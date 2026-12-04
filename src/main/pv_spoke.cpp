// See pv_spoke.h.
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dbghelp.h>

#include "pv_spoke.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <io.h>
#include <mutex>
#include <string>
#include <thread>

#include "pvproto.h"
#include "render/rt64_offscreen_swap_chain.h"

#include <librecomp/game.hpp>
#include <librecomp/gbcart.hpp>
#include <ultramodern/ultramodern.hpp>

#define PV_LOG(...)                   \
    do {                              \
        std::fprintf(stderr, "[PV] "); \
        std::fprintf(stderr, __VA_ARGS__); \
        std::fprintf(stderr, "\n");   \
    } while (0)

extern "C" const char* pkmnstadium_trace_at(uint64_t idx);
extern "C" uint64_t pkmnstadium_trace_write_idx(void);
extern "C" uint32_t pkmnstadium_trace_capacity(void);

namespace pkmnstadium::pv_spoke {
namespace {

constexpr char game_id[] = "pokestadium";
constexpr uintmax_t save_bytes = 0x20000; // 1 Mbit FlashRAM
constexpr uintmax_t rom_bytes = 32u * 1024 * 1024;
constexpr uint32_t console_bytes = 8u * 1024 * 1024;

// A host that stops reading must not freeze the game: a write gets this long,
// then the host counts as gone.
constexpr DWORD write_timeout_ms = 1000;

// The game saves in many small steps, and some saves change its own memory and one or
// two Game Boy cartridges. A save is finished when no step followed for this long: when
// Pokemon go to the console's storage, almost 200 ms lie between its own memory and the
// cartridge.
constexpr int64_t save_quiet_ms = 500;
// How long a save may take to finish. The host waits 3 s for a flush, 2 s for the end.
constexpr ULONGLONG flush_limit_ms = 2500;
constexpr ULONGLONG exit_limit_ms = 1000;

// Ending with abort()'s usual code 3 would look like PV_EXIT_HOST_LOST.
constexpr UINT exit_aborted = 0x40000015; // STATUS_FATAL_APP_EXIT

struct Message {
    uint16_t type = 0;
    uint16_t flags = 0;
    std::vector<uint8_t> payload;
};

struct State {
    std::string instance_id;
    std::filesystem::path rom;
    std::filesystem::path save;

    HANDLE pipe = INVALID_HANDLE_VALUE;
    HANDLE read_event = nullptr;
    HANDLE write_event = nullptr;
    HANDLE frame_event = nullptr;
    void* frames = nullptr;
    std::mutex write_mutex;
    std::atomic<bool> pipe_lost{false};
    ULONGLONG start_ticks = 0;

    std::atomic<uint64_t> pads[PV_PAD_PORTS]; // PvPad bytes
    std::atomic<bool> rumble[PV_PAD_PORTS];
    std::atomic<float> volume{0.0f};
    std::atomic<uint64_t> sequence{0};
    std::atomic<const uint8_t*> memory{nullptr}; // the console's, once the game runs

    // Present thread writes, graphics thread reads once per period.
    std::mutex stats_mutex;
    std::vector<float> copy_ms;
    std::vector<float> age_ms;
    uint64_t skipped_before = 0;
};
State& state = *new State; // never destroyed: other threads use it until the process ends

std::string win_error(DWORD code) {
    char buf[256] = {0};
    DWORD n = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code, 0, buf,
                             sizeof(buf), nullptr);
    while (n > 0 && (buf[n - 1] == '\r' || buf[n - 1] == '\n')) buf[--n] = '\0';
    return std::string(buf) + " (" + std::to_string(code) + ")";
}

// Destructors and exit handlers would wait for threads that never end.
[[noreturn]] void end_process(UINT code) {
    std::fflush(stdout);
    std::fflush(stderr);
    TerminateProcess(GetCurrentProcess(), code);
    for (;;) Sleep(INFINITE);
}

// ---- Pipe -------------------------------------------------------------------

bool pipe_write(const std::vector<uint8_t>& data) {
    std::lock_guard lock(state.write_mutex);
    size_t done = 0;
    while (done < data.size()) {
        if (state.pipe_lost) return false;
        OVERLAPPED ov = {};
        ov.hEvent = state.write_event;
        ResetEvent(state.write_event);
        DWORD written = 0;
        if (!WriteFile(state.pipe, data.data() + done, DWORD(data.size() - done), nullptr, &ov)) {
            if (GetLastError() != ERROR_IO_PENDING) {
                state.pipe_lost = true;
                return false;
            }
            if (WaitForSingleObject(state.write_event, write_timeout_ms) != WAIT_OBJECT_0) {
                CancelIoEx(state.pipe, &ov);
                GetOverlappedResult(state.pipe, &ov, &written, TRUE);
                PV_LOG("pipe write timed out, the host is not reading");
                state.pipe_lost = true;
                CancelIoEx(state.pipe, nullptr); // wakes the reader, which ends the game
                return false;
            }
        }
        if (!GetOverlappedResult(state.pipe, &ov, &written, TRUE) || written == 0) {
            state.pipe_lost = true;
            return false;
        }
        done += written;
    }
    return true;
}

bool pipe_read(uint8_t* data, size_t size, DWORD timeout_ms) {
    size_t done = 0;
    while (done < size) {
        if (state.pipe_lost) return false;
        OVERLAPPED ov = {};
        ov.hEvent = state.read_event;
        ResetEvent(state.read_event);
        DWORD got = 0;
        if (!ReadFile(state.pipe, data + done, DWORD(size - done), nullptr, &ov)) {
            if (GetLastError() != ERROR_IO_PENDING) return false;
            if (WaitForSingleObject(state.read_event, timeout_ms) != WAIT_OBJECT_0) {
                CancelIoEx(state.pipe, &ov);
                GetOverlappedResult(state.pipe, &ov, &got, TRUE);
                return false;
            }
        }
        if (!GetOverlappedResult(state.pipe, &ov, &got, TRUE) || got == 0) return false;
        done += got;
    }
    return true;
}

bool send(uint16_t type, uint16_t flags, const void* payload, size_t size, const char* text = "") {
    if (state.pipe == INVALID_HANDLE_VALUE) return false;
    const size_t text_size = std::strlen(text);
    std::vector<uint8_t> data(PV_MSG_HEADER_SIZE + size + text_size);
    pv_encode_header(data.data(), uint32_t(size + text_size), type, flags);
    std::memcpy(data.data() + PV_MSG_HEADER_SIZE, payload, size);
    std::memcpy(data.data() + PV_MSG_HEADER_SIZE + size, text, text_size);
    return pipe_write(data);
}

void send_error(uint32_t code, bool fatal, const char* text) {
    PV_LOG("error %u%s: %s", code, fatal ? " (fatal)" : "", text);
    const PvError error = {code};
    send(PV_MSG_ERROR, fatal ? PV_FLAG_FATAL : 0, &error, sizeof(error), text);
}

bool read_message(Message& out, DWORD timeout_ms) {
    uint8_t raw[PV_MSG_HEADER_SIZE];
    if (!pipe_read(raw, sizeof(raw), timeout_ms)) return false;
    const PvMsgHeader header = pv_decode_header(raw);
    if (header.length > PV_MSG_MAX_PAYLOAD) {
        PV_LOG("message 0x%04X is too long (%u bytes)", header.type, header.length);
        return false;
    }
    out.type = header.type;
    out.flags = header.flags;
    out.payload.assign(header.length, 0);
    return header.length == 0 || pipe_read(out.payload.data(), header.length, timeout_ms);
}

std::string error_text(const Message& m) {
    if (m.payload.size() <= sizeof(PvError)) return "";
    return std::string(m.payload.begin() + sizeof(PvError), m.payload.end());
}

template <typename T>
bool decode(const Message& m, T& out) {
    if (m.payload.size() < sizeof(T)) {
        send_error(PV_ERR_BAD_MESSAGE, false, ("message " + std::to_string(m.type) + " is too short").c_str());
        return false;
    }
    std::memcpy(&out, m.payload.data(), sizeof(T));
    return true;
}

// ---- Messages while the game runs ---------------------------------------------

uint64_t pack(const PvPad& pad) {
    uint64_t bits = 0;
    static_assert(sizeof(bits) == sizeof(pad));
    std::memcpy(&bits, &pad, sizeof(pad));
    return bits;
}

uint64_t save_changes() {
    return ultramodern::save_changes() + librecomp::gbcart::save_changes();
}

// Writes Stadium's save and the Game Boy saves, as they are between two saves of the
// game: all of them belong together. Returns why it failed, or an empty text. Nothing
// changes the files afterwards when this is the final time.
std::string flush_saves(bool final_flush) {
    const ULONGLONG deadline = GetTickCount64() + (final_flush ? exit_limit_ms : flush_limit_ms);
    std::string problem = "the game is still saving";
    uint64_t before = 0;
    for (;;) {
        before = save_changes();
        if (ultramodern::ms_since_save_change() >= save_quiet_ms && librecomp::gbcart::saves_settled()) {
            problem.clear();
            if (!ultramodern::flush_save_file()) problem = "failed to write the save file";
            const std::array<bool, 4> written = librecomp::gbcart::flush_all();
            for (size_t port = 0; port < written.size(); port++) {
                if (!written[port]) problem = "failed to write the save in port " + std::to_string(port + 1);
            }
            // A save that began meanwhile may be in one file and not in the other.
            if (save_changes() == before) break;
            problem = "the game is still saving";
        }
        if (GetTickCount64() >= deadline) break;
        Sleep(10);
    }
    if (final_flush) {
        ultramodern::flush_save_file(true);
        librecomp::gbcart::close_all();
        if (save_changes() != before) problem = "the game is still saving";
    }
    return problem;
}

// For tests: the console's memory by its address in the game, and the RAM of the
// cartridge in port n at 0x10000 * (n - 1).
void send_memory(const PvRamRead& request) {
    PvRamData answer = {request.request_id, request.region, request.address, 0, PV_ERR_BAD_MESSAGE};
    std::vector<uint8_t> data(sizeof(answer));
    if (request.length <= PV_DEBUG_RAM_MAX) {
        std::vector<uint8_t> bytes(request.length);
        bool ok = false;
        if (request.region == PV_MEM_CART_RAM) {
            ok = librecomp::gbcart::read_ram(int(request.address >> 16), request.address & 0xFFFF, bytes.size(),
                                             bytes.data());
        } else if (request.region == PV_MEM_BUS) {
            const uint32_t offset = request.address - 0x80000000u;
            const uint8_t* memory = state.memory;
            ok = memory != nullptr && offset < console_bytes && request.length <= console_bytes - offset;
            // Words are kept in the byte order of this machine.
            for (uint32_t i = 0; ok && i < request.length; i++) bytes[i] = memory[(offset + i) ^ 3];
        }
        if (ok) {
            answer.length = request.length;
            answer.status = PV_ERR_NONE;
            data.insert(data.end(), bytes.begin(), bytes.end());
        }
    }
    std::memcpy(data.data(), &answer, sizeof(answer));
    send(PV_MSG_DEBUG_RAM_DATA, 0, data.data(), data.size());
}

[[noreturn]] void finish(UINT code) {
    state.volume = 0.0f;
    const std::string problem = flush_saves(true);
    const bool saved = problem.empty();
    if (!saved) send_error(PV_ERR_SAVE_WRITE, false, problem.c_str());
    PV_LOG("ending with code %u, saves %s", code, saved ? "written" : "NOT written");
    // A host must not store a save that isn't there.
    end_process(!saved && code == PV_EXIT_OK ? PV_EXIT_ERROR : code);
}

void handle(const Message& m) {
    switch (m.type) {
    case PV_MSG_PAD: {
        PvPad pad;
        if (decode(m, pad) && pad.port < PV_PAD_PORTS) state.pads[pad.port] = pack(pad);
        break;
    }
    case PV_MSG_VOLUME: {
        PvVolume volume;
        if (decode(m, volume)) state.volume = volume.muted ? 0.0f : std::min<int>(volume.percent, 100) / 100.0f;
        break;
    }
    case PV_MSG_SAVE_FLUSH: {
        PvSaveFlush request;
        if (!decode(m, request)) break;
        const ULONGLONG begin = GetTickCount64();
        const std::string problem = flush_saves(false);
        const bool ok = problem.empty();
        if (!ok) send_error(PV_ERR_SAVE_WRITE, false, problem.c_str());
        const PvSaveFlushAck ack = {request.request_id, uint32_t(ok ? PV_ERR_NONE : PV_ERR_SAVE_WRITE)};
        send(PV_MSG_SAVE_FLUSH_ACK, 0, &ack, sizeof(ack));
        PV_LOG("save flush %u: %s after %llu ms", request.request_id, ok ? "ok" : "failed", GetTickCount64() - begin);
        break;
    }
    case PV_MSG_EXIT:
        PV_LOG("the host asked the game to end");
        finish(PV_EXIT_OK);
    case PV_MSG_ERROR:
        PV_LOG("host error: %s", error_text(m).c_str());
        if (m.flags & PV_FLAG_FATAL) finish(PV_EXIT_ERROR);
        break;
    case PV_MSG_DEBUG_RAM_READ: {
        PvRamRead request;
        if (decode(m, request)) send_memory(request);
        break;
    }
    case PV_MSG_DEBUG_RAM_WRITE:
    case PV_MSG_DEBUG_INPUT_SCRIPT:
    case PV_MSG_LINK_ATTACH:
    case PV_MSG_LINK_DETACH:
    case PV_MSG_LINK_PACKET:
        PV_LOG("ignored message 0x%04X, it is for Game Boy games", m.type);
        break;
    default:
        send_error(PV_ERR_BAD_MESSAGE, false, ("unknown message type " + std::to_string(m.type)).c_str());
        break;
    }
}

// The game's own threads may hang or wait for the GPU. This one never does, so
// that the host can always get the save and end the game.
void reader_main() {
    Message m;
    while (read_message(m, INFINITE)) handle(m);
    PV_LOG("the host is gone");
    finish(PV_EXIT_HOST_LOST);
}

void heartbeat_main() {
    for (;;) {
        PvHeartbeat beat = {};
        beat.frame_sequence = state.sequence;
        beat.uptime_ms = uint32_t(GetTickCount64() - state.start_ticks);
        send(PV_MSG_HEARTBEAT, 0, &beat, sizeof(beat));
        Sleep(1000);
    }
}

// ---- Start --------------------------------------------------------------------

// Settings meant for developers can make the game write files, open ports or
// change its behaviour. Only the Transfer Pak's come from the host.
void clean_environment() {
    std::vector<std::wstring> drop;
    wchar_t* block = GetEnvironmentStringsW();
    if (block == nullptr) return;
    for (const wchar_t* entry = block; *entry; entry += wcslen(entry) + 1) {
        const std::wstring text(entry);
        const size_t end = text.find(L'=', 1);
        if (end == std::wstring::npos) continue;
        std::wstring name = text.substr(0, end);
        for (wchar_t& c : name) c = towupper(c);
        const auto starts = [&](const wchar_t* prefix) { return name.rfind(prefix, 0) == 0; };
        if (!starts(L"PSR_") && !starts(L"RECOMP_") && !starts(L"N64RECOMP_") && !starts(L"N64MR_") &&
            !starts(L"RT64_") && !starts(L"SDL_"))
            continue;
        bool keep = false;
        for (wchar_t port = L'1'; port <= L'4'; port++) {
            const std::wstring pak = std::wstring(L"PSR_TRANSFER_PAK_P") + port;
            keep = keep || name == pak + L"_ROM" || name == pak + L"_SAVE";
        }
        if (!keep) drop.push_back(name);
    }
    FreeEnvironmentStringsW(block);
    for (const std::wstring& name : drop) _wputenv_s(name.c_str(), L"");
}

bool open_log() {
    char name[PV_IPC_NAME_MAX];
    const wchar_t* base = _wgetenv(L"LOCALAPPDATA");
    if (base == nullptr || !pv_log_file_name(name, sizeof(name), state.instance_id.c_str())) return false;
    const std::filesystem::path dir = std::filesystem::path(base) / PV_DATA_DIR_NAME / PV_LOGS_DIR_NAME;
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const std::filesystem::path file = dir / name;
    // A program without a console has no stdout to redirect until it is opened once.
    if (!_wfreopen(file.c_str(), L"w", stdout) || !_wfreopen(L"NUL", L"w", stderr)) {
        _wfreopen(L"NUL", L"w", stdout);
        _wfreopen(L"NUL", L"w", stderr);
        return false;
    }
    if (_dup2(_fileno(stdout), _fileno(stderr)) < 0) return false;
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    return true;
}

[[noreturn]] void usage(const char* problem) {
    std::fprintf(stderr,
                 "%s\n"
                 "This program is started by its host:\n"
                 "  --pv-instance ID   names the host's pipe and shared memory\n"
                 "  --rom FILE         Pokemon Stadium (US v1.0), .z64\n"
                 "  --save FILE        the save file, created when the game saves\n",
                 problem);
    end_process(PV_EXIT_ARGS);
}

// The host made the pipe before it started us.
void connect() {
    char name[PV_IPC_NAME_MAX];
    pv_pipe_name(name, sizeof(name), state.instance_id.c_str());
    const ULONGLONG deadline = GetTickCount64() + 5000;
    for (;;) {
        state.pipe = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED,
                                 nullptr);
        if (state.pipe != INVALID_HANDLE_VALUE) break;
        const DWORD error = GetLastError();
        if (GetTickCount64() > deadline || (error != ERROR_PIPE_BUSY && error != ERROR_FILE_NOT_FOUND)) {
            PV_LOG("cannot open %s: %s", name, win_error(error).c_str());
            end_process(PV_EXIT_ERROR);
        }
        Sleep(50);
    }

    PvHello hello = {};
    hello.protocol_version = PV_PROTOCOL_VERSION;
    hello.pid = GetCurrentProcessId();
    std::snprintf(hello.game_id, sizeof(hello.game_id), "%s", game_id);
    std::snprintf(hello.instance_id, sizeof(hello.instance_id), "%s", state.instance_id.c_str());
    Message reply;
    if (!send(PV_MSG_HELLO, 0, &hello, sizeof(hello)) || !read_message(reply, 10000)) {
        PV_LOG("no answer from the host");
        end_process(PV_EXIT_ERROR);
    }
    if (reply.type == PV_MSG_ERROR) {
        PV_LOG("the host refused the connection: %s", error_text(reply).c_str());
        end_process(PV_EXIT_ERROR);
    }
    PvHello host;
    if (reply.type != PV_MSG_HELLO || !decode(reply, host)) fail(PV_ERR_BAD_MESSAGE, "expected HELLO");
    if (host.protocol_version != PV_PROTOCOL_VERSION) {
        fail(PV_ERR_VERSION, ("protocol version mismatch: game " + std::to_string(PV_PROTOCOL_VERSION) + ", host " +
                              std::to_string(host.protocol_version)).c_str());
    }
    host.instance_id[sizeof(host.instance_id) - 1] = '\0';
    if (state.instance_id != host.instance_id) fail(PV_ERR_BAD_MESSAGE, "HELLO is for another instance");
    PV_LOG("connected, protocol %u, host pid %u", PV_PROTOCOL_VERSION, host.pid);
}

void open_frames() {
    char name[PV_IPC_NAME_MAX];
    pv_frame_shm_name(name, sizeof(name), state.instance_id.c_str());
    const HANDLE mapping = OpenFileMappingA(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, name);
    if (mapping) state.frames = MapViewOfFile(mapping, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, PV_FRAME_SHM_BYTES);
    if (!state.frames) fail(PV_ERR_IPC, ("cannot open the picture memory: " + win_error(GetLastError())).c_str());
    pv_frame_event_name(name, sizeof(name), state.instance_id.c_str());
    state.frame_event = OpenEventA(EVENT_MODIFY_STATE, FALSE, name);
    if (!state.frame_event) fail(PV_ERR_IPC, ("cannot open the picture event: " + win_error(GetLastError())).c_str());
    if (!pv_frame_init(state.frames, picture_width, picture_height)) fail(PV_ERR_IPC, "the picture does not fit");
}

// ---- Crashes ------------------------------------------------------------------

void log_address(int index, uint64_t address) {
    HMODULE module = nullptr;
    char name[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<const char*>(address), &module))
        GetModuleFileNameA(module, name, sizeof(name));
    const char* file = std::strrchr(name, '\\');
    PV_LOG("  #%02d %s+0x%llX", index, file ? file + 1 : name,
           (unsigned long long)(module ? address - reinterpret_cast<uint64_t>(module) : address));
}

// Logs where it happened and ends the process: no dialog, no report, no dump.
// The save is not written, what the game had in memory can't be trusted.
LONG WINAPI crash_filter(EXCEPTION_POINTERS* info) {
    static std::atomic<bool> entered{false};
    if (entered.exchange(true)) {
        TerminateProcess(GetCurrentProcess(), info->ExceptionRecord->ExceptionCode);
        return EXCEPTION_EXECUTE_HANDLER;
    }
    const EXCEPTION_RECORD& record = *info->ExceptionRecord;
    PV_LOG("crash 0x%08lX at %p, thread %lu", record.ExceptionCode, record.ExceptionAddress, GetCurrentThreadId());
    if (record.ExceptionCode == EXCEPTION_ACCESS_VIOLATION && record.NumberParameters >= 2) {
        const ULONG_PTR kind = record.ExceptionInformation[0];
        PV_LOG("  %s address 0x%llX", kind == 0 ? "reading" : kind == 1 ? "writing" : "running",
               (unsigned long long)record.ExceptionInformation[1]);
    }
    // Offsets in the exe; the .pdb of the build turns them into names.
    CONTEXT context = *info->ContextRecord;
    for (int i = 0; i < 24 && context.Rip != 0; i++) {
        log_address(i, context.Rip);
        DWORD64 base = 0;
        RUNTIME_FUNCTION* function = RtlLookupFunctionEntry(context.Rip, &base, nullptr);
        if (function == nullptr) break;
        void* handler_data = nullptr;
        DWORD64 frame = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, context.Rip, function, &context, &handler_data, &frame, nullptr);
    }
    TerminateProcess(GetCurrentProcess(), record.ExceptionCode);
    return EXCEPTION_EXECUTE_HANDLER;
}

void install_crash_handlers() {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    SetUnhandledExceptionFilter(crash_filter);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    std::signal(SIGABRT, [](int) {
        PV_LOG("the game aborted, see the lines above");
        end_process(exit_aborted);
    });
    _set_invalid_parameter_handler([](const wchar_t*, const wchar_t*, const wchar_t*, unsigned, uintptr_t) {
        PV_LOG("a C library function got an invalid parameter");
        end_process(exit_aborted);
    });
    _set_purecall_handler([] {
        PV_LOG("pure virtual call");
        end_process(exit_aborted);
    });
    // Nothing exits the normal way on purpose: whoever calls exit() gave up.
    const auto gave_up = [] {
        PV_LOG("the game gave up, see the lines above");
        end_process(PV_EXIT_ERROR);
    };
    std::atexit(gave_up);
    std::at_quick_exit(gave_up);
}

// ---- Picture --------------------------------------------------------------------

void publish(const RT64::OffscreenFrame& frame) {
    const uint64_t sequence = state.sequence + 1;
    pv_frame_publish(state.frames, sequence, frame.pixels, frame.rowBytes);
    state.sequence = sequence;
    SetEvent(state.frame_event);
    if (sequence == 1) PV_LOG("first picture after %llu ms", GetTickCount64() - state.start_ticks);

    const auto now = std::chrono::steady_clock::now();
    using Ms = std::chrono::duration<float, std::milli>;
    std::lock_guard lock(state.stats_mutex);
    state.copy_ms.push_back(Ms(now - frame.drawTime).count());
    state.age_ms.push_back(Ms(now - frame.screenTime).count());
}

} // namespace

void start(int argc, char** argv) {
    state.start_ticks = GetTickCount64();
    clean_environment();

    for (int i = 1; i < argc; i++) {
        const std::string name = argv[i];
        if (i + 1 >= argc) usage(("missing value for " + name).c_str());
        const char* value = argv[++i];
        if (name == "--pv-instance") state.instance_id = value;
        else if (name == "--rom") state.rom = std::filesystem::u8path(value);
        else if (name == "--save") state.save = std::filesystem::u8path(value);
        else usage(("unknown option " + name).c_str());
    }
    if (!pv_instance_id_valid(state.instance_id.c_str())) usage("--pv-instance is missing or invalid");
    if (state.rom.empty() || state.save.empty()) usage("--rom and --save are required");

    const bool logging = open_log();
    install_crash_handlers();

    PvPad idle = {};
    state.pads[0] = pack(idle);
    idle.flags = PV_PAD_UNPLUGGED;
    for (uint32_t port = 1; port < PV_PAD_PORTS; port++) state.pads[port] = pack(idle);

    state.read_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    state.write_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    connect();
    if (!logging) send_error(PV_ERR_INTERNAL, false, "the log file can't be written");
    open_frames();

    std::error_code ec;
    if (std::filesystem::exists(state.save, ec) && std::filesystem::file_size(state.save, ec) != save_bytes)
        fail(PV_ERR_SAVE_READ, "the save file is not 131072 bytes long");

    ultramodern::set_external_save_file(state.save); // before the host can ask for it
    std::thread(reader_main).detach();
    std::thread(heartbeat_main).detach();
}

std::vector<uint8_t> read_rom() {
    std::error_code ec;
    if (std::filesystem::file_size(state.rom, ec) != rom_bytes || ec)
        fail(PV_ERR_ROM, "the ROM is missing or not 32 MiB long");
    std::vector<uint8_t> data(rom_bytes);
    std::ifstream file(state.rom, std::ios::binary);
    if (!file.read(reinterpret_cast<char*>(data.data()), data.size())) fail(PV_ERR_ROM, "the ROM can't be read");
    return data;
}

void fail(uint32_t code, const char* text) {
    send_error(code, true, text);
    end_process(PV_EXIT_ERROR);
}

void report(const char* text) {
    // The runtime tells us in words only. Find out whether it was about the save.
    const bool save_failed = !ultramodern::flush_save_file();
    send_error(save_failed ? PV_ERR_SAVE_WRITE : PV_ERR_INTERNAL, false, text);
}

Pad pad(int port) {
    Pad out;
    if (port < 0 || port >= int(PV_PAD_PORTS)) return out;
    PvPad raw;
    const uint64_t bits = state.pads[port];
    std::memcpy(&raw, &bits, sizeof(raw));
    out.plugged = (raw.flags & PV_PAD_UNPLUGGED) == 0;
    if (out.plugged) {
        out.buttons = raw.buttons;
        out.x = raw.axis_x;
        out.y = raw.axis_y;
    }
    return out;
}

void set_rumble(int port, bool on) {
    if (port < 0 || port >= int(PV_PAD_PORTS) || state.rumble[port].exchange(on) == on) return;
    const PvRumble rumble = {uint8_t(port), uint8_t(on ? 1 : 0), 0};
    send(PV_MSG_RUMBLE, 0, &rumble, sizeof(rumble));
}

float volume() { return state.volume; }

void set_memory(const uint8_t* memory) { state.memory = memory; }

void enable_picture() {
    RT64::SetOffscreenOutput({picture_width, picture_height, publish});
}

void log_picture_stats(double seconds) {
    std::vector<float> copy, age;
    {
        std::lock_guard lock(state.stats_mutex);
        copy.swap(state.copy_ms);
        age.swap(state.age_ms);
    }
    const uint64_t skipped_total = RT64::offscreenSkippedFrames;
    const uint64_t skipped = skipped_total - state.skipped_before;
    state.skipped_before = skipped_total;
    const auto average = [](const std::vector<float>& v) {
        double sum = 0;
        for (float x : v) sum += x;
        return v.empty() ? 0.0 : sum / double(v.size());
    };
    const auto p99 = [](std::vector<float>& v) {
        if (v.empty()) return 0.0f;
        std::sort(v.begin(), v.end());
        return v[std::min(v.size() - 1, v.size() * 99 / 100)];
    };
    const auto over = [](const std::vector<float>& v, float limit) {
        return int(std::count_if(v.begin(), v.end(), [&](float x) { return x > limit; }));
    };
    std::fprintf(stderr,
                 "[picture-stats] %.1f published/s, %llu skipped; copy and publish avg %.2f ms p99 %.2f ms, %d over 8 ms; "
                 "age avg %.1f ms p99 %.1f ms, %d over 33 ms\n",
                 double(copy.size()) / seconds, (unsigned long long)skipped, average(copy), p99(copy), over(copy, 8.0f),
                 average(age), p99(age), over(age, 33.4f));
}

} // namespace pkmnstadium::pv_spoke

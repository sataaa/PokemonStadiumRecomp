// transfer_pak.cpp — PSR-specific Transfer Pak config glue.
//
// The Game Boy cartridge model (MBC1/3/5 + battery RAM + open-bus padding) and
// the libultra accessory HLE (__osContRamRead/Write, __osPfsGetStatus) now live
// in the shared engine: librecomp/src/gbcart.cpp + gbpak.cpp. This file used to
// carry its own copy of all of that; it was the origin those were promoted from,
// but the duplicate drifted (issue #17). PSR now uses the shared model, and this
// file is reduced to the only PSR-specific part: reading launcher.cfg (per-port
// GB ROM + save paths, with PSR_TRANSFER_PAK_P*_ROM/SAVE env overrides) and
// registering the carts with librecomp::gbcart.
#include "transfer_pak.h"

#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>

#include "librecomp/gbcart.hpp"

#include "app_paths.h"
#ifdef PV_SPOKE
#include <cstdint>

#include "pvproto.h"
#include "pv_spoke.h"
#else
#include "gen1recomp_bridge.h"
#include "save_backup.h"
#endif

namespace pkmnstadium::transfer_pak {
namespace {
    constexpr int port_count = 4;

    std::once_flag config_once;

#ifdef PV_SPOKE
    // The check Pokemon Red, Blue and Yellow make themselves when they load a save.
    // Stadium stores a wrong checksum first and the right one at the end.
    bool is_complete_save(const uint8_t* ram, size_t size) {
        if (size != 0x8000) {
            return false;
        }
        uint8_t sum = 0;
        for (size_t i = 0x2598; i < 0x3523; i++) {
            sum = static_cast<uint8_t>(sum + ram[i]);
        }
        return static_cast<uint8_t>(~sum) == ram[0x3523];
    }

    std::filesystem::path wide_variable(const std::wstring& name) {
        const wchar_t* value = _wgetenv(name.c_str());
        return value == nullptr ? std::filesystem::path{} : std::filesystem::path{value};
    }

    // Only what the host puts in the environment, and all of it or no game: a port
    // that silently stays empty, or a blank save, would cost the player Pokemon.
    void load_config() {
        librecomp::gbcart::set_save_check(is_complete_save);
        for (int port = 0; port < port_count; port++) {
            const std::wstring prefix = L"PSR_TRANSFER_PAK_P" + std::to_wstring(port + 1);
            const std::filesystem::path rom = wide_variable(prefix + L"_ROM");
            const std::filesystem::path save = wide_variable(prefix + L"_SAVE");
            if (rom.empty() && save.empty()) {
                continue;
            }
            const std::string name = "Transfer Pak, port " + std::to_string(port + 1) + ": ";
            if (rom.empty() || save.empty()) {
                pv_spoke::fail(rom.empty() ? PV_ERR_ROM : PV_ERR_SAVE_READ,
                               (name + (rom.empty() ? "a save without a ROM" : "a ROM without a save")).c_str());
            }
            std::error_code ec;
            if (!std::filesystem::is_regular_file(rom, ec)) {
                pv_spoke::fail(PV_ERR_ROM, (name + "the ROM is missing").c_str());
            }
            std::string error;
            if (!librecomp::gbcart::set_cart(port, rom, save, true, &error)) {
                // The ROM is checked first: what is wrong with a save names the save.
                const bool save_problem = error.rfind("the save ", 0) == 0;
                pv_spoke::fail(save_problem ? PV_ERR_SAVE_READ : PV_ERR_ROM, (name + error).c_str());
            }
        }
    }
#else
    std::string trim(std::string value) {
        while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front()))) {
            value.erase(value.begin());
        }
        while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) {
            value.pop_back();
        }
        if (value.size() >= 2 &&
            ((value.front() == '"' && value.back() == '"') ||
             (value.front() == '\'' && value.back() == '\''))) {
            value = value.substr(1, value.size() - 2);
        }
        return value;
    }

    std::string lower(std::string value) {
        for (char& ch : value) {
            ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        }
        return value;
    }

    std::unordered_map<std::string, std::string> read_config_file(
        const std::filesystem::path& path) {
        std::unordered_map<std::string, std::string> values;
        std::ifstream file(path);
        if (!file) {
            return values;
        }

        std::string line;
        while (std::getline(file, line)) {
            const size_t comment = line.find_first_of("#;");
            if (comment != std::string::npos) {
                line.resize(comment);
            }
            line = trim(line);
            if (line.empty() || line.front() == '[') {
                continue;
            }
            const size_t separator = line.find('=');
            if (separator == std::string::npos) {
                continue;
            }
            std::string key = lower(trim(line.substr(0, separator)));
            std::string value = trim(line.substr(separator + 1));
            if (!key.empty() && !value.empty()) {
                values[std::move(key)] = std::move(value);
            }
        }
        return values;
    }

    std::filesystem::path make_path(const std::string& value,
                                    const std::filesystem::path& base) {
        if (value.empty()) {
            return {};
        }
        std::filesystem::path path(value);
        return path.is_relative() ? base / path : path;
    }

    std::filesystem::path port_path(
        int port,
        const char* env_suffix,
        const char* config_suffix,
        const std::unordered_map<std::string, std::string>& config,
        const std::filesystem::path& config_base) {
        const std::string env_name =
            "PSR_TRANSFER_PAK_P" + std::to_string(port + 1) + "_" + env_suffix;
        if (const char* env = std::getenv(env_name.c_str()); env != nullptr && env[0] != '\0') {
            return make_path(env, std::filesystem::current_path());
        }

        const std::string config_name =
            "p" + std::to_string(port + 1) + "_" + config_suffix;
        auto it = config.find(config_name);
        return it == config.end() ? std::filesystem::path{} : make_path(it->second, config_base);
    }

    void load_config() {
        // Next to the exe, matching the launcher's writer
        // (recompui_launcher.cpp) so the emulated Transfer Pak reads the same
        // launcher.cfg the GUI writes, regardless of the process's working dir.
        const std::filesystem::path config_path =
            pkmnstadium::exe_dir() / "launcher.cfg";
        const auto config = read_config_file(config_path);

        for (int port = 0; port < port_count; port++) {
            const std::filesystem::path rom =
                port_path(port, "ROM", "rom", config, config_path.parent_path());
            std::filesystem::path save =
                port_path(port, "SAVE", "save", config, config_path.parent_path());
            if (rom.empty()) {
                continue;
            }
            if (save.empty()) {
                // No save chosen: use <rom>.sav next to the ROM, the emulator
                // convention, instead of memory-only cart RAM that is lost at exit.
                save = rom;
                save.replace_extension(".sav");
            }
            if (gen1recomp::is_slot(save)) {
                save = gen1recomp::prepare_cart(port, save);
                if (save.empty()) {
                    continue;
                }
            } else {
                backup_save(save, save.stem().string());
            }
            // Hand off to the shared cart model; it loads the file, picks the
            // MBC, and logs "[gbcart] port N configured".
            librecomp::gbcart::set_cart(port, rom, save);
        }
    }
#endif // PV_SPOKE

    void ensure_configured() {
        std::call_once(config_once, load_config);
    }
}

void initialize() {
    ensure_configured();
}

bool has_transfer_pak(int port) {
    ensure_configured();
    return librecomp::gbcart::has_pak(port);
}

void shutdown() {
#ifdef PV_SPOKE
    librecomp::gbcart::flush_all();
#else
    if (std::getenv("PSR_GBRING") != nullptr) {
        librecomp::gbcart::ring_dump(app_file("gbcart_ring.txt").string().c_str(), 0);
    }
    librecomp::gbcart::flush_all();
    gen1recomp::finish_all();
#endif
}
}

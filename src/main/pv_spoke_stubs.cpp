// What the runner asks of the parts that are left out of the PV_SPOKE build:
// the debug server, crash reports, netplay and the launcher.

#include <cstdio>

#include "debug_server.h"

namespace pkmnstadium::dbg {

std::atomic<bool>     g_fast_forward{false};
std::atomic<bool>     g_enable_instant_present_request{false};
std::atomic<uint64_t> g_vi_ticks{0};
std::atomic<uint64_t> g_frame_count{0};

std::atomic<uint64_t> g_send_dl_count{0};
std::atomic<uint64_t> g_update_screen_count{0};
std::atomic<uint64_t> g_send_dl_audio_count{0};
std::atomic<uint64_t> g_send_dl_gfx_count{0};
std::atomic<uint64_t> g_send_dl_other_count{0};

} // namespace pkmnstadium::dbg

// Reports are files; the log gets the reason instead.
extern "C" void psr_post_mortem_dump(const char* reason, void*) {
    std::fprintf(stderr, "[PV] report asked for: %s\n", reason ? reason : "?");
}

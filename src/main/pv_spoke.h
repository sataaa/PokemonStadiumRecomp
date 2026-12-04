// The game as a child process of a host program: no window, no menus, no files
// of its own. The host gives it a ROM and a save file, sends the controllers'
// state and the volume over a named pipe, and takes the picture from shared
// memory. The messages are defined in include/pvproto.h.
//
// Only built with -DPV_SPOKE=ON (Windows).
#pragma once

#include <cstdint>
#include <filesystem>
#include <vector>

namespace pkmnstadium::pv_spoke {

struct Pad {
    bool plugged = false;
    uint32_t buttons = 0; // PV_PAD_*
    int8_t x = 0;         // right positive
    int8_t y = 0;         // up positive
};

// Reads the command line, opens the log and connects to the host. Ends the
// process if any of it fails.
void start(int argc, char** argv);

// The ROM the host named. Ends the process if it can't be read.
std::vector<uint8_t> read_rom();

// Tells the host why, then ends the process. `code` is a PvErrorCode.
[[noreturn]] void fail(uint32_t code, const char* text);

// Passes a message from the runtime on to the host. The game goes on.
void report(const char* text);

Pad pad(int port);
void set_rumble(int port, bool on);

// 0 until the host has sent a volume, so that a muted game never makes a sound.
float volume();

// The console's memory, so that the host's tests can read it.
void set_memory(const uint8_t* memory);

// Output size of the picture, and the callback RT64 gives each one to.
constexpr uint32_t picture_width = 960;
constexpr uint32_t picture_height = 720;
void enable_picture();

// Writes one line of picture statistics to the log and starts the next period.
void log_picture_stats(double seconds);

} // namespace pkmnstadium::pv_spoke

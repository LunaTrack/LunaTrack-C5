#pragma once

#include <cstddef>
#include <cstdint>

namespace c5::log_ring {

// The C5 and AG32 log lines of the last few seconds, in RAM, for LOG forwarding
// to the PC (facial_v2_hdl protocol/v2/CONTROL_UDP.md) and the setup page.
// install() hooks esp_log: every ESP_LOGx line still goes to the console and
// is also copied here; the AG32's lines arrive over UART1 and are pushed by
// the AG32 link. The ring keeps the newest lines and overwrites the oldest;
// a reader that falls behind learns how many it missed.

enum Source : std::uint8_t {
    SOURCE_C5 = 0U,
    SOURCE_AG32 = 1U,
};

// Levels as in LOG: 0 error, 1 warning, 2 info, 3 debug (verbose counts as debug).
constexpr std::size_t TEXT_MAX_BYTES = 200U;

struct Line {
    std::uint32_t sequence = 0U;
    std::uint32_t uptime_ms = 0U;
    std::uint16_t dropped = 0U; // lines the source itself dropped before this one
    std::uint8_t  source = 0U;
    std::uint8_t  level = 0U;
    std::uint8_t  length = 0U;
    char          text[TEXT_MAX_BYTES] = {};
};

// Hooks esp_log. Call once, early.
void install();

// Adds a line; text is cut to TEXT_MAX_BYTES. Any task, not from an ISR.
void push(Source source, std::uint8_t level, std::uint16_t dropped, std::uint32_t uptime_ms, const char* text, std::size_t length);

// The sequence number the next line will get. A reader that starts here sees
// only lines added from now on.
std::uint32_t head();

// Copies the oldest line at or after cursor into line and moves cursor past
// it. skipped is the number of lines between cursor and line that the ring
// already overwrote. Returns false when no such line exists yet.
bool read(std::uint32_t& cursor, Line& line, std::uint32_t& skipped);

} // namespace c5::log_ring

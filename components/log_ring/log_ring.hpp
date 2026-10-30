#pragma once

#include <cstddef>
#include <cstdint>

namespace c5::log_ring {

// The boot log of the C5 and the AG32 (hdl repo docs/DIAGNOSTIC_LOGS.md): a
// record stream per boot in PSRAM noinit memory, which survives a software
// reset. Of the two slots the current boot writes one; the other keeps the
// boot before it when that one ended in a software reset. A slot starts with
// a pinned area for the boot itself and continues in a ring that overwrites
// its oldest records.
//
// install() hooks esp_log: every ESP_LOGx line still goes to the console and
// is also stored here; the AG32's lines arrive over UART1 and are pushed by
// the AG32 link. Readers address the stream by byte offset, as LOG_READ does.

enum Source : std::uint8_t {
    SOURCE_C5 = 0U,
    SOURCE_AG32 = 1U,
};

enum Kind : std::uint8_t {
    KIND_LINE = 1U,
    KIND_BOOT = 2U,
    KIND_FAULT = 3U,
    KIND_GAP = 4U,
};

enum Slot : std::uint8_t {
    SLOT_CURRENT = 0U,
    SLOT_PREVIOUS = 1U,
};

// Levels as in LOG: 0 error, 1 warning, 2 info, 3 debug (verbose counts as debug).
constexpr std::size_t TEXT_MAX_BYTES = 512U;
constexpr std::size_t RECORD_HEADER_BYTES = 4U;
constexpr std::size_t LINE_HEADER_BYTES = 12U;
constexpr std::size_t RECORD_MAX_BYTES = LINE_HEADER_BYTES + TEXT_MAX_BYTES;

// A position in the current boot's stream: byte offset and record index.
struct Cursor {
    std::uint32_t offset = 0U;
    std::uint32_t index = 0U;
};

struct Line {
    Cursor        at;
    std::uint32_t uptime_ms = 0U;
    std::uint16_t dropped = 0U; // lines the source itself dropped before this one
    std::uint8_t  source = 0U;
    std::uint8_t  level = 0U;
    std::uint16_t length = 0U;
    char          text[TEXT_MAX_BYTES] = {};
};

struct Extent {
    bool          valid = false; // the slot holds a boot
    std::uint32_t serial = 0U;   // boots in a row that found PSRAM intact
    std::uint32_t boot_number = 0U;
    std::uint32_t pinned_end = 0U;
    std::uint32_t ring_oldest = 0U; // bytes from pinned_end up to here are gone
    std::uint32_t end = 0U;         // offset after the last record
};

// Picks the slots and hooks esp_log. Call once, first thing in app_main.
void install();

// Ends the pinned boot area delay_ms from now; later records go to the ring.
// The area also ends by itself when it is full. Only the first call counts.
void end_boot_phase(std::uint32_t delay_ms);

// Adds a line; text longer than TEXT_MAX_BYTES is cut and ends with "...".
// Any task, not from an ISR.
void push(Source        source,
          std::uint8_t  level,
          std::uint16_t dropped,
          std::uint32_t uptime_ms,
          const char*   text,
          std::size_t   length);

// Adds a complete record (BOOT, FAULT, GAP) whose header is filled in.
void append(const std::uint8_t* record, std::size_t bytes);

// The position the next record gets. A reader that starts here sees only
// records added from now on.
Cursor head();

// Copies the first LINE record at or after cursor into line and moves cursor
// past it; other kinds are skipped. skipped is the number of records between
// cursor and line that the ring already overwrote. Returns false when no such
// line exists yet.
bool read(Cursor& cursor, Line& line, std::uint32_t& skipped);

// Copies stream bytes of a slot starting at offset, or at the oldest byte
// still kept if offset fell into the overwritten part, which moves offset
// there. Returns the number of bytes copied, 0 at the end.
std::size_t read_stream(Slot slot, std::uint32_t& offset, std::uint8_t* out, std::size_t capacity);

// Like read_stream(), but copies whole records only, so offset must start a
// record: 0, or the last call's offset plus the bytes it returned. As in
// read_stream(), offset moves only past overwritten bytes, never past the
// copy. Returns 0 when not even one record fits capacity or none is there yet.
std::size_t read_records(Slot slot, std::uint32_t& offset, std::uint8_t* out, std::size_t capacity);

// Names this boot's slot with its boot number (hdl repo docs/DIAGNOSTIC_LOGS.md).
void set_boot_number(std::uint32_t boot_number);

// Drops the previous boot's slot (CLEAR_LOGS).
void forget_previous();

Extent extent(Slot slot);

} // namespace c5::log_ring

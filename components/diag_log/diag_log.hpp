#pragma once

#include <cstddef>
#include <cstdint>

namespace c5::diag_log {

// The stored diagnostic logs of hdl repo docs/DIAGNOSTIC_LOGS.md that live in
// flash: the boot number, the fault history and the one-shot recording of a
// boot, in the diag NVS and logs partitions. The boot logs themselves are in
// log_ring; read_area() serves all four areas of LOG_READ.

enum Area : std::uint8_t {
    AREA_FAULTS = 0U,
    AREA_RECORDING = 1U,
    AREA_PREVIOUS_BOOT = 2U,
    AREA_CURRENT_BOOT = 3U,
};

// Fault codes the last reset leaves (CONTROL_UDP.md fault codes).
constexpr std::uint8_t FAULT_PANIC = 8U;
constexpr std::uint8_t FAULT_WATCHDOG = 9U;
constexpr std::uint8_t FAULT_BROWNOUT = 10U;

// DEVICE_INFO log flags.
constexpr std::uint8_t FLAG_ARMED = 0x01U;
constexpr std::uint8_t FLAG_RECORDING = 0x02U;
constexpr std::uint8_t FLAG_STORED = 0x04U;
constexpr std::uint8_t FLAG_FULL = 0x08U;
constexpr std::uint8_t FLAG_ERASING = 0x10U;

// Opens the diag partition, counts this boot, appends the BOOT record and,
// when this boot was armed, starts recording it. Call right after
// log_ring::install() and before Wi-Fi: a recording area left half erased is
// finished here.
void init(const char* firmware_identity, std::uint8_t reset_reason);

std::uint32_t boot_number();

// The fault the last reset left (FAULT_PANIC, FAULT_WATCHDOG, FAULT_BROWNOUT),
// 0 for none. The caller records it with record_fault() like any other.
std::uint8_t reset_fault();

// Adds a FAULT record to the history and to this boot's log. A reset fault
// carries the panic details and the boot number of the boot that died.
void record_fault(std::uint8_t code);

std::uint8_t flags();

// RECORD_NEXT_BOOT and CLEAR_LOGS. The caller checks that capture is stopped
// and no update runs, since both erase flash. Both refuse (false) while this
// boot is being recorded.
bool arm(bool armed);
bool clear();

// LOG_DELIVERED: false for an area or generation that is not current.
bool mark_delivered(std::uint8_t area, std::uint32_t generation);
bool delivered(std::uint8_t area, std::uint32_t generation);

// The generation of an area the C5 pushes on connection (docs/DIAGNOSTIC_LOGS.md,
// "On connection"), or 0 when that area has nothing to push: it is empty or
// already delivered, the recording is still being written, or the previous
// boot ended normally.
std::uint32_t push_generation(std::uint8_t area);

struct Chunk {
    std::uint32_t generation = 0U;
    std::uint32_t offset = 0U; // of the first data byte
    std::uint32_t total = 0U;  // end of the area now
    std::size_t   bytes = 0U;
};

// One LOG_READ chunk of an area from offset into out (capacity bytes). A
// nonzero generation must be the area's current one. Returns false for an
// unknown area or a generation the area does not hold.
bool read_area(std::uint8_t  area,
               std::uint32_t generation,
               std::uint32_t offset,
               std::uint8_t* out,
               std::size_t   capacity,
               Chunk&        chunk);

} // namespace c5::diag_log

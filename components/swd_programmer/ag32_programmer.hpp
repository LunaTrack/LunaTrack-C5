#pragma once

#include <cstddef>
#include <cstdint>

namespace c5 {

// One block of AG32 memory: an address and the bytes that belong there.
struct Ag32Region {
    std::uint32_t       address = 0U;
    const std::uint8_t* data = nullptr;
    std::uint32_t       bytes = 0U;
};

enum class ProgramError : std::uint8_t {
    NONE = 0U,
    NO_TARGET = 1U,      // no SWD answer: DPIDR read failed or the power-up was not acknowledged
    DEBUG_MODULE = 2U,   // the RISC-V Debug Module is missing, inactive or reports an error
    NOT_HALTED = 3U,     // the hart did not halt or did not resume
    WRONG_DEVICE = 4U,   // the device ID at 0x03000100 is not 0x40200001
    READ_PROTECTED = 5U, // flash read protection is on (FLASH OBR RDPRT)
    OPTION_BYTES = 6U,   // the option bytes do not point at the expected bitstream address
    LOADER = 7U,         // the SRAM flash loader did not start or answered with a bad status
    FLASH = 8U,          // erase or program failed (loader STATUS_FLASH_ERROR)
    VERIFY = 9U,         // a CRC-32 after programming differs from the image
    TIMEOUT = 10U,       // a loader command did not finish in time
};

const char* program_error_name(ProgramError error);

// What one programming run did, for the log and DEVICE_INFO.
struct ProgramReport {
    ProgramError  error = ProgramError::NONE;
    std::uint32_t dpidr = 0U;
    std::uint32_t detail = 0U;          // error specific: the value that failed the check
    std::uint32_t regions_written = 0U; // regions erased and programmed
    std::uint32_t regions_skipped = 0U; // regions whose flash CRC already matched
    std::uint32_t elapsed_ms = 0U;
};

// Programs the AG32 flash over SWD (hdl repo docs/FIRMWARE_UPDATE.md):
// bit-banged SWD on GPIO0 (SWDIO) and GPIO1 (SWCLK), the ADIv5 SWJ-DP, the
// RISC-V Debug Module behind AP 0, and the SRAM flash loader that does the
// erasing and programming (hdl repo src/include/loader/flash_loader_mailbox.hpp).
//
// Outside program() GPIO0, GPIO1 and GPIO9 (nRST) are high-impedance inputs,
// so an external probe on J1 can attach. Not thread-safe; the AG32 manager
// worker is its only user, and nothing else may touch the AG32 meanwhile.
class Ag32Programmer {
public:
    // progress(done, total) in bytes over all regions, called between blocks.
    using Progress = void (*)(std::uint32_t done, std::uint32_t total, void* context);

    // Halts the AG32 out of reset, checks the device ID, read protection and
    // that the option bytes point at bitstream_address, loads loader, then for
    // each region in order: skips it if the flash CRC-32 already matches,
    // otherwise erases it, programs it in 4 KiB blocks and checks its CRC-32.
    // Ends with the Debug Module released and an nRST pulse, so the AG32 boots
    // the new image. Takes seconds; blocks the calling task.
    ProgramReport program(const Ag32Region& loader,
                          const Ag32Region* regions,
                          std::size_t       region_count,
                          std::uint32_t     bitstream_address,
                          Progress          progress,
                          void*             context);
};

} // namespace c5

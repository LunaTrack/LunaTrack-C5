#pragma once

#include <cstddef>
#include <cstdint>

#include "swd_link.hpp"

namespace c5 {

// RISC-V Debug Module (spec 0.13) of the AG32 behind AP 0. AP 0 is a MEM-AP
// whose address space is the Debug Module: register n sits at byte address
// 4 * n, reached through TAR (AP 0x04) and DRW (AP 0x0C), as the OpenOCD
// "riscv -dap" target does with mem_ap_write_u32(ap, 4 * n, value). Its CSW
// comes out of reset with an 8-bit access size, so probe() sets 32-bit
// accesses first; otherwise only the low byte of every register gets through.
class RiscvDebug {
public:
    explicit RiscvDebug(SwdLink& link);

    // Sets the AP to single 32-bit accesses without address increment, then
    // finds out whether a data access still moves the index register.
    bool probe();

    bool dm_read(std::uint32_t index, std::uint32_t& value);
    bool dm_write(std::uint32_t index, std::uint32_t value);

    // Writes a 32-bit RISC-V CSR of the halted hart: an abstract command, or
    // the program buffer when the Debug Module has no abstract CSR access.
    bool write_csr(std::uint32_t regno, std::uint32_t value);

    // Checks sbversion and 32-bit support and clears stale system bus errors.
    bool init_bus();

    bool bus_read32(std::uint32_t address, std::uint32_t& value);
    bool bus_write32(std::uint32_t address, std::uint32_t value);
    bool bus_write_block(std::uint32_t address, const std::uint32_t* words, std::size_t count);
    bool bus_read_block(std::uint32_t address, std::uint32_t* words, std::size_t count);

    // Forgets the cached index, access size and bus mode, e.g. after a reset
    // that may have reset the AP or the Debug Module.
    void invalidate_cache() {
        this->index_valid = false;
        this->csw_valid = false;
        this->mode_valid = false;
    }

    // True once any Debug Module register has been written.
    bool touched() const {
        return this->touched_dm;
    }

    // The value that explains the last failure (sbcs, abstractcs, ...), 0 if there is none.
    std::uint32_t detail() const {
        return this->last_detail;
    }

private:
    bool select(std::uint32_t index);
    bool set_csw();
    bool run_abstract(std::uint32_t command);
    bool set_sbcs(std::uint32_t mode);
    bool finish_bus_access();

    SwdLink&      link;
    bool          touched_dm = false;
    bool          index_valid = false;
    bool          csw_valid = false;
    std::uint32_t csw = 0U;
    bool          auto_increment = false;
    std::uint32_t current_index = 0U;
    bool          mode_valid = false;
    std::uint32_t current_mode = 0U;
    std::uint32_t last_detail = 0U;
};

} // namespace c5

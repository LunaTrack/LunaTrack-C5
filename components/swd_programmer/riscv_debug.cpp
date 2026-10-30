#include "riscv_debug.hpp"

#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

namespace c5 {

namespace {

constexpr const char* TAG = "swd";

constexpr std::uint32_t AP_CSW = 0x00U;

// MEM-AP CSW: Size (bits 2:0, 2 = 32-bit) and AddrInc (bits 5:4, 0 = off).
// The other bits (DeviceEn, Prot, ...) keep their reset values.
constexpr std::uint32_t CSW_SIZE_MASK = 0x7U;
constexpr std::uint32_t CSW_SIZE_32 = 0x2U;
constexpr std::uint32_t CSW_ADDRINC_MASK = 0x3U << 4;
constexpr std::uint32_t AP_INDEX = 0x04U;
constexpr std::uint32_t AP_DATA = 0x0CU;

constexpr std::uint32_t DM_DATA0 = 0x04U;
constexpr std::uint32_t DM_DMSTATUS = 0x11U;
constexpr std::uint32_t DM_ABSTRACTCS = 0x16U;
constexpr std::uint32_t DM_COMMAND = 0x17U;
constexpr std::uint32_t DM_PROGBUF0 = 0x20U;
constexpr std::uint32_t DM_PROGBUF1 = 0x21U;

constexpr std::uint32_t DMSTATUS_IMPEBREAK = 1U << 22;
constexpr std::uint32_t DM_SBCS = 0x38U;
constexpr std::uint32_t DM_SBADDRESS0 = 0x39U;
constexpr std::uint32_t DM_SBDATA0 = 0x3CU;

constexpr std::uint32_t ABSTRACTCS_BUSY = 1U << 12;
constexpr std::uint32_t ABSTRACTCS_CMDERR_MASK = 7U << 8;
constexpr std::uint32_t ABSTRACTCS_CMDERR_CLEAR = 0x700U;
constexpr std::uint32_t ABSTRACTCS_CMDERR_SHIFT = 8U;
constexpr std::uint32_t ABSTRACTCS_PROGBUFSIZE_SHIFT = 24U;
constexpr std::uint32_t ABSTRACTCS_PROGBUFSIZE_MASK = 0x1FU;

// Abstract command "access register": 32-bit transfer, write direction.
constexpr std::uint32_t COMMAND_WRITE_REGISTER = (2U << 20) | (1U << 17) | (1U << 16);
constexpr std::uint32_t COMMAND_POSTEXEC = 1U << 18;

// GPR s0 (x8) in the abstract command register numbering.
constexpr std::uint32_t REGNO_S0 = 0x1008U;

// csrw <csr>, s0 (csrrw x0, csr, x8) and ebreak.
constexpr std::uint32_t csrw_from_s0(std::uint32_t csr) {
    return (csr << 20) | (8U << 15) | (1U << 12) | 0x73U;
}
constexpr std::uint32_t EBREAK = 0x00100073U;

const char* cmderr_name(std::uint32_t cmderr) {
    switch (cmderr) {
    case 1U:
        return "busy";
    case 2U:
        return "not supported";
    case 3U:
        return "exception";
    case 4U:
        return "hart not halted";
    case 5U:
        return "bus error";
    default:
        return "other";
    }
}

constexpr std::uint32_t SBCS_SBVERSION_SHIFT = 29U;
constexpr std::uint32_t SBCS_SBBUSYERROR = 1U << 22;
constexpr std::uint32_t SBCS_SBBUSY = 1U << 21;
constexpr std::uint32_t SBCS_SBREADONADDR = 1U << 20;
constexpr std::uint32_t SBCS_SBACCESS32 = 2U << 17;
constexpr std::uint32_t SBCS_SBAUTOINCREMENT = 1U << 16;
constexpr std::uint32_t SBCS_SBREADONDATA = 1U << 15;
constexpr std::uint32_t SBCS_SBERROR_MASK = 7U << 12;
constexpr std::uint32_t SBCS_SBERROR_CLEAR = 0x7000U;
constexpr std::uint32_t SBCS_SUPPORTS_32 = 1U << 2;

// System bus access modes, all with 32-bit accesses.
constexpr std::uint32_t MODE_SINGLE = SBCS_SBACCESS32;
constexpr std::uint32_t MODE_READ_ONE = SBCS_SBACCESS32 | SBCS_SBREADONADDR;
constexpr std::uint32_t MODE_WRITE_STREAM = SBCS_SBACCESS32 | SBCS_SBAUTOINCREMENT;
constexpr std::uint32_t MODE_READ_STREAM = SBCS_SBACCESS32 | SBCS_SBREADONADDR | SBCS_SBAUTOINCREMENT | SBCS_SBREADONDATA;
constexpr std::uint32_t MODE_READ_LAST = SBCS_SBACCESS32 | SBCS_SBAUTOINCREMENT;

constexpr std::int64_t BUSY_TIMEOUT_US = 20000;

} // namespace

RiscvDebug::RiscvDebug(SwdLink& link) : link(link) {}

bool RiscvDebug::probe() {
    std::uint32_t reset_csw = 0U;
    if (!this->link.ap_read(AP_CSW, reset_csw)) {
        return false;
    }
    this->csw = (reset_csw & ~(CSW_SIZE_MASK | CSW_ADDRINC_MASK)) | CSW_SIZE_32;
    this->csw_valid = false;
    if (!this->set_csw()) {
        return false;
    }

    std::uint32_t readback = 0U;
    if (!this->link.ap_read(AP_CSW, readback)) {
        return false;
    }
    ESP_LOGI(TAG,
             "AP 0 CSW 0x%08X after reset, 0x%08X with 32-bit access",
             static_cast<unsigned>(reset_csw),
             static_cast<unsigned>(readback));
    if ((readback & CSW_SIZE_MASK) != CSW_SIZE_32) {
        ESP_LOGE(TAG, "AP 0 does not take 32-bit accesses");
        return false;
    }

    // A throwaway read of dmstatus shows whether the index moves on its own.
    const std::uint32_t expected = DM_DMSTATUS * 4U;
    std::uint32_t       status = 0U;
    std::uint32_t       index = 0U;
    if (!this->link.ap_write(AP_INDEX, expected) || !this->link.ap_read(AP_DATA, status)
        || !this->link.ap_read(AP_INDEX, index)) {
        return false;
    }

    this->auto_increment = index != expected;
    this->index_valid = false;
    ESP_LOGI(TAG,
             "DM index after read 0x%X (expected 0x%X), auto-increment %s",
             static_cast<unsigned>(index),
             static_cast<unsigned>(expected),
             this->auto_increment ? "on" : "off");
    return true;
}

bool RiscvDebug::set_csw() {
    if (this->csw_valid) {
        return true;
    }
    if (!this->link.ap_write(AP_CSW, this->csw)) {
        return false;
    }
    this->csw_valid = true;
    return true;
}

bool RiscvDebug::select(std::uint32_t index) {
    if (!this->set_csw()) {
        this->index_valid = false;
        return false;
    }
    if (this->index_valid && !this->auto_increment && this->current_index == index) {
        return true;
    }
    if (!this->link.ap_write(AP_INDEX, index * 4U)) {
        this->index_valid = false;
        return false;
    }
    this->current_index = index;
    this->index_valid = true;
    return true;
}

bool RiscvDebug::dm_read(std::uint32_t index, std::uint32_t& value) {
    return this->select(index) && this->link.ap_read(AP_DATA, value);
}

bool RiscvDebug::dm_write(std::uint32_t index, std::uint32_t value) {
    this->touched_dm = true;
    return this->select(index) && this->link.ap_write(AP_DATA, value);
}

// Writes a CSR straight through an abstract command if the Debug Module
// supports that, which the specification leaves optional. Otherwise the way
// OpenOCD does it on this target ("riscv set_mem_access sysbus progbuf"):
// the value goes into s0 by an abstract command, which is mandatory for GPRs,
// and the program buffer runs csrw <csr>, s0 after it. s0 is free to clobber,
// since the loader that runs next sets up its own registers.
bool RiscvDebug::write_csr(std::uint32_t regno, std::uint32_t value) {
    this->last_detail = 0U;

    // cmderr is sticky and blocks every later command until it is cleared.
    if (!this->dm_write(DM_ABSTRACTCS, ABSTRACTCS_CMDERR_CLEAR)) {
        return false;
    }
    if (!this->dm_write(DM_DATA0, value)) {
        return false;
    }
    if (this->run_abstract(COMMAND_WRITE_REGISTER | regno)) {
        return true;
    }

    std::uint32_t abstractcs = 0U;
    std::uint32_t dmstatus = 0U;
    if (!this->dm_read(DM_ABSTRACTCS, abstractcs) || !this->dm_read(DM_DMSTATUS, dmstatus)) {
        return false;
    }

    const std::uint32_t progbuf_size = (abstractcs >> ABSTRACTCS_PROGBUFSIZE_SHIFT) & ABSTRACTCS_PROGBUFSIZE_MASK;
    const bool          implicit_ebreak = (dmstatus & DMSTATUS_IMPEBREAK) != 0U;
    ESP_LOGI(TAG,
             "writing CSR 0x%03X through the program buffer (%u words, implicit ebreak %s, dmstatus 0x%08X)",
             static_cast<unsigned>(regno),
             static_cast<unsigned>(progbuf_size),
             implicit_ebreak ? "yes" : "no",
             static_cast<unsigned>(dmstatus));
    if (progbuf_size == 0U || (progbuf_size == 1U && !implicit_ebreak)) {
        this->last_detail = abstractcs;
        return false;
    }

    if (!this->dm_write(DM_PROGBUF0, csrw_from_s0(regno))) {
        return false;
    }
    if (progbuf_size >= 2U && !this->dm_write(DM_PROGBUF1, EBREAK)) {
        return false;
    }
    if (!this->dm_write(DM_DATA0, value)) {
        return false;
    }
    return this->run_abstract(COMMAND_WRITE_REGISTER | COMMAND_POSTEXEC | REGNO_S0);
}

// Starts one abstract command and waits for it; on an error last_detail holds
// abstractcs and cmderr is cleared for the next command.
bool RiscvDebug::run_abstract(std::uint32_t command) {
    if (!this->dm_write(DM_COMMAND, command)) {
        return false;
    }

    const std::int64_t start = esp_timer_get_time();
    for (;;) {
        std::uint32_t status = 0U;
        if (!this->dm_read(DM_ABSTRACTCS, status)) {
            return false;
        }
        if ((status & ABSTRACTCS_BUSY) == 0U) {
            if ((status & ABSTRACTCS_CMDERR_MASK) != 0U) {
                const std::uint32_t cmderr = (status & ABSTRACTCS_CMDERR_MASK) >> ABSTRACTCS_CMDERR_SHIFT;
                ESP_LOGW(TAG,
                         "abstract command 0x%08X failed: cmderr %u (%s), abstractcs 0x%08X",
                         static_cast<unsigned>(command),
                         static_cast<unsigned>(cmderr),
                         cmderr_name(cmderr),
                         static_cast<unsigned>(status));
                this->last_detail = status;
                this->dm_write(DM_ABSTRACTCS, ABSTRACTCS_CMDERR_CLEAR);
                return false;
            }
            return true;
        }
        if (esp_timer_get_time() - start > BUSY_TIMEOUT_US) {
            this->last_detail = status;
            return false;
        }
    }
}

bool RiscvDebug::init_bus() {
    this->last_detail = 0U;
    this->mode_valid = false;

    std::uint32_t sbcs = 0U;
    if (!this->dm_read(DM_SBCS, sbcs)) {
        return false;
    }
    if ((sbcs >> SBCS_SBVERSION_SHIFT) != 1U || (sbcs & SBCS_SUPPORTS_32) == 0U) {
        this->last_detail = sbcs;
        ESP_LOGE(TAG, "unsupported system bus, sbcs 0x%08X", static_cast<unsigned>(sbcs));
        return false;
    }

    // Writing 1s clears the sticky error bits.
    return this->dm_write(DM_SBCS, SBCS_SBBUSYERROR | SBCS_SBERROR_CLEAR | MODE_SINGLE);
}

// sbcs is only rewritten when the mode changes, because streaming loops keep
// one mode for thousands of accesses. The error bits are write-1-to-clear, so
// writing 0 there leaves them alone.
bool RiscvDebug::set_sbcs(std::uint32_t mode) {
    if (this->mode_valid && this->current_mode == mode) {
        return true;
    }
    if (!this->dm_write(DM_SBCS, mode)) {
        this->mode_valid = false;
        return false;
    }
    this->current_mode = mode;
    this->mode_valid = true;
    return true;
}

// Waits for the bus access to finish and reports any error bit sbcs raised.
bool RiscvDebug::finish_bus_access() {
    const std::int64_t start = esp_timer_get_time();
    for (;;) {
        std::uint32_t sbcs = 0U;
        if (!this->dm_read(DM_SBCS, sbcs)) {
            return false;
        }

        if ((sbcs & (SBCS_SBBUSYERROR | SBCS_SBERROR_MASK)) != 0U) {
            this->last_detail = sbcs;
            ESP_LOGE(TAG, "system bus error, sbcs 0x%08X", static_cast<unsigned>(sbcs));
            this->dm_write(DM_SBCS, SBCS_SBBUSYERROR | SBCS_SBERROR_CLEAR | this->current_mode);
            return false;
        }
        if ((sbcs & SBCS_SBBUSY) == 0U) {
            return true;
        }

        if (esp_timer_get_time() - start > BUSY_TIMEOUT_US) {
            this->last_detail = sbcs;
            return false;
        }
    }
}

bool RiscvDebug::bus_read32(std::uint32_t address, std::uint32_t& value) {
    this->last_detail = 0U;
    return this->set_sbcs(MODE_READ_ONE) && this->dm_write(DM_SBADDRESS0, address) && this->finish_bus_access()
           && this->dm_read(DM_SBDATA0, value);
}

bool RiscvDebug::bus_write32(std::uint32_t address, std::uint32_t value) {
    this->last_detail = 0U;
    return this->set_sbcs(MODE_SINGLE) && this->dm_write(DM_SBADDRESS0, address) && this->dm_write(DM_SBDATA0, value)
           && this->finish_bus_access();
}

bool RiscvDebug::bus_write_block(std::uint32_t address, const std::uint32_t* words, std::size_t count) {
    this->last_detail = 0U;
    if (!this->set_sbcs(MODE_WRITE_STREAM) || !this->dm_write(DM_SBADDRESS0, address)) {
        return false;
    }

    // The address register auto-increments on every sbdata0 write.
    for (std::size_t i = 0U; i < count; i++) {
        if (!this->dm_write(DM_SBDATA0, words[i])) {
            return false;
        }
    }
    return this->finish_bus_access();
}

bool RiscvDebug::bus_read_block(std::uint32_t address, std::uint32_t* words, std::size_t count) {
    this->last_detail = 0U;
    if (count == 0U) {
        return true;
    }
    if (!this->set_sbcs(MODE_READ_STREAM) || !this->dm_write(DM_SBADDRESS0, address)) {
        return false;
    }

    // Each sbdata0 read starts the next bus read, so the last word is read with
    // read-on-data off to avoid one access past the end of the range.
    for (std::size_t i = 0U; i + 1U < count; i++) {
        if (!this->dm_read(DM_SBDATA0, words[i])) {
            return false;
        }
    }
    if (!this->finish_bus_access() || !this->set_sbcs(MODE_READ_LAST) || !this->dm_read(DM_SBDATA0, words[count - 1U])) {
        return false;
    }
    return this->finish_bus_access();
}

} // namespace c5

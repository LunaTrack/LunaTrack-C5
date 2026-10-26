#include "ag32_programmer.hpp"

#include <cstring>

#include <driver/gpio.h>
#include <esp_log.h>
#include <esp_rom_crc.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "board_pins.hpp"
#include "riscv_debug.hpp"
#include "swd_link.hpp"

namespace c5 {

namespace {

constexpr const char* TAG = "swd";

// Debug Module register indices and bits.
constexpr std::uint32_t DM_DMCONTROL = 0x10U;
constexpr std::uint32_t DM_DMSTATUS = 0x11U;

constexpr std::uint32_t DMCONTROL_DMACTIVE = 1U << 0;
constexpr std::uint32_t DMCONTROL_NDMRESET = 1U << 1;
constexpr std::uint32_t DMCONTROL_CLRRESETHALTREQ = 1U << 2;
constexpr std::uint32_t DMCONTROL_SETRESETHALTREQ = 1U << 3;
constexpr std::uint32_t DMCONTROL_ACKHAVERESET = 1U << 28;
constexpr std::uint32_t DMCONTROL_RESUMEREQ = 1U << 30;
constexpr std::uint32_t DMCONTROL_HALTREQ = 1U << 31;

constexpr std::uint32_t DMSTATUS_VERSION_MASK = 0xFU;
constexpr std::uint32_t DMSTATUS_VERSION_0_13 = 2U;
constexpr std::uint32_t DMSTATUS_ALLHALTED = 1U << 9;
constexpr std::uint32_t DMSTATUS_ALLRESUMEACK = 1U << 17;

constexpr std::uint32_t CSR_DPC = 0x7B1U;

// AG32 memory map.
constexpr std::uint32_t IWDG_CONTROL = 0x0300001CU;
constexpr std::uint32_t IWDG_STOP_BITS = 0xFU;
constexpr std::uint32_t DEVICE_ID_ADDRESS = 0x03000100U;
constexpr std::uint32_t DEVICE_ID = 0x40200001U;
constexpr std::uint32_t FLASH_OBR = 0x4000101CU;
constexpr std::uint32_t OBR_RDPRT = 1U << 1;
constexpr std::uint32_t OPTION_FPGA_CONFIG = 0x81000030U;
constexpr std::uint32_t OPTION_FPGA_CONFIG_INV = 0x81000034U;
constexpr std::uint32_t OPTION_COMPRESSED = 0x81000038U;
constexpr std::uint32_t OPTION_COMPRESSED_INV = 0x8100003CU;

// SRAM flash loader (hdl repo src/include/loader/flash_loader_mailbox.hpp).
constexpr std::uint32_t MAILBOX_BASE = 0x20002000U;
constexpr std::uint32_t MAILBOX_READY = MAILBOX_BASE + 0x00U;
constexpr std::uint32_t MAILBOX_VERSION = MAILBOX_BASE + 0x04U;
constexpr std::uint32_t MAILBOX_COMMAND = MAILBOX_BASE + 0x08U;
constexpr std::uint32_t MAILBOX_STATUS = MAILBOX_BASE + 0x0CU;
constexpr std::uint32_t MAILBOX_ADDRESS = MAILBOX_BASE + 0x10U;
constexpr std::uint32_t MAILBOX_LENGTH = MAILBOX_BASE + 0x14U;
constexpr std::uint32_t MAILBOX_RESULT = MAILBOX_BASE + 0x18U;
constexpr std::uint32_t BUFFER_ADDRESS = 0x20003000U;
constexpr std::uint32_t BLOCK_BYTES = 4096U;
constexpr std::uint32_t BLOCK_WORDS = BLOCK_BYTES / 4U;
constexpr std::uint32_t LOADER_READY = 0x4C325646U;
constexpr std::uint32_t LOADER_VERSION = 1U;

constexpr std::uint32_t COMMAND_ERASE = 1U;
constexpr std::uint32_t COMMAND_PROGRAM = 2U;
constexpr std::uint32_t COMMAND_CRC32 = 3U;

constexpr std::uint32_t STATUS_OK = 0U;
constexpr std::uint32_t STATUS_FLASH_ERROR = 3U;
constexpr std::uint32_t STATUS_PENDING = 0xFFFFFFFFU;

constexpr std::int64_t HALT_TIMEOUT_US = 100000;
constexpr std::int64_t RESUME_TIMEOUT_US = 100000;
constexpr std::int64_t LOADER_START_TIMEOUT_US = 200000;
constexpr std::int64_t SIMPLE_COMMAND_TIMEOUT_US = 2000000;
// The loader computes the CRC bit by bit on HSI: about a second for the 100 KB
// bitstream, so this leaves a wide margin.
constexpr std::int64_t CRC_TIMEOUT_US = 10000000;
constexpr std::int64_t ERASE_BASE_TIMEOUT_US = 1000000;
constexpr std::int64_t ERASE_PER_SECTOR_TIMEOUT_US = 150000;

constexpr std::uint32_t RESET_HALT_SETTLE_MS = 20U;
constexpr std::uint32_t RESET_PULSE_MS = 10U;

constexpr gpio_num_t NRST = AG32_NRST;

// One block of words for the loader image, the flash blocks and the read-back.
// Static because the caller's task stack is small.
std::uint32_t block_words[BLOCK_WORDS];
std::uint32_t verify_words[BLOCK_WORDS];

void sleep_ms(std::uint32_t ms) {
    vTaskDelay(pdMS_TO_TICKS(ms) > 0 ? pdMS_TO_TICKS(ms) : 1);
}

// nRST is open-drain: only ever pulled low, the board pull-up does the rest.
void nrst_assert() {
    gpio_config_t cfg = {};
    cfg.pin_bit_mask = 1ULL << NRST;
    cfg.mode = GPIO_MODE_INPUT_OUTPUT_OD;
    cfg.pull_up_en = GPIO_PULLUP_DISABLE;
    cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    cfg.intr_type = GPIO_INTR_DISABLE;
    gpio_set_level(NRST, 0);
    gpio_config(&cfg);
    gpio_set_level(NRST, 0);
}

// Back to a plain input so a probe or SW4 can still reset the AG32.
void nrst_release() {
    gpio_config_t cfg = {};
    cfg.pin_bit_mask = 1ULL << NRST;
    cfg.mode = GPIO_MODE_INPUT;
    cfg.pull_up_en = GPIO_PULLUP_DISABLE;
    cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    cfg.intr_type = GPIO_INTR_DISABLE;
    gpio_config(&cfg);
}

// CRC-32 (IEEE) of the data the way the loader computes it.
std::uint32_t crc32_bitwise(const std::uint8_t* data, std::uint32_t length) {
    std::uint32_t crc = 0xFFFFFFFFU;
    for (std::uint32_t i = 0U; i < length; i++) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; bit++) {
            crc = (crc & 1U) != 0U ? (crc >> 1) ^ 0xEDB88320U : crc >> 1;
        }
    }
    return ~crc;
}

std::uint32_t host_crc32(const std::uint8_t* data, std::uint32_t length) {
    static int rom_crc_ok = -1;
    if (rom_crc_ok < 0) {
        const std::uint8_t check[] = { '1', '2', '3', '4', '5', '6', '7', '8', '9' };
        rom_crc_ok = esp_rom_crc32_le(0U, check, sizeof(check)) == 0xCBF43926U ? 1 : 0;
        if (rom_crc_ok == 0) {
            ESP_LOGW(TAG, "ROM CRC-32 is not the IEEE variant, using the bitwise one");
        }
    }
    return rom_crc_ok == 1 ? esp_rom_crc32_le(0U, data, length) : crc32_bitwise(data, length);
}

// One programming run. Every step returns false after recording the error.
class Session {
public:
    Session() : debug(link) {}

    ProgramReport run(const Ag32Region&        loader,
                      const Ag32Region*        regions,
                      std::size_t              region_count,
                      std::uint32_t            bitstream_address,
                      Ag32Programmer::Progress progress,
                      void*                    context);

private:
    bool fail(ProgramError error, std::uint32_t detail);
    bool fail_debug(ProgramError error);

    bool connect();
    bool halt_out_of_reset();
    bool check_device(std::uint32_t bitstream_address);
    bool load_loader(const Ag32Region& loader);
    bool run_command(std::uint32_t  command,
                     std::uint32_t  address,
                     std::uint32_t  length,
                     std::int64_t   timeout_us,
                     std::uint32_t& result);
    bool flash_crc(std::uint32_t address, std::uint32_t length, std::uint32_t& crc);
    bool program_region(const Ag32Region& region, std::uint32_t total, Ag32Programmer::Progress progress, void* context);
    void teardown();

    SwdLink       link;
    RiscvDebug    debug;
    ProgramReport report;
    std::uint32_t done_bytes = 0U;
};

bool Session::fail(ProgramError error, std::uint32_t detail) {
    if (this->report.error == ProgramError::NONE) {
        this->report.error = error;
        this->report.detail = detail;
    }
    return false;
}

bool Session::fail_debug(ProgramError error) {
    return this->fail(error, this->debug.detail());
}

bool Session::connect() {
    if (!this->link.connect(this->report.dpidr)) {
        return this->fail(ProgramError::NO_TARGET, 0U);
    }
    ESP_LOGI(TAG, "DPIDR 0x%08X", static_cast<unsigned>(this->report.dpidr));

    if (!this->link.power_up()) {
        return this->fail(ProgramError::NO_TARGET, 0U);
    }
    if (!this->debug.probe()) {
        return this->fail(ProgramError::DEBUG_MODULE, 0U);
    }
    return true;
}

// Connect-under-reset, copied from the vendor OpenOCD configuration: the reset
// halt request makes the hart stop at its reset vector before any ROM or
// firmware code runs, with the system still on HSI and the FPGA unconfigured.
bool Session::halt_out_of_reset() {
    if (!this->debug.dm_write(DM_DMCONTROL, DMCONTROL_DMACTIVE)
        || !this->debug.dm_write(DM_DMCONTROL, DMCONTROL_SETRESETHALTREQ | DMCONTROL_DMACTIVE)) {
        return this->fail(ProgramError::DEBUG_MODULE, 0U);
    }

    nrst_release();
    sleep_ms(RESET_HALT_SETTLE_MS);
    this->debug.invalidate_cache();

    // Clear the reset halt request now, so later resets boot normally, and acknowledge havereset.
    if (!this->debug.dm_write(DM_DMCONTROL, DMCONTROL_CLRRESETHALTREQ | DMCONTROL_DMACTIVE | DMCONTROL_ACKHAVERESET)) {
        return this->fail(ProgramError::DEBUG_MODULE, 0U);
    }

    std::uint32_t status = 0U;
    if (!this->debug.dm_read(DM_DMSTATUS, status)) {
        return this->fail(ProgramError::DEBUG_MODULE, 0U);
    }
    if ((status & DMSTATUS_VERSION_MASK) != DMSTATUS_VERSION_0_13) {
        ESP_LOGE(TAG, "unexpected Debug Module version, dmstatus 0x%08X", static_cast<unsigned>(status));
        return this->fail(ProgramError::DEBUG_MODULE, status);
    }

    if ((status & DMSTATUS_ALLHALTED) == 0U) {
        // OpenOCD's "reset halt" on this target: a Debug Module reset with the
        // halt request held, so the hart also stops at its reset vector.
        ESP_LOGW(TAG, "hart not halted by reset (dmstatus 0x%08X), trying ndmreset", static_cast<unsigned>(status));
        if (!this->debug.dm_write(DM_DMCONTROL, DMCONTROL_HALTREQ | DMCONTROL_NDMRESET | DMCONTROL_DMACTIVE)) {
            return this->fail(ProgramError::DEBUG_MODULE, 0U);
        }
        sleep_ms(RESET_PULSE_MS);
        if (!this->debug.dm_write(DM_DMCONTROL, DMCONTROL_HALTREQ | DMCONTROL_DMACTIVE)) {
            return this->fail(ProgramError::DEBUG_MODULE, 0U);
        }

        const std::int64_t start = esp_timer_get_time();
        while ((status & DMSTATUS_ALLHALTED) == 0U) {
            if (esp_timer_get_time() - start > HALT_TIMEOUT_US) {
                return this->fail(ProgramError::NOT_HALTED, status);
            }
            if (!this->debug.dm_read(DM_DMSTATUS, status)) {
                return this->fail(ProgramError::DEBUG_MODULE, 0U);
            }
        }
        if (!this->debug.dm_write(DM_DMCONTROL, DMCONTROL_DMACTIVE)) {
            return this->fail(ProgramError::DEBUG_MODULE, 0U);
        }
    }

    return true;
}

bool Session::check_device(std::uint32_t bitstream_address) {
    if (!this->debug.init_bus()) {
        return this->fail_debug(ProgramError::DEBUG_MODULE);
    }

    // The independent watchdog would reset the halted hart otherwise.
    std::uint32_t value = 0U;
    if (!this->debug.bus_read32(IWDG_CONTROL, value) || !this->debug.bus_write32(IWDG_CONTROL, value | IWDG_STOP_BITS)) {
        return this->fail_debug(ProgramError::DEBUG_MODULE);
    }

    if (!this->debug.bus_read32(DEVICE_ID_ADDRESS, value)) {
        return this->fail_debug(ProgramError::DEBUG_MODULE);
    }
    ESP_LOGI(TAG, "device ID 0x%08X", static_cast<unsigned>(value));
    if (value != DEVICE_ID) {
        return this->fail(ProgramError::WRONG_DEVICE, value);
    }

    if (!this->debug.bus_read32(FLASH_OBR, value)) {
        return this->fail_debug(ProgramError::DEBUG_MODULE);
    }
    if ((value & OBR_RDPRT) != 0U) {
        return this->fail(ProgramError::READ_PROTECTED, value);
    }

    // The programmer never writes the option bytes: they only have to point at the bitstream.
    std::uint32_t config = 0U;
    std::uint32_t config_inv = 0U;
    std::uint32_t compressed = 0U;
    std::uint32_t compressed_inv = 0U;
    if (!this->debug.bus_read32(OPTION_FPGA_CONFIG, config) || !this->debug.bus_read32(OPTION_FPGA_CONFIG_INV, config_inv)
        || !this->debug.bus_read32(OPTION_COMPRESSED, compressed)
        || !this->debug.bus_read32(OPTION_COMPRESSED_INV, compressed_inv)) {
        return this->fail_debug(ProgramError::DEBUG_MODULE);
    }
    ESP_LOGI(TAG,
             "option bytes 0x%08X/0x%08X, compressed 0x%08X/0x%08X",
             static_cast<unsigned>(config),
             static_cast<unsigned>(config_inv),
             static_cast<unsigned>(compressed),
             static_cast<unsigned>(compressed_inv));

    const bool config_ok = config == bitstream_address && config_inv == ~bitstream_address;
    const bool compressed_valid = compressed == ~compressed_inv;
    if (!config_ok || compressed_valid) {
        return this->fail(ProgramError::OPTION_BYTES, config);
    }
    return true;
}

bool Session::load_loader(const Ag32Region& loader) {
    if (!this->debug.bus_write32(MAILBOX_READY, 0U)) {
        return this->fail_debug(ProgramError::DEBUG_MODULE);
    }

    const std::uint32_t total_words = (loader.bytes + 3U) / 4U;

    // Write, then read back and compare, in chunks of one block.
    for (std::uint32_t word = 0U; word < total_words; word += BLOCK_WORDS) {
        const std::uint32_t count = total_words - word < BLOCK_WORDS ? total_words - word : BLOCK_WORDS;
        const std::uint32_t byte_offset = word * 4U;
        const std::uint32_t chunk_bytes = loader.bytes - byte_offset < count * 4U ? loader.bytes - byte_offset : count * 4U;

        std::memset(block_words, 0, count * 4U);
        std::memcpy(block_words, loader.data + byte_offset, chunk_bytes);

        const std::uint32_t address = loader.address + byte_offset;
        if (!this->debug.bus_write_block(address, block_words, count)) {
            return this->fail_debug(ProgramError::DEBUG_MODULE);
        }
        if (!this->debug.bus_read_block(address, verify_words, count)) {
            return this->fail_debug(ProgramError::DEBUG_MODULE);
        }
        if (std::memcmp(block_words, verify_words, count * 4U) != 0) {
            ESP_LOGE(TAG, "loader read-back mismatch at 0x%08X", static_cast<unsigned>(address));
            return this->fail(ProgramError::LOADER, address);
        }
        vTaskDelay(1);
    }
    ESP_LOGI(TAG, "loader written and read back, %u bytes at 0x%08X", (unsigned) loader.bytes, (unsigned) loader.address);
    return true;
}

// Runs one mailbox command and waits for the loader to finish it. The command
// word is written last because it is what the loader polls.
bool Session::run_command(std::uint32_t  command,
                          std::uint32_t  address,
                          std::uint32_t  length,
                          std::int64_t   timeout_us,
                          std::uint32_t& result) {
    if (!this->debug.bus_write32(MAILBOX_ADDRESS, address) || !this->debug.bus_write32(MAILBOX_LENGTH, length)
        || !this->debug.bus_write32(MAILBOX_STATUS, STATUS_PENDING) || !this->debug.bus_write32(MAILBOX_COMMAND, command)) {
        return this->fail_debug(ProgramError::DEBUG_MODULE);
    }

    const std::int64_t start = esp_timer_get_time();
    for (;;) {
        std::uint32_t pending = 0U;
        if (!this->debug.bus_read32(MAILBOX_COMMAND, pending)) {
            return this->fail_debug(ProgramError::DEBUG_MODULE);
        }
        if (pending == 0U) {
            break;
        }
        if (esp_timer_get_time() - start > timeout_us) {
            return this->fail(ProgramError::TIMEOUT, command);
        }
        vTaskDelay(1);
    }

    std::uint32_t status = 0U;
    if (!this->debug.bus_read32(MAILBOX_STATUS, status) || !this->debug.bus_read32(MAILBOX_RESULT, result)) {
        return this->fail_debug(ProgramError::DEBUG_MODULE);
    }
    if (status == STATUS_OK) {
        return true;
    }
    if (status == STATUS_FLASH_ERROR) {
        return this->fail(ProgramError::FLASH, result);
    }
    return this->fail(ProgramError::LOADER, status);
}

bool Session::flash_crc(std::uint32_t address, std::uint32_t length, std::uint32_t& crc) {
    return this->run_command(COMMAND_CRC32, address, length, CRC_TIMEOUT_US, crc);
}

bool Session::program_region(const Ag32Region& region, std::uint32_t total, Ag32Programmer::Progress progress, void* context) {
    const std::uint32_t expected = host_crc32(region.data, region.bytes);

    std::uint32_t crc = 0U;
    ESP_LOGI(TAG,
             "region 0x%08X: %u bytes, image CRC 0x%08X",
             (unsigned) region.address,
             (unsigned) region.bytes,
             (unsigned) expected);
    if (!this->flash_crc(region.address, region.bytes, crc)) {
        return false;
    }
    if (crc == expected) {
        ESP_LOGI(TAG, "region 0x%08X already matches", static_cast<unsigned>(region.address));
        this->report.regions_skipped++;
        this->done_bytes += region.bytes;
        if (progress != nullptr) {
            progress(this->done_bytes, total, context);
        }
        return true;
    }

    const std::uint32_t first_sector = region.address / BLOCK_BYTES;
    const std::uint32_t last_sector = (region.address + region.bytes - 1U) / BLOCK_BYTES;
    const std::int64_t  erase_timeout = ERASE_BASE_TIMEOUT_US + ERASE_PER_SECTOR_TIMEOUT_US * (last_sector - first_sector + 1U);

    std::uint32_t result = 0U;
    ESP_LOGI(TAG, "region 0x%08X: flash CRC 0x%08X, erasing", (unsigned) region.address, (unsigned) crc);
    if (!this->run_command(COMMAND_ERASE, region.address, region.bytes, erase_timeout, result)) {
        return false;
    }

    ESP_LOGI(TAG, "region 0x%08X: erased, programming", (unsigned) region.address);
    for (std::uint32_t offset = 0U; offset < region.bytes; offset += BLOCK_BYTES) {
        const std::uint32_t chunk = region.bytes - offset < BLOCK_BYTES ? region.bytes - offset : BLOCK_BYTES;
        const std::uint32_t padded = (chunk + 3U) & ~3U;

        // Pad with erased flash bytes so the last word programs as nothing.
        std::memset(block_words, 0xFF, padded);
        std::memcpy(block_words, region.data + offset, chunk);

        if (!this->debug.bus_write_block(BUFFER_ADDRESS, block_words, padded / 4U)) {
            return this->fail_debug(ProgramError::DEBUG_MODULE);
        }
        if (!this->run_command(COMMAND_PROGRAM, region.address + offset, padded, SIMPLE_COMMAND_TIMEOUT_US, result)) {
            return false;
        }

        this->done_bytes += chunk;
        if (progress != nullptr) {
            progress(this->done_bytes, total, context);
        }
        vTaskDelay(1);
    }

    if (!this->flash_crc(region.address, region.bytes, crc)) {
        return false;
    }
    if (crc != expected) {
        ESP_LOGE(TAG,
                 "region 0x%08X verify failed, flash CRC 0x%08X, image CRC 0x%08X",
                 static_cast<unsigned>(region.address),
                 static_cast<unsigned>(crc),
                 static_cast<unsigned>(expected));
        return this->fail(ProgramError::VERIFY, crc);
    }
    ESP_LOGI(TAG, "region 0x%08X: programmed and verified", (unsigned) region.address);
    this->report.regions_written++;
    return true;
}

// Always runs, also after errors. Without clearing the reset halt request the
// next reset would leave the AG32 halted forever.
void Session::teardown() {
    if (this->debug.touched()) {
        this->debug.dm_write(DM_DMCONTROL, DMCONTROL_CLRRESETHALTREQ | DMCONTROL_DMACTIVE);
        this->debug.dm_write(DM_DMCONTROL, 0U);
    }

    nrst_assert();
    sleep_ms(RESET_PULSE_MS);
    nrst_release();

    this->link.end();
}

ProgramReport Session::run(const Ag32Region&        loader,
                           const Ag32Region*        regions,
                           std::size_t              region_count,
                           std::uint32_t            bitstream_address,
                           Ag32Programmer::Progress progress,
                           void*                    context) {
    const std::int64_t start = esp_timer_get_time();

    std::uint32_t total = 0U;
    for (std::size_t i = 0U; i < region_count; i++) {
        total += regions[i].bytes;
    }

    this->link.begin();
    nrst_assert();
    sleep_ms(1);

    bool ok = this->connect() && this->halt_out_of_reset() && this->check_device(bitstream_address) && this->load_loader(loader);

    // Set the program counter to the loader entry and resume the hart.
    if (ok) {
        ok = this->debug.write_csr(CSR_DPC, loader.address);
        if (!ok) {
            this->fail_debug(ProgramError::DEBUG_MODULE);
        }
    }
    if (ok) {
        ok = this->debug.dm_write(DM_DMCONTROL, DMCONTROL_RESUMEREQ | DMCONTROL_DMACTIVE);
        if (!ok) {
            this->fail(ProgramError::DEBUG_MODULE, 0U);
        }
    }
    if (ok) {
        std::uint32_t      status = 0U;
        const std::int64_t resume_start = esp_timer_get_time();
        while ((status & DMSTATUS_ALLRESUMEACK) == 0U) {
            if (esp_timer_get_time() - resume_start > RESUME_TIMEOUT_US) {
                ok = this->fail(ProgramError::NOT_HALTED, status);
                break;
            }
            if (!this->debug.dm_read(DM_DMSTATUS, status)) {
                ok = this->fail(ProgramError::DEBUG_MODULE, 0U);
                break;
            }
        }
    }
    if (ok && !this->debug.dm_write(DM_DMCONTROL, DMCONTROL_DMACTIVE)) {
        ok = this->fail(ProgramError::DEBUG_MODULE, 0U);
    }

    // The loader announces itself in the mailbox once it runs.
    if (ok) {
        const std::int64_t loader_start = esp_timer_get_time();
        std::uint32_t      ready = 0U;
        std::uint32_t      version = 0U;
        for (;;) {
            if (!this->debug.bus_read32(MAILBOX_READY, ready)) {
                ok = this->fail_debug(ProgramError::DEBUG_MODULE);
                break;
            }
            if (ready == LOADER_READY) {
                break;
            }
            if (esp_timer_get_time() - loader_start > LOADER_START_TIMEOUT_US) {
                ok = this->fail(ProgramError::LOADER, ready);
                break;
            }
            vTaskDelay(1);
        }
        if (ok && (!this->debug.bus_read32(MAILBOX_VERSION, version) || version != LOADER_VERSION)) {
            ok = this->fail(ProgramError::LOADER, version);
        }
    }

    if (ok) ESP_LOGI(TAG, "loader running");

    for (std::size_t i = 0U; ok && i < region_count; i++) {
        ok = this->program_region(regions[i], total, progress, context);
    }

    this->teardown();

    this->report.elapsed_ms = static_cast<std::uint32_t>((esp_timer_get_time() - start) / 1000);
    if (this->report.error == ProgramError::NONE) {
        ESP_LOGI(TAG,
                 "programmed %u region(s), skipped %u, in %u ms",
                 static_cast<unsigned>(this->report.regions_written),
                 static_cast<unsigned>(this->report.regions_skipped),
                 static_cast<unsigned>(this->report.elapsed_ms));
    } else {
        ESP_LOGE(TAG,
                 "programming failed: %s (detail 0x%08X) after %u ms",
                 program_error_name(this->report.error),
                 static_cast<unsigned>(this->report.detail),
                 static_cast<unsigned>(this->report.elapsed_ms));
    }
    return this->report;
}

} // namespace

const char* program_error_name(ProgramError error) {
    switch (error) {
    case ProgramError::NONE:
        return "none";
    case ProgramError::NO_TARGET:
        return "no target";
    case ProgramError::DEBUG_MODULE:
        return "debug module";
    case ProgramError::NOT_HALTED:
        return "not halted";
    case ProgramError::WRONG_DEVICE:
        return "wrong device";
    case ProgramError::READ_PROTECTED:
        return "read protected";
    case ProgramError::OPTION_BYTES:
        return "option bytes";
    case ProgramError::LOADER:
        return "loader";
    case ProgramError::FLASH:
        return "flash";
    case ProgramError::VERIFY:
        return "verify";
    case ProgramError::TIMEOUT:
        return "timeout";
    }
    return "unknown";
}

ProgramReport Ag32Programmer::program(const Ag32Region& loader,
                                      const Ag32Region* regions,
                                      std::size_t       region_count,
                                      std::uint32_t     bitstream_address,
                                      Progress          progress,
                                      void*             context) {
    Session session;
    return session.run(loader, regions, region_count, bitstream_address, progress, context);
}

} // namespace c5

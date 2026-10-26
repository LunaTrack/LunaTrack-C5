#include "swd_link.hpp"

#include <driver/gpio.h>
#include <esp_cpu.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <soc/gpio_reg.h>
#include <soc/soc.h>

namespace c5 {

namespace {

constexpr const char* TAG = "swd";

constexpr gpio_num_t SWDIO = GPIO_NUM_0;
constexpr gpio_num_t SWCLK = GPIO_NUM_1;

constexpr std::uint32_t SWDIO_MASK = 1U << 0;
constexpr std::uint32_t SWCLK_MASK = 1U << 1;

// Half of one SWCLK period in CPU cycles: 120 cycles at 240 MHz is about 2 MHz
// before the register write overhead, which the AG32 handles with margin.
constexpr std::uint32_t HALF_PERIOD_CYCLES = 120U;

constexpr std::uint32_t ACK_OK = 1U;
constexpr std::uint32_t ACK_WAIT = 2U;
constexpr std::uint32_t ACK_FAULT = 4U;

constexpr int           MAX_WAIT_RETRIES = 100;
constexpr int           IDLE_CYCLES = 8;
constexpr int           CONNECT_TRIES = 3;
constexpr std::uint32_t JTAG_TO_SWD = 0xE79EU;

constexpr std::uint32_t DP_ABORT = 0x0U;
constexpr std::uint32_t DP_CTRL_STAT = 0x4U;
constexpr std::uint32_t DP_SELECT = 0x8U;
constexpr std::uint32_t DP_RDBUFF = 0xCU;

constexpr std::uint32_t ABORT_CLEAR_ERRORS = 0x1EU;
constexpr std::uint32_t CTRL_STAT_POWER_REQUEST = 0x50000000U;
constexpr std::uint32_t CTRL_STAT_POWER_ACK = 0xA0000000U;
constexpr std::int64_t  POWER_UP_TIMEOUT_US = 100000;

inline void wait_cycles(std::uint32_t cycles) {
    const std::uint32_t start = esp_cpu_get_cycle_count();
    while (static_cast<std::uint32_t>(esp_cpu_get_cycle_count() - start) < cycles) {
    }
}

inline void swclk_high() {
    REG_WRITE(GPIO_OUT_W1TS_REG, SWCLK_MASK);
}

inline void swclk_low() {
    REG_WRITE(GPIO_OUT_W1TC_REG, SWCLK_MASK);
}

inline void swdio_level(bool level) {
    REG_WRITE(level ? GPIO_OUT_W1TS_REG : GPIO_OUT_W1TC_REG, SWDIO_MASK);
}

} // namespace

void SwdLink::begin() {
    // The output registers keep their value across the mode change, so preset
    // them to avoid a glitch on SWCLK when the pin turns into an output.
    swclk_low();
    swdio_level(true);

    gpio_config_t clk = {};
    clk.pin_bit_mask = 1ULL << SWCLK;
    clk.mode = GPIO_MODE_INPUT_OUTPUT;
    clk.pull_up_en = GPIO_PULLUP_DISABLE;
    clk.pull_down_en = GPIO_PULLDOWN_DISABLE;
    clk.intr_type = GPIO_INTR_DISABLE;
    gpio_config(&clk);

    // The pull-up keeps the line defined while neither side drives it.
    gpio_config_t io = clk;
    io.pin_bit_mask = 1ULL << SWDIO;
    io.pull_up_en = GPIO_PULLUP_ENABLE;
    gpio_config(&io);
}

void SwdLink::end() {
    gpio_config_t cfg = {};
    cfg.pin_bit_mask = (1ULL << SWDIO) | (1ULL << SWCLK);
    cfg.mode = GPIO_MODE_INPUT;
    cfg.pull_up_en = GPIO_PULLUP_DISABLE;
    cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    cfg.intr_type = GPIO_INTR_DISABLE;
    gpio_config(&cfg);
}

void SwdLink::release_swdio() {
    REG_WRITE(GPIO_ENABLE_W1TC_REG, SWDIO_MASK);
}

void SwdLink::claim_swdio() {
    swdio_level(false);
    REG_WRITE(GPIO_ENABLE_W1TS_REG, SWDIO_MASK);
}

// The target samples SWDIO on the rising edge, so the data is set a half
// period before it.
void SwdLink::write_bits(std::uint32_t value, int count) {
    for (int i = 0; i < count; i++) {
        swdio_level(((value >> i) & 1U) != 0U);
        wait_cycles(HALF_PERIOD_CYCLES);
        swclk_high();
        wait_cycles(HALF_PERIOD_CYCLES);
        swclk_low();
    }
}

// The target changes SWDIO after a rising edge, so the line is sampled at the
// end of the low phase, right before the next rising edge.
bool SwdLink::read_bit() {
    wait_cycles(HALF_PERIOD_CYCLES);
    const bool level = (REG_READ(GPIO_IN_REG) & SWDIO_MASK) != 0U;
    swclk_high();
    wait_cycles(HALF_PERIOD_CYCLES);
    swclk_low();
    return level;
}

std::uint32_t SwdLink::read_bits(int count) {
    std::uint32_t value = 0U;
    for (int i = 0; i < count; i++) {
        if (this->read_bit()) {
            value |= 1U << i;
        }
    }
    return value;
}

void SwdLink::line_reset() {
    swdio_level(true);
    this->write_bits(0xFFFFFFFFU, 32);
    this->write_bits(0x00FFFFFFU, 24);
}

bool SwdLink::connect(std::uint32_t& dpidr) {
    for (int attempt = 0; attempt < CONNECT_TRIES; attempt++) {
        this->claim_swdio();

        this->line_reset();
        this->write_bits(JTAG_TO_SWD, 16);
        this->line_reset();
        this->write_bits(0U, 4);

        std::uint32_t id = 0U;
        if (this->dp_read(0x0U, id) && id != 0U && id != 0xFFFFFFFFU) {
            dpidr = id;
            return true;
        }
    }
    return false;
}

bool SwdLink::power_up() {
    if (!this->dp_write(DP_CTRL_STAT, CTRL_STAT_POWER_REQUEST)) {
        return false;
    }

    const std::int64_t start = esp_timer_get_time();
    for (;;) {
        std::uint32_t status = 0U;
        if (!this->dp_read(DP_CTRL_STAT, status)) {
            return false;
        }
        if ((status & CTRL_STAT_POWER_ACK) == CTRL_STAT_POWER_ACK) {
            break;
        }
        if (esp_timer_get_time() - start > POWER_UP_TIMEOUT_US) {
            ESP_LOGE(TAG, "power-up not acknowledged, CTRL/STAT 0x%08X", static_cast<unsigned>(status));
            return false;
        }
        vTaskDelay(1);
    }

    return this->dp_write(DP_SELECT, 0U);
}

bool SwdLink::dp_read(std::uint32_t reg, std::uint32_t& value) {
    return this->transfer(false, true, reg, value, true);
}

bool SwdLink::dp_write(std::uint32_t reg, std::uint32_t value) {
    return this->transfer(false, false, reg, value, true);
}

bool SwdLink::ap_read(std::uint32_t reg, std::uint32_t& value) {
    std::uint32_t stale = 0U;
    if (!this->transfer(true, true, reg, stale, true)) {
        return false;
    }
    return this->transfer(false, true, DP_RDBUFF, value, true);
}

bool SwdLink::ap_write(std::uint32_t reg, std::uint32_t value) {
    return this->transfer(true, false, reg, value, true);
}

bool SwdLink::transfer(bool ap, bool read, std::uint32_t reg, std::uint32_t& data, bool abort_on_fault) {
    const std::uint32_t address_bits = (reg >> 2) & 3U;
    const std::uint32_t parity
        = (static_cast<std::uint32_t>(ap) + static_cast<std::uint32_t>(read) + (address_bits & 1U) + (address_bits >> 1)) & 1U;
    const std::uint32_t request = 0x01U | (static_cast<std::uint32_t>(ap) << 1) | (static_cast<std::uint32_t>(read) << 2)
                                  | (address_bits << 3) | (parity << 5) | 0x80U;

    for (int attempt = 0; attempt < MAX_WAIT_RETRIES; attempt++) {
        this->write_bits(request, 8);

        // One turnaround clock hands the line to the target, which answers with the ACK.
        this->release_swdio();
        this->read_bit();
        const std::uint32_t ack = this->read_bits(3);

        if (ack == ACK_OK) {
            bool ok = true;

            if (read) {
                const std::uint32_t value = this->read_bits(32);
                const bool          parity_bit = this->read_bit();
                ok = parity_bit == (__builtin_parity(value) != 0);
                data = value;

                this->read_bit();
                this->claim_swdio();
            } else {
                this->read_bit();
                this->claim_swdio();
                this->write_bits(data, 32);
                this->write_bits(static_cast<std::uint32_t>(__builtin_parity(data) != 0), 1);
            }

            // The idle cycles with SWDIO low let posted writes complete.
            this->write_bits(0U, IDLE_CYCLES);

            if (!ok) {
                ESP_LOGW(TAG, "parity error on %s reg 0x%X", ap ? "AP" : "DP", static_cast<unsigned>(reg));
                if (abort_on_fault) {
                    std::uint32_t abort_value = ABORT_CLEAR_ERRORS;
                    this->transfer(false, false, DP_ABORT, abort_value, false);
                }
            }
            return ok;
        }

        // No data phase on WAIT, FAULT or garbage; only the turnaround back to the host.
        this->read_bit();
        this->claim_swdio();
        this->write_bits(0U, IDLE_CYCLES);

        if (ack == ACK_WAIT) {
            continue;
        }

        if (ack == ACK_FAULT && abort_on_fault) {
            ESP_LOGW(TAG, "FAULT on %s reg 0x%X", ap ? "AP" : "DP", static_cast<unsigned>(reg));
            std::uint32_t abort_value = ABORT_CLEAR_ERRORS;
            this->transfer(false, false, DP_ABORT, abort_value, false);
        }
        return false;
    }

    ESP_LOGW(TAG, "WAIT retries exhausted on %s reg 0x%X", ap ? "AP" : "DP", static_cast<unsigned>(reg));
    return false;
}

} // namespace c5

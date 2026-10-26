#include "status_led.hpp"

#include <driver/rmt_encoder.h>
#include <driver/rmt_tx.h>
#include <esp_err.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <atomic>

#include "board_pins.hpp"

namespace c5 {

namespace {

// SK6812 bit timing at a 10 MHz RMT clock: 0 = 0.3 us high, 0.9 us low;
// 1 = 0.6 us high, 0.6 us low. The line idles low between frames, which is the
// reset (over 80 us) before the next one.
constexpr std::uint32_t RMT_RESOLUTION_HZ = 10000000U;
constexpr std::uint32_t FRAME_PERIOD_MS = 20U;
constexpr std::uint32_t TASK_STACK_BYTES = 3072U;
constexpr UBaseType_t   TASK_PRIORITY = 2U;

struct Color {
    std::uint8_t red;
    std::uint8_t green;
    std::uint8_t blue;
};

constexpr Color PURPLE { 160U, 0U, 255U };
constexpr Color BLUE { 0U, 0U, 255U };
constexpr Color GREEN { 0U, 255U, 0U };
constexpr Color AMBER { 255U, 120U, 0U };
constexpr Color RED { 255U, 0U, 0U };

// IDLE breathes from dark to the configured brightness and back.
constexpr std::uint32_t PULSE_PERIOD_MS = 2000U;
constexpr std::uint32_t BREATH_PERIOD_MS = 5000U;

std::atomic<std::uint8_t> state { (std::uint8_t) LedState::BOOTING };
std::atomic<std::uint8_t> blink_code { 0U };
std::atomic<std::uint8_t> brightness { 32U };
std::atomic<bool>         capture_off { false };
std::atomic<bool>         capture_running { false };

rmt_channel_handle_t channel = nullptr;
rmt_encoder_handle_t encoder = nullptr;

Color scale(Color color, std::uint32_t level) {
    return Color { (std::uint8_t) (color.red * level / 255U),
                   (std::uint8_t) (color.green * level / 255U),
                   (std::uint8_t) (color.blue * level / 255U) };
}

// Triangle wave 0..255 over period_ms.
std::uint32_t pulse(std::uint32_t now_ms, std::uint32_t period_ms) {
    const std::uint32_t phase = now_ms % period_ms;
    const std::uint32_t half = period_ms / 2U;

    return phase < half ? phase * 255U / half : (period_ms - phase) * 255U / half;
}

// The triangle squared: the eye sees brightness roughly logarithmically, so a
// linear ramp would look like a quick flash with a long plateau.
std::uint32_t breath(std::uint32_t now_ms) {
    const std::uint32_t level = pulse(now_ms, BREATH_PERIOD_MS);

    return level * level / 255U;
}

// code short flashes (200 ms on, 300 ms off), then a 2 s pause.
bool blink_on(std::uint32_t now_ms, std::uint32_t code) {
    if (code == 0U) code = 1U;

    const std::uint32_t period = code * 500U + 2000U;
    const std::uint32_t phase = now_ms % period;

    return phase < code * 500U && phase % 500U < 200U;
}

Color frame(std::uint32_t now_ms) {
    const bool          dark_for_capture = capture_off.load() && capture_running.load();
    const std::uint32_t level = brightness.load();

    switch ((LedState) state.load()) {
    case LedState::BOOTING:
        return BLUE;
    case LedState::PROGRAMMING:
        return scale(PURPLE, pulse(now_ms, PULSE_PERIOD_MS));
    case LedState::WIFI_CONNECTING:
        return now_ms % 1000U < 500U ? BLUE : Color {};
    case LedState::IDLE:
        return dark_for_capture ? Color {} : scale(GREEN, level * breath(now_ms) / 255U);
    case LedState::STREAMING:
        return dark_for_capture ? Color {} : scale(GREEN, level);
    case LedState::TRIAL:
        // Never blanked for capture: no PC can capture during a self-test, and
        // the person updating must see that the device is not ready yet.
        return scale(PURPLE, breath(now_ms));
    case LedState::SETUP:
        return scale(AMBER, pulse(now_ms, PULSE_PERIOD_MS));
    case LedState::FAILSAFE:
        return blink_on(now_ms, blink_code.load()) ? RED : Color {};
    }
    return Color {};
}

bool show(Color color) {
    // The SK6812 takes green, red, blue, most significant bit first.
    const std::uint8_t    grb[3] = { color.green, color.red, color.blue };
    rmt_transmit_config_t config = {};

    config.loop_count = 0;
    if (rmt_transmit(channel, encoder, grb, sizeof(grb), &config) != ESP_OK) return false;

    rmt_tx_wait_all_done(channel, 10);
    return true;
}

void led_task(void*) {
    Color      previous { 1U, 1U, 1U };
    TickType_t wake = xTaskGetTickCount();

    while (true) {
        const Color next = frame((std::uint32_t) (xTaskGetTickCount() * portTICK_PERIOD_MS));

        if (next.red != previous.red || next.green != previous.green || next.blue != previous.blue) {
            // A frame the RMT refused is sent again on the next pass.
            if (show(next)) previous = next;
        }
        vTaskDelayUntil(&wake, pdMS_TO_TICKS(FRAME_PERIOD_MS));
    }
}

} // namespace

void StatusLed::start() {
    rmt_tx_channel_config_t channel_config = {};

    channel_config.gpio_num = STATUS_LED;
    channel_config.clk_src = RMT_CLK_SRC_DEFAULT;
    channel_config.resolution_hz = RMT_RESOLUTION_HZ;
    channel_config.mem_block_symbols = 48U;
    channel_config.trans_queue_depth = 2U;
    ESP_ERROR_CHECK(rmt_new_tx_channel(&channel_config, &channel));

    rmt_bytes_encoder_config_t encoder_config = {};

    encoder_config.bit0.level0 = 1U;
    encoder_config.bit0.duration0 = 3U;
    encoder_config.bit0.level1 = 0U;
    encoder_config.bit0.duration1 = 9U;
    encoder_config.bit1.level0 = 1U;
    encoder_config.bit1.duration0 = 6U;
    encoder_config.bit1.level1 = 0U;
    encoder_config.bit1.duration1 = 6U;
    encoder_config.flags.msb_first = 1U;
    ESP_ERROR_CHECK(rmt_new_bytes_encoder(&encoder_config, &encoder));
    ESP_ERROR_CHECK(rmt_enable(channel));

    xTaskCreate(led_task, "status_led", TASK_STACK_BYTES, nullptr, TASK_PRIORITY, nullptr);
}

void StatusLed::set_state(LedState next, std::uint8_t code) {
    blink_code.store(code);
    state.store((std::uint8_t) next);
}

void StatusLed::set_options(std::uint8_t level, bool off_while_capturing) {
    brightness.store(level);
    capture_off.store(off_while_capturing);
}

void StatusLed::set_capture_running(bool running) {
    capture_running.store(running);
}

} // namespace c5

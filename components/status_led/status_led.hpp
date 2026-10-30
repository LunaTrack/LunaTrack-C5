#pragma once

#include <cstdint>

namespace c5 {

// What the status LED D2 shows (docs/SUPERVISOR.md, Status LED).
enum class LedState : std::uint8_t {
    BOOTING,         // blue, steady
    PROGRAMMING,     // purple, pulsing: AG32 programming or firmware update
    WIFI_CONNECTING, // blue, blinking
    IDLE,            // green, breathing over 5 s: no PC connected
    STREAMING,       // green: PC connected
    TRIAL,           // purple, breathing: an updated image is on trial, until its self-test decided
    SETUP,           // amber, pulsing
    FAILSAFE,        // red blink code
};

// SK6812 status LED on GPIO25, driven by the RMT peripheral from a task of its
// own that redraws every 20 ms. The settings STATUS_LED_BRIGHTNESS and
// STATUS_LED_CAPTURE_OFF apply to IDLE and STREAMING only; every other state
// needs attention and shows at full brightness. Every call is safe from any task.
class StatusLed {
public:
    void start();

    // code is the FAILSAFE blink count and ignored otherwise.
    void set_state(LedState state, std::uint8_t code = 0U);

    void set_options(std::uint8_t brightness, bool capture_off);

    // While capture is RUNNING and capture_off is set, IDLE and STREAMING are dark.
    void set_capture_running(bool running);
};

} // namespace c5

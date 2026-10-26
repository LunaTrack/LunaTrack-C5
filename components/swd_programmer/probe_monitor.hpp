#pragma once

#include <driver/pulse_cnt.h>
#include <esp_timer.h>

#include <atomic>
#include <cstdint>

namespace c5 {

// Notices an external debug probe on the AG32 SWD port (J1). An attached
// probe clocks SWCLK (C5 GPIO1) thousands of times a second, while the idle
// line, which the C5 leaves high-impedance, sees at most stray edges. The
// pulse counter peripheral counts the edges in hardware, so even a probe at
// several MHz costs the CPU nothing; a timer samples the count every 100 ms.
//
// The AG32 manager leaves the AG32 alone while a probe is active: no resets,
// no programming. Only the input of GPIO1 is enabled, without pulls, so the
// line stays as passive as before.
class ProbeMonitor {
public:
    // Starts counting; false (logged) if the pulse counter is unavailable,
    // after which active() is always false.
    bool start();

    // True when probe traffic was seen within the last 10 s.
    bool active() const;

    // The C5's own SWD programming clocks SWCLK too: its user pauses the
    // monitor for it. resume() also drops anything counted meanwhile.
    void pause();
    void resume();

private:
    static void sample(void* self);
    static bool on_limit(pcnt_unit_handle_t unit, const pcnt_watch_event_data_t* event, void* self);
    void        mark_active();

    pcnt_unit_handle_t        unit = nullptr;
    pcnt_channel_handle_t     channel = nullptr;
    esp_timer_handle_t        timer = nullptr;
    std::atomic<std::int64_t> last_activity_us { 0 };
    std::atomic<bool>         seen { false };
    std::atomic<bool>         paused { false };
    bool                      reported = false; // timer task only
};

} // namespace c5

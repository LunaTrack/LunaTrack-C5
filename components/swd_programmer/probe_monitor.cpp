#include "probe_monitor.hpp"

#include <driver/gpio.h>
#include <esp_log.h>

namespace c5 {

namespace {

constexpr const char* TAG = "swd";

constexpr gpio_num_t SWCLK = GPIO_NUM_1;

// The counter wraps at the limit and raises an event, so traffic too fast for
// the 100 ms samples (a probe at MHz rates) is noticed by the event instead.
constexpr int COUNT_LIMIT = 32767;

// Edges in one 100 ms sample that mean a probe; a stray edge on the idle line
// stays far below. A probe's shortest transaction is about 50 clocks.
constexpr int           ACTIVE_EDGES = 64;
constexpr std::uint64_t SAMPLE_US = 100 * 1000;
constexpr std::int64_t  ACTIVE_HOLD_US = 10LL * 1000 * 1000;

} // namespace

bool ProbeMonitor::start() {
    pcnt_unit_config_t unit_config = {};

    unit_config.low_limit = -1;
    unit_config.high_limit = COUNT_LIMIT;

    pcnt_chan_config_t channel_config = {};

    channel_config.edge_gpio_num = SWCLK;
    channel_config.level_gpio_num = -1;

    const esp_timer_create_args_t timer_args = {
        .callback = sample,
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "probe_monitor",
        .skip_unhandled_events = true,
    };
    pcnt_event_callbacks_t callbacks = {};

    callbacks.on_reach = on_limit;

    const bool ok
        = pcnt_new_unit(&unit_config, &this->unit) == ESP_OK
          && pcnt_new_channel(this->unit, &channel_config, &this->channel) == ESP_OK
          && pcnt_channel_set_edge_action(this->channel, PCNT_CHANNEL_EDGE_ACTION_INCREASE, PCNT_CHANNEL_EDGE_ACTION_HOLD)
                 == ESP_OK
          && pcnt_unit_add_watch_point(this->unit, COUNT_LIMIT) == ESP_OK
          && pcnt_unit_register_event_callbacks(this->unit, &callbacks, this) == ESP_OK && pcnt_unit_enable(this->unit) == ESP_OK
          && pcnt_unit_clear_count(this->unit) == ESP_OK && pcnt_unit_start(this->unit) == ESP_OK
          && esp_timer_create(&timer_args, &this->timer) == ESP_OK && esp_timer_start_periodic(this->timer, SAMPLE_US) == ESP_OK;

    if (!ok) {
        ESP_LOGE(TAG, "SWCLK pulse counter unavailable: an external probe will not be noticed");
        this->unit = nullptr;
        return false;
    }
    return true;
}

bool ProbeMonitor::active() const {
    if (!this->seen.load()) return false;
    return esp_timer_get_time() - this->last_activity_us.load() < ACTIVE_HOLD_US;
}

void ProbeMonitor::pause() {
    this->paused.store(true);
}

void ProbeMonitor::resume() {
    if (this->unit != nullptr) pcnt_unit_clear_count(this->unit);
    this->seen.store(false);
    this->paused.store(false);
}

void ProbeMonitor::mark_active() {
    if (this->paused.load()) return;
    this->last_activity_us.store(esp_timer_get_time());
    this->seen.store(true);
}

void ProbeMonitor::sample(void* self) {
    auto* const monitor = static_cast<ProbeMonitor*>(self);
    int         count = 0;

    if (pcnt_unit_get_count(monitor->unit, &count) != ESP_OK) return;
    pcnt_unit_clear_count(monitor->unit);
    if (count >= ACTIVE_EDGES) monitor->mark_active();

    // Logged on the change only, here rather than in the interrupt.
    const bool now = monitor->active();

    if (now == monitor->reported) return;
    monitor->reported = now;
    if (now) ESP_LOGW(TAG, "external debug probe active on SWD: the AG32 is left alone");
    else ESP_LOGI(TAG, "SWD quiet for 10 s: AG32 supervision resumes");
}

// Interrupt context: only atomics, no log.
bool ProbeMonitor::on_limit(pcnt_unit_handle_t, const pcnt_watch_event_data_t*, void* self) {
    static_cast<ProbeMonitor*>(self)->mark_active();
    return false;
}

} // namespace c5

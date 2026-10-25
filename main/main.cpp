#include <driver/gpio.h>
#include <esp_app_desc.h>
#include <esp_attr.h>
#include <esp_flash.h>
#include <esp_log.h>
#include <esp_ota_ops.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lwip/netbuf.h>
#include <lwip/pbuf.h>

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "ag32_manager.hpp"
#include "app_backend.hpp"
#include "board_pins.hpp"
#include "config_store.hpp"
#include "control_server.hpp"
#include "log_ring.hpp"
#include "spi_receiver.hpp"
#include "status_led.hpp"
#include "udp_forwarder.hpp"
#include "wifi_link.hpp"

// facial_v2 C5 production firmware, the RUN path of docs/SUPERVISOR.md: brings
// up the AG32 (Ag32Manager), joins the Wi-Fi station, serves PC control v2
// (facial_v2_hdl protocol/v2/CONTROL_UDP.md) through ControlServer and
// AppBackend, and forwards every AG32 record from SPI2 to the connected PC.
// app_main stays as the supervisor: status LED, crash-loop counter, rollback
// confirmation, the periodic report and the BOOT button. Setup mode and the
// fault escalations into it are milestone M4.

namespace {

constexpr const char* TAG = "main";

// The record path outranks everything; the control server outranks the AG32
// worker, whose UART waits must not delay a PONG. The server stack holds the
// HMAC-SHA256 (PSA) state, datagrams and a CommandResult.
constexpr std::uint32_t RECEIVER_STACK_BYTES = 4096U;
constexpr std::uint32_t SERVER_STACK_BYTES = 8192U;
constexpr UBaseType_t   RECEIVER_PRIORITY = 10U;
constexpr UBaseType_t   SERVER_PRIORITY = 6U;

constexpr std::uint32_t TICK_MS = 100U;
constexpr std::uint32_t REPORT_TICKS = 100U;    // 10 s
constexpr std::uint32_t WIFI_REPORT_TICKS = 300U; // 30 s
constexpr std::int64_t  HEALTHY_RUN_US = 60LL * 1000 * 1000;
constexpr std::int64_t  BUTTON_HOLD_US = 3LL * 1000 * 1000;

constexpr std::uint32_t MIN_FLASH_BYTES = 4U * 1024U * 1024U;

// Supervisor fault codes (docs/SUPERVISOR.md).
constexpr std::uint8_t FAULT_CRASH_LOOP = 1U;
constexpr std::uint8_t FAULT_NO_CREDENTIALS = 7U;
constexpr std::uint32_t CRASH_LOOP_BOOTS = 3U;

// Boots that did not reach 60 s of healthy RUN. RTC no-init memory survives a
// panic, a watchdog and esp_restart(), but not a power-on, so unplugging the
// board always allows another normal attempt; the magic tells garbage after
// power-on from a count.
struct BootCounter {
    std::uint32_t magic;
    std::uint32_t count;
};

constexpr std::uint32_t BOOT_COUNTER_MAGIC = 0x42325646U; // "FV2B"

RTC_NOINIT_ATTR BootCounter boot_counter;

c5::ConfigStore   store;
c5::StatusLed     led;
c5::WifiLink      wifi;
c5::UdpForwarder  forwarder;
c5::SpiReceiver   receiver;
c5::ControlServer server;
app::Ag32Manager  manager;
app::AppBackend   backend;
bool              backend_started = false;

// The fault record, written once per distinct code per boot so that a fault
// repeated by a recovery loop does not wear the flash.
portMUX_TYPE    fault_lock = portMUX_INITIALIZER_UNLOCKED;
c5::FaultRecord fault_record {};
std::uint32_t   faults_this_boot = 0U;

// Records go to the PC as they are, without a copy and without checking: the PC
// checks the CRC-32 of each. Without a PC the buffer is posted again at once.
class RecordRouter final : public c5::RecordSink {
public:
    bool on_record(netbuf* record, std::size_t length) override {
        if (!forwarder.active() || length == 0U) return false;

        // The Wi-Fi driver's reference keeps the pbuf alive after the delete;
        // the receiver gives the buffer a fresh netbuf.
        pbuf_realloc(record->p, (u16_t) length);
        forwarder.forward(record);
        netbuf_delete(record);
        return true;
    }
};

RecordRouter router;

// Kept for the stack report; the other tasks are found by name.
TaskHandle_t receiver_handle = nullptr;
TaskHandle_t server_handle = nullptr;

void receiver_task(void*) {
    receiver.run();
}

void server_task(void*) {
    server.run();
}

void record_fault(std::uint8_t code) {
    if (code == 0U || code >= 32U) return;

    c5::FaultRecord copy {};
    bool            first = false;

    portENTER_CRITICAL(&fault_lock);
    first = (faults_this_boot & (1UL << code)) == 0U;
    if (first) {
        faults_this_boot |= 1UL << code;
        fault_record.last_code = code;
        fault_record.total++;
        fault_record.uptime_s = (std::uint32_t) (esp_timer_get_time() / 1000000);
        copy = fault_record;
    }
    portEXIT_CRITICAL(&fault_lock);

    if (!first) return;

    ESP_LOGW(TAG, "fault %u recorded (%u since the last factory reset)", (unsigned) code, (unsigned) copy.total);
    store.save_fault(copy);
    if (backend_started) backend.set_fault_record(copy);
}

// Counts this boot. A deliberate restart (REBOOT, factory reset) is not a
// crash and leaves the count as it is.
std::uint32_t count_boot(esp_reset_reason_t reason) {
    if (boot_counter.magic != BOOT_COUNTER_MAGIC || reason == ESP_RST_POWERON) {
        boot_counter.magic = BOOT_COUNTER_MAGIC;
        boot_counter.count = 0U;
    }

    if (reason != ESP_RST_SW) boot_counter.count++;
    return boot_counter.count;
}

// Overwrites a secret so it does not linger on the stack; volatile keeps the
// compiler from dropping the stores.
void wipe(char* secret, std::size_t bytes) {
    volatile char* target = secret;

    for (std::size_t index = 0U; index < bytes; index++) target[index] = 0;
}

void configure_button() {
    gpio_config_t config = {};

    config.pin_bit_mask = 1ULL << c5::BOOT_BUTTON;
    config.mode = GPIO_MODE_INPUT;
    config.pull_up_en = GPIO_PULLUP_ENABLE;
    config.pull_down_en = GPIO_PULLDOWN_DISABLE;
    config.intr_type = GPIO_INTR_DISABLE;
    gpio_config(&config);
}

// The least free stack a task ever had, in bytes; 0 for a task that does not run.
unsigned stack_free(TaskHandle_t task) {
    return task != nullptr ? (unsigned) uxTaskGetStackHighWaterMark(task) : 0U;
}

void print_report(std::uint8_t state, std::uint16_t epoch) {
    const c5::ForwardCounters          forward = forwarder.counters();
    const c5::Ag32LinkCounters&        link = manager.link_counters();
    const c5::ControlServerCounters&   control = server.counters();
    const app::Ag32ManagerCounters&    ag32 = manager.counters();

    ESP_LOGI(TAG,
             "records fwd %u enc %u drop %u retry %u | ready-low %u | uart req %u rep %u timeout %u bad %u | server dgram %u "
             "drop %u hs %u rej %u ended %u | capture %u epoch %u | ag32 bring-ups %u faults %u restarts %u",
             (unsigned) forward.forwarded,
             (unsigned) forward.encrypted,
             (unsigned) forward.dropped,
             (unsigned) forward.retries,
             (unsigned) receiver.ready_low_events(),
             (unsigned) link.requests,
             (unsigned) link.replies,
             (unsigned) link.timeouts,
             (unsigned) link.bad_frames,
             (unsigned) control.datagrams,
             (unsigned) control.dropped,
             (unsigned) control.handshakes,
             (unsigned) control.rejected,
             (unsigned) control.connections_ended,
             (unsigned) state,
             (unsigned) epoch,
             (unsigned) ag32.bring_ups,
             (unsigned) ag32.capture_faults,
             (unsigned) ag32.capture_restarts);

    // A minimum near zero is a stack about to overflow.
    ESP_LOGI(TAG,
             "stack free (min bytes): spi_rx %u ctrl %u ag32 %u ag32_rx %u status_led %u main %u",
             stack_free(receiver_handle),
             stack_free(server_handle),
             stack_free(xTaskGetHandle("ag32")),
             stack_free(xTaskGetHandle("ag32_rx")),
             stack_free(xTaskGetHandle("status_led")),
             (unsigned) uxTaskGetStackHighWaterMark(nullptr));
}

} // namespace

extern "C" void app_main() {
    // First, so the ring holds the boot log too.
    c5::log_ring::install();

    const esp_reset_reason_t reset_reason = esp_reset_reason();
    const std::uint32_t      boots = count_boot(reset_reason);

    led.start();
    led.set_state(c5::LedState::BOOTING);
    store.open();

    std::uint32_t flash_bytes = 0U;

    ESP_LOGI(TAG,
             "facial_v2 C5 %s, reset reason %d, boot %u without a healthy run",
             esp_app_get_description()->version,
             (int) reset_reason,
             (unsigned) boots);
    if (esp_flash_get_physical_size(nullptr, &flash_bytes) == ESP_OK) {
        ESP_LOGI(TAG, "flash %u KB", (unsigned) (flash_bytes / 1024U));
        if (flash_bytes < MIN_FLASH_BYTES) ESP_LOGW(TAG, "flash is smaller than 4 MB, the update partitions do not fit");
    }

    fault_record = store.load_fault();

    // Setup mode follows in M4; until then the crash loop is only recorded, once,
    // on the boot that reaches the limit.
    if (boots >= CRASH_LOOP_BOOTS) {
        ESP_LOGW(TAG, "crash loop: %u boots without a healthy run", (unsigned) boots);
        if (boots == CRASH_LOOP_BOOTS) record_fault(FAULT_CRASH_LOOP);
    }

    const c5::DeviceSettings settings = store.load_device();

    app::apply_c5_log_level(settings.log_level_c5);
    led.set_options(settings.status_led_brightness, settings.status_led_capture_off != 0U);
    configure_button();

    // The device key authenticates pairing; it is never printed.
    char        key_buffer[c5::DEVICE_KEY_MAX_BYTES + 1U] = {};
    const char* key = nullptr;

    if (store.load_device_key(key_buffer)) {
        key = key_buffer;
    } else {
        const char* const seed = c5::dev_seed_device_key();

        if (seed != nullptr && seed[0] != '\0') {
            ESP_LOGW(TAG, "device key from the development seed");
            key = seed;
        } else {
            ESP_LOGE(TAG, "no device key: pairing is impossible until one is provisioned");
        }
    }

    // ConfigStore and WifiSettings share the 32 + 1 and 64 + 1 byte buffers.
    c5::WifiSettings wifi_settings;
    bool             networking = true;

    if (store.load_wifi(wifi_settings.ssid, wifi_settings.password)) {
        ESP_LOGI(TAG, "Wi-Fi credentials from NVS (SSID %s)", wifi_settings.ssid);
    } else if (c5::dev_seed_wifi(wifi_settings)) {
        ESP_LOGW(TAG, "Wi-Fi credentials from the development seed (SSID %s)", wifi_settings.ssid);
    } else {
        networking = false;
    }

    if (!networking) {
        // Setup mode is M4: the AG32 still comes up for the console log, but
        // nothing listens on the network.
        ESP_LOGE(TAG, "no Wi-Fi credentials: networking stays off (setup mode is not implemented yet)");
        record_fault(FAULT_NO_CREDENTIALS);
        led.set_state(c5::LedState::FAILSAFE, FAULT_NO_CREDENTIALS);
        manager.start(store, nullptr, settings.log_level_ag32, record_fault);
    } else {
        wifi_settings.band = (c5::WifiBand) settings.wifi_band;
        wifi_settings.tx_power_dbm = settings.wifi_tx_power_dbm;

        backend.start(store, settings, manager, wifi, led, forwarder, receiver, server);
        backend_started = true;
        backend.set_fault_record(fault_record);

        wifi.start(wifi_settings);
        wipe(wifi_settings.password, sizeof(wifi_settings.password));
        forwarder.start();

        // The golden record of protocol/v2 through the same AES-CTR path as the
        // live records, so a broken cipher shows at boot and not as a PC that
        // cannot decrypt.
        if (c5::UdpForwarder::self_test()) ESP_LOGI(TAG, "AES-CTR record self-test PASS");
        else ESP_LOGE(TAG, "AES-CTR record self-test FAIL: encrypted records will not decrypt");

        // The manager's first use of the server follows its first bring-up,
        // seconds after server.start().
        manager.start(store, &server, settings.log_level_ag32, record_fault);
        server.start(store, backend, forwarder, key);
        receiver.start(router);

        xTaskCreate(receiver_task, "spi_rx", RECEIVER_STACK_BYTES, nullptr, RECEIVER_PRIORITY, &receiver_handle);
        xTaskCreate(server_task, "ctrl", SERVER_STACK_BYTES, nullptr, SERVER_PRIORITY, &server_handle);
        ESP_LOGI(TAG, "station started on band %u, control server and SPI receiver running", (unsigned) settings.wifi_band);
    }

    // The server copied the key.
    wipe(key_buffer, sizeof(key_buffer));

    TickType_t    last_wake = xTaskGetTickCount();
    std::uint32_t tick = 0U;
    c5::LedState  shown = networking ? c5::LedState::BOOTING : c5::LedState::FAILSAFE;
    std::int64_t  healthy_since_us = 0;
    bool          confirmed = false;
    bool          exhaustion_handled = false;
    std::int64_t  button_since_us = 0;
    bool          button_reported = false;

    while (true) {
        vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(TICK_MS));
        tick++;

        const std::int64_t now_us = esp_timer_get_time();
        std::uint8_t       state = app::CAPTURE_STOPPED;
        std::uint16_t      epoch = 0U;

        manager.capture_state(state, epoch);
        led.set_capture_running(state == app::CAPTURE_RUNNING);

        if (networking) {
            const bool         station_up = wifi.connected();
            const bool         pc_connected = server.connected();
            const c5::LedState next = !manager.first_bring_up_done() ? c5::LedState::BOOTING
                                      : !station_up                  ? c5::LedState::WIFI_CONNECTING
                                      : pc_connected                 ? c5::LedState::STREAMING
                                                                     : c5::LedState::IDLE;

            if (next != shown) {
                led.set_state(next);
                shown = next;
            }

            backend.poll();

            // The forwarder stops an encrypted stream before a counter block
            // would repeat; the connection must end with it.
            if (pc_connected && forwarder.key_exhausted() && !exhaustion_handled) {
                server.end_connection("data key exhausted");
                exhaustion_handled = true;
            }
            if (!pc_connected) exhaustion_handled = false;

            // 60 s with the station up and the AG32 ready is a healthy run: the
            // crash-loop count restarts and an updated image is kept.
            if (station_up && manager.ready()) {
                if (healthy_since_us == 0) healthy_since_us = now_us;
            } else {
                healthy_since_us = 0;
            }

            if (!confirmed && healthy_since_us != 0 && now_us - healthy_since_us >= HEALTHY_RUN_US) {
                const esp_err_t result = esp_ota_mark_app_valid_cancel_rollback();

                boot_counter.count = 0U;
                confirmed = true;
                ESP_LOGI(TAG, "healthy run: boot counter cleared, image confirmed (%s)", esp_err_to_name(result));
            }
        }

        if (tick % REPORT_TICKS == 0U) print_report(state, epoch);
        if (networking && tick % WIFI_REPORT_TICKS == 0U) wifi.print_state();

        // SW3 held for 3 s will enter setup mode (M4).
        if (gpio_get_level(c5::BOOT_BUTTON) == 0) {
            if (button_since_us == 0) button_since_us = now_us;
            if (!button_reported && now_us - button_since_us >= BUTTON_HOLD_US) {
                ESP_LOGW(TAG, "BOOT button held: setup mode is not implemented yet");
                button_reported = true;
            }
        } else {
            button_since_us = 0;
            button_reported = false;
        }
    }
}

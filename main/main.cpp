#include <bootloader_random.h>
#include <driver/gpio.h>
#include <esp_attr.h>
#include <esp_flash.h>
#include <esp_log.h>
#include <esp_ota_ops.h>
#include <esp_rom_crc.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lwip/netbuf.h>
#include <lwip/pbuf.h>

#include <atomic>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "ag32_manager.hpp"
#include "app_backend.hpp"
#include "board_pins.hpp"
#include "build_identity.hpp"
#include "bytes.hpp"
#include "config_store.hpp"
#include "control_server.hpp"
#include "device_key.hpp"
#include "diag_log.hpp"
#include "log_ring.hpp"
#include "self_test.hpp"
#include "setup_portal.hpp"
#include "spi_receiver.hpp"
#include "status_led.hpp"
#include "supervisor.hpp"
#include "udp_forwarder.hpp"
#include "wifi_link.hpp"

// LunaTrack C5 production firmware (docs/SUPERVISOR.md). In RUN it brings up
// the AG32 (Ag32Manager), joins the Wi-Fi station, serves PC control v2
// (hdl repo protocol/v2/CONTROL_UDP.md) through ControlServer and
// AppBackend, and forwards every AG32 record from SPI2 to the connected PC.
// In SETUP it serves the setup page on its own access point (SetupPortal);
// if that fails, FAILSAFE blinks the cause. app_main stays as the
// supervisor: the mode decision, status LED, crash-loop counter, fault
// escalation, rollback confirmation, the periodic report and the BOOT button.

namespace {

constexpr const char* TAG = "main";

// The record path outranks everything; the control server outranks the AG32
// worker, whose UART waits must not delay a PONG. The server stack holds the
// HMAC-SHA256 (PSA) state, datagrams and a CommandResult.
constexpr std::uint32_t RECEIVER_STACK_BYTES = 4096U;
constexpr std::uint32_t SERVER_STACK_BYTES = 8192U;
constexpr UBaseType_t   RECEIVER_PRIORITY = 10U;
constexpr UBaseType_t   SERVER_PRIORITY = 6U;

// The self-test of an updated image waits most of its time; it holds an
// UpdateRecord and writes NVS.
constexpr std::uint32_t SELF_TEST_STACK_BYTES = 4096U;
constexpr UBaseType_t   SELF_TEST_PRIORITY = 4U;

// Of the self-test's 60 s, the station gets up to the first 45 s before the
// capture check runs anyway.
constexpr std::int64_t CAPTURE_RESERVE_US = 15LL * 1000 * 1000;

constexpr std::uint32_t TICK_MS = 100U;
constexpr std::uint32_t REPORT_TICKS = 100U;       // 10 s
constexpr std::uint32_t WIFI_REPORT_TICKS = 300U;  // 30 s
constexpr std::uint32_t SETUP_REPORT_TICKS = 300U; // 30 s
constexpr std::uint32_t KEY_REPEAT_TICKS = 50U;    // 5 s

// The periodic report: its lines, the longest one, and how often an unchanged
// line is repeated anyway.
constexpr std::size_t  REPORT_LINES = 5U;
constexpr std::size_t  REPORT_LINE_BYTES = 160U;
constexpr std::int64_t REPORT_REPEAT_US = 5LL * 60 * 1000 * 1000;
constexpr std::int64_t HEALTHY_RUN_US = 60LL * 1000 * 1000;
constexpr std::int64_t BUTTON_HOLD_US = 3LL * 1000 * 1000;
constexpr std::int64_t STATION_TIMEOUT_US = 120LL * 1000 * 1000;
constexpr std::int64_t SETUP_TIMEOUT_US = 10LL * 60 * 1000 * 1000;
constexpr std::int64_t SETUP_RESTART_DELAY_US = 500 * 1000;

// Refusals before the first address that mean a wrong password. At a power-on a
// router was seen to refuse the right one twice, probably because it still held
// the connection from before.
constexpr std::uint32_t AUTH_FAILURES_LIMIT = 5U;

constexpr std::uint32_t MIN_FLASH_BYTES = 16U * 1024U * 1024U;

// The pinned boot log runs until RUN (station up, AG32 ready) or SETUP, and
// this much longer (hdl repo docs/DIAGNOSTIC_LOGS.md).
constexpr std::uint32_t BOOT_LOG_TAIL_MS = 5000U;

// Supervisor fault codes (docs/SUPERVISOR.md); 8 is only a blink code.
constexpr std::uint8_t  FAULT_CRASH_LOOP = 1U;
constexpr std::uint8_t  FAULT_STATION = 2U;
constexpr std::uint8_t  FAULT_AG32_UNREACHABLE = 3U;
constexpr std::uint8_t  FAULT_CAMERA = 5U;
constexpr std::uint8_t  FAULT_CAPTURE_LOOP = 6U;
constexpr std::uint8_t  FAULT_NO_CREDENTIALS = 7U;
constexpr std::uint8_t  BLINK_SETUP_FAILED = 8U;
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

// The setup mode request across the restart into it, with the fault code.
struct SetupRequest {
    std::uint32_t magic;
    std::uint32_t code;
};

constexpr std::uint32_t SETUP_REQUEST_MAGIC = 0x53325646U; // "FV2S"

RTC_NOINIT_ATTR SetupRequest setup_request;

c5::ConfigStore   store;
c5::StatusLed     led;
c5::WifiLink      wifi;
c5::UdpForwarder  forwarder;
c5::SpiReceiver   receiver;
c5::ControlServer server;
app::Ag32Manager  manager;
app::AppBackend   backend;
c5::SetupPortal   portal;
bool              backend_started = false;

// Set by record_fault() in RUN for the faults that send the C5 to setup mode;
// the supervisor loop restarts into it. 0 while none.
std::atomic<bool>         running { false };
std::atomic<std::uint8_t> escalation { 0U };

// The update record (hdl repo docs/FIRMWARE_UPDATE.md, "Self-test"), and
// whether this boot is the first of an updated image, still on trial.
c5::UpdateRecord  update_record {};
std::atomic<bool> self_testing { false };

// The fault record, written once per distinct code per boot so that a fault
// repeated by a recovery loop does not wear the flash.
portMUX_TYPE    fault_lock = portMUX_INITIALIZER_UNLOCKED;
c5::FaultRecord fault_record {};
std::uint32_t   faults_this_boot = 0U;

// A v2 data record (hdl repo protocol/v2/DATA_RECORD.md), for the self-test.
constexpr std::size_t   RECORD_METADATA_BYTES = 14U;
constexpr std::size_t   RECORD_HEADER_BYTES = 18U;
constexpr std::size_t   RECORD_PAYLOAD_BYTES = 1400U;
constexpr std::uint16_t RECORD_MAGIC = 0xC532U;
constexpr std::uint8_t  RECORD_VERSION = 2U;

// Header, flags zero (the AG32 sets none) and the CRC-32 of bytes 0-13 and the payload.
int valid_record_stream(const std::uint8_t* data, std::size_t length) {
    if (length < RECORD_HEADER_BYTES + RECORD_PAYLOAD_BYTES) return -1;
    if (app::read_le16(data) != RECORD_MAGIC || data[2] != RECORD_VERSION || data[3] > 2U) return -1;
    if (app::read_le16(data + 6) != 0U || app::read_le16(data + 12) != RECORD_PAYLOAD_BYTES) return -1;

    const std::uint32_t crc
        = esp_rom_crc32_le(esp_rom_crc32_le(0U, data, RECORD_METADATA_BYTES), data + RECORD_HEADER_BYTES, RECORD_PAYLOAD_BYTES);

    return crc == app::read_le32(data + RECORD_METADATA_BYTES) ? data[3] : -1;
}

// Records go to the PC as they are, without a copy and without checking: the PC
// checks the CRC-32 of each. Without a PC the buffer is posted again at once.
// During a self-test capture the records are checked and counted instead, and
// none reaches a PC.
class RecordRouter final : public c5::RecordSink, public app::RecordProbe {
public:
    void begin() override {
        for (std::atomic<std::uint32_t>& count : this->valid) count.store(0U);
        this->ready_low_at_begin = receiver.ready_low_events();
        this->probing.store(true);
    }

    void end(std::uint32_t (&valid)[3]) override {
        this->probing.store(false);
        for (std::size_t stream = 0U; stream < 3U; stream++) valid[stream] = this->valid[stream].load();

        // Back-pressure on the AG32 shows as READY dropping; it would end the
        // capture in a QUEUE_OVERRUN fault.
        ESP_LOGI(TAG,
                 "self-test capture: %u READY-low events",
                 (unsigned) (receiver.ready_low_events() - this->ready_low_at_begin));
    }

    bool on_record(netbuf* record, std::size_t length) override {
        if (this->probing.load()) {
            const int stream = valid_record_stream(static_cast<const std::uint8_t*>(record->p->payload), length);

            if (stream >= 0) this->valid[stream]++;
            return false;
        }

        if (!forwarder.active() || length == 0U) return false;

        // The Wi-Fi driver's reference keeps the pbuf alive after the delete;
        // the receiver gives the buffer a fresh netbuf.
        pbuf_realloc(record->p, (u16_t) length);
        forwarder.forward(record);
        netbuf_delete(record);
        return true;
    }

private:
    std::atomic<bool>          probing { false };
    std::uint32_t              ready_low_at_begin = 0U;
    std::atomic<std::uint32_t> valid[3] {};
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
    c5::diag_log::record_fault(code);
    store.save_fault(copy);
    if (backend_started) backend.set_fault_record(copy);

    // Codes 2 to 6 arise while running; 1 and 7 are decided at boot. In SETUP
    // the AG32 manager still records, but nothing escalates further. During a
    // self-test the self-test decides: a failure rolls the image back.
    if (running.load() && !self_testing.load() && code >= FAULT_STATION && code <= FAULT_CAPTURE_LOOP) escalation.store(code);
}

// The setup request left by restart_into_setup(), consumed so that the boot
// after setup mode runs normally. A power-on leaves garbage in RTC memory,
// which the magic and the reset reason rule out.
bool take_setup_request(esp_reset_reason_t reason, std::uint8_t& code) {
    const bool valid = setup_request.magic == SETUP_REQUEST_MAGIC && reason == ESP_RST_SW && setup_request.code < 32U;

    code = valid ? (std::uint8_t) setup_request.code : 0U;
    setup_request.magic = 0U;
    return valid;
}

// The faults that may clear by themselves: setup mode gives up on them after
// 10 min without a visitor and tries RUN again, if credentials exist.
bool transient(std::uint8_t code) {
    return code == FAULT_STATION || code == FAULT_AG32_UNREACHABLE || code == FAULT_CAMERA || code == FAULT_CAPTURE_LOOP;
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

// Shows the key on the USB console. printf, not esp_log: the log ring would
// forward the key to a PC.
void print_device_key(const char* key) {
    std::printf("\n==== Device key (write it on the label; it is also the setup access point password) ====\n"
                "%s\n"
                "==========================================================================================\n\n",
                key);
    std::fflush(stdout);
}

// A board without a key gets one, saved and shown on the USB console. The
// radio is still off, so the bootloader's entropy source feeds the RNG
// meanwhile.
void generate_device_key(char (&key)[c5::DEVICE_KEY_MAX_BYTES + 1U]) {
    bootloader_random_enable();
    c5::device_key::generate(key);
    bootloader_random_disable();

    if (store.save_device_key(key)) {
        ESP_LOGW(TAG, "no device key: generated and saved a new one, printed on the console");
    } else {
        ESP_LOGE(TAG, "no device key: the new one could not be saved and is valid only until the restart");
    }
    print_device_key(key);
}

[[noreturn]] void failsafe(std::uint8_t code) {
    ESP_LOGE(TAG, "FAILSAFE: setup mode could not start, blink code %u; reset or power-cycle to retry", (unsigned) code);
    led.set_state(c5::LedState::FAILSAFE, code);

    while (true) {
        vTaskDelay(pdMS_TO_TICKS(30000));
        ESP_LOGE(TAG, "FAILSAFE, blink code %u", (unsigned) code);
    }
}

// Starts the self-test of an image on trial (defined below).
void start_self_test(bool in_setup);

// The application side of the setup page. status() runs in the HTTP server
// task; restart() only arms the restart, which the supervisor loop performs.
class SetupApp final : public c5::SetupBackend {
public:
    std::uint8_t              code = 0U;
    std::uint32_t             boots = 0U;
    std::int32_t              reset_reason = 0;
    bool                      times_out = false;
    std::atomic<std::int64_t> restart_at_us { 0 };

    void status(c5::SetupStatus& status) override {
        const app::HelloInfo hello = manager.hello();

        portENTER_CRITICAL(&fault_lock);
        status.fault_total = fault_record.total;
        status.fault_uptime_s = fault_record.uptime_s;
        portEXIT_CRITICAL(&fault_lock);

        status.fault_code = this->code;
        status.boots = this->boots;
        status.reset_reason = this->reset_reason;
        status.timeout_s = 0U;
        if (this->times_out) {
            const std::int64_t left_us = SETUP_TIMEOUT_US - (esp_timer_get_time() - portal.last_station_us());

            status.timeout_s = left_us > 0 ? (std::uint32_t) (left_us / 1000000) : 0U;
        }

        std::snprintf(status.c5_version, sizeof(status.c5_version), "%s", app::firmware_identity());
        status.ag32_ready = manager.ready();
        if (hello.valid) {
            std::memcpy(status.ag32_version, hello.version, sizeof(status.ag32_version));
            std::memcpy(status.bitstream, hello.bitstream, sizeof(status.bitstream));
            std::memcpy(status.camera_status, hello.camera_status, sizeof(status.camera_status));
            std::memcpy(status.camera_chip_id, hello.camera_chip_id, sizeof(status.camera_chip_id));
        }

        if (update_record.state == c5::UPDATE_RECORD_ROLLED_BACK) {
            status.update_rolled_back = true;
            status.update_error = update_record.reason;
            status.update_detail = update_record.detail;
        }
    }

    void restart() override {
        this->restart_at_us.store(esp_timer_get_time() + SETUP_RESTART_DELAY_US);
    }
};

SetupApp setup_app;

// SETUP: the AG32 still comes up, for the page's status and its log lines,
// but nothing listens for a PC. Never returns.
[[noreturn]] void run_setup(std::uint8_t code, bool has_credentials, const c5::DeviceSettings& settings, const char* key) {
    char default_name[app::DEVICE_NAME_MAX_BYTES + 1U] = {};

    ESP_LOGW(TAG, "SETUP mode, fault code %u", (unsigned) code);
    c5::log_ring::end_boot_phase(BOOT_LOG_TAIL_MS);
    led.set_state(self_testing.load() ? c5::LedState::TRIAL : c5::LedState::SETUP);
    manager.start(store, nullptr, settings.log_level_ag32, record_fault);
    if (self_testing.load()) start_self_test(true);

    // The device key doubles as the WPA2 passphrase, which must be printable
    // ASCII of 8 to 63 bytes; a development seed might not be.
    if (!c5::device_key::valid(key)) {
        ESP_LOGE(TAG, "the device key cannot serve as the access point password");
        failsafe(code != 0U ? code : BLINK_SETUP_FAILED);
    }

    app::default_device_name(default_name);
    setup_app.code = code;
    setup_app.times_out = transient(code) && has_credentials;
    if (!portal.start(store, wifi, setup_app, default_name, key)) failsafe(code != 0U ? code : BLINK_SETUP_FAILED);

    ESP_LOGI(TAG, "setup access point %s is up, page at %s or http://%s/", portal.ssid(), c5::SETUP_URL, c5::SETUP_ADDRESS);

    TickType_t    last_wake = xTaskGetTickCount();
    std::uint32_t tick = 0U;
    c5::LedState  shown = self_testing.load() ? c5::LedState::TRIAL : c5::LedState::SETUP;

    // A new board generates its key right after flashing, before anyone can
    // open the console. So without Wi-Fi settings the key is shown again until
    // somebody has joined with it.
    bool show_key = !has_credentials;

    while (true) {
        vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(TICK_MS));
        tick++;

        const std::int64_t now_us = esp_timer_get_time();
        const std::int64_t restart_at_us = setup_app.restart_at_us.load();
        const c5::LedState next = manager.programming() ? c5::LedState::PROGRAMMING
                                  : self_testing.load() ? c5::LedState::TRIAL
                                                        : c5::LedState::SETUP;

        if (next != shown) {
            led.set_state(next);
            shown = next;
        }

        // A person chose to leave: the crash-loop count starts over.
        if (restart_at_us != 0 && now_us >= restart_at_us) {
            ESP_LOGW(TAG, "leaving setup mode on request");
            boot_counter.count = 0U;

            // Into an image uploaded on the page: the station does not run
            // here and no records are received, so the baseline holds only the
            // AG32 checks.
            app::record_baseline(store, manager, nullptr, false, false);
            esp_restart();
        }

        if (setup_app.times_out && now_us - portal.last_station_us() >= SETUP_TIMEOUT_US) {
            ESP_LOGW(TAG, "no station joined for 10 min after fault %u, trying normal operation again", (unsigned) code);
            esp_restart();
        }

        if (wifi.access_point_stations() != 0U) show_key = false;
        if (show_key && tick % KEY_REPEAT_TICKS == 0U) print_device_key(key);

        if (tick % SETUP_REPORT_TICKS == 0U) {
            ESP_LOGI(TAG,
                     "setup mode: %u stations joined, heap free %u",
                     (unsigned) wifi.access_point_stations(),
                     (unsigned) esp_get_free_heap_size());
        }
    }
}

bool image_on_trial() {
    esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;

    return esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK && state == ESP_OTA_IMG_PENDING_VERIFY;
}

// The record at boot: an image on trial starts its self-test (with the
// baseline the old image left for it, if any); an old image finds a self-test
// that never finished, which a reset interrupted.
void take_update_record(bool trial) {
    update_record = store.load_update();

    if (trial) {
        if (std::strcmp(update_record.target, app::firmware_identity()) != 0) {
            // No baseline for this image: uploaded on the setup page, or
            // restarted without REBOOT. Only the always-required checks apply.
            update_record = c5::UpdateRecord {};
            std::snprintf(update_record.target, sizeof(update_record.target), "%s", app::firmware_identity());
        }
        update_record.state = c5::UPDATE_RECORD_SELF_TEST;
        update_record.reason = 0U;
        update_record.detail = 0xFFU;
        store.save_update(update_record);
        self_testing.store(true);
        ESP_LOGW(TAG, "updated image on trial, running its self-test");
        return;
    }

    if (update_record.state != c5::UPDATE_RECORD_SELF_TEST) return;

    if (std::strcmp(update_record.target, app::firmware_identity()) == 0) {
        // Marked valid, but reset before the record was saved.
        update_record.state = c5::UPDATE_RECORD_CONFIRMED;
    } else {
        update_record.state = c5::UPDATE_RECORD_ROLLED_BACK;
        update_record.reason = (std::uint8_t) c5::UpdateError::RESET_DURING_SELF_TEST;
        update_record.detail = 0xFFU;
        ESP_LOGW(TAG, "the update to %s was reset during its self-test and rolled back", update_record.target);
    }
    store.save_update(update_record);
}

std::uint32_t ms_until(std::int64_t deadline_us) {
    const std::int64_t left_us = deadline_us - esp_timer_get_time();

    return left_us > 0 ? (std::uint32_t) (left_us / 1000) : 0U;
}

// The self-test of an image on trial. Passing marks the image valid; failing
// records the reason and rolls back to the previous image, which then boots
// in normal operation and re-pairs the AG32. setup is non-null in setup mode,
// where the station does not run and no records are received.
void self_test_task(void* setup) {
    const bool         in_setup = setup != nullptr;
    const std::int64_t deadline_us = esp_timer_get_time() + (std::int64_t) app::SELF_TEST_LIMIT_MS * 1000;

    // The first bring-up programs the AG32 when its images differ.
    while (!manager.first_bring_up_done() && esp_timer_get_time() < deadline_us) vTaskDelay(pdMS_TO_TICKS(TICK_MS));

    // The capture waits for the station: while it associates, the key
    // derivation and the driver's flash writes can stall the record task
    // longer than the receive buffers last, READY drops, and the AG32 ends
    // the capture with QUEUE_OVERRUN. Normal streaming never meets this, as
    // the station is long up by then.
    const std::int64_t capture_by_us = deadline_us - CAPTURE_RESERVE_US;

    if (!in_setup) {
        while (!wifi.connected() && esp_timer_get_time() < capture_by_us) vTaskDelay(pdMS_TO_TICKS(TICK_MS));
    }

    const app::Ag32SelfTest ag32
        = manager.self_test(in_setup ? nullptr : &router, app::SELF_TEST_CAPTURE_MS, ms_until(deadline_us));
    const std::uint16_t required = app::required_checks(update_record.baseline);

    // The station gets the rest of the time when it is required.
    if (!in_setup && (required & app::CHECK_WIFI) != 0U) {
        while (!wifi.connected() && esp_timer_get_time() < deadline_us) vTaskDelay(pdMS_TO_TICKS(TICK_MS));
    }

    const c5::SelfTestResult result = app::make_result(ag32, !in_setup, !in_setup && wifi.connected());
    std::uint8_t             detail = 0xFFU;
    const c5::UpdateError    error = ag32.answered ? app::judge(update_record.baseline, result, ag32.programming_failed, detail)
                                                   : c5::UpdateError::SELF_TEST_TIMEOUT;

    update_record.result = result;
    ESP_LOGI(TAG,
             "self-test: required 0x%03X, tested 0x%03X, passed 0x%03X, error %u",
             (unsigned) required,
             (unsigned) result.tested,
             (unsigned) result.passed,
             (unsigned) error);

    if (error == c5::UpdateError::NONE) {
        // Valid first, then the record: a reset in between leaves a record
        // that take_update_record() completes.
        const esp_err_t marked = esp_ota_mark_app_valid_cancel_rollback();

        update_record.state = c5::UPDATE_RECORD_CONFIRMED;
        store.save_update(update_record);
        self_testing.store(false);
        if (backend_started) backend.set_update_state(update_record, false);
        ESP_LOGI(TAG, "self-test passed, image %s confirmed (%s)", app::firmware_identity(), esp_err_to_name(marked));
        vTaskDelete(nullptr);
    }

    update_record.state = c5::UPDATE_RECORD_ROLLED_BACK;
    update_record.reason = (std::uint8_t) error;
    update_record.detail = detail;
    store.save_update(update_record);
    if (backend_started) backend.set_update_state(update_record, false);
    ESP_LOGE(TAG, "self-test failed (error %u, detail %u), rolling back", (unsigned) error, (unsigned) detail);

    // Lets the event and the log line out before the restart.
    vTaskDelay(pdMS_TO_TICKS(300));
    esp_ota_mark_app_invalid_rollback_and_reboot();
    esp_restart();
}

void start_self_test(bool in_setup) {
    static int setup_marker = 0;

    xTaskCreate(self_test_task,
                "self_test",
                SELF_TEST_STACK_BYTES,
                in_setup ? &setup_marker : nullptr,
                SELF_TEST_PRIORITY,
                nullptr);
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

const char* capture_state_name(std::uint8_t state) {
    switch (state) {
    case app::CAPTURE_STOPPED:
        return "stopped";
    case app::CAPTURE_STARTING:
        return "starting";
    case app::CAPTURE_RUNNING:
        return "running";
    case app::CAPTURE_STOPPING:
        return "stopping";
    case app::CAPTURE_FAULT:
        return "fault";
    default:
        return "unknown";
    }
}

// One line of the periodic report. It is logged when its text differs from
// the last time, and repeated after REPORT_REPEAT_US as a sign of life, so an
// idle device does not fill the log with the same numbers.
void report_line(std::size_t line, std::int64_t now_us, const char* format, ...) __attribute__((format(printf, 3, 4)));

void report_line(std::size_t line, std::int64_t now_us, const char* format, ...) {
    static char         last_text[REPORT_LINES][REPORT_LINE_BYTES] = {};
    static std::int64_t last_us[REPORT_LINES] = {};

    char    text[REPORT_LINE_BYTES];
    va_list arguments;

    va_start(arguments, format);
    std::vsnprintf(text, sizeof(text), format, arguments);
    va_end(arguments);

    if (std::strcmp(text, last_text[line]) == 0 && now_us - last_us[line] < REPORT_REPEAT_US) return;

    std::memcpy(last_text[line], text, sizeof(text));
    last_us[line] = now_us;
    ESP_LOGI(TAG, "%s", text);
}

void print_report(std::uint8_t state, std::uint16_t epoch) {
    const c5::ForwardCounters        forward = forwarder.counters();
    const c5::Ag32LinkCounters&      link = manager.link_counters();
    const c5::ControlServerCounters& control = server.counters();
    const app::Ag32ManagerCounters&  ag32 = manager.counters();
    const std::int64_t               now_us = esp_timer_get_time();

    // The forwarding rate over the time since the last report.
    static std::uint32_t last_forwarded = 0U;
    static std::int64_t  last_report_us = 0;
    const std::uint32_t  forwarded = (std::uint32_t) forward.forwarded;
    const unsigned       per_second
        = last_report_us != 0 && now_us > last_report_us
              ? (unsigned) ((std::uint64_t) (forwarded - last_forwarded) * 1000000U / (std::uint64_t) (now_us - last_report_us))
              : 0U;

    last_forwarded = forwarded;
    last_report_us = now_us;

    report_line(0U,
                now_us,
                "capture %s, epoch %u: %u records/s, %u records forwarded (%u encrypted)",
                capture_state_name(state),
                (unsigned) epoch,
                per_second,
                (unsigned) forwarded,
                (unsigned) forward.encrypted);
    report_line(1U,
                now_us,
                "data path problems: %u records dropped, %u send retries, READY low %u times",
                (unsigned) (forward.dropped + receiver.unbuffered_records()),
                (unsigned) forward.retries,
                (unsigned) receiver.ready_low_events());
    report_line(2U,
                now_us,
                "AG32: brought up %u times, %u capture faults, %u capture restarts; link %u timeouts, %u bad frames",
                (unsigned) ag32.bring_ups,
                (unsigned) ag32.capture_faults,
                (unsigned) ag32.capture_restarts,
                (unsigned) link.timeouts,
                (unsigned) link.bad_frames);
    report_line(3U,
                now_us,
                "PC control: %u handshakes, %u rejected, %u connections ended, %u datagrams dropped",
                (unsigned) control.handshakes,
                (unsigned) control.rejected,
                (unsigned) control.connections_ended,
                (unsigned) control.dropped);

    // A minimum near zero is a stack about to overflow.
    report_line(4U,
                now_us,
                "smallest free stack (bytes): spi_rx %u, ctrl %u, ag32 %u, ag32_rx %u, status_led %u, main %u",
                stack_free(receiver_handle),
                stack_free(server_handle),
                stack_free(xTaskGetHandle("ag32")),
                stack_free(xTaskGetHandle("ag32_rx")),
                stack_free(xTaskGetHandle("status_led")),
                (unsigned) uxTaskGetStackHighWaterMark(nullptr));
}

} // namespace

namespace app {

void restart_into_setup(std::uint8_t code) {
    ESP_LOGW(TAG, "restarting into setup mode (fault code %u)", (unsigned) code);
    setup_request.magic = SETUP_REQUEST_MAGIC;
    setup_request.code = code;

    // Lets the log line reach the console before the restart.
    vTaskDelay(pdMS_TO_TICKS(50));
    esp_restart();
}

} // namespace app

extern "C" void app_main() {
    // First, so the ring holds the boot log too.
    c5::log_ring::install();

    const esp_reset_reason_t reset_reason = esp_reset_reason();
    const std::uint32_t      boots = count_boot(reset_reason);

    // The boot number and the BOOT record come next, and a recording of this
    // boot starts here when the last boot armed one.
    c5::diag_log::init(app::firmware_identity(), (std::uint8_t) reset_reason);

    led.start();
    // An image on trial shows it from the first frame, not after a blue boot.
    led.set_state(image_on_trial() ? c5::LedState::TRIAL : c5::LedState::BOOTING);
    store.open();

    std::uint32_t flash_bytes = 0U;

    ESP_LOGI(TAG,
             "LunaTrack C5 %s, reset reason %d, boot %u without a healthy run",
             app::firmware_identity(),
             (int) reset_reason,
             (unsigned) boots);
    if (esp_flash_get_physical_size(nullptr, &flash_bytes) == ESP_OK) {
        ESP_LOGI(TAG, "flash %u KB", (unsigned) (flash_bytes / 1024U));
        if (flash_bytes < MIN_FLASH_BYTES) ESP_LOGW(TAG, "flash is smaller than 16 MB, the log partitions do not fit");
    }

    fault_record = store.load_fault();

    // A panic, watchdog or brownout reset is recorded now, with what the
    // panic handler kept.
    if (const std::uint8_t reset_fault = c5::diag_log::reset_fault(); reset_fault != 0U) record_fault(reset_fault);
    take_update_record(image_on_trial());

    // A requested setup mode wins; otherwise a crash loop leads there. The
    // crash loop is recorded once, on the boot that reaches the limit.
    std::uint8_t setup_code = 0U;
    bool         setup = take_setup_request(reset_reason, setup_code);

    if (!setup && boots >= CRASH_LOOP_BOOTS) {
        ESP_LOGW(TAG, "crash loop: %u boots without a healthy run", (unsigned) boots);
        if (boots == CRASH_LOOP_BOOTS) record_fault(FAULT_CRASH_LOOP);
        setup = true;
        setup_code = FAULT_CRASH_LOOP;
    }

    const c5::DeviceSettings settings = store.load_device();

    app::apply_c5_log_level(settings.log_level_c5);
    led.set_options(settings.status_led_brightness, settings.status_led_capture_off != 0U);
    configure_button();

    // The device key authenticates pairing and is the setup access point
    // password; it is never logged.
    char        key_buffer[c5::DEVICE_KEY_MAX_BYTES + 1U] = {};
    const char* key = key_buffer;

    if (!store.load_device_key(key_buffer)) {
        const char* const seed = c5::dev_seed_device_key();

        if (seed != nullptr && seed[0] != '\0') {
            ESP_LOGW(TAG, "device key from the development seed");
            key = seed;
        } else {
            generate_device_key(key_buffer);
        }
    }

    // ConfigStore and WifiSettings share the 32 + 1 and 64 + 1 byte buffers.
    c5::WifiSettings wifi_settings;
    bool             has_credentials = true;

    if (store.load_wifi(wifi_settings.ssid, wifi_settings.password)) {
        ESP_LOGI(TAG, "Wi-Fi credentials from NVS (SSID %s)", wifi_settings.ssid);
    } else if (c5::dev_seed_wifi(wifi_settings)) {
        ESP_LOGW(TAG, "Wi-Fi credentials from the development seed (SSID %s)", wifi_settings.ssid);
    } else {
        has_credentials = false;
    }

    if (!setup && !has_credentials) {
        ESP_LOGW(TAG, "no Wi-Fi credentials");
        record_fault(FAULT_NO_CREDENTIALS);
        setup = true;
        setup_code = FAULT_NO_CREDENTIALS;
    }

    if (setup) {
        wipe(wifi_settings.password, sizeof(wifi_settings.password));
        setup_app.boots = boots;
        setup_app.reset_reason = (std::int32_t) reset_reason;
        run_setup(setup_code, has_credentials, settings, key);
    }

    wifi_settings.band = (c5::WifiBand) settings.wifi_band;
    wifi_settings.tx_power_dbm = settings.wifi_tx_power_dbm;

    backend.start(store, settings, manager, wifi, led, forwarder, receiver, server);
    backend_started = true;
    backend.set_fault_record(fault_record);
    backend.set_record_probe(&router);
    backend.set_update_state(update_record, self_testing.load());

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

    // The server copied the key.
    wipe(key_buffer, sizeof(key_buffer));
    running.store(true);
    if (self_testing.load()) start_self_test(false);

    TickType_t         last_wake = xTaskGetTickCount();
    std::uint32_t      tick = 0U;
    c5::LedState       shown = c5::LedState::BOOTING;
    const std::int64_t station_started_us = esp_timer_get_time();
    bool               station_ever_up = false;
    std::int64_t       healthy_since_us = 0;
    bool               confirmed = false;
    bool               exhaustion_handled = false;
    std::int64_t       button_since_us = 0;

    while (true) {
        vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(TICK_MS));
        tick++;

        const std::int64_t now_us = esp_timer_get_time();
        std::uint8_t       state = app::CAPTURE_STOPPED;
        std::uint16_t      epoch = 0U;

        manager.capture_state(state, epoch);
        led.set_capture_running(state == app::CAPTURE_RUNNING);

        const bool station_up = wifi.connected();
        const bool pc_connected = server.connected();
        // An image on trial shows it from boot until the self-test decided,
        // also while it waits for the AG32 or the station; only SWD programming
        // keeps its own purple pulse.
        const c5::LedState next = manager.programming() || backend.updating() ? c5::LedState::PROGRAMMING
                                  : self_testing.load()                       ? c5::LedState::TRIAL
                                  : !manager.first_bring_up_done()            ? c5::LedState::BOOTING
                                  : !station_up                               ? c5::LedState::WIFI_CONNECTING
                                  : pc_connected                              ? c5::LedState::STREAMING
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
        // crash-loop count restarts. An updated image is kept by its self-test.
        if (station_up && manager.ready()) {
            if (healthy_since_us == 0) healthy_since_us = now_us;
            c5::log_ring::end_boot_phase(BOOT_LOG_TAIL_MS);
        } else {
            healthy_since_us = 0;
        }

        if (!confirmed && healthy_since_us != 0 && now_us - healthy_since_us >= HEALTHY_RUN_US) {
            boot_counter.count = 0U;
            confirmed = true;
            ESP_LOGI(TAG, "healthy run: boot counter cleared");
        }

        // Only the first connection can fail for good. A router that goes away
        // later is waited for, as the station reconnects by itself; while it
        // restarts it also refuses stations, which looks like a wrong password.
        if (station_up) station_ever_up = true;
        if (!station_ever_up && now_us - station_started_us >= STATION_TIMEOUT_US) {
            ESP_LOGE(TAG, "no station address 120 s after the start");
            record_fault(FAULT_STATION);
        }
        if (!station_ever_up && wifi.auth_failures() >= AUTH_FAILURES_LIMIT) {
            ESP_LOGE(TAG, "%u authentication failures in a row", (unsigned) wifi.auth_failures());
            record_fault(FAULT_STATION);
        }

        const std::uint8_t fault = escalation.load();

        if (fault != 0U) app::restart_into_setup(fault);

        if (tick % REPORT_TICKS == 0U) print_report(state, epoch);
        if (tick % WIFI_REPORT_TICKS == 0U) wifi.print_state();

        // SW3 held for 3 s enters setup mode.
        if (gpio_get_level(c5::BOOT_BUTTON) == 0) {
            if (button_since_us == 0) button_since_us = now_us;
            if (now_us - button_since_us >= BUTTON_HOLD_US) {
                ESP_LOGW(TAG, "BOOT button held for 3 s");
                app::restart_into_setup(0U);
            }
        } else {
            button_since_us = 0;
        }
    }
}

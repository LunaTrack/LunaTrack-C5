#include "app_backend.hpp"

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_mac.h>
#include <esp_ota_ops.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "ag32_manager.hpp"
#include "build_identity.hpp"
#include "bytes.hpp"
#include "control_server.hpp"
#include "diag_log.hpp"
#include "self_test.hpp"
#include "spi_receiver.hpp"
#include "status_led.hpp"
#include "supervisor.hpp"
#include "udp_forwarder.hpp"
#include "wifi_link.hpp"

namespace app {

namespace {

constexpr const char* TAG = "backend";

constexpr std::uint8_t OP_GET = 0U;
constexpr std::uint8_t OP_SET = 1U;
constexpr std::uint8_t OP_SAVE = 2U;
constexpr std::uint8_t OP_RESET = 3U;

constexpr std::uint8_t TARGET_GLOBAL = 0xFFU;
constexpr std::uint8_t TARGET_STRING = 0xFEU;
constexpr std::uint8_t WILDCARD = 0xFFU;
constexpr std::size_t  NUMERIC_ENTRY_BYTES = 6U;

// Device parameters (hdl repo protocol/v2/CONFIG_PARAMS.md).
constexpr std::uint8_t PARAM_DATA_ENCRYPTION = 0x01U;
constexpr std::uint8_t PARAM_LOG_FORWARD = 0x02U;
constexpr std::uint8_t PARAM_LOG_LEVEL_C5 = 0x03U;
constexpr std::uint8_t PARAM_LOG_LEVEL_AG32 = 0x04U;
constexpr std::uint8_t PARAM_DISCOVERY_ENABLE = 0x05U;
constexpr std::uint8_t PARAM_WIFI_TX_POWER = 0x06U;
constexpr std::uint8_t PARAM_WIFI_BAND = 0x07U;
constexpr std::uint8_t PARAM_STATUS_LED_BRIGHTNESS = 0x08U;
constexpr std::uint8_t PARAM_STATUS_LED_CAPTURE_OFF = 0x09U;
constexpr std::uint8_t PARAM_DEBUG_ENABLE = 0x0AU;
constexpr std::uint8_t PARAM_DEVICE_NAME = 0x20U;
constexpr std::uint8_t PARAM_CONFIRM = 0x7FU;

// The capture parameter that needs DEBUG_ENABLE.
constexpr std::uint8_t PARAM_RAW_REG = 0x30U;

struct NumericParam {
    std::uint8_t param;
    std::int32_t min;
    std::int32_t max;
};

// The numeric device parameters in wildcard GET order. The defaults are those
// of DeviceSettings.
constexpr NumericParam NUMERIC_PARAMS[] = {
    { PARAM_DATA_ENCRYPTION, 0, 2 },
    { PARAM_LOG_FORWARD, 0, 3 },
    { PARAM_LOG_LEVEL_C5, 0, 3 },
    { PARAM_LOG_LEVEL_AG32, 0, 3 },
    { PARAM_DISCOVERY_ENABLE, 0, 1 },
    { PARAM_WIFI_TX_POWER, c5::TX_POWER_MIN_DBM, c5::TX_POWER_MAX_DBM },
    { PARAM_WIFI_BAND, 0, 2 },
    { PARAM_STATUS_LED_BRIGHTNESS, 0, 255 },
    { PARAM_STATUS_LED_CAPTURE_OFF, 0, 1 },
    { PARAM_DEBUG_ENABLE, 0, 1 },
};

// A WIFI_BAND reconnect or a restart waits this long after the reply, so the
// ACK is on the air first.
constexpr std::int64_t DEFERRAL_US = 200 * 1000;

// How long a new WIFI_BAND has to give the station an address before the
// previous band comes back.
constexpr std::int64_t BAND_TRIAL_US = 30LL * 1000 * 1000;

// STATUS result (hdl repo protocol/v2/CONTROL_UDP.md) and the offsets of
// the UART STATUS result that feed it (protocol/uart/CONTROL_UART.md).
constexpr std::size_t STATUS_RESULT_BYTES = 62U;
constexpr std::size_t UART_RECORDS_SENT = 3U;
constexpr std::size_t UART_SPI_ERRORS = 7U;
constexpr std::size_t UART_SOURCE_OVERRUNS = 15U;
constexpr std::size_t UART_QUEUE_OVERRUNS = 19U;
constexpr std::size_t UART_CRC_ERRORS = 23U;
constexpr std::size_t UART_DMA_ERRORS = 27U;
constexpr std::size_t UART_CONTROL_CRC_ERRORS = 31U;
constexpr std::size_t UART_CONTROL_FORMAT_ERRORS = 35U;
constexpr std::size_t UART_CAMERA_STATUS = 39U;

// DEVICE_INFO: the fixed part, then three strings of at most 32 bytes.
// DEVICE_ACTION TEST_FAULT: the kinds, and how long the ACK has to get out.
constexpr std::uint8_t  TEST_FAULT_PANIC = 0U;
constexpr std::uint8_t  TEST_FAULT_WATCHDOG = 1U;
constexpr std::uint32_t TEST_FAULT_DELAY_MS = 200U;
constexpr std::uint32_t TEST_FAULT_STACK_BYTES = 4096U;
constexpr UBaseType_t   TEST_FAULT_PRIORITY = 5U;

constexpr std::size_t DEVICE_INFO_MAX_BYTES = 29U + 3U * 33U + 1U + 4U + 1U;
constexpr std::size_t VERSION_MAX_BYTES = 32U;

const NumericParam* find_param(std::uint8_t param) {
    for (const NumericParam& entry : NUMERIC_PARAMS) {
        if (entry.param == param) return &entry;
    }
    return nullptr;
}

std::int32_t get_value(const c5::DeviceSettings& settings, std::uint8_t param) {
    switch (param) {
    case PARAM_DATA_ENCRYPTION:
        return settings.data_encryption;
    case PARAM_LOG_FORWARD:
        return settings.log_forward;
    case PARAM_LOG_LEVEL_C5:
        return settings.log_level_c5;
    case PARAM_LOG_LEVEL_AG32:
        return settings.log_level_ag32;
    case PARAM_DISCOVERY_ENABLE:
        return settings.discovery_enable;
    case PARAM_WIFI_TX_POWER:
        return settings.wifi_tx_power_dbm;
    case PARAM_WIFI_BAND:
        return settings.wifi_band;
    case PARAM_STATUS_LED_BRIGHTNESS:
        return settings.status_led_brightness;
    case PARAM_STATUS_LED_CAPTURE_OFF:
        return settings.status_led_capture_off;
    case PARAM_DEBUG_ENABLE:
        return settings.debug_enable;
    default:
        return 0;
    }
}

// value is already range-checked.
void set_value(c5::DeviceSettings& settings, std::uint8_t param, std::int32_t value) {
    switch (param) {
    case PARAM_DATA_ENCRYPTION:
        settings.data_encryption = (std::uint8_t) value;
        break;
    case PARAM_LOG_FORWARD:
        settings.log_forward = (std::uint8_t) value;
        break;
    case PARAM_LOG_LEVEL_C5:
        settings.log_level_c5 = (std::uint8_t) value;
        break;
    case PARAM_LOG_LEVEL_AG32:
        settings.log_level_ag32 = (std::uint8_t) value;
        break;
    case PARAM_DISCOVERY_ENABLE:
        settings.discovery_enable = (std::uint8_t) value;
        break;
    case PARAM_WIFI_TX_POWER:
        settings.wifi_tx_power_dbm = (std::int8_t) value;
        break;
    case PARAM_WIFI_BAND:
        settings.wifi_band = (std::uint8_t) value;
        break;
    case PARAM_STATUS_LED_BRIGHTNESS:
        settings.status_led_brightness = (std::uint8_t) value;
        break;
    case PARAM_STATUS_LED_CAPTURE_OFF:
        settings.status_led_capture_off = (std::uint8_t) value;
        break;
    case PARAM_DEBUG_ENABLE:
        settings.debug_enable = (std::uint8_t) value;
        break;
    default:
        break;
    }
}

// Well-formed UTF-8 without overlong forms, surrogates or code points above
// U+10FFFF, and without control characters, which would break the name in a
// DISCOVERY list or the setup page.
bool valid_utf8(const std::uint8_t* text, std::size_t length) {
    std::size_t index = 0U;

    while (index < length) {
        const std::uint8_t lead = text[index];
        std::size_t        extra = 0U;
        std::uint32_t      code = 0U;

        if (lead < 0x80U) {
            if (lead < 0x20U || lead == 0x7FU) return false;
            index++;
            continue;
        }

        if ((lead & 0xE0U) == 0xC0U) {
            extra = 1U;
            code = lead & 0x1FU;
        } else if ((lead & 0xF0U) == 0xE0U) {
            extra = 2U;
            code = lead & 0x0FU;
        } else if ((lead & 0xF8U) == 0xF0U) {
            extra = 3U;
            code = lead & 0x07U;
        } else {
            return false;
        }

        if (index + extra >= length) return false;

        for (std::size_t offset = 1U; offset <= extra; offset++) {
            const std::uint8_t next = text[index + offset];

            if ((next & 0xC0U) != 0x80U) return false;
            code = (code << 6U) | (next & 0x3FU);
        }

        static constexpr std::uint32_t MINIMUM[] = { 0U, 0x80U, 0x800U, 0x10000U };

        if (code < MINIMUM[extra] || code > 0x10FFFFU || (code >= 0xD800U && code <= 0xDFFFU)) return false;
        index += extra + 1U;
    }

    return true;
}

// TEST_FAULT, in a task of its own: it waits until the ACK is out, then
// crashes the C5 on purpose.
void test_fault_task(void* kind) {
    vTaskDelay(pdMS_TO_TICKS(TEST_FAULT_DELAY_MS));

    if ((std::uintptr_t) kind == TEST_FAULT_PANIC) {
        // An illegal instruction, which faults whatever the memory protection
        // setting (a load from address 0 faults only with it on). Not
        // __builtin_trap(): that is an ebreak, which an attached OpenOCD takes
        // as a breakpoint, so the panic handler never runs.
        ESP_LOGE(TAG, "TEST_FAULT: illegal instruction now");
        vTaskDelay(pdMS_TO_TICKS(20));
        __asm__ volatile("unimp");
    }

    // Nothing runs with interrupts off, so the interrupt watchdog resets the
    // chip. Not with OpenOCD attached: it turns the watchdogs off.
    ESP_LOGE(TAG, "TEST_FAULT: interrupts off until the watchdog resets the C5");
    vTaskDelay(pdMS_TO_TICKS(20));
    portDISABLE_INTERRUPTS();
    while (true) {
    }
}

// False when the task cannot start: the PC then gets FAILED instead of an ACK
// that announces a restart which never comes.
bool schedule_test_fault(std::uint8_t kind) {
    ESP_LOGW(TAG, "TEST_FAULT %u in %u ms", (unsigned) kind, (unsigned) TEST_FAULT_DELAY_MS);
    if (xTaskCreate(test_fault_task,
                    "test_fault",
                    TEST_FAULT_STACK_BYTES,
                    (void*) (std::uintptr_t) kind,
                    TEST_FAULT_PRIORITY,
                    nullptr)
        != pdPASS) {
        ESP_LOGE(TAG, "TEST_FAULT: cannot start its task");
        return false;
    }
    return true;
}

} // namespace

void apply_c5_log_level(std::uint8_t level) {
    static constexpr esp_log_level_t LEVELS[] = { ESP_LOG_ERROR, ESP_LOG_WARN, ESP_LOG_INFO, ESP_LOG_DEBUG };

    const esp_log_level_t chosen = LEVELS[level <= 3U ? level : 2U];

    esp_log_level_set("*", chosen);

    // The Wi-Fi driver's own tags write most of the log at info level (each
    // association, power-save and TWT step), which buries everything else.
    // They show their warnings and errors, and everything only at debug; the
    // C5's own wifi_link lines (address, state report) stay.
    static constexpr const char* DRIVER_TAGS[]
        = { "wifi", "wifi_init", "phy_init", "phy", "pp", "net80211", "esp_netif_handlers", "esp_netif_lwip" };
    const esp_log_level_t driver = chosen >= ESP_LOG_DEBUG ? chosen : (chosen < ESP_LOG_WARN ? chosen : ESP_LOG_WARN);

    for (const char* tag : DRIVER_TAGS) esp_log_level_set(tag, driver);
}

void default_device_name(char (&name)[DEVICE_NAME_MAX_BYTES + 1U]) {
    // The C5 has an 802.15.4 radio, so this call writes an 8 byte EUI-64, not a
    // 6 byte MAC. Only the last two bytes differ between boards of one batch.
    std::uint8_t device_id[8] = {};

    esp_efuse_mac_get_default(device_id);
    std::snprintf(name, sizeof(name), "LunaTrack-%02X%02X", (unsigned) device_id[6], (unsigned) device_id[7]);
}

void AppBackend::start(c5::ConfigStore&          store,
                       const c5::DeviceSettings& settings,
                       Ag32Manager&              manager,
                       c5::WifiLink&             wifi,
                       c5::StatusLed&            led,
                       c5::UdpForwarder&         forwarder,
                       c5::SpiReceiver&          receiver,
                       c5::ControlServer&        server) {
    this->store = &store;
    this->manager = &manager;
    this->wifi = &wifi;
    this->led = &led;
    this->forwarder = &forwarder;
    this->receiver = &receiver;
    this->server = &server;
    this->current = settings;
    this->fault = store.load_fault();
    this->mutex = xSemaphoreCreateMutex();
    configASSERT(this->mutex != nullptr);
    this->publish();
    this->ota.start(on_update_progress, this);
}

bool AppBackend::updating() const {
    // A verified image waits for the restart; the update is not over until then.
    const c5::UpdateStatus status = this->ota.status();

    return status.active() || status.state == c5::UpdateState::READY;
}

void AppBackend::on_update_progress(const c5::UpdateStatus&, void* self) {
    auto* const  backend = static_cast<AppBackend*>(self);
    std::uint8_t result[UPDATE_STATUS_RESULT_MAX_BYTES] = {};

    backend->server->send_event(c5::EVENT_UPDATE_PROGRESS, result, backend->encode_update_status(result));
}

void AppBackend::set_record_probe(RecordProbe* probe) {
    this->probe = probe;
}

void AppBackend::set_update_state(const c5::UpdateRecord& record, bool self_testing) {
    xSemaphoreTake(this->mutex, portMAX_DELAY);
    this->update_record = record;
    xSemaphoreGive(this->mutex);
    this->self_test_now.store(self_testing);

    std::uint8_t result[UPDATE_STATUS_RESULT_MAX_BYTES] = {};

    if (this->server->connected())
        this->server->send_event(c5::EVENT_UPDATE_PROGRESS, result, this->encode_update_status(result));
}

// A transfer of this boot reports itself; otherwise the update record tells
// how the last update ended, across the reboot into it and a rollback.
std::size_t AppBackend::encode_update_status(std::uint8_t* out) {
    c5::UpdateStatus status = this->ota.status();
    std::uint8_t     detail = 0xFFU;
    char             target[sizeof(c5::UpdateRecord::target)] = {};

    if (status.state == c5::UpdateState::IDLE) {
        xSemaphoreTake(this->mutex, portMAX_DELAY);
        const c5::UpdateRecord record = this->update_record;
        xSemaphoreGive(this->mutex);

        std::memcpy(target, record.target, sizeof(target));
        if (this->self_testing()) {
            status.state = c5::UpdateState::SELF_TEST;
        } else if (record.state == c5::UPDATE_RECORD_CONFIRMED) {
            status.state = c5::UpdateState::CONFIRMED;
        } else if (record.state == c5::UPDATE_RECORD_ROLLED_BACK) {
            status.state = c5::UpdateState::ROLLED_BACK;
            status.error = (c5::UpdateError) record.reason;
            detail = record.detail;
        } else {
            target[0] = '\0';
        }
    }

    std::uint8_t encoded[c5::UPDATE_STATUS_BYTES] = {};
    std::size_t  length = sizeof(encoded);

    status.encode(encoded);
    std::memcpy(out, encoded, sizeof(encoded));
    out[length++] = detail;

    std::size_t target_bytes = std::strlen(target);

    if (target_bytes > 32U) target_bytes = 32U;
    out[length++] = (std::uint8_t) target_bytes;
    std::memcpy(out + length, target, target_bytes);
    return length + target_bytes;
}

void AppBackend::update_begin(const std::uint8_t* body, std::size_t body_bytes, c5::CommandResult& result) {
    // The server checked the length: image_bytes, SHA-256, then the version.
    if (body_bytes < 36U) {
        result = c5::CommandResult::nack(c5::REASON_INVALID_PARAM, 0xFFU, "malformed UPDATE_BEGIN");
        return;
    }

    const std::uint32_t image_bytes = read_le32(body);
    std::uint8_t        sha256[32] = {};

    std::memcpy(sha256, body + 4, sizeof(sha256));

    // A cancel (image_bytes 0) is allowed in any capture state.
    std::uint8_t  state = CAPTURE_STOPPED;
    std::uint16_t epoch = 0U;

    this->manager->capture_state(state, epoch);
    if (image_bytes != 0U && (state != CAPTURE_STOPPED || this->manager->programming())) {
        result = c5::CommandResult::nack(c5::REASON_INVALID_STATE, 0xFFU, "capture is not stopped");
        return;
    }

    // The image goes to the same flash, which the erase keeps busy.
    if (image_bytes != 0U && (c5::diag_log::flags() & c5::diag_log::FLAG_ERASING) != 0U) {
        result = c5::CommandResult::nack(c5::REASON_INVALID_STATE, 0xFFU, "erasing the stored logs, try again");
        return;
    }

    std::uint16_t      port = 0U;
    std::uint8_t       token[c5::UPDATE_TOKEN_BYTES] = {};
    const std::uint8_t reason = this->ota.begin(image_bytes, sha256, port, token);

    if (reason != c5::REASON_OK) {
        const char* text = reason == c5::REASON_UPDATE_ACTIVE   ? "an update is running"
                           : reason == c5::REASON_INVALID_STATE ? "running image not confirmed yet"
                           : reason == c5::REASON_INVALID_PARAM ? "image does not fit the update slot"
                                                                : "update listener failed";

        result = c5::CommandResult::nack(reason, 0xFFU, text);
        return;
    }

    result = c5::CommandResult {};
    if (image_bytes == 0U) return; // cancelled: an empty ACK

    // A new update replaces the outcome of the last one.
    xSemaphoreTake(this->mutex, portMAX_DELAY);
    this->update_record = c5::UpdateRecord {};
    xSemaphoreGive(this->mutex);
    this->store->save_update(c5::UpdateRecord {});

    write_le16(result.result, port);
    std::memcpy(result.result + 2, token, sizeof(token));
    result.result_bytes = 2U + sizeof(token);
    std::memset(token, 0, sizeof(token));
}

void AppBackend::diag_action(const std::uint8_t* args, std::size_t args_bytes, c5::CommandResult& result) {
    result = c5::CommandResult {};

    if (args[0] == c5::ACTION_TEST_FAULT) {
        if (!this->debug_now.load()) {
            result = c5::CommandResult::nack(c5::REASON_DENIED, 0xFFU, "needs DEBUG_ENABLE");
        } else if (args[1] > TEST_FAULT_WATCHDOG) {
            result = c5::CommandResult::nack(c5::REASON_INVALID_PARAM, 0xFFU, "kind is 0 or 1");
        } else if (!schedule_test_fault(args[1])) {
            result = c5::CommandResult::nack(c5::REASON_FAILED, 0xFFU, "cannot start the fault task");
        }
        return;
    }

    if (args[0] == c5::ACTION_LOG_DELIVERED) {
        if (!c5::diag_log::mark_delivered(args[1], read_le32(args + 2)))
            result = c5::CommandResult::nack(c5::REASON_INVALID_PARAM, 0xFFU, "not a current pushed area");
        return;
    }

    if (args[0] == c5::ACTION_CLEAR_LOGS && read_le32(args + 1) != c5::CONFIRM_VALUE) {
        result = c5::CommandResult::nack(c5::REASON_DENIED, 0xFFU, "confirmation required");
        return;
    }
    if (args[0] == c5::ACTION_RECORD_NEXT_BOOT && args[1] > 1U) {
        result = c5::CommandResult::nack(c5::REASON_INVALID_PARAM, 0xFFU, "arm is 0 or 1");
        return;
    }

    // Both erase flash, which stalls the C5 for long enough to overrun the
    // AG32 queues while capture runs.
    std::uint8_t  state = app::CAPTURE_STOPPED;
    std::uint16_t epoch = 0U;

    this->capture_state(state, epoch);
    if (this->updating()) {
        result = c5::CommandResult::nack(c5::REASON_UPDATE_ACTIVE, 0xFFU, "an update is in progress");
        return;
    }
    if (state != app::CAPTURE_STOPPED) {
        result = c5::CommandResult::nack(c5::REASON_INVALID_STATE, 0xFFU, "stop capture first");
        return;
    }

    const bool done = args[0] == c5::ACTION_CLEAR_LOGS ? c5::diag_log::clear() : c5::diag_log::arm(args[1] != 0U);

    if (!done) result = c5::CommandResult::nack(c5::REASON_INVALID_STATE, 0xFFU, "this boot is being recorded");
}

std::uint32_t AppBackend::congestion_events() {
    const c5::ForwardCounters forward = this->forwarder->counters();

    return forward.retries + forward.dropped + this->receiver->unbuffered_records() + this->receiver->ready_low_events();
}

std::size_t AppBackend::update_status(std::uint8_t* out, std::size_t capacity) {
    if (capacity < UPDATE_STATUS_RESULT_MAX_BYTES) return 0U;
    return this->encode_update_status(out);
}

void AppBackend::poll() {
    const std::int64_t now_us = esp_timer_get_time();
    bool               send_policy = false;
    std::uint8_t       policy[2] = {};
    bool               change_band = false;
    std::uint8_t       band = 0U;
    bool               restart = false;
    bool               setup = false;

    xSemaphoreTake(this->mutex, portMAX_DELAY);
    if (this->policy_pending) {
        send_policy = true;
        policy[0] = this->policy_previous;
        policy[1] = this->policy_next;
        this->policy_pending = false;
    }
    if (this->band_pending && now_us >= this->band_at_us) {
        change_band = true;
        band = this->band_next;
        this->band_pending = false;
        this->band_pending_had_previous = false;
    }
    restart = this->restart_pending && now_us >= this->restart_at_us;
    setup = this->setup_pending && now_us >= this->setup_at_us;

    const bool reboot = this->reboot_pending && now_us >= this->reboot_at_us;

    xSemaphoreGive(this->mutex);

    this->wifi->watch_connection(now_us);

    // Outside the lock: these post to other tasks or block.
    if (send_policy && this->server->connected()) this->server->send_event(c5::EVENT_ENCRYPTION_POLICY, policy, sizeof(policy));

    if (change_band) {
        ESP_LOGW(TAG, "switching the station band to %u, the connection drops", (unsigned) band);
        if (this->wifi->set_band((c5::WifiBand) band)) {
            this->band_trial = true;
            this->band_trial_until_us = now_us + BAND_TRIAL_US;
            this->wifi->pause_auth_failures(true);
            this->restore_tx_power();
        } else {
            // The radio stays where it was, so the setting must say so too.
            ESP_LOGE(TAG, "the station band stays unchanged");
            xSemaphoreTake(this->mutex, portMAX_DELAY);
            this->current.wifi_band = this->band_previous;
            xSemaphoreGive(this->mutex);
            this->restore_tx_power();
        }
    } else if (this->band_trial && this->wifi->connected()) {
        this->band_trial = false;
        this->wifi->pause_auth_failures(false);
    } else if (this->band_trial && now_us >= this->band_trial_until_us) {
        xSemaphoreTake(this->mutex, portMAX_DELAY);
        const std::uint8_t previous_band = this->band_previous;
        this->current.wifi_band = previous_band;
        xSemaphoreGive(this->mutex);

        // A PC learns it from GET after it reconnects; the saved value is untouched.
        ESP_LOGW(TAG, "no address on the new station band, going back to band %u", (unsigned) previous_band);

        if (this->wifi->set_band((c5::WifiBand) previous_band)) {
            this->band_trial = false;
            this->wifi->pause_auth_failures(false);
            this->restore_tx_power();
        } else {
            // Without the old band the station has no way back, so keep trying.
            ESP_LOGE(TAG, "going back failed, trying again");
            this->band_trial_until_us = now_us + BAND_TRIAL_US;
        }
    }

    if (restart) {
        // Erased only now: a handshake or SAVE between the ACK and the restart
        // would otherwise write settings back that the reset was to remove.
        ESP_LOGW(TAG, "erasing the stored settings and restarting after the factory reset");
        this->store->factory_reset();
        esp_restart();
    }

    if (setup) restart_into_setup(0U);

    if (reboot) {
        // Into a waiting update: the old image first records what works now,
        // the baseline the new image's self-test must match. Blocks a few
        // seconds; this is the supervisor task.
        record_baseline(*this->store, *this->manager, this->probe, true, this->wifi->connected());
        esp_restart();
    }
}

void AppBackend::set_fault_record(const c5::FaultRecord& record) {
    xSemaphoreTake(this->mutex, portMAX_DELAY);
    this->fault = record;
    xSemaphoreGive(this->mutex);
}

c5::DeviceSettings AppBackend::settings() {
    xSemaphoreTake(this->mutex, portMAX_DELAY);
    const c5::DeviceSettings copy = this->current;
    xSemaphoreGive(this->mutex);
    return copy;
}

bool AppBackend::submit(std::uint32_t token, std::uint8_t request_type, const std::uint8_t* body, std::size_t body_bytes) {
    // RAW_REG writes and reads sensor registers behind the parameter model, so
    // it needs DEBUG_ENABLE. The check is here because only the C5 knows the
    // setting; the denial still goes through the manager queue so that it is
    // completed outside this call.
    if (request_type == c5::PC_CONFIGURE_CAPTURE && body_bytes >= 2U && (body[0] == OP_GET || body[0] == OP_SET)) {
        if (this->debug_now.load() == 0U) {
            const std::size_t count = body[1];

            for (std::size_t index = 0U; index < count; index++) {
                const std::size_t offset = 2U + index * NUMERIC_ENTRY_BYTES;

                if (offset + NUMERIC_ENTRY_BYTES > body_bytes) break;
                if (body[offset] == PARAM_RAW_REG) return this->manager->deny(token, c5::REASON_DENIED);
            }
        }
    }

    // The new image is written while capture is stopped; streaming would only
    // slow it down, and a STOPPED AG32 is what UPDATE_BEGIN checked.
    if ((request_type == c5::PC_START_CAPTURE || request_type == c5::PC_RESTART_CAPTURE) && this->ota.status().active())
        return this->manager->deny(token, c5::REASON_UPDATE_ACTIVE);

    // The self-test owns the AG32 and the capture until it decides.
    if (this->self_testing()) return this->manager->deny(token, c5::REASON_UPDATE_ACTIVE);

    return this->manager->submit(token, request_type, body, body_bytes);
}

bool AppBackend::next_entry(const std::uint8_t*& cursor, const std::uint8_t* end, Entry& entry) {
    // The server checked the framing; this only guards against reading past it.
    if (end - cursor < 2) return false;

    entry = Entry {};
    entry.param = cursor[0];
    entry.target = cursor[1];

    if (entry.target == TARGET_STRING) {
        if (end - cursor < 3 || end - cursor < 3 + cursor[2]) return false;
        entry.is_string = true;
        entry.length = cursor[2];
        entry.text = cursor + 3;
        cursor += 3 + entry.length;
        return true;
    }

    if (end - cursor < (std::ptrdiff_t) NUMERIC_ENTRY_BYTES) return false;
    entry.value = (std::int32_t) read_le32(cursor + 2);
    cursor += NUMERIC_ENTRY_BYTES;
    return true;
}

void AppBackend::configure_device(const std::uint8_t* body, std::size_t body_bytes, c5::CommandResult& result) {
    if (body_bytes < 2U) {
        result = c5::CommandResult::nack(c5::REASON_INVALID_PARAM, 0xFFU, "malformed configure body");
        return;
    }

    const std::uint8_t        op = body[0];
    const std::uint8_t        count = body[1];
    const std::uint8_t* const entries = body + 2;
    const std::uint8_t* const end = body + body_bytes;

    xSemaphoreTake(this->mutex, portMAX_DELAY);

    switch (op) {
    case OP_GET:
        this->configure_get(entries, end, count, result);
        break;

    case OP_SET:
        this->configure_set(entries, end, count, result);
        break;

    case OP_SAVE:
        this->configure_save(entries, end, count, result);
        break;

    case OP_RESET:
        this->configure_reset(entries, end, count, result);
        break;

    default:
        result = c5::CommandResult::nack(c5::REASON_INVALID_PARAM, 0xFFU, "unknown op");
        break;
    }

    xSemaphoreGive(this->mutex);
}

void AppBackend::configure_save(const std::uint8_t* entries,
                                const std::uint8_t* end,
                                std::uint8_t        count,
                                c5::CommandResult&  result) {
    // Without entries the values in effect are saved. With entries they go over
    // what is stored, and only once every entry is known to be valid.
    c5::DeviceSettings  saved = count == 0U ? this->current : this->store->load_device();
    const std::uint8_t* cursor = entries;
    Entry               entry;

    for (std::size_t index = 0U; index < count; index++) {
        if (!next_entry(cursor, end, entry)) {
            result = c5::CommandResult::nack(c5::REASON_INVALID_PARAM, (std::uint8_t) index, "malformed entry");
            return;
        }

        if (entry.param == WILDCARD && entry.target == TARGET_GLOBAL) {
            for (const NumericParam& param : NUMERIC_PARAMS) set_value(saved, param.param, get_value(this->current, param.param));
        } else if ((entry.param == WILDCARD || entry.param == PARAM_DEVICE_NAME) && entry.is_string) {
            std::memcpy(saved.device_name, this->current.device_name, sizeof(saved.device_name));
        } else if (!entry.is_string && entry.target == TARGET_GLOBAL && find_param(entry.param) != nullptr) {
            set_value(saved, entry.param, get_value(this->current, entry.param));
        } else {
            // CONFIRM is not a setting and has nothing to save.
            result = c5::CommandResult::nack(c5::REASON_INVALID_PARAM, (std::uint8_t) index, "unknown parameter or target");
            return;
        }
    }

    if (!this->store->save_device(saved)) {
        result = c5::CommandResult::nack(c5::REASON_FAILED, 0xFFU, "cannot write the flash");
        return;
    }
    ESP_LOGI(TAG, "device settings saved");

    result = c5::CommandResult {};
    result.result[0] = OP_SAVE;
    result.result[1] = 0U;
    result.result_bytes = 2U;
}

void AppBackend::configure_get(const std::uint8_t* entries,
                               const std::uint8_t* end,
                               std::uint8_t        count,
                               c5::CommandResult&  result) {
    result = c5::CommandResult {};
    result.result[0] = OP_GET;
    result.result_bytes = 2U;

    const std::uint8_t* cursor = entries;
    Entry               entry;

    for (std::size_t index = 0U; index < count; index++) {
        if (!next_entry(cursor, end, entry)) {
            result = c5::CommandResult::nack(c5::REASON_INVALID_PARAM, (std::uint8_t) index, "malformed entry");
            return;
        }

        bool fits = true;

        if (entry.param == WILDCARD && entry.target == TARGET_GLOBAL) {
            for (const NumericParam& param : NUMERIC_PARAMS) fits = fits && this->append_numeric(result, param.param);
        } else if (entry.param == WILDCARD && entry.is_string) {
            fits = this->append_name(result);
        } else if (entry.param == PARAM_DEVICE_NAME && entry.is_string) {
            fits = this->append_name(result);
        } else if (!entry.is_string && entry.target == TARGET_GLOBAL && find_param(entry.param) != nullptr) {
            fits = this->append_numeric(result, entry.param);
        } else {
            // CONFIRM is not a setting and has nothing to read.
            result = c5::CommandResult::nack(c5::REASON_INVALID_PARAM, (std::uint8_t) index, "unknown parameter or target");
            return;
        }

        if (!fits) {
            result = c5::CommandResult::nack(c5::REASON_INVALID_PARAM, (std::uint8_t) index, "result too long");
            return;
        }
    }
}

void AppBackend::configure_set(const std::uint8_t* entries,
                               const std::uint8_t* end,
                               std::uint8_t        count,
                               c5::CommandResult&  result) {
    // Validate every entry before applying any.
    const std::uint8_t* cursor = entries;
    Entry               entry;
    bool                confirmed = false;
    int                 lowering = -1;

    for (std::size_t index = 0U; index < count; index++) {
        const std::uint8_t at = (std::uint8_t) index;

        if (!next_entry(cursor, end, entry)) {
            result = c5::CommandResult::nack(c5::REASON_INVALID_PARAM, at, "malformed entry");
            return;
        }

        if (entry.is_string) {
            if (entry.param != PARAM_DEVICE_NAME || entry.length < 1U || entry.length > DEVICE_NAME_MAX_BYTES
                || !valid_utf8(entry.text, entry.length)) {
                result = c5::CommandResult::nack(c5::REASON_INVALID_PARAM, at, "invalid name");
                return;
            }
            continue;
        }

        if (entry.target != TARGET_GLOBAL) {
            result = c5::CommandResult::nack(c5::REASON_INVALID_PARAM, at, "wrong target");
            return;
        }

        // A CONFIRM with another value counts as absent.
        if (entry.param == PARAM_CONFIRM) {
            if ((std::uint32_t) entry.value == c5::CONFIRM_VALUE) confirmed = true;
            continue;
        }

        const NumericParam* const param = find_param(entry.param);

        if (param == nullptr || entry.value < param->min || entry.value > param->max) {
            result = c5::CommandResult::nack(c5::REASON_INVALID_PARAM, at, "unknown parameter or value out of range");
            return;
        }

        if (entry.param == PARAM_DATA_ENCRYPTION && entry.value < this->current.data_encryption && lowering < 0) lowering = at;
    }

    // A weaker data policy needs the confirmation entry, so a stray SET cannot
    // downgrade it.
    if (lowering >= 0 && !confirmed) {
        result = c5::CommandResult::nack(c5::REASON_DENIED, (std::uint8_t) lowering, "lowering DATA_ENCRYPTION needs CONFIRM");
        return;
    }

    c5::DeviceSettings next = this->current;

    cursor = entries;
    for (std::size_t index = 0U; index < count; index++) {
        next_entry(cursor, end, entry);

        if (entry.is_string) {
            std::memcpy(next.device_name, entry.text, entry.length);
            next.device_name[entry.length] = '\0';
        } else if (entry.param != PARAM_CONFIRM) {
            set_value(next, entry.param, entry.value);
        }
    }

    this->apply(this->current, next);
    this->current = next;
    this->publish();

    // The reply carries every entry but CONFIRM, with the value in effect.
    result = c5::CommandResult {};
    result.result[0] = OP_SET;
    result.result_bytes = 2U;

    cursor = entries;
    for (std::size_t index = 0U; index < count; index++) {
        next_entry(cursor, end, entry);

        const bool fits = entry.is_string                ? this->append_name(result)
                          : entry.param != PARAM_CONFIRM ? this->append_numeric(result, entry.param)
                                                         : true;

        if (!fits) {
            // Cannot happen: the reply is never longer than the request.
            result = c5::CommandResult::nack(c5::REASON_INVALID_PARAM, (std::uint8_t) index, "result too long");
            return;
        }
    }
}

void AppBackend::configure_reset(const std::uint8_t* entries,
                                 const std::uint8_t* end,
                                 std::uint8_t        count,
                                 c5::CommandResult&  result) {
    // Without entries everything; otherwise the targets named by 0xFF entries.
    const std::uint8_t* cursor = entries;
    Entry               entry;
    bool                numeric = count == 0U;
    bool                name_too = count == 0U;

    for (std::size_t index = 0U; index < count; index++) {
        const std::uint8_t at = (std::uint8_t) index;

        if (!next_entry(cursor, end, entry)) {
            result = c5::CommandResult::nack(c5::REASON_INVALID_PARAM, at, "malformed entry");
            return;
        }

        if (entry.param == WILDCARD && entry.is_string) {
            name_too = true;
        } else if (entry.param == WILDCARD && entry.target == TARGET_GLOBAL) {
            numeric = true;
        } else if (entry.param == PARAM_CONFIRM && !entry.is_string && entry.target == TARGET_GLOBAL) {
            // Not needed, and ignored with any value: RESET never lowers
            // DATA_ENCRYPTION.
        } else {
            result = c5::CommandResult::nack(c5::REASON_INVALID_PARAM, at, "RESET takes 0xFF entries");
            return;
        }
    }

    c5::DeviceSettings       next = this->current;
    const c5::DeviceSettings defaults {};

    if (numeric) {
        for (const NumericParam& param : NUMERIC_PARAMS) set_value(next, param.param, get_value(defaults, param.param));
    }
    if (name_too) next.device_name[0] = '\0';

    // RESET would otherwise be a way around the confirmation of a SET: it keeps
    // a stronger policy than the default.
    if (next.data_encryption < this->current.data_encryption) {
        ESP_LOGW(TAG,
                 "RESET keeps DATA_ENCRYPTION at %u (the default is %u)",
                 (unsigned) this->current.data_encryption,
                 (unsigned) next.data_encryption);
        next.data_encryption = this->current.data_encryption;
    }

    this->apply(this->current, next);
    this->current = next;
    this->publish();
    ESP_LOGI(TAG, "device settings reset to the defaults (not saved)");

    result = c5::CommandResult {};
    result.result[0] = OP_RESET;
    result.result[1] = 0U;
    result.result_bytes = 2U;
}

void AppBackend::apply(const c5::DeviceSettings& previous, c5::DeviceSettings& next) {
    if (next.log_level_c5 != previous.log_level_c5) apply_c5_log_level(next.log_level_c5);

    if (next.log_level_ag32 != previous.log_level_ag32) this->manager->set_log_level(next.log_level_ag32);

    next.wifi_tx_power_dbm = std::min(next.wifi_tx_power_dbm, c5::tx_power_limit_dbm(next.wifi_band));

    // The driver rounds; the setting keeps the value in effect, so GET and the
    // reply show it. With a band change the radio is still on the old band,
    // whose answer says nothing about the new one, and restore_tx_power follows.
    if (next.wifi_tx_power_dbm != previous.wifi_tx_power_dbm) {
        const std::int8_t in_effect = this->wifi->set_tx_power(next.wifi_tx_power_dbm);

        if (next.wifi_band == previous.wifi_band) next.wifi_tx_power_dbm = in_effect;
    }

    // The reconnect would drop the reply, so it follows it.
    if (next.wifi_band != previous.wifi_band) {
        this->band_pending = true;
        this->band_next = next.wifi_band;

        // A second change before the first went out: the band to go back to is
        // still the one known to work.
        if (!this->band_pending_had_previous) this->band_previous = previous.wifi_band;
        this->band_pending_had_previous = true;
        this->band_at_us = esp_timer_get_time() + DEFERRAL_US;
    }

    if (next.status_led_brightness != previous.status_led_brightness
        || next.status_led_capture_off != previous.status_led_capture_off) {
        this->led->set_options(next.status_led_brightness, next.status_led_capture_off != 0U);
    }

    // It applies from the next handshake on, which reads data_encryption().
    if (next.data_encryption != previous.data_encryption) {
        ESP_LOGW(TAG,
                 "DATA_ENCRYPTION changed from %u to %u, effective for the next connection",
                 (unsigned) previous.data_encryption,
                 (unsigned) next.data_encryption);

        // Several changes before the next poll report the first previous value.
        if (!this->policy_pending) this->policy_previous = previous.data_encryption;
        this->policy_next = next.data_encryption;
        this->policy_pending = true;
    }
}

bool AppBackend::append_numeric(c5::CommandResult& result, std::uint8_t param) {
    if (result.result_bytes + NUMERIC_ENTRY_BYTES > c5::MAX_RESULT_BYTES || result.result[1] == 0xFFU) return false;

    std::uint8_t* const entry = result.result + result.result_bytes;

    entry[0] = param;
    entry[1] = TARGET_GLOBAL;
    write_le32(entry + 2, (std::uint32_t) get_value(this->current, param));
    result.result_bytes += NUMERIC_ENTRY_BYTES;
    result.result[1]++;
    return true;
}

bool AppBackend::append_name(c5::CommandResult& result) {
    const std::size_t length = std::strlen(this->name);

    if (result.result_bytes + 3U + length > c5::MAX_RESULT_BYTES || result.result[1] == 0xFFU) return false;

    std::uint8_t* const entry = result.result + result.result_bytes;

    entry[0] = PARAM_DEVICE_NAME;
    entry[1] = TARGET_STRING;
    entry[2] = (std::uint8_t) length;
    std::memcpy(entry + 3, this->name, length);
    result.result_bytes += 3U + length;
    result.result[1]++;
    return true;
}

// Settings lock held (or before the server starts).
void AppBackend::restore_tx_power() {
    xSemaphoreTake(this->mutex, portMAX_DELAY);
    this->current.wifi_tx_power_dbm = std::min(this->current.wifi_tx_power_dbm, c5::tx_power_limit_dbm(this->current.wifi_band));
    const std::int8_t power = this->current.wifi_tx_power_dbm;
    xSemaphoreGive(this->mutex);

    this->wifi->set_tx_power(power);
}

void AppBackend::publish() {
    this->encryption_now.store(this->current.data_encryption);
    this->discovery_now.store(this->current.discovery_enable);
    this->log_forward_now.store(this->current.log_forward);
    this->debug_now.store(this->current.debug_enable);

    char next[DEVICE_NAME_MAX_BYTES + 1U] = {};

    if (this->current.device_name[0] != '\0') {
        std::memcpy(next, this->current.device_name, strnlen(this->current.device_name, DEVICE_NAME_MAX_BYTES));
    } else {
        default_device_name(next);
    }

    std::memcpy(this->name, next, sizeof(this->name));
}

std::size_t AppBackend::status(std::uint8_t data_flags, std::uint8_t* out, std::size_t capacity) {
    if (capacity < STATUS_RESULT_BYTES) return 0U;

    std::uint8_t  state = CAPTURE_STOPPED;
    std::uint16_t epoch = 0U;
    std::uint8_t  ag32[AG32_STATUS_BYTES] = {};

    this->manager->capture_state(state, epoch);

    // Zeros until the first STATUS after a bring-up.
    this->manager->status(ag32);

    const c5::ForwardCounters   forward = this->forwarder->counters();
    const c5::Ag32LinkCounters& link = this->manager->link_counters();
    const c5::WifiInfo          radio = this->wifi->info();

    std::memset(out, 0, STATUS_RESULT_BYTES);
    out[0] = state;
    write_le16(out + 1, epoch);
    out[3] = data_flags;
    write_le32(out + 4, forward.forwarded);
    write_le32(out + 8, forward.dropped + this->receiver->unbuffered_records());
    write_le32(out + 12, forward.retries);
    write_le32(out + 16, this->receiver->ready_low_events());
    write_le32(out + 20, link.timeouts + link.bad_frames);
    write_le32(out + 24, read_le32(ag32 + UART_RECORDS_SENT));
    write_le32(out + 28, read_le32(ag32 + UART_SPI_ERRORS));
    write_le32(out + 32, read_le32(ag32 + UART_SOURCE_OVERRUNS));
    write_le32(out + 36, read_le32(ag32 + UART_QUEUE_OVERRUNS));
    write_le32(out + 40, read_le32(ag32 + UART_CRC_ERRORS));
    write_le32(out + 44, read_le32(ag32 + UART_DMA_ERRORS));
    write_le32(out + 48, read_le32(ag32 + UART_CONTROL_CRC_ERRORS) + read_le32(ag32 + UART_CONTROL_FORMAT_ERRORS));
    std::memcpy(out + 52, ag32 + UART_CAMERA_STATUS, 3U);
    out[55] = (std::uint8_t) radio.rssi;
    out[56] = radio.channel;
    out[57] = radio.phy;
    write_le32(out + 58, (std::uint32_t) heap_caps_get_minimum_free_size(MALLOC_CAP_DEFAULT));
    return STATUS_RESULT_BYTES;
}

std::size_t AppBackend::device_info(std::uint8_t* out, std::size_t capacity) {
    if (capacity < DEVICE_INFO_MAX_BYTES) return 0U;

    xSemaphoreTake(this->mutex, portMAX_DELAY);
    const c5::FaultRecord fault = this->fault;
    xSemaphoreGive(this->mutex);

    const HelloInfo hello = this->manager->hello();

    // device_id: the 8 byte factory EUI-64, as in DISCOVERY.
    std::memset(out, 0, 29U);
    esp_efuse_mac_get_default(out);
    write_le32(out + 8, (std::uint32_t) (esp_timer_get_time() / 1000000));
    out[12] = (std::uint8_t) esp_reset_reason();
    out[13] = fault.last_code;
    write_le16(out + 14, fault.total);
    out[16] = hello.uart_version;
    write_le32(out + 17, hello.boot_id);
    std::memcpy(out + 21, hello.bitstream, sizeof(hello.bitstream));

    std::size_t length = 29U;

    const auto append_string = [&](const char* text) {
        std::size_t bytes = std::strlen(text);

        if (bytes > VERSION_MAX_BYTES) bytes = VERSION_MAX_BYTES;
        out[length] = (std::uint8_t) bytes;
        std::memcpy(out + length + 1U, text, bytes);
        length += 1U + bytes;
    };

    append_string(firmware_identity());
    append_string(hello.version);
    append_string(this->name);

    // Image flags (CONTROL_UDP.md): this image is on trial, an earlier image
    // was rolled back, the AG32 was programmed this boot, an external probe
    // is active.
    esp_ota_img_states_t running_state = ESP_OTA_IMG_UNDEFINED;
    std::uint8_t         flags = 0U;

    if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &running_state) == ESP_OK
        && running_state == ESP_OTA_IMG_PENDING_VERIFY)
        flags |= 0x01U;
    if (esp_ota_get_last_invalid_partition() != nullptr) flags |= 0x02U;
    if (this->manager->programmed_this_boot()) flags |= 0x04U;
    if (this->manager->debugger_active()) flags |= 0x08U;
    out[length++] = flags;

    // The boot number and the log flags (docs/DIAGNOSTIC_LOGS.md in the hdl repo).
    write_le32(out + length, c5::diag_log::boot_number());
    length += 4U;
    out[length++] = c5::diag_log::flags();
    return length;
}

void AppBackend::capture_state(std::uint8_t& state, std::uint16_t& epoch) {
    this->manager->capture_state(state, epoch);
}

std::uint8_t AppBackend::data_encryption() {
    return this->encryption_now.load();
}

bool AppBackend::discovery_enabled() {
    // No broadcast while the station has no address.
    return this->discovery_now.load() != 0U && this->wifi->connected();
}

std::uint8_t AppBackend::log_forward() {
    return this->log_forward_now.load();
}

const char* AppBackend::device_name() {
    return this->name;
}

void AppBackend::connection_started(bool encrypted) {
    this->manager->connection_started(encrypted);
}

void AppBackend::connection_ended() {
    this->manager->connection_ended();
}

bool AppBackend::supports_setup() {
    return true;
}

void AppBackend::enter_setup() {
    // As for the factory reset, the restart waits for the ACK to leave.
    ESP_LOGW(TAG, "setup mode requested by the PC");
    xSemaphoreTake(this->mutex, portMAX_DELAY);
    this->setup_pending = true;
    this->setup_at_us = esp_timer_get_time() + DEFERRAL_US;
    xSemaphoreGive(this->mutex);
}

void AppBackend::reboot() {
    // The ACK is already out; the restart waits a little so it leaves the radio.
    xSemaphoreTake(this->mutex, portMAX_DELAY);
    this->reboot_pending = true;
    this->reboot_at_us = esp_timer_get_time() + DEFERRAL_US;
    xSemaphoreGive(this->mutex);
}

void AppBackend::factory_reset() {
    // The ACK is already out; the restart waits a little so it leaves the radio.
    // poll() erases the settings right before the restart, so nothing written in
    // the meantime survives the reset.
    xSemaphoreTake(this->mutex, portMAX_DELAY);
    this->restart_pending = true;
    this->restart_at_us = esp_timer_get_time() + DEFERRAL_US;
    xSemaphoreGive(this->mutex);
}

} // namespace app

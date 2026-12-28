#include "ag32_manager.hpp"

#include <esp_log.h>
#include <esp_timer.h>

#include <algorithm>
#include <cstring>

#include "bytes.hpp"
#include "ag32_images.hpp"
#include "control_server.hpp"
#include "diag_log.hpp"
#include "log_ring.hpp"

namespace app {

namespace {

constexpr const char* TAG = "ag32";

// The worker sits below the control server (6) and the SPI receiver (10): a
// UART exchange may wait, a record may not. The stack holds a Command and a
// CommandResult in the nested bring-up of REBOOT_AG32, and ConfigStore keeps
// a 1 KB profile buffer on the stack while NVS writes it.
constexpr std::uint32_t WORKER_STACK_BYTES = 7168U;
constexpr UBaseType_t   WORKER_PRIORITY = 5U;
constexpr UBaseType_t   NOTICE_DEPTH = 16U;
constexpr UBaseType_t   COMMAND_DEPTH = 4U;

// UART reply timeouts (hdl repo protocol/uart/CONTROL_UART.md); the link
// retransmits up to three times on its own.
constexpr std::uint32_t QUERY_TIMEOUT_MS = 100U;
// START and RESTART are answered once the cameras are armed, which the AG32
// bounds at 500 ms.
constexpr std::uint32_t CAPTURE_TIMEOUT_MS = 1000U;
// A lost request costs the user this much waiting. All four attempts together
// last longer than the AG32 needs for the largest change, about 0.6 s, and end
// before the PC gives up after 3.1 s, so the PC learns the reason.
constexpr std::uint32_t CONFIGURE_TIMEOUT_MS = 250U;

// After a reset the AG32 brings its cameras up first and announces itself with
// EVENT BOOTED, about 2 s later; HELLO goes out anyway after 5 s.
constexpr std::uint32_t BOOTED_TIMEOUT_MS = 5000U;
constexpr std::uint32_t BRING_UP_ATTEMPTS = 3U;
// Attempts while some cameras are up and others not: the first and one retry.
constexpr std::uint32_t PARTIAL_CAMERA_ATTEMPTS = 2U;
constexpr std::int64_t  BRING_UP_RETRY_US = 10 * 1000 * 1000;

// While an external probe is active the bring-up waits; checked every second,
// so supervision resumes soon after the probe's 10 s of quiet.
constexpr std::int64_t PROBE_RETRY_US = 1000 * 1000;

// SWD programming runs per bring-up before the fault "AG32 programming failed".
constexpr std::uint32_t PROGRAM_ATTEMPTS = 2U;

// STATUS every 250 ms while a PC watches the counters, every second otherwise;
// three unanswered polls in a row mean the AG32 hangs.
constexpr std::int64_t  POLL_CONNECTED_US = 250 * 1000;
constexpr std::int64_t  POLL_IDLE_US = 1000 * 1000;
constexpr std::uint32_t MISSED_POLLS_LIMIT = 3U;

// A fault that persists through a RESTART is not retried faster than this, so
// a hard fault does not flood the UART; five faults within 60 s are a loop.
constexpr std::int64_t  RESTART_BACKOFF_US = 1000 * 1000;
constexpr std::uint32_t FAULT_WINDOW_S = 60U;

// An encrypted connection must not reuse an epoch number under its data key.
constexpr std::uint32_t MAX_CONNECTION_EPOCHS = 65535U;

// CONFIGURE_CAPTURE body: op, count, then numeric entries of 6 bytes; 39 fit
// in one UART payload.
constexpr std::uint8_t CONFIGURE_GET = 0U;
constexpr std::uint8_t CONFIGURE_SET = 1U;
constexpr std::uint8_t CONFIGURE_SAVE = 2U;
constexpr std::size_t  ENTRY_BYTES = 6U;
constexpr std::size_t  MAX_UART_ENTRIES = 39U;
constexpr std::uint8_t WILDCARD = 0xFFU;
constexpr std::uint8_t GLOBAL_TARGET = 0xFFU;

// Saved capture parameters: RAW_REG (0x30) bypasses the parameter model and
// 0x40 and above are read-only.
constexpr std::uint8_t FIRST_UNSAVED_PARAM = 0x30U;

// The crop window: its range depends on the scale, so a SAVE keeps them together.
constexpr std::uint8_t PARAM_ROI_SCALE = 0x13U;
constexpr std::uint8_t PARAM_ROI_Y = 0x15U;
constexpr std::uint8_t CAMERA_TARGETS = 3U;
constexpr std::uint8_t STRING_TARGET = 0xFEU;

// HELLO and STATUS replies: the request type, then the result.
constexpr std::size_t HELLO_MIN_PAYLOAD_BYTES = 1U + 28U;
constexpr std::size_t STATUS_PAYLOAD_BYTES = 1U + AG32_STATUS_BYTES;

// Camera status bits: present and configured, without a fault since.
constexpr std::uint8_t CAMERA_PRESENT = 0x01U;
constexpr std::uint8_t CAMERA_CONFIGURED = 0x02U;
constexpr std::uint8_t CAMERA_FAULTED = 0x04U;

constexpr std::size_t CAMERA_COUNT = 3U;

// Capture fault QUEUE_OVERRUN (hdl repo protocol/uart/CONTROL_UART.md, "Fault
// codes"), and the cause of a fault whose EVENT was lost: STATUS has no cause.
constexpr std::uint8_t CAPTURE_FAULT_UNKNOWN = 0U;
constexpr std::uint8_t CAPTURE_FAULT_QUEUE_OVERRUN = 4U;

constexpr std::uint8_t FAULT_AG32_UNREACHABLE = 3U;
constexpr std::uint8_t FAULT_AG32_PROGRAMMING = 4U;
constexpr std::uint8_t FAULT_CAMERA = 5U;
constexpr std::uint8_t FAULT_CAPTURE_LOOP = 6U;

// START_CAPTURE (or the RESTART that replaces it) timing out this many times
// in a row is a capture fault loop too.
constexpr std::uint32_t START_TIMEOUTS_LIMIT = 3U;

bool camera_healthy(std::uint8_t status) {
    return (status & (CAMERA_PRESENT | CAMERA_CONFIGURED)) == (CAMERA_PRESENT | CAMERA_CONFIGURED)
           && (status & CAMERA_FAULTED) == 0U;
}

const char* reason_text(std::uint8_t reason) {
    switch (reason) {
    case c5::REASON_UNSUPPORTED:
        return "AG32: unsupported";
    case c5::REASON_BUSY:
        return "AG32: busy";
    case c5::REASON_FAILED:
        return "AG32: failed";
    case c5::REASON_TIMEOUT:
        return "AG32 did not answer";
    case c5::REASON_INVALID_STATE:
        return "AG32: invalid capture state";
    case c5::REASON_INVALID_PARAM:
        return "AG32: invalid parameter";
    default:
        return "AG32 refused";
    }
}

TickType_t ticks_until(std::int64_t deadline_us) {
    const std::int64_t remaining_us = deadline_us - esp_timer_get_time();

    if (remaining_us <= 0) return 0U;

    // Rounded up, so the wait never ends just before the deadline.
    return pdMS_TO_TICKS((std::uint32_t) (remaining_us / 1000) + 1U);
}

} // namespace

void Ag32Manager::start(c5::ConfigStore& store, c5::ControlServer* server, std::uint8_t log_level, FaultRecorder record_fault) {
    this->store = &store;
    this->server = server;
    this->log_level = log_level;
    this->record_fault = record_fault;

    this->probe_monitor.start();
    this->notices = xQueueCreate(NOTICE_DEPTH, sizeof(Notice));
    this->self_test_done = xSemaphoreCreateBinary();
    configASSERT(this->self_test_done != nullptr);
    this->commands = xQueueCreate(COMMAND_DEPTH, sizeof(Command));
    configASSERT(this->notices != nullptr && this->commands != nullptr);

    // The worker starts the link itself, so the reader never posts before the
    // worker exists.
    xTaskCreate(worker_task, "ag32", WORKER_STACK_BYTES, this, WORKER_PRIORITY, &this->worker);
}

bool Ag32Manager::submit(std::uint32_t token, std::uint8_t request_type, const std::uint8_t* body, std::size_t body_bytes) {
    Command posted;

    posted.token = token;
    posted.generation = (std::uint16_t) (token >> 16U);

    if (body_bytes > sizeof(posted.body)) {
        // More configure entries than one UART frame carries: the first one
        // that does not fit is the offending entry.
        posted.request_type = 0U;
        posted.reason = c5::REASON_INVALID_PARAM;
        posted.detail = (std::uint8_t) MAX_UART_ENTRIES;
    } else {
        posted.request_type = request_type;
        posted.body_bytes = (std::uint16_t) body_bytes;
        if (body_bytes > 0U) std::memcpy(posted.body, body, body_bytes);
    }

    if (xQueueSend(this->commands, &posted, 0) != pdTRUE) return false;
    xTaskNotifyGive(this->worker);
    return true;
}

bool Ag32Manager::deny(std::uint32_t token, std::uint8_t reason) {
    Command posted;

    posted.token = token;
    posted.generation = (std::uint16_t) (token >> 16U);
    posted.request_type = 0U;
    posted.reason = reason;
    posted.detail = 0xFFU; // an entry index is only for INVALID_PARAM, INVALID_STATE and FAILED

    if (xQueueSend(this->commands, &posted, 0) != pdTRUE) return false;
    xTaskNotifyGive(this->worker);
    return true;
}

void Ag32Manager::set_log_level(std::uint8_t level) {
    Notice notice;

    notice.kind = Notice::LOG_LEVEL;
    notice.length = 1U;
    notice.data[0] = level;
    this->post_notice(notice);
}

void Ag32Manager::connection_started(bool encrypted) {
    Notice notice;

    notice.kind = Notice::CONNECTION_STARTED;
    notice.length = 1U;
    notice.data[0] = encrypted ? 1U : 0U;
    this->post_notice(notice);
}

void Ag32Manager::connection_ended() {
    Notice notice;

    notice.kind = Notice::CONNECTION_ENDED;
    this->post_notice(notice);
}

bool Ag32Manager::ready() const {
    portENTER_CRITICAL(&this->lock);
    const bool value = this->is_ready;
    portEXIT_CRITICAL(&this->lock);
    return value;
}

bool Ag32Manager::first_bring_up_done() const {
    portENTER_CRITICAL(&this->lock);
    const bool value = this->first_done;
    portEXIT_CRITICAL(&this->lock);
    return value;
}

bool Ag32Manager::programming() const {
    portENTER_CRITICAL(&this->lock);
    const bool value = this->is_programming;
    portEXIT_CRITICAL(&this->lock);
    return value;
}

Ag32SelfTest Ag32Manager::self_test(RecordProbe* probe, std::uint32_t capture_ms, std::uint32_t timeout_ms) {
    Ag32SelfTest result;

    xSemaphoreTake(this->self_test_done, 0); // drop a give left by a request that timed out

    portENTER_CRITICAL(&this->lock);
    this->self_test_probe = probe;
    this->self_test_capture_ms = capture_ms;
    this->self_test_pending = true;
    portEXIT_CRITICAL(&this->lock);
    xTaskNotifyGive(this->worker);

    if (xSemaphoreTake(this->self_test_done, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
        portENTER_CRITICAL(&this->lock);
        this->self_test_pending = false;
        portEXIT_CRITICAL(&this->lock);
        ESP_LOGW(TAG, "self-test: no answer from the AG32 worker in %u ms", (unsigned) timeout_ms);
        return result;
    }

    portENTER_CRITICAL(&this->lock);
    result = this->self_test_result;
    portEXIT_CRITICAL(&this->lock);
    return result;
}

void Ag32Manager::serve_self_test() {
    portENTER_CRITICAL(&this->lock);
    const bool          pending = this->self_test_pending;
    RecordProbe* const  probe = this->self_test_probe;
    const std::uint32_t capture_ms = this->self_test_capture_ms;
    this->self_test_pending = false;
    portEXIT_CRITICAL(&this->lock);

    if (!pending) return;

    Ag32SelfTest  result;
    const bool    up = this->ready();
    HelloInfo     hello = this->hello();
    std::uint8_t  state = CAPTURE_STOPPED;
    std::uint16_t epoch = 0U;

    result.answered = true;
    result.images_intact = this->images_intact;
    result.paired = up && hello.valid && this->paired(hello);
    result.programming_failed = this->totals.failed_programs > 0U && !this->programmed_this_boot();
    for (std::size_t camera = 0U; camera < 3U; camera++)
        result.camera_ok[camera] = up && camera_healthy(hello.camera_status[camera]);

    // The capture runs only when nobody else uses it: a PC's capture is never
    // interrupted, and then this check is simply not made.
    this->capture_state(state, epoch);
    if (up && probe != nullptr && state == CAPTURE_STOPPED) {
        std::uint8_t reason = c5::REASON_OK;
        std::uint8_t detail = 0xFFU;

        if (this->capture_command(c5::CONTROL_START_CAPTURE, epoch, reason, detail)) {
            probe->begin();
            vTaskDelay(pdMS_TO_TICKS(capture_ms));
            probe->end(result.valid_records);
            result.capture_ran = true;
        } else {
            ESP_LOGW(TAG, "self-test: START_CAPTURE refused (reason %u, detail %u)", (unsigned) reason, (unsigned) detail);
            result.capture_ran = true; // no records counted: every stream fails
        }
        // A fault during the capture or its stop stays latched, which is as
        // stopped as STOPPED; the next START clears it with a RESTART.
        if (!this->capture_command(c5::CONTROL_STOP_CAPTURE, epoch, reason, detail)) {
            if (reason == c5::REASON_FAILED && detail != 0xFFU)
                ESP_LOGI(TAG, "self-test: capture ended in fault %u, latched until the next START", (unsigned) detail);
            else ESP_LOGW(TAG, "self-test: STOP_CAPTURE failed (reason %u)", (unsigned) reason);
        }
    }

    ESP_LOGI(TAG,
             "self-test: images %s, paired %s, cameras %u%u%u, capture %s, records %u/%u/%u",
             result.images_intact ? "ok" : "damaged",
             result.paired ? "yes" : "no",
             (unsigned) result.camera_ok[0],
             (unsigned) result.camera_ok[1],
             (unsigned) result.camera_ok[2],
             result.capture_ran ? "ran" : "skipped",
             (unsigned) result.valid_records[0],
             (unsigned) result.valid_records[1],
             (unsigned) result.valid_records[2]);

    portENTER_CRITICAL(&this->lock);
    this->self_test_result = result;
    portEXIT_CRITICAL(&this->lock);
    xSemaphoreGive(this->self_test_done);
}

bool Ag32Manager::programmed_this_boot() const {
    portENTER_CRITICAL(&this->lock);
    const bool value = this->programmed;
    portEXIT_CRITICAL(&this->lock);
    return value;
}

void Ag32Manager::capture_state(std::uint8_t& state, std::uint16_t& epoch) const {
    portENTER_CRITICAL(&this->lock);
    state = this->state;
    epoch = this->epoch;
    portEXIT_CRITICAL(&this->lock);
}

HelloInfo Ag32Manager::hello() const {
    portENTER_CRITICAL(&this->lock);
    const HelloInfo copy = this->info;
    portEXIT_CRITICAL(&this->lock);
    return copy;
}

bool Ag32Manager::status(std::uint8_t (&result)[AG32_STATUS_BYTES]) const {
    portENTER_CRITICAL(&this->lock);
    const bool valid = this->status_valid;
    std::memcpy(result, this->status_result, sizeof(result));
    portEXIT_CRITICAL(&this->lock);
    return valid;
}

void Ag32Manager::on_unsolicited(const c5::ControlFrame& frame, void* self) {
    // Runs in the link reader task: copy and return.
    if (frame.type == c5::CONTROL_LOG && frame.payload_bytes >= 7U) {
        c5::log_ring::push(c5::log_ring::SOURCE_AG32,
                           frame.payload[0],
                           read_le16(frame.payload + 1U),
                           read_le32(frame.payload + 3U),
                           (const char*) frame.payload + 7U,
                           frame.payload_bytes - 7U);
        return;
    }

    if (frame.type != c5::CONTROL_EVENT || frame.payload_bytes < 1U) return;

    Notice notice;

    notice.kind = Notice::EVENT;
    notice.length = (std::uint8_t) (frame.payload_bytes < sizeof(notice.data) ? frame.payload_bytes : sizeof(notice.data));
    std::memcpy(notice.data, frame.payload, notice.length);
    static_cast<Ag32Manager*>(self)->post_notice(notice);
}

void Ag32Manager::post_notice(const Notice& notice) {
    // Events come from the reader task, which must not stall; a connection
    // change may wait briefly for room, since losing it would leave capture
    // running for nobody.
    const TickType_t wait = notice.kind == Notice::EVENT ? 0U : pdMS_TO_TICKS(50U);

    if (xQueueSend(this->notices, &notice, wait) != pdTRUE) {
        if (notice.kind == Notice::EVENT) this->totals.dropped_events++;
        ESP_LOGW(TAG, "notice queue full, notice %u dropped", (unsigned) notice.kind);
        return;
    }

    xTaskNotifyGive(this->worker);
}

void Ag32Manager::worker_task(void* self) {
    static_cast<Ag32Manager*>(self)->run();
}

void Ag32Manager::run() {
    this->link.start(on_unsolicited, this);

    // A damaged application image must not program the AG32. It is still
    // driven as it is; the image never becomes valid, so a restart rolls back.
    this->images_intact = c5::ag32_images_intact();
    if (!this->images_intact) ESP_LOGE(TAG, "embedded AG32 images are damaged, the AG32 will not be programmed");

    // The first bring-up resets the AG32, so its state is known whatever ran
    // before this boot. A PC that connected during it saw an AG32 that was not
    // ready and could not send its settings, so it is told as for any restart.
    if (this->bring_up(true)) this->announce_reboot();

    std::int64_t next_poll_us = esp_timer_get_time();

    while (true) {
        const std::int64_t wake_us = this->ready() ? next_poll_us : this->retry_at_us;

        ulTaskNotifyTake(pdTRUE, ticks_until(wake_us));
        this->drain_notices();

        // Served here and not from drain_notices(), which also runs inside a
        // bring-up: the self-test capture must not interleave with one.
        this->serve_self_test();

        if (!this->ready()) {
            if (esp_timer_get_time() >= this->retry_at_us && this->bring_up(true)) this->announce_reboot();

            // Commands that arrived during a bring-up that succeeded are run, not
            // refused.
            this->drain_commands(!this->ready());
            continue;
        }

        // A BOOTED with an unknown boot_id: the AG32 restarted on its own (a
        // watchdog, a panic, SW4). It is already up, so HELLO needs no reset.
        if (this->booted_seen && this->booted_id != this->hello().boot_id) {
            ESP_LOGW(TAG, "the AG32 restarted on its own (boot %08X)", (unsigned) this->booted_id);
            if (this->bring_up(false)) this->announce_reboot();
            continue;
        }
        this->booted_seen = false;

        this->drain_commands(false);

        if (esp_timer_get_time() >= next_poll_us) {
            const bool connected = this->server != nullptr && this->server->connected();

            this->poll_status();
            next_poll_us = esp_timer_get_time() + (connected ? POLL_CONNECTED_US : POLL_IDLE_US);
        }
    }
}

void Ag32Manager::drain_notices() {
    Notice notice;

    while (xQueueReceive(this->notices, &notice, 0) == pdTRUE) this->handle_notice(notice);
}

void Ag32Manager::handle_notice(const Notice& notice) {
    switch (notice.kind) {
    case Notice::EVENT:
        this->handle_event(notice.data, notice.length);
        break;

    case Notice::LOG_LEVEL:
        // Kept for the next bring-up either way.
        this->log_level = notice.data[0];
        if (this->ready() && !this->send_log_level()) ESP_LOGW(TAG, "SET_LOG_LEVEL %u failed", (unsigned) this->log_level);
        break;

    case Notice::CONNECTION_STARTED:
        // Epochs count per data key, and every connection has its own.
        this->connection_encrypted = notice.data[0] != 0U;
        this->connection_epochs = 0U;
        break;

    case Notice::CONNECTION_ENDED: {
        std::uint8_t  state = CAPTURE_STOPPED;
        std::uint16_t epoch = 0U;
        std::uint8_t  reason = c5::REASON_OK;
        std::uint8_t  detail = 0xFFU;

        this->capture_wanted = false;
        this->connection_encrypted = false;

        // Nothing queued by that connection may run under the next one.
        this->discard_stale_commands();
        this->capture_state(state, epoch);

        // Nobody receives the records any more; the AG32 would otherwise keep
        // the IR LEDs on and fill the SPI link for nothing.
        if (this->ready() && state != CAPTURE_STOPPED && state != CAPTURE_FAULT) {
            ESP_LOGI(TAG, "connection ended, stopping capture");
            if (!this->capture_command(c5::CONTROL_STOP_CAPTURE, epoch, reason, detail))
                ESP_LOGW(TAG, "STOP_CAPTURE failed: reason %u, detail %u", (unsigned) reason, (unsigned) detail);
        }
        break;
    }
    }
}

void Ag32Manager::handle_event(const std::uint8_t* data, std::size_t bytes) {
    switch (data[0]) {
    case c5::CONTROL_EVENT_BOOTED:
        if (bytes < 6U) break;
        this->booted_seen = true;
        this->booted_id = read_le32(data + 1U);
        ESP_LOGI(TAG, "AG32 booted: boot %08X, reset cause %u", (unsigned) this->booted_id, (unsigned) data[5]);
        break;

    case c5::CONTROL_EVENT_CAPTURE_STATE:
        if (bytes < 4U) break;
        this->set_capture(data[1], read_le16(data + 2U));
        this->send_event(c5::EVENT_CAPTURE_STATE, data + 1U, 3U);
        break;

    case c5::CONTROL_EVENT_CAPTURE_FAULT: {
        if (bytes < 4U) break;

        const std::uint16_t faulted_epoch = read_le16(data + 2U);
        std::uint8_t        state = CAPTURE_STOPPED;
        std::uint16_t       epoch = 0U;

        ESP_LOGW(TAG, "capture fault %u in epoch %u", (unsigned) data[1], (unsigned) faulted_epoch);

        // A STATUS poll may have restarted capture already; a stale event must
        // not mark the new epoch faulted.
        this->capture_state(state, epoch);
        if (faulted_epoch == epoch) this->set_capture(CAPTURE_FAULT, epoch);

        // Kept for the STATUS poll that handles this fault after the back-off.
        this->fault_cause = data[1];
        this->fault_cause_epoch = faulted_epoch;

        this->send_event(c5::EVENT_CAPTURE_FAULT, data + 1U, 3U);
        this->capture_fault_seen(faulted_epoch);
        break;
    }

    case c5::CONTROL_EVENT_CAMERA_FAULT:
        if (bytes < 3U) break;
        ESP_LOGW(TAG, "camera %u fault %u", (unsigned) data[1], (unsigned) data[2]);
        this->send_event(c5::EVENT_CAMERA_FAULT, data + 1U, 2U);
        break;

    // The AG32 sets a camera up again by itself, for example after a loose
    // cable; the PC shows it and leaves the camera out meanwhile.
    case c5::CONTROL_EVENT_CAMERA_RECONNECT:
        if (bytes < 3U) break;
        ESP_LOGW(TAG, "camera %u %s", (unsigned) data[1], data[2] != 0U ? "reconnecting" : "is back");
        this->send_event(c5::EVENT_CAMERA_RECONNECT, data + 1U, 2U);
        break;

    // The AG32's drift watchdog lengthened a camera's row, so its frame rate
    // may now be lower than the target; the PC shows a notice.
    case c5::CONTROL_EVENT_CAMERA_TIMING_MARGIN:
        if (bytes < 5U) break;
        ESP_LOGW(TAG, "camera %u timing margin: Hb %u, step %u", (unsigned) data[1], (unsigned) read_le16(data + 2U),
                 (unsigned) data[4]);
        this->send_event(c5::EVENT_CAMERA_TIMING_MARGIN, data + 1U, 4U);
        break;

    default:
        ESP_LOGW(TAG, "unknown AG32 event %u", (unsigned) data[0]);
        break;
    }
}

void Ag32Manager::drain_commands(bool answer_not_ready) {
    if (!answer_not_ready) {
        while (xQueueReceive(this->commands, &this->command, 0) == pdTRUE) {
            if (this->stale(this->command)) {
                ESP_LOGW(TAG, "dropping a command of an ended connection (type 0x%02X)", (unsigned) this->command.request_type);
            } else {
                this->execute(this->command);
            }

            // A connection change between two commands applies before the next.
            this->drain_notices();
        }
        return;
    }

    // During a bring-up, possibly nested in REBOOT_AG32, which still uses
    // this->command: answer from a copy of our own.
    Command waiting;

    while (xQueueReceive(this->commands, &waiting, 0) == pdTRUE) {
        if (this->server == nullptr || this->stale(waiting)) continue;

        if (waiting.request_type == 0U) {
            const char* const text = waiting.reason == c5::REASON_DENIED ? "RAW_REG needs DEBUG_ENABLE" : "too many entries";

            this->server->complete(waiting.token, c5::CommandResult::nack(waiting.reason, waiting.detail, text));
        } else {
            this->server->complete(waiting.token,
                                   c5::CommandResult::nack(c5::REASON_INVALID_STATE, 0xFFU, "AG32 not ready"));
        }
    }
}

bool Ag32Manager::stale(const Command& command) const {
    return this->server != nullptr && command.generation != (std::uint16_t) this->server->generation();
}

void Ag32Manager::discard_stale_commands() {
    // Only the worker receives, so the count cannot shrink under the loop;
    // commands of the current connection go back to the queue.
    Command           waiting;
    const UBaseType_t queued = uxQueueMessagesWaiting(this->commands);

    for (UBaseType_t index = 0U; index < queued; index++) {
        if (xQueueReceive(this->commands, &waiting, 0) != pdTRUE) break;
        if (this->stale(waiting)) continue;

        if (xQueueSend(this->commands, &waiting, 0) != pdTRUE && this->server != nullptr)
            this->server->complete(waiting.token, c5::CommandResult::nack(c5::REASON_BUSY, 0xFFU, "device busy"));
    }
}

void Ag32Manager::execute(const Command& command) {
    const std::uint32_t token = command.token;
    c5::CommandResult   result;
    std::uint16_t       epoch = 0U;
    std::uint8_t        reason = c5::REASON_OK;
    std::uint8_t        detail = 0xFFU;
    bool                started = false;

    const bool starts_capture = command.request_type == c5::PC_START_CAPTURE || command.request_type == c5::PC_RESTART_CAPTURE;

    // The erase that CLEAR_LOGS and RECORD_NEXT_BOOT leave running stalls the C5
    // for long enough to overrun the AG32 queues.
    if (starts_capture && (c5::diag_log::flags() & c5::diag_log::FLAG_ERASING) != 0U) {
        result = c5::CommandResult::nack(c5::REASON_INVALID_STATE, 0xFFU, "erasing the stored logs, try again");
        if (this->server != nullptr) this->server->complete(token, result);
        return;
    }

    switch (command.request_type) {
    case 0U:
        result = c5::CommandResult::nack(command.reason,
                                         command.detail,
                                         command.reason == c5::REASON_DENIED ? "RAW_REG needs DEBUG_ENABLE"
                                                                             : "too many entries");
        break;

    case c5::PC_CONFIGURE_CAPTURE:
        this->configure(command, result);
        break;

    case c5::PC_START_CAPTURE: {
        std::uint8_t  state = CAPTURE_STOPPED;
        std::uint16_t current = 0U;

        started = this->capture_command(c5::CONTROL_START_CAPTURE, epoch, reason, detail);
        this->capture_state(state, current);

        // START in FAULT is refused with the latched fault code as detail; a
        // RESTART clears the fault and starts a new epoch.
        if (!started && reason == c5::REASON_INVALID_STATE && (detail != 0xFFU || state == CAPTURE_FAULT)) {
            ESP_LOGI(TAG, "START_CAPTURE refused in FAULT (fault %u), sending RESTART_CAPTURE", (unsigned) detail);
            started = this->capture_command(c5::CONTROL_RESTART_CAPTURE, epoch, reason, detail);
        }
        break;
    }

    case c5::PC_RESTART_CAPTURE:
        started = this->capture_command(c5::CONTROL_RESTART_CAPTURE, epoch, reason, detail);
        break;

    case c5::PC_STOP_CAPTURE:
        // The PC no longer wants capture even if the STOP fails.
        this->capture_wanted = false;
        if (this->capture_command(c5::CONTROL_STOP_CAPTURE, epoch, reason, detail)) {
            result.kind = c5::CommandResult::ACK;
        } else {
            result = c5::CommandResult::nack(reason, detail, reason_text(reason));
        }
        break;

    case c5::PC_DEVICE_ACTION: {
        // REBOOT_AG32: stop capture, reset, HELLO and the saved profile.
        std::uint8_t  state = CAPTURE_STOPPED;
        std::uint16_t current = 0U;

        this->capture_state(state, current);
        if (state != CAPTURE_STOPPED) this->capture_command(c5::CONTROL_STOP_CAPTURE, current, reason, detail);

        ESP_LOGI(TAG, "AG32 reboot requested by the PC");

        // The ACK goes out now: the bring-up (about 2.5 s for the cameras
        // alone, more with a retry) outlasts the PC's 3.1 s of retransmissions.
        // The outcome follows as AG32_REBOOTED. The bring-up also ends an
        // encrypted connection before it resets the AG32 (the new boot repeats
        // its epochs under the same data key); the post queue delivers this
        // ACK before that END.
        if (this->server != nullptr) this->server->complete(token, c5::CommandResult {});

        // The event goes to whoever is connected now. An AG32 that does not
        // come back is retried and recorded as a fault like at boot.
        if (this->bring_up(true)) this->announce_reboot();
        return;
    }

    default:
        result = c5::CommandResult::nack(c5::REASON_UNSUPPORTED, 0xFFU, "unsupported");
        break;
    }

    if (starts_capture) {
        this->start_timeouts = started ? 0U : reason == c5::REASON_TIMEOUT ? this->start_timeouts + 1U : this->start_timeouts;
        if (this->start_timeouts >= START_TIMEOUTS_LIMIT) {
            ESP_LOGE(TAG, "START_CAPTURE unacknowledged %u times in a row", (unsigned) this->start_timeouts);
            if (this->record_fault != nullptr) this->record_fault(FAULT_CAPTURE_LOOP);
        }

        if (started) {
            result.kind = c5::CommandResult::EPOCH_STARTED;
            result.epoch = epoch;
            this->capture_wanted = true;
        } else {
            result = c5::CommandResult::nack(reason, detail, reason_text(reason));
        }
    }

    if (this->server != nullptr) this->server->complete(token, result);

    // After the reply, so an encrypted connection that runs out of epochs ends
    // only after the PC saw its EPOCH_STARTED.
    if (started) this->epoch_started(epoch);
}

// HELLO with up to BRING_UP_ATTEMPTS resets; true once the AG32 answered.
// healthy_cameras counts the cameras that came up in the last answer.
bool Ag32Manager::contact(bool reset, HelloInfo& hello, std::size_t& healthy_cameras) {
    bool answered = false;

    healthy_cameras = 0U;
    for (std::size_t attempt = 1U; attempt <= BRING_UP_ATTEMPTS; attempt++) {
        if (reset || attempt > 1U) {
            // A BOOTED still queued from before the reset must not count.
            this->drain_notices();
            this->booted_seen = false;

            ESP_LOGI(TAG, "resetting the AG32 (attempt %u)", (unsigned) attempt);
            this->link.reset_ag32();
            if (!this->wait_booted(BOOTED_TIMEOUT_MS)) ESP_LOGW(TAG, "no BOOTED within 5 s, sending HELLO anyway");
        }
        this->booted_seen = false;

        answered = this->hello_request(hello);
        if (!answered) {
            ESP_LOGW(TAG, "no HELLO reply (attempt %u)", (unsigned) attempt);
            continue;
        }

        healthy_cameras = 0U;
        for (std::size_t camera = 0U; camera < CAMERA_COUNT; camera++) {
            if (camera_healthy(hello.camera_status[camera])) {
                healthy_cameras++;
                continue;
            }
            ESP_LOGW(TAG,
                     "camera %u not ready: status %02X, chip ID %02X",
                     (unsigned) camera,
                     (unsigned) hello.camera_status[camera],
                     (unsigned) hello.camera_chip_id[camera]);
        }

        // A bad camera is worth another AG32 reset, since it may come up the
        // next time and capture then has all three. With some cameras up, one
        // retry is enough: a camera that stays bad is left out of capture by
        // the AG32, and each reset costs about 2.5 s of every bring-up. With
        // none up, every attempt is used before the camera fault.
        if (healthy_cameras == CAMERA_COUNT || attempt == BRING_UP_ATTEMPTS) break;
        if (healthy_cameras != 0U && attempt >= PARTIAL_CAMERA_ATTEMPTS) break;
    }

    return answered;
}

// The AG32 runs the embedded images: the firmware version and the bitstream
// SHA-256 prefix in HELLO equal the manifest.
bool Ag32Manager::paired(const HelloInfo& hello) const {
    const c5::Ag32Images& images = c5::ag32_images();

    return std::strcmp(hello.version, images.firmware_version) == 0
           && std::memcmp(hello.bitstream, images.bitstream.sha256, sizeof(hello.bitstream)) == 0;
}

bool Ag32Manager::program_ag32() {
    const c5::Ag32Images& images = c5::ag32_images();

    // The bitstream goes first and the firmware last, so an interrupted run
    // leaves an AG32 without firmware, which fails HELLO and is programmed
    // again at the next bring-up.
    const c5::Ag32Region loader { images.loader.address, images.loader.data, images.loader.bytes };
    const c5::Ag32Region regions[] = {
        { images.bitstream.address, images.bitstream.data, images.bitstream.bytes },
        { images.firmware.address, images.firmware.data, images.firmware.bytes },
    };

    ESP_LOGW(TAG, "programming the AG32 with firmware %s over SWD", images.firmware_version);

    portENTER_CRITICAL(&this->lock);
    this->is_programming = true;
    portEXIT_CRITICAL(&this->lock);

    // The programmer's own clock on SWCLK is not a probe.
    this->probe_monitor.pause();
    const c5::ProgramReport report = this->programmer.program(loader, regions, 2U, images.bitstream.address, nullptr, nullptr);
    this->probe_monitor.resume();

    portENTER_CRITICAL(&this->lock);
    this->is_programming = false;
    if (report.error == c5::ProgramError::NONE) this->programmed = true;
    portEXIT_CRITICAL(&this->lock);

    this->totals.programs++;
    if (report.error != c5::ProgramError::NONE) {
        this->totals.failed_programs++;
        return false;
    }
    return true;
}

bool Ag32Manager::bring_up(bool reset) {
    // An external probe owns the AG32 while it is active: no reset, no HELLO
    // retries that end in a reset, no programming. A halted AG32 does not
    // answer, which would otherwise look like a hang.
    if (this->probe_monitor.active()) {
        portENTER_CRITICAL(&this->lock);
        this->is_ready = false;
        this->status_valid = false;
        this->first_done = true;
        portEXIT_CRITICAL(&this->lock);
        this->retry_at_us = esp_timer_get_time() + PROBE_RETRY_US;
        return false;
    }

    // The new boot starts its epochs again, so the stream's counter blocks would
    // repeat under the connection's data key: an encrypted connection ends
    // before the AG32 is touched. A plaintext one lives on and learns of the
    // reboot from the event.
    if (this->server != nullptr && this->server->connected() && this->server->encrypted())
        this->server->end_connection("AG32 rebooted");

    portENTER_CRITICAL(&this->lock);
    this->is_ready = false;
    this->status_valid = false;
    portEXIT_CRITICAL(&this->lock);

    // A restarted AG32 is STOPPED; the PC learns it from AG32_REBOOTED and
    // starts again.
    this->capture_wanted = false;
    this->missed_polls = 0U;

    HelloInfo   hello;
    std::size_t healthy_cameras = 0U;
    bool        answered = this->contact(reset, hello, healthy_cameras);

    // The AG32 must run the images this application carries
    // (hdl repo docs/FIRMWARE_UPDATE.md, "Boot sequence"). A silent AG32
    // or one with other images is programmed over SWD, twice at most; the
    // programmer's nRST pulse then boots the new images and HELLO must match.
    if (this->images_intact && (!answered || !this->paired(hello))) {
        bool flashed = false;

        if (answered)
            ESP_LOGW(TAG,
                     "the AG32 runs firmware %s, bitstream %02X%02X%02X%02X; this image carries %s, %02X%02X%02X%02X",
                     hello.version,
                     (unsigned) hello.bitstream[0],
                     (unsigned) hello.bitstream[1],
                     (unsigned) hello.bitstream[2],
                     (unsigned) hello.bitstream[3],
                     c5::ag32_images().firmware_version,
                     (unsigned) c5::ag32_images().bitstream.sha256[0],
                     (unsigned) c5::ag32_images().bitstream.sha256[1],
                     (unsigned) c5::ag32_images().bitstream.sha256[2],
                     (unsigned) c5::ag32_images().bitstream.sha256[3]);
        else ESP_LOGW(TAG, "the AG32 does not answer HELLO");

        for (std::uint32_t attempt = 1U; attempt <= PROGRAM_ATTEMPTS && !flashed; attempt++) flashed = this->program_ag32();

        if (flashed) answered = this->contact(true, hello, healthy_cameras);
        if (!flashed || (answered && !this->paired(hello))) {
            if (flashed) ESP_LOGE(TAG, "the AG32 still reports other images after programming");
            this->totals.bring_ups++;
            this->totals.failed_bring_ups++;
            this->retry_at_us = esp_timer_get_time() + BRING_UP_RETRY_US;
            if (this->record_fault != nullptr) this->record_fault(FAULT_AG32_PROGRAMMING);

            portENTER_CRITICAL(&this->lock);
            this->first_done = true;
            portEXIT_CRITICAL(&this->lock);
            return false;
        }
    }

    this->totals.bring_ups++;

    if (!answered) {
        this->totals.failed_bring_ups++;
        this->retry_at_us = esp_timer_get_time() + BRING_UP_RETRY_US;
        ESP_LOGE(TAG, "AG32 unreachable after %u attempts, retrying every 10 s", (unsigned) BRING_UP_ATTEMPTS);
        if (this->record_fault != nullptr) this->record_fault(FAULT_AG32_UNREACHABLE);

        portENTER_CRITICAL(&this->lock);
        this->first_done = true;
        portEXIT_CRITICAL(&this->lock);
        return false;
    }

    // Capture needs one camera; the AG32 leaves the bad ones out of it and
    // reports them (CAMERA_FAULT, the STATUS camera bytes). Only a device
    // without any camera is a fault.
    if (healthy_cameras == 0U) {
        ESP_LOGE(TAG, "no camera is ready after %u AG32 resets, capture cannot start", (unsigned) BRING_UP_ATTEMPTS);
        if (this->record_fault != nullptr) this->record_fault(FAULT_CAMERA);
    } else if (healthy_cameras < CAMERA_COUNT) {
        ESP_LOGW(TAG,
                 "%u of %u cameras are ready, the AG32 leaves the others out of capture",
                 (unsigned) healthy_cameras,
                 (unsigned) CAMERA_COUNT);
    }

    portENTER_CRITICAL(&this->lock);
    this->info = hello;
    this->state = hello.capture_state;
    this->epoch = hello.capture_epoch;
    portEXIT_CRITICAL(&this->lock);

    ESP_LOGI(TAG,
             "HELLO: UART v%u, boot %08X, reset cause %u, firmware %s, XCLK %u Hz, cameras %02X/%02X %02X/%02X %02X/%02X, "
             "bitstream %02X%02X%02X%02X",
             (unsigned) hello.uart_version,
             (unsigned) hello.boot_id,
             (unsigned) hello.reset_cause,
             hello.version,
             (unsigned) hello.xclk_hz,
             (unsigned) hello.camera_status[0],
             (unsigned) hello.camera_chip_id[0],
             (unsigned) hello.camera_status[1],
             (unsigned) hello.camera_chip_id[1],
             (unsigned) hello.camera_status[2],
             (unsigned) hello.camera_chip_id[2],
             (unsigned) hello.bitstream[0],
             (unsigned) hello.bitstream[1],
             (unsigned) hello.bitstream[2],
             (unsigned) hello.bitstream[3]);

    if (!this->send_log_level()) ESP_LOGW(TAG, "SET_LOG_LEVEL %u failed", (unsigned) this->log_level);

    // START is allowed only after the profile went out; an AG32 that stops
    // answering in the middle gets another bring-up.
    if (!this->push_profile()) {
        this->retry_at_us = esp_timer_get_time() + BRING_UP_RETRY_US;
        ESP_LOGE(TAG, "the AG32 stopped answering during the capture profile, retrying in 10 s");

        portENTER_CRITICAL(&this->lock);
        this->first_done = true;
        portEXIT_CRITICAL(&this->lock);
        return false;
    }

    portENTER_CRITICAL(&this->lock);
    this->is_ready = true;
    this->first_done = true;
    portEXIT_CRITICAL(&this->lock);

    ESP_LOGI(TAG, "AG32 ready");
    return true;
}

bool Ag32Manager::wait_booted(std::uint32_t timeout_ms) {
    const std::int64_t deadline_us = esp_timer_get_time() + (std::int64_t) timeout_ms * 1000;

    while (!this->booted_seen) {
        if (esp_timer_get_time() >= deadline_us) return false;

        ulTaskNotifyTake(pdTRUE, ticks_until(deadline_us));
        this->drain_notices();
        this->drain_commands(true);
    }

    return true;
}

bool Ag32Manager::hello_request(HelloInfo& hello) {
    if (!this->request(c5::CONTROL_HELLO, nullptr, 0U, QUERY_TIMEOUT_MS)) return false;

    if (this->reply.type != c5::CONTROL_ACK || this->reply.payload_bytes < HELLO_MIN_PAYLOAD_BYTES
        || this->reply.payload[0] != c5::CONTROL_HELLO) {
        ESP_LOGW(TAG,
                 "HELLO answered with type 0x%02X, %u payload bytes",
                 (unsigned) this->reply.type,
                 (unsigned) this->reply.payload_bytes);
        return false;
    }

    // HELLO result: version 0, boot_id 1, reset cause 5, state 6, epoch 7,
    // XCLK 9, cameras 13 (status, chip ID), bitstream hash 19, firmware 27.
    const std::uint8_t* const result = this->reply.payload + 1U;
    const std::size_t         result_bytes = this->reply.payload_bytes - 1U;

    hello = HelloInfo {};
    hello.valid = true;
    hello.uart_version = result[0];
    hello.boot_id = read_le32(result + 1U);
    hello.reset_cause = result[5];
    hello.capture_state = result[6];
    hello.capture_epoch = read_le16(result + 7U);
    hello.xclk_hz = read_le32(result + 9U);
    for (std::size_t camera = 0U; camera < 3U; camera++) {
        hello.camera_status[camera] = result[13U + camera * 2U];
        hello.camera_chip_id[camera] = result[14U + camera * 2U];
    }
    std::memcpy(hello.bitstream, result + 19U, sizeof(hello.bitstream));

    std::size_t length = result[27];

    if (length > result_bytes - 28U) length = result_bytes - 28U;
    if (length > sizeof(hello.version) - 1U) length = sizeof(hello.version) - 1U;
    std::memcpy(hello.version, result + 28U, length);
    hello.version[length] = '\0';
    return true;
}

bool Ag32Manager::send_log_level() {
    // The UART0 mirror stays off: the AG32 lines reach the log ring over UART1.
    const std::uint8_t level[2] = { this->log_level, 0U };

    if (!this->request(c5::CONTROL_SET_LOG_LEVEL, level, sizeof(level), QUERY_TIMEOUT_MS)) return false;
    return this->reply.type == c5::CONTROL_ACK;
}

bool Ag32Manager::push_profile() {
    const std::size_t count = this->store->load_capture(this->profile);

    if (count == 0U) {
        ESP_LOGI(TAG, "no saved capture profile, the AG32 keeps its defaults");
        return true;
    }

    // Global entries first: XCLK and the LED settings come before the cameras.
    static constexpr std::uint8_t TARGETS[] = { GLOBAL_TARGET, 0U, 1U, 2U };
    std::size_t                   applied = 0U;

    for (const std::uint8_t target : TARGETS) {
        std::size_t index = 0U;

        while (index < count) {
            std::size_t entries = 0U;

            for (; index < count && entries < MAX_UART_ENTRIES; index++) {
                const c5::CaptureEntry& entry = this->profile[index];

                if (entry.target != target) continue;

                std::uint8_t* const encoded = this->payload + 2U + entries * ENTRY_BYTES;

                encoded[0] = entry.param;
                encoded[1] = entry.target;
                write_le32(encoded + 2U, (std::uint32_t) entry.value);
                entries++;
            }

            if (entries == 0U) break;

            this->payload[0] = CONFIGURE_SET;
            this->payload[1] = (std::uint8_t) entries;

            if (!this->request(c5::CONTROL_CONFIGURE_CAPTURE, this->payload, 2U + entries * ENTRY_BYTES, CONFIGURE_TIMEOUT_MS))
                return false;

            // A profile the AG32 refuses (saved by older firmware, say) is
            // reported but does not block capture: the AG32 keeps its defaults
            // for that target.
            if (this->reply.type == c5::CONTROL_ACK) {
                applied += entries;
            } else {
                ESP_LOGE(TAG,
                         "capture profile for target %02X refused: type 0x%02X, reason %u, detail %u",
                         (unsigned) target,
                         (unsigned) this->reply.type,
                         this->reply.payload_bytes >= 3U ? (unsigned) this->reply.payload[1] : 0U,
                         this->reply.payload_bytes >= 3U ? (unsigned) this->reply.payload[2] : 0U);
            }
        }
    }

    ESP_LOGI(TAG, "capture profile: %u of %u entries applied", (unsigned) applied, (unsigned) count);
    return true;
}

void Ag32Manager::announce_reboot() {
    if (this->server == nullptr || !this->server->connected()) return;

    const HelloInfo hello = this->hello();
    std::uint8_t    data[5];

    write_le32(data, hello.boot_id);
    data[4] = hello.reset_cause;
    this->server->send_event(c5::EVENT_AG32_REBOOTED, data, sizeof(data));
}

void Ag32Manager::poll_status() {
    if (!this->request(c5::CONTROL_STATUS, nullptr, 0U, QUERY_TIMEOUT_MS)) {
        this->missed_polls++;
        ESP_LOGW(TAG, "STATUS unanswered (%u in a row)", (unsigned) this->missed_polls);

        if (this->missed_polls >= MISSED_POLLS_LIMIT) {
            ESP_LOGE(TAG, "the AG32 stopped answering, resetting it");
            if (this->bring_up(true)) this->announce_reboot();
        }
        return;
    }

    this->missed_polls = 0U;

    if (this->reply.type != c5::CONTROL_ACK || this->reply.payload_bytes < STATUS_PAYLOAD_BYTES
        || this->reply.payload[0] != c5::CONTROL_STATUS) {
        ESP_LOGW(TAG,
                 "STATUS answered with type 0x%02X, %u payload bytes",
                 (unsigned) this->reply.type,
                 (unsigned) this->reply.payload_bytes);
        return;
    }

    const std::uint8_t* const result = this->reply.payload + 1U;
    const std::uint8_t        state = result[0];
    const std::uint16_t       epoch = read_le16(result + 1U);

    portENTER_CRITICAL(&this->lock);
    std::memcpy(this->status_result, result, AG32_STATUS_BYTES);
    this->status_valid = true;
    this->state = state;
    this->epoch = epoch;
    portEXIT_CRITICAL(&this->lock);

    // Covers a fault whose EVENT was lost.
    if (state == CAPTURE_FAULT) this->capture_fault_seen(epoch);

    this->stop_unwanted_capture();
}

void Ag32Manager::stop_unwanted_capture() {
    std::uint8_t  state = CAPTURE_STOPPED;
    std::uint16_t epoch = 0U;

    this->capture_state(state, epoch);

    // Capture runs for a connected PC that started it, and for nobody else: the
    // IR LEDs and the SPI link would work for nothing. A latched FAULT is
    // already stopped, and STOP cannot clear it (only RESTART can, which the
    // next START becomes), so it is left alone.
    const bool active = state == CAPTURE_STARTING || state == CAPTURE_RUNNING;
    const bool wanted = this->server != nullptr && this->server->connected() && this->capture_wanted;

    if (!active || wanted) {
        this->unwanted_logged = false;
        return;
    }

    // Logged once per episode; the STOP is repeated on every poll until the
    // AG32 reports STOPPED.
    if (!this->unwanted_logged) {
        ESP_LOGW(TAG, "capture state %u with no PC wanting it, stopping capture", (unsigned) state);
        this->unwanted_logged = true;
    }

    std::uint8_t reason = c5::REASON_OK;
    std::uint8_t detail = 0xFFU;

    if (!this->capture_command(c5::CONTROL_STOP_CAPTURE, epoch, reason, detail))
        ESP_LOGD(TAG, "STOP_CAPTURE failed: reason %u, detail %u", (unsigned) reason, (unsigned) detail);
}

void Ag32Manager::capture_fault_seen(std::uint16_t faulted_epoch) {
    std::uint8_t  state = CAPTURE_STOPPED;
    std::uint16_t epoch = 0U;

    this->capture_state(state, epoch);

    // Without a streaming PC the fault stays latched until the next START.
    // A fault of an older epoch was already handled by a RESTART.
    if (!this->capture_wanted || faulted_epoch != epoch) return;

    // Within the back-off the next STATUS poll comes back here.
    const std::int64_t now_us = esp_timer_get_time();

    if (this->last_restart_us != 0 && now_us - this->last_restart_us < RESTART_BACKOFF_US) return;

    const std::uint8_t cause = this->fault_cause_epoch == faulted_epoch ? this->fault_cause : CAPTURE_FAULT_UNKNOWN;

    this->totals.capture_faults++;

    // The records did not leave in time, because Wi-Fi or a flash write held them
    // up. The cameras and the AG32 are fine, setup mode could not help, and it
    // would take the device away from the PC, so this never counts as a loop.
    if (cause != CAPTURE_FAULT_QUEUE_OVERRUN) this->count_capture_fault((std::uint32_t) (now_us / 1000000));

    this->restart_capture();
}

void Ag32Manager::count_capture_fault(std::uint32_t now_s) {
    const std::size_t window = sizeof(this->fault_times_s) / sizeof(this->fault_times_s[0]);

    this->fault_times_s[this->fault_index % window] = now_s;
    this->fault_index++;

    // The oldest of the last five faults is the next slot to be overwritten.
    if (this->fault_index >= window && now_s - this->fault_times_s[this->fault_index % window] < FAULT_WINDOW_S) {
        ESP_LOGE(TAG, "%u capture faults within %u s", (unsigned) window, (unsigned) FAULT_WINDOW_S);
        if (this->record_fault != nullptr) this->record_fault(FAULT_CAPTURE_LOOP);
    }
}

void Ag32Manager::restart_capture() {
    std::uint16_t epoch = 0U;
    std::uint8_t  reason = c5::REASON_OK;
    std::uint8_t  detail = 0xFFU;

    this->last_restart_us = esp_timer_get_time();

    if (!this->capture_command(c5::CONTROL_RESTART_CAPTURE, epoch, reason, detail)) {
        ESP_LOGW(TAG, "RESTART_CAPTURE after a fault failed: reason %u, detail %u", (unsigned) reason, (unsigned) detail);
        return;
    }

    this->totals.capture_restarts++;
    ESP_LOGI(TAG, "capture restarted after a fault, epoch %u", (unsigned) epoch);

    // The PC did not ask for this epoch, so it learns it from an EVENT.
    std::uint8_t data[3] = { CAPTURE_RUNNING, 0U, 0U };

    write_le16(data + 1U, epoch);
    this->send_event(c5::EVENT_CAPTURE_STATE, data, sizeof(data));
    this->epoch_started(epoch);
}

bool Ag32Manager::capture_command(std::uint8_t type, std::uint16_t& epoch, std::uint8_t& reason, std::uint8_t& detail) {
    // STOP is answered once the FPGA acknowledges it; START and RESTART wait for
    // the cameras to arm.
    const std::uint32_t timeout_ms = type == c5::CONTROL_STOP_CAPTURE ? QUERY_TIMEOUT_MS : CAPTURE_TIMEOUT_MS;

    reason = c5::REASON_OK;
    detail = 0xFFU;

    if (!this->request(type, nullptr, 0U, timeout_ms)) {
        reason = c5::REASON_TIMEOUT;
        return false;
    }

    if (type != c5::CONTROL_STOP_CAPTURE && this->reply.type == c5::CONTROL_EPOCH_STARTED && this->reply.payload_bytes >= 3U) {
        epoch = read_le16(this->reply.payload + 1U);
        this->set_capture(CAPTURE_RUNNING, epoch);
        return true;
    }

    if (type == c5::CONTROL_STOP_CAPTURE && this->reply.type == c5::CONTROL_ACK) {
        std::uint8_t  state = CAPTURE_STOPPED;
        std::uint16_t current = 0U;

        this->capture_state(state, current);
        this->set_capture(CAPTURE_STOPPED, current);
        epoch = current;
        return true;
    }

    if (this->reply.type == c5::CONTROL_NACK && this->reply.payload_bytes >= 3U) {
        reason = this->reply.payload[1];
        detail = this->reply.payload[2];
        return false;
    }

    reason = c5::REASON_FAILED;
    return false;
}

void Ag32Manager::configure(const Command& command, c5::CommandResult& result) {
    if (command.body_bytes < 2U) {
        result = c5::CommandResult::nack(c5::REASON_INVALID_PARAM, 0xFFU, "malformed configure body");
        return;
    }

    // The AG32 has no persistent settings; the C5 saves for it.
    if (command.body[0] == CONFIGURE_SAVE) {
        this->save_profile(command.body + 2U, command.body_bytes - 2U, command.body[1], result);
        return;
    }

    // The configure body is the UART payload as it is.
    if (!this->request(c5::CONTROL_CONFIGURE_CAPTURE, command.body, command.body_bytes, CONFIGURE_TIMEOUT_MS)) {
        result = c5::CommandResult::nack(c5::REASON_TIMEOUT, 0xFFU, reason_text(c5::REASON_TIMEOUT));
        return;
    }

    if (this->reply.type == c5::CONTROL_ACK && this->reply.payload_bytes >= 1U
        && this->reply.payload[0] == c5::CONTROL_CONFIGURE_CAPTURE) {
        // ACK [request_type, op, count, entries]: the result is everything after
        // the request type.
        result = c5::CommandResult {};
        result.result_bytes = this->reply.payload_bytes - 1U;
        std::memcpy(result.result, this->reply.payload + 1U, result.result_bytes);
        return;
    }

    if (this->reply.type == c5::CONTROL_NACK && this->reply.payload_bytes >= 3U) {
        result = c5::CommandResult::nack(this->reply.payload[1], this->reply.payload[2], reason_text(this->reply.payload[1]));
        return;
    }

    result = c5::CommandResult::nack(c5::REASON_FAILED, 0xFFU, "unexpected AG32 reply");
}

namespace {

bool is_roi_param(std::uint8_t param) {
    return param >= PARAM_ROI_SCALE && param <= PARAM_ROI_Y;
}

// Whether a SAVE entry names this saved value.
bool entry_names(const std::uint8_t* named, const c5::CaptureEntry& value) {
    if (named[1] != value.target) return false;

    return named[0] == WILDCARD || named[0] == value.param || (is_roi_param(named[0]) && is_roi_param(value.param));
}

} // namespace

void Ag32Manager::save_profile(const std::uint8_t* entries,
                               std::size_t         entries_bytes,
                               std::size_t         count,
                               c5::CommandResult&  result) {
    // Anything wrong with the form is refused before the AG32 is asked.
    if (entries_bytes != count * ENTRY_BYTES) {
        // Numeric entries have 6 bytes, so the first string entry is the offender.
        std::size_t index = 0U;

        while (index < count && entries_bytes >= (index + 1U) * ENTRY_BYTES
               && entries[index * ENTRY_BYTES + 1U] != STRING_TARGET) {
            index++;
        }
        result = c5::CommandResult::nack(c5::REASON_INVALID_PARAM, (std::uint8_t) index, "SAVE takes numeric entries");
        return;
    }

    // Reads every parameter of the global target and the three cameras and
    // keeps the ones that are settings.
    static constexpr std::uint8_t TARGETS[] = { GLOBAL_TARGET, 0U, 1U, 2U };
    std::size_t                   values = 0U;

    for (const std::uint8_t target : TARGETS) {
        const std::uint8_t get[2U + ENTRY_BYTES] = { CONFIGURE_GET, 1U, WILDCARD, target, 0U, 0U, 0U, 0U };

        if (!this->request(c5::CONTROL_CONFIGURE_CAPTURE, get, sizeof(get), CONFIGURE_TIMEOUT_MS)) {
            result = c5::CommandResult::nack(c5::REASON_TIMEOUT, 0xFFU, reason_text(c5::REASON_TIMEOUT));
            return;
        }

        if (this->reply.type == c5::CONTROL_NACK && this->reply.payload_bytes >= 3U) {
            result = c5::CommandResult::nack(this->reply.payload[1], 0xFFU, reason_text(this->reply.payload[1]));
            return;
        }

        if (this->reply.type != c5::CONTROL_ACK || this->reply.payload_bytes < 3U) {
            result = c5::CommandResult::nack(c5::REASON_FAILED, 0xFFU, "unexpected AG32 reply");
            return;
        }

        // ACK [request_type, op, count, entries].
        const std::size_t entries = this->reply.payload[2];

        for (std::size_t index = 0U; index < entries; index++) {
            const std::size_t offset = 3U + index * ENTRY_BYTES;

            if (offset + ENTRY_BYTES > this->reply.payload_bytes) break;

            const std::uint8_t* const entry = this->reply.payload + offset;

            if (entry[0] == 0U || entry[0] >= FIRST_UNSAVED_PARAM) continue;
            if (values == c5::MAX_CAPTURE_ENTRIES) break;

            this->in_effect[values].param = entry[0];
            this->in_effect[values].target = entry[1];
            this->in_effect[values].value = (std::int32_t) read_le32(entry + 2U);
            values++;
        }
    }

    // Every entry must name a target or one of the saved values, or nothing is
    // saved. The first bad entry is the offender, in request order.
    for (std::size_t index = 0U; index < count; index++) {
        const std::uint8_t* const named = entries + index * ENTRY_BYTES;
        const auto                end = this->in_effect + values;
        const bool                valid = named[0] == WILDCARD
            ? named[1] == GLOBAL_TARGET || named[1] < CAMERA_TARGETS
            : std::any_of(this->in_effect, end, [named](const c5::CaptureEntry& value) {
                  return value.param == named[0] && value.target == named[1];
              });

        if (!valid) {
            result = c5::CommandResult::nack(c5::REASON_INVALID_PARAM, (std::uint8_t) index, "not a saved parameter");
            return;
        }
    }

    // Without entries the values in effect replace the profile. With entries
    // they go over what is stored; a target never saved stays at the AG32's
    // factory defaults, which it boots with.
    std::size_t saved = 0U;

    if (count == 0U) {
        std::copy(this->in_effect, this->in_effect + values, this->profile);
        saved = values;
    } else {
        saved = this->store->load_capture(this->profile);

        for (std::size_t value = 0U; value < values; value++) {
            const c5::CaptureEntry& current = this->in_effect[value];
            bool                    named = false;

            for (std::size_t index = 0U; index < count && !named; index++) {
                named = entry_names(entries + index * ENTRY_BYTES, current);
            }
            if (!named) continue;

            const auto end = this->profile + saved;
            const auto stored = std::find_if(this->profile, end, [&current](const c5::CaptureEntry& entry) {
                return entry.param == current.param && entry.target == current.target;
            });

            if (stored != end) {
                *stored = current;
            } else if (saved < c5::MAX_CAPTURE_ENTRIES) {
                this->profile[saved++] = current;
            }
        }
    }

    if (!this->store->save_capture(this->profile, saved)) {
        result = c5::CommandResult::nack(c5::REASON_FAILED, 0xFFU, "cannot write the flash");
        return;
    }
    ESP_LOGI(TAG, "capture profile saved: %u entries", (unsigned) saved);

    result = c5::CommandResult {};
    result.result[0] = CONFIGURE_SAVE;
    result.result[1] = 0U;
    result.result_bytes = 2U;
}

void Ag32Manager::epoch_started(std::uint16_t epoch) {
    this->connection_epochs++;

    if (this->connection_encrypted && this->connection_epochs >= MAX_CONNECTION_EPOCHS && this->server != nullptr) {
        ESP_LOGW(TAG,
                 "encrypted connection reached %u epochs (last %u), ending it",
                 (unsigned) this->connection_epochs,
                 (unsigned) epoch);
        this->server->end_connection("capture epochs exhausted");
    }
}

void Ag32Manager::set_capture(std::uint8_t state, std::uint16_t epoch) {
    portENTER_CRITICAL(&this->lock);
    this->state = state;
    this->epoch = epoch;
    portEXIT_CRITICAL(&this->lock);
}

void Ag32Manager::send_event(std::uint8_t event, const std::uint8_t* data, std::size_t bytes) {
    if (this->server != nullptr && this->server->connected()) this->server->send_event(event, data, bytes);
}

bool Ag32Manager::request(std::uint8_t type, const std::uint8_t* payload, std::size_t bytes, std::uint32_t timeout_ms) {
    return this->link.request(type, payload, bytes, timeout_ms, this->reply);
}

} // namespace app

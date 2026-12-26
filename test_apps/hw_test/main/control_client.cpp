#include "control_client.hpp"

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <cstddef>
#include <cstdio>

namespace hw_test {

namespace {

// The control task wakes every tick to follow the capture request quickly and
// sends HELLO or STATUS every fifth tick (500 ms). START waits for the cameras to
// arm, which the AG32 bounds at 500 ms, so capture commands wait longer.
constexpr std::uint32_t TICK_MS = 100U;
constexpr std::uint32_t QUERY_TICKS = 5U;
constexpr std::uint32_t QUERY_TIMEOUT_MS = 100U;
constexpr std::uint32_t COMMAND_TIMEOUT_MS = 1000U;
constexpr std::uint32_t CONFIGURE_TIMEOUT_MS = 250U;
constexpr std::uint32_t COMMAND_BACKOFF_MS = 1000U;

// UART v2: request type, then the STATUS result (protocol/uart/CONTROL_UART.md):
// capture state at 1, epoch at 2, records sent at 4, camera status at 40.
constexpr std::size_t  STATUS_PAYLOAD_BYTES = 1U + 46U;
constexpr std::size_t  HELLO_PAYLOAD_MIN_BYTES = 1U + 28U;
constexpr std::uint8_t STATE_STARTING = 1U;
constexpr std::uint8_t STATE_RUNNING = 2U;

// Replies are printed in full a few times; later only failures are printed.
constexpr std::uint32_t REPLY_REPORTS = 4U;

std::uint16_t read_le16(const std::uint8_t* source) {
    return (std::uint16_t) (source[0] | (source[1] << 8U));
}

std::uint32_t read_le32(const std::uint8_t* source) {
    return (std::uint32_t) source[0] | ((std::uint32_t) source[1] << 8U) | ((std::uint32_t) source[2] << 16U)
           | ((std::uint32_t) source[3] << 24U);
}

// AG32 log lines and events, printed as they arrive.
void print_unsolicited(const c5::ControlFrame& frame) {
    if (frame.type == c5::CONTROL_LOG && frame.payload_bytes >= 7U) {
        static const char* const LEVELS[] = { "E", "W", "I", "D" };
        const unsigned           dropped = read_le16(frame.payload + 1U);

        std::printf("AG32 %s %u: %.*s%s\n",
                    frame.payload[0] < 4U ? LEVELS[frame.payload[0]] : "?",
                    (unsigned) read_le32(frame.payload + 3U),
                    (int) (frame.payload_bytes - 7U),
                    (const char*) frame.payload + 7U,
                    dropped != 0U ? " (lines dropped before)" : "");
        return;
    }

    if (frame.type == c5::CONTROL_EVENT && frame.payload_bytes >= 1U) {
        std::printf("AG32 event %u:", (unsigned) frame.payload[0]);
        for (std::size_t index = 1U; index < frame.payload_bytes; index++) std::printf(" %02X", (unsigned) frame.payload[index]);
        std::printf("\n");
    }
}

} // namespace

void ControlClient::start() {
    this->link.set_unsolicited_handler(print_unsolicited);
    this->link.start();
}

bool ControlClient::request_configure(const std::uint8_t* payload, std::size_t bytes, ConfigureDone done, void* context) {
    if (bytes > c5::CONTROL_MAX_PAYLOAD_BYTES) return false;

    portENTER_CRITICAL(&this->configure_lock);
    const bool free = !this->configure_pending;
    if (free) {
        this->configure_pending = true;
        this->configure_bytes = bytes;
        for (std::size_t index = 0U; index < bytes; index++) this->configure_payload[index] = payload[index];
        this->configure_done = done;
        this->configure_context = context;
    }
    portEXIT_CRITICAL(&this->configure_lock);

    return free;
}

void ControlClient::run_configure() {
    if (!this->configure_pending) return;

    c5::ControlFrame request;
    c5::ControlFrame reply;

    request.type = c5::CONTROL_CONFIGURE_CAPTURE;
    request.payload_bytes = (std::uint16_t) this->configure_bytes;
    for (std::size_t index = 0U; index < this->configure_bytes; index++) request.payload[index] = this->configure_payload[index];

    const bool answered = this->link.exchange(request, CONFIGURE_TIMEOUT_MS, reply);

    if (this->configure_done != nullptr) this->configure_done(answered ? &reply : nullptr, this->configure_context);

    portENTER_CRITICAL(&this->configure_lock);
    this->configure_pending = false;
    portEXIT_CRITICAL(&this->configure_lock);
}

void ControlClient::run(bool (*capture_wanted)()) {
    std::uint32_t tick = 0U;

    while (true) {
        // Waiting on the UART instead of sleeping prints AG32 log lines as they come.
        this->link.drain(TICK_MS);
        tick++;

        this->run_configure();

        const bool wanted = capture_wanted();

        if (wanted && !this->totals.capturing) {
            if (this->command(c5::CONTROL_START_CAPTURE)) {
                this->totals.capturing = true;
                this->totals.starts++;
            } else {
                // Refused or unanswered: try again after the back-off.
                this->totals.refused++;
                vTaskDelay(pdMS_TO_TICKS(COMMAND_BACKOFF_MS));
            }

            continue;
        }

        if (!wanted && this->totals.capturing) {
            // Stop tracking the capture even if the STOP fails: the AG32 stops on
            // its own when READY stays low, and a later START restarts it cleanly.
            this->command(c5::CONTROL_STOP_CAPTURE);
            this->totals.capturing = false;
            continue;
        }

        if (tick % QUERY_TICKS != 0U) continue;

        bool active = false;

        if (!this->query((tick / QUERY_TICKS) % 2U == 0U ? c5::CONTROL_HELLO : c5::CONTROL_STATUS, active)) continue;

        // The service left RUNNING by itself (FAULT): a RESTART starts a new epoch.
        if (this->totals.capturing && !active) {
            std::printf("control: the AG32 capture is inactive, sending RESTART_CAPTURE\n");
            if (this->command(c5::CONTROL_RESTART_CAPTURE)) this->totals.restarts++;
        }
    }
}

bool ControlClient::query(std::uint8_t type, bool& capture_active) {
    c5::ControlFrame reply;

    if (!this->exchange(type, QUERY_TIMEOUT_MS, reply)) return false;

    const std::size_t expected_bytes = type == c5::CONTROL_HELLO ? HELLO_PAYLOAD_MIN_BYTES : STATUS_PAYLOAD_BYTES;

    if (reply.type != c5::CONTROL_ACK || reply.payload_bytes < expected_bytes || reply.payload[0] != type) {
        std::printf("control: %s answered with type 0x%02X, %u payload bytes\n",
                    type == c5::CONTROL_HELLO ? "HELLO" : "STATUS",
                    (unsigned) reply.type,
                    (unsigned) reply.payload_bytes);
        return false;
    }

    if (type == c5::CONTROL_HELLO) {
        // HELLO result after the request type: version 1, boot_id 2, reset cause 6,
        // state 7, epoch 8, XCLK 10, cameras 14 (status, chip ID), bitstream hash 20,
        // firmware version 28.
        const std::uint8_t* result = reply.payload;
        capture_active = result[7] == STATE_STARTING || result[7] == STATE_RUNNING;
        if (this->reports < REPLY_REPORTS) {
            this->reports++;
            std::printf("control: HELLO v%u, boot %08X, reset %u, state %u, epoch %u, XCLK %u Hz, cameras %02X/%02X "
                        "%02X/%02X %02X/%02X, bitstream %02X%02X%02X%02X, firmware %.*s\n",
                        (unsigned) result[1],
                        (unsigned) read_le32(result + 2U),
                        (unsigned) result[6],
                        (unsigned) result[7],
                        (unsigned) read_le16(result + 8U),
                        (unsigned) read_le32(result + 10U),
                        (unsigned) result[14],
                        (unsigned) result[15],
                        (unsigned) result[16],
                        (unsigned) result[17],
                        (unsigned) result[18],
                        (unsigned) result[19],
                        (unsigned) result[20],
                        (unsigned) result[21],
                        (unsigned) result[22],
                        (unsigned) result[23],
                        (int) result[28],
                        (const char*) result + 29U);
        }
        return true;
    }

    this->totals.last_records_sent = read_le32(reply.payload + 4U);
    capture_active = reply.payload[1] == STATE_STARTING || reply.payload[1] == STATE_RUNNING;

    if (this->reports < REPLY_REPORTS) {
        this->reports++;
        std::printf("control: STATUS ACK, state %u, epoch %u, records sent %u, cameras %02X %02X %02X, round trip %u us\n",
                    (unsigned) reply.payload[1],
                    (unsigned) read_le16(reply.payload + 2U),
                    (unsigned) this->totals.last_records_sent,
                    (unsigned) reply.payload[40],
                    (unsigned) reply.payload[41],
                    (unsigned) reply.payload[42],
                    (unsigned) this->link.counters().round_trip_us);
    }

    return true;
}

bool ControlClient::command(std::uint8_t type) {
    const char* const name = type == c5::CONTROL_START_CAPTURE  ? "START_CAPTURE"
                             : type == c5::CONTROL_STOP_CAPTURE ? "STOP_CAPTURE"
                                                                : "RESTART_CAPTURE";

    // START and RESTART succeed with EPOCH_STARTED once the cameras are armed,
    // STOP with ACK once the FPGA acknowledged it. The AG32 defers the reply until
    // then and ignores a retransmission meanwhile, then replays its answer.
    const std::uint8_t expected = type == c5::CONTROL_STOP_CAPTURE ? c5::CONTROL_ACK : c5::CONTROL_EPOCH_STARTED;
    c5::ControlFrame   reply;

    if (!this->exchange(type, COMMAND_TIMEOUT_MS, reply)) {
        std::printf("control: %s got no reply\n", name);
        return false;
    }

    if (reply.type != expected) {
        std::printf("control: %s answered with type 0x%02X, reason %u, detail %u (NACK 0x81: refused or faulted)\n",
                    name,
                    (unsigned) reply.type,
                    reply.payload_bytes >= 3U ? (unsigned) reply.payload[1] : 0U,
                    reply.payload_bytes >= 3U ? (unsigned) reply.payload[2] : 0U);
        return false;
    }

    if (expected == c5::CONTROL_EPOCH_STARTED && reply.payload_bytes >= 3U)
        this->totals.capture_epoch = read_le16(reply.payload + 1U);

    std::printf("control: %s done in %u us%s",
                name,
                (unsigned) this->link.counters().round_trip_us,
                expected == c5::CONTROL_EPOCH_STARTED ? ", epoch " : "\n");
    if (expected == c5::CONTROL_EPOCH_STARTED) std::printf("%u\n", (unsigned) this->totals.capture_epoch);

    return true;
}

bool ControlClient::exchange(std::uint8_t type, std::uint32_t timeout_ms, c5::ControlFrame& reply) {
    c5::ControlFrame request;

    request.type = type;
    return this->link.exchange(request, timeout_ms, reply);
}

} // namespace hw_test

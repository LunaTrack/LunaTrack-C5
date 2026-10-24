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
constexpr std::uint32_t COMMAND_BACKOFF_MS = 1000U;

constexpr std::size_t STATUS_PAYLOAD_BYTES = 8U;

// Replies are printed in full a few times; later only failures are printed.
constexpr std::uint32_t REPLY_REPORTS = 4U;

std::uint16_t read_le16(const std::uint8_t* source) {
    return (std::uint16_t) (source[0] | (source[1] << 8U));
}

std::uint32_t read_le32(const std::uint8_t* source) {
    return (std::uint32_t) source[0] | ((std::uint32_t) source[1] << 8U) | ((std::uint32_t) source[2] << 16U)
           | ((std::uint32_t) source[3] << 24U);
}

} // namespace

void ControlClient::start() {
    this->link.start();
}

void ControlClient::run(bool (*capture_wanted)()) {
    std::uint32_t tick = 0U;

    while (true) {
        vTaskDelay(pdMS_TO_TICKS(TICK_MS));
        tick++;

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

    if (reply.type != c5::CONTROL_ACK || reply.payload_bytes != STATUS_PAYLOAD_BYTES) {
        std::printf("control: %s answered with type 0x%02X, %u payload bytes\n",
                    type == c5::CONTROL_HELLO ? "HELLO" : "STATUS",
                    (unsigned) reply.type,
                    (unsigned) reply.payload_bytes);
        return false;
    }

    this->totals.last_records_sent = read_le32(reply.payload + 2U);
    capture_active = reply.payload[6] != 0U;

    if (this->reports < REPLY_REPORTS) {
        this->reports++;
        std::printf("control: %s ACK, epoch %u, records sent %u, capture active %u, ready %u, round trip %u us\n",
                    type == c5::CONTROL_HELLO ? "HELLO" : "STATUS",
                    (unsigned) read_le16(reply.payload),
                    (unsigned) this->totals.last_records_sent,
                    (unsigned) reply.payload[6],
                    (unsigned) reply.payload[7],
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
        std::printf("control: %s answered with type 0x%02X (NACK 0x81: refused or the capture faulted)\n",
                    name,
                    (unsigned) reply.type);
        return false;
    }

    if (expected == c5::CONTROL_EPOCH_STARTED && reply.payload_bytes >= 2U) this->totals.capture_epoch = read_le16(reply.payload);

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

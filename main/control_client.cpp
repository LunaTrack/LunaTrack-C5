#include "control_client.hpp"

#include <cstdio>
#include <cstring>

#include <driver/uart.h>
#include <esp_err.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "board_pins.hpp"

namespace hw_test {

namespace {

constexpr uart_port_t CONTROL_UART = UART_NUM_1;
constexpr int         CONTROL_BAUD = 921600;
constexpr int         RX_BUFFER_BYTES = 1024;

// The control task wakes every tick to follow the capture request quickly and
// sends HELLO or STATUS every fifth tick (500 ms). START waits for the cameras to
// arm, which the AG32 bounds at 500 ms, so capture commands wait longer.
constexpr std::uint32_t TICK_MS = 100U;
constexpr std::uint32_t QUERY_TICKS = 5U;
constexpr std::uint32_t QUERY_TIMEOUT_MS = 100U;
constexpr std::uint32_t COMMAND_TIMEOUT_MS = 1000U;
constexpr std::uint32_t COMMAND_BACKOFF_MS = 1000U;

constexpr std::uint8_t CONTROL_VERSION = 1U;
constexpr std::uint8_t TYPE_HELLO = 0x01U;
constexpr std::uint8_t TYPE_STATUS = 0x02U;
constexpr std::uint8_t TYPE_START = 0x04U;
constexpr std::uint8_t TYPE_STOP = 0x05U;
constexpr std::uint8_t TYPE_RESTART = 0x06U;
constexpr std::uint8_t TYPE_ACK = 0x80U;
constexpr std::uint8_t TYPE_EPOCH_STARTED = 0x82U;

// version, type, transaction (2), payload length (2), payload, CRC-16 (2).
constexpr std::size_t HEADER_BYTES = 6U;
constexpr std::size_t CRC_BYTES = 2U;
constexpr std::size_t STATUS_PAYLOAD_BYTES = 8U;
constexpr std::size_t FRAME_CAPACITY = 80U;

// Replies are printed in full a few times; later only failures are printed.
constexpr std::uint32_t REPLY_REPORTS = 4U;

std::uint16_t read_le16(const std::uint8_t* source) {
    return (std::uint16_t) (source[0] | (source[1] << 8U));
}

std::uint32_t read_le32(const std::uint8_t* source) {
    return (std::uint32_t) source[0] | ((std::uint32_t) source[1] << 8U) | ((std::uint32_t) source[2] << 16U)
           | ((std::uint32_t) source[3] << 24U);
}

// CRC-16/CCITT-FALSE: polynomial 0x1021, initial 0xFFFF, no reflection, no final XOR.
std::uint16_t crc16_ccitt(const std::uint8_t* data, std::size_t bytes) {
    std::uint16_t crc = 0xFFFFU;

    for (std::size_t index = 0U; index < bytes; index++) {
        crc ^= (std::uint16_t) (data[index] << 8U);

        for (int bit = 0; bit < 8; bit++)
            crc = (crc & 0x8000U) != 0U ? (std::uint16_t) ((crc << 1U) ^ 0x1021U) : (std::uint16_t) (crc << 1U);
    }

    return crc;
}

// COBS without the 0x00 terminator. Returns the encoded length.
std::size_t cobs_encode(const std::uint8_t* input, std::size_t bytes, std::uint8_t* output) {
    std::size_t  code_index = 0U;
    std::size_t  write_index = 1U;
    std::uint8_t code = 1U;

    for (std::size_t index = 0U; index < bytes; index++) {
        if (input[index] == 0U) {
            output[code_index] = code;
            code_index = write_index++;
            code = 1U;
        } else {
            output[write_index++] = input[index];
            code++;

            if (code == 0xFFU) {
                output[code_index] = code;
                code_index = write_index++;
                code = 1U;
            }
        }
    }

    output[code_index] = code;
    return write_index;
}

// Returns the decoded length, or 0 for a malformed frame.
std::size_t cobs_decode(const std::uint8_t* input, std::size_t bytes, std::uint8_t* output, std::size_t capacity) {
    std::size_t read_index = 0U;
    std::size_t write_index = 0U;

    while (read_index < bytes) {
        const std::uint8_t code = input[read_index++];

        if (code == 0U || read_index + code - 1U > bytes) return 0U;

        for (std::uint8_t step = 1U; step < code; step++) {
            if (write_index >= capacity) return 0U;
            output[write_index++] = input[read_index++];
        }

        if (code != 0xFFU && read_index < bytes) {
            if (write_index >= capacity) return 0U;
            output[write_index++] = 0U;
        }
    }

    return write_index;
}

} // namespace

void ControlClient::start() {
    uart_config_t config = {};

    config.baud_rate = CONTROL_BAUD;
    config.data_bits = UART_DATA_8_BITS;
    config.parity = UART_PARITY_DISABLE;
    config.stop_bits = UART_STOP_BITS_1;
    config.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
    config.source_clk = UART_SCLK_DEFAULT;

    ESP_ERROR_CHECK(uart_driver_install(CONTROL_UART, RX_BUFFER_BYTES, 0, 0, nullptr, 0));
    ESP_ERROR_CHECK(uart_param_config(CONTROL_UART, &config));
    ESP_ERROR_CHECK(uart_set_pin(CONTROL_UART, CONTROL_TX, CONTROL_RX, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
}

void ControlClient::run(bool (*capture_wanted)()) {
    std::uint32_t tick = 0U;

    while (true) {
        vTaskDelay(pdMS_TO_TICKS(TICK_MS));
        tick++;

        const bool wanted = capture_wanted();

        if (wanted && !this->totals.capturing) {
            if (this->command(TYPE_START)) {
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
            this->command(TYPE_STOP);
            this->totals.capturing = false;
            continue;
        }

        if (tick % QUERY_TICKS != 0U) continue;

        bool active = false;

        if (!this->query((tick / QUERY_TICKS) % 2U == 0U ? TYPE_HELLO : TYPE_STATUS, active)) continue;

        // The service left RUNNING by itself (FAULT): a RESTART starts a new epoch.
        if (this->totals.capturing && !active) {
            std::printf("control: the AG32 capture is inactive, sending RESTART_CAPTURE\n");
            if (this->command(TYPE_RESTART)) this->totals.restarts++;
        }
    }
}

bool ControlClient::query(std::uint8_t type, bool& capture_active) {
    Reply reply;

    if (!this->exchange(type, QUERY_TIMEOUT_MS, reply)) return false;

    if (reply.type != TYPE_ACK || reply.payload_bytes != STATUS_PAYLOAD_BYTES) {
        this->totals.bad_frames++;
        std::printf("control: %s answered with type 0x%02X, %u payload bytes\n",
                    type == TYPE_HELLO ? "HELLO" : "STATUS",
                    (unsigned) reply.type,
                    (unsigned) reply.payload_bytes);
        return false;
    }

    this->totals.last_records_sent = read_le32(reply.payload + 2U);
    capture_active = reply.payload[6] != 0U;

    if (this->reports < REPLY_REPORTS) {
        this->reports++;
        std::printf("control: %s ACK, epoch %u, records sent %u, capture active %u, ready %u, round trip %u us\n",
                    type == TYPE_HELLO ? "HELLO" : "STATUS",
                    (unsigned) read_le16(reply.payload),
                    (unsigned) this->totals.last_records_sent,
                    (unsigned) reply.payload[6],
                    (unsigned) reply.payload[7],
                    (unsigned) this->totals.round_trip_us);
    }

    return true;
}

bool ControlClient::command(std::uint8_t type) {
    const char* const name = type == TYPE_START ? "START_CAPTURE" : type == TYPE_STOP ? "STOP_CAPTURE" : "RESTART_CAPTURE";

    // START and RESTART succeed with EPOCH_STARTED once the cameras are armed,
    // STOP with ACK once the FPGA acknowledged it. The AG32 defers the reply until
    // then and ignores a retransmission meanwhile, then replays its answer.
    const std::uint8_t expected = type == TYPE_STOP ? TYPE_ACK : TYPE_EPOCH_STARTED;
    Reply              reply;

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

    if (expected == TYPE_EPOCH_STARTED && reply.payload_bytes >= 2U) this->totals.capture_epoch = read_le16(reply.payload);

    std::printf("control: %s done in %u us%s",
                name,
                (unsigned) this->totals.round_trip_us,
                expected == TYPE_EPOCH_STARTED ? ", epoch " : "\n");
    if (expected == TYPE_EPOCH_STARTED) std::printf("%u\n", (unsigned) this->totals.capture_epoch);

    return true;
}

bool ControlClient::exchange(std::uint8_t type, std::uint32_t timeout_ms, Reply& reply) {
    std::uint8_t decoded[FRAME_CAPACITY];
    std::uint8_t encoded[FRAME_CAPACITY + 2U];

    const std::uint16_t transaction = this->transaction++;

    decoded[0] = CONTROL_VERSION;
    decoded[1] = type;
    decoded[2] = (std::uint8_t) transaction;
    decoded[3] = (std::uint8_t) (transaction >> 8U);
    decoded[4] = 0U;
    decoded[5] = 0U;

    const std::uint16_t crc = crc16_ccitt(decoded, HEADER_BYTES);

    decoded[6] = (std::uint8_t) crc;
    decoded[7] = (std::uint8_t) (crc >> 8U);

    std::size_t encoded_bytes = cobs_encode(decoded, HEADER_BYTES + CRC_BYTES, encoded);

    encoded[encoded_bytes++] = 0U;

    // Drop stale bytes so the reply read below belongs to this request.
    uart_flush_input(CONTROL_UART);

    const std::int64_t start_us = esp_timer_get_time();

    uart_write_bytes(CONTROL_UART, encoded, encoded_bytes);
    this->totals.requests++;

    const std::size_t frame_bytes = this->read_frame(encoded, sizeof(encoded), timeout_ms);

    if (frame_bytes == 0U) {
        this->totals.timeouts++;
        std::printf("control: transaction %u timed out\n", (unsigned) transaction);
        return false;
    }

    const std::size_t reply_bytes = cobs_decode(encoded, frame_bytes, decoded, sizeof(decoded));
    const bool        sized
        = reply_bytes >= HEADER_BYTES + CRC_BYTES && reply_bytes == HEADER_BYTES + read_le16(decoded + 4) + CRC_BYTES;
    const bool crc_ok = sized && crc16_ccitt(decoded, reply_bytes - CRC_BYTES) == read_le16(decoded + reply_bytes - CRC_BYTES);
    const bool valid = crc_ok && decoded[0] == CONTROL_VERSION && read_le16(decoded + 2) == transaction
                       && read_le16(decoded + 4) <= sizeof(reply.payload);

    if (!valid) {
        this->totals.bad_frames++;
        std::printf("control: bad reply to transaction %u (%u encoded bytes, %u decoded, CRC %s):",
                    (unsigned) transaction,
                    (unsigned) frame_bytes,
                    (unsigned) reply_bytes,
                    crc_ok ? "ok" : "BAD");
        for (std::size_t index = 0U; index < reply_bytes; index++) std::printf(" %02X", (unsigned) decoded[index]);
        std::printf("\n");
        return false;
    }

    reply.type = decoded[1];
    reply.payload_bytes = read_le16(decoded + 4);
    std::memcpy(reply.payload, decoded + HEADER_BYTES, reply.payload_bytes);

    this->totals.replies++;
    this->totals.round_trip_us = (std::uint32_t) (esp_timer_get_time() - start_us);
    return true;
}

std::size_t ControlClient::read_frame(std::uint8_t* encoded, std::size_t capacity, std::uint32_t timeout_ms) {
    const std::int64_t deadline_us = esp_timer_get_time() + (std::int64_t) timeout_ms * 1000;
    std::size_t        length = 0U;

    while (esp_timer_get_time() < deadline_us) {
        std::uint8_t byte = 0U;

        if (uart_read_bytes(CONTROL_UART, &byte, 1U, pdMS_TO_TICKS(10)) != 1) continue;

        if (byte == 0U) {
            if (length > 0U) return length;
            continue;
        }

        if (length < capacity) encoded[length++] = byte;
    }

    return 0U;
}

} // namespace hw_test

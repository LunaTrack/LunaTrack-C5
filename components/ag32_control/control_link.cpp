#include "control_link.hpp"

#include <driver/uart.h>
#include <esp_err.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>

#include <cstdio>

#include "board_pins.hpp"

namespace c5 {

namespace {

constexpr uart_port_t CONTROL_UART = UART_NUM_1;
constexpr int         CONTROL_BAUD = 921600;
constexpr int         RX_BUFFER_BYTES = 2048;

// Retransmissions of a request without a reply (protocol/uart/CONTROL_UART.md).
constexpr std::uint32_t REQUEST_RETRANSMISSIONS = 3U;

} // namespace

void ControlLink::start() {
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

bool ControlLink::exchange(ControlFrame& request, std::uint32_t timeout_ms, ControlFrame& reply) {
    std::uint8_t request_encoded[CONTROL_ENCODED_MAX_BYTES + 1U];
    std::uint8_t encoded[CONTROL_ENCODED_MAX_BYTES + 1U];

    // Transaction 0 belongs to unsolicited frames.
    if (this->transaction == 0U) this->transaction = 1U;
    request.transaction = this->transaction++;

    const std::size_t request_bytes = encode_control_frame(request, request_encoded);

    ESP_ERROR_CHECK(request_bytes != 0U ? ESP_OK : ESP_ERR_INVALID_SIZE);

    const std::int64_t start_us = esp_timer_get_time();

    // A retransmission reuses the transaction, so the AG32 finishes or replays its
    // reply instead of running the command again.
    for (std::uint32_t attempt = 0U; attempt <= REQUEST_RETRANSMISSIONS; attempt++) {
        const std::int64_t deadline_us = esp_timer_get_time() + (std::int64_t) timeout_ms * 1000;

        uart_write_bytes(CONTROL_UART, request_encoded, request_bytes);
        this->totals.requests++;

        // Frames before the reply are LOG and EVENT, or late replies to an earlier
        // request. A steady stream of LOG frames must not hold the attempt open.
        while (true) {
            const std::size_t frame_bytes = this->read_frame(encoded, sizeof(encoded), deadline_us);
            if (frame_bytes == 0U) break;

            if (this->receive(encoded, frame_bytes, reply)) {
                if (reply.transaction == request.transaction) {
                    this->totals.replies++;
                    this->totals.round_trip_us = (std::uint32_t) (esp_timer_get_time() - start_us);
                    return true;
                }
                this->totals.stale_replies++;
            }

            if (esp_timer_get_time() >= deadline_us) break;
        }

        this->totals.timeouts++;
        std::printf("control: transaction %u attempt %u timed out\n", (unsigned) request.transaction, (unsigned) attempt + 1U);
    }

    return false;
}

void ControlLink::drain(std::uint32_t timeout_ms) {
    std::uint8_t       encoded[CONTROL_ENCODED_MAX_BYTES + 1U];
    const std::int64_t deadline_us = esp_timer_get_time() + (std::int64_t) timeout_ms * 1000;

    while (true) {
        const std::size_t frame_bytes = this->read_frame(encoded, sizeof(encoded), deadline_us);

        if (frame_bytes == 0U) return;

        ControlFrame frame;

        if (this->receive(encoded, frame_bytes, frame)) this->totals.stale_replies++;
        if (esp_timer_get_time() >= deadline_us) return;
    }
}

bool ControlLink::receive(const std::uint8_t* encoded, std::size_t bytes, ControlFrame& frame) {
    std::uint8_t decoded[CONTROL_DECODED_MAX_BYTES];

    if (decode_control_frame(encoded, bytes, frame, decoded) == 0U) {
        this->totals.bad_frames++;
        std::printf("control: bad frame, %u encoded bytes\n", (unsigned) bytes);
        return false;
    }

    if (frame.transaction == 0U && (frame.type == CONTROL_LOG || frame.type == CONTROL_EVENT)) {
        this->totals.unsolicited++;
        if (this->unsolicited != nullptr) this->unsolicited(frame);
        return false;
    }

    return true;
}

std::size_t ControlLink::read_frame(std::uint8_t* encoded, std::size_t capacity, std::int64_t deadline_us) {
    std::size_t length = 0U;

    while (true) {
        std::uint8_t byte = 0U;

        // At least one read, so drain(0) still takes what is already buffered.
        const int read = uart_read_bytes(CONTROL_UART, &byte, 1U, pdMS_TO_TICKS(10));

        if (read == 1) {
            if (byte == 0U) {
                if (length > 0U) return length;
                continue;
            }
            if (length < capacity) encoded[length++] = byte;
            continue;
        }

        // Idle: stop at the deadline, unless a frame is half received.
        if (esp_timer_get_time() >= deadline_us && length == 0U) return 0U;
        if (esp_timer_get_time() >= deadline_us + 10000) return 0U;
    }
}

} // namespace c5

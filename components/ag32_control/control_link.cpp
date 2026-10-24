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
constexpr int         RX_BUFFER_BYTES = 1024;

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
    std::uint8_t encoded[CONTROL_ENCODED_MAX_BYTES + 1U];
    std::uint8_t decoded[CONTROL_DECODED_MAX_BYTES];

    request.transaction = this->transaction++;

    const std::size_t request_bytes = encode_control_frame(request, encoded);

    ESP_ERROR_CHECK(request_bytes != 0U ? ESP_OK : ESP_ERR_INVALID_SIZE);

    // Drop stale bytes so the reply read below belongs to this request.
    uart_flush_input(CONTROL_UART);

    const std::int64_t start_us = esp_timer_get_time();

    uart_write_bytes(CONTROL_UART, encoded, request_bytes);
    this->totals.requests++;

    const std::size_t frame_bytes = this->read_frame(encoded, sizeof(encoded), timeout_ms);

    if (frame_bytes == 0U) {
        this->totals.timeouts++;
        std::printf("control: transaction %u timed out\n", (unsigned) request.transaction);
        return false;
    }

    if (decode_control_frame(encoded, frame_bytes, reply, decoded) == 0U || reply.transaction != request.transaction) {
        this->totals.bad_frames++;
        std::printf("control: bad reply to transaction %u, %u encoded bytes:",
                    (unsigned) request.transaction,
                    (unsigned) frame_bytes);
        for (std::size_t index = 0U; index < frame_bytes; index++) std::printf(" %02X", (unsigned) encoded[index]);
        std::printf("\n");
        return false;
    }

    this->totals.replies++;
    this->totals.round_trip_us = (std::uint32_t) (esp_timer_get_time() - start_us);
    return true;
}

std::size_t ControlLink::read_frame(std::uint8_t* encoded, std::size_t capacity, std::uint32_t timeout_ms) {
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

} // namespace c5

#include "ag32_link.hpp"

#include <driver/gpio.h>
#include <driver/uart.h>
#include <esp_err.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <cstring>

#include "board_pins.hpp"

namespace c5 {

namespace {

constexpr char TAG[] = "ag32";

constexpr uart_port_t CONTROL_UART = UART_NUM_1;
constexpr int         CONTROL_BAUD = 921600;
constexpr int         RX_BUFFER_BYTES = 2048;

constexpr std::uint32_t READER_STACK_BYTES = 4096U;
constexpr UBaseType_t   READER_PRIORITY = 7U;
constexpr std::size_t   READ_CHUNK_BYTES = 64U;
constexpr TickType_t    READ_TIMEOUT_TICKS = pdMS_TO_TICKS(20);

// The shortest frame, a header and the CRC with no payload, COBS-encodes to 9
// bytes (hdl repo protocol/uart/CONTROL_UART.md).
constexpr std::size_t ENCODED_MIN_BYTES = CONTROL_HEADER_BYTES + CONTROL_CRC_BYTES + 1U;

// Retransmissions of a request without a reply (protocol/uart/CONTROL_UART.md).
constexpr std::uint32_t REQUEST_RETRANSMISSIONS = 3U;

// Time for the reader task to give the semaphore of a reply it has already
// claimed at the moment the waiter timed out.
constexpr TickType_t LATE_GIVE_TICKS = pdMS_TO_TICKS(10);

constexpr std::uint32_t RESET_PULSE_MS = 10U;

// Guards waiting_transaction and reply_slot between the reader task and
// request(), so a reply that arrives after the waiter gave up cannot overwrite a
// slot the next request is using.
portMUX_TYPE handoff_lock = portMUX_INITIALIZER_UNLOCKED;

} // namespace

void Ag32Link::start(UnsolicitedHandler handler, void* context) {
    uart_config_t config = {};

    this->unsolicited = handler;
    this->unsolicited_context = context;

    config.baud_rate = CONTROL_BAUD;
    config.data_bits = UART_DATA_8_BITS;
    config.parity = UART_PARITY_DISABLE;
    config.stop_bits = UART_STOP_BITS_1;
    config.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
    config.source_clk = UART_SCLK_DEFAULT;

    ESP_ERROR_CHECK(uart_driver_install(CONTROL_UART, RX_BUFFER_BYTES, 0, 0, nullptr, 0));
    ESP_ERROR_CHECK(uart_param_config(CONTROL_UART, &config));
    ESP_ERROR_CHECK(uart_set_pin(CONTROL_UART, CONTROL_TX, CONTROL_RX, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));

    this->request_mutex = xSemaphoreCreateMutex();
    this->reply_ready = xSemaphoreCreateBinary();
    ESP_ERROR_CHECK(this->request_mutex != nullptr && this->reply_ready != nullptr ? ESP_OK : ESP_ERR_NO_MEM);

    const BaseType_t created = xTaskCreate(&Ag32Link::reader_task, "ag32_rx", READER_STACK_BYTES, this, READER_PRIORITY, nullptr);

    ESP_ERROR_CHECK(created == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
}

void Ag32Link::reader_task(void* self) {
    static_cast<Ag32Link*>(self)->read_forever();
}

void Ag32Link::read_forever() {
    std::uint8_t chunk[READ_CHUNK_BYTES];
    std::uint8_t encoded[CONTROL_ENCODED_MAX_BYTES];
    std::size_t  length = 0U;
    bool         discarding = false;

    while (true) {
        const int read = uart_read_bytes(CONTROL_UART, chunk, sizeof(chunk), READ_TIMEOUT_TICKS);

        for (int i = 0; i < read; i++) {
            const std::uint8_t byte = chunk[i];

            if (byte == 0U) {
                // An overflowed frame ends here; its bytes are already gone.
                if (discarding) {
                    this->totals.bad_frames++;
                    ESP_LOGD(TAG, "oversized frame discarded");
                } else if (length >= ENCODED_MIN_BYTES) {
                    this->dispatch(encoded, length);
                } else if (length > 0U) {
                    // Too short for any frame: line noise from an AG32 reset,
                    // which its start delimiter cuts off. Not a link error.
                    ESP_LOGD(TAG, "%u noise bytes ignored", (unsigned) length);
                }
                length = 0U;
                discarding = false;
                continue;
            }

            if (discarding) continue;

            if (length >= sizeof(encoded)) {
                discarding = true;
                continue;
            }
            encoded[length++] = byte;
        }
    }
}

void Ag32Link::dispatch(const std::uint8_t* encoded, std::size_t bytes) {
    ControlFrame frame;
    std::uint8_t decoded[CONTROL_DECODED_MAX_BYTES];

    if (decode_control_frame(encoded, bytes, frame, decoded) == 0U) {
        this->totals.bad_frames++;
        ESP_LOGD(TAG, "bad frame, %u encoded bytes", (unsigned) bytes);
        return;
    }

    if (frame.transaction == 0U && (frame.type == CONTROL_LOG || frame.type == CONTROL_EVENT)) {
        this->totals.unsolicited++;
        if (this->unsolicited != nullptr) this->unsolicited(frame, this->unsolicited_context);
        return;
    }

    bool matched = false;

    // Claiming the slot and clearing waiting are one step, so a duplicate reply
    // to a retransmission finds nobody waiting and counts as stale.
    portENTER_CRITICAL(&handoff_lock);
    if (this->waiting_transaction != 0U && this->waiting_transaction == frame.transaction) {
        this->reply_slot = frame;
        this->waiting_transaction = 0U;
        matched = true;
    }
    portEXIT_CRITICAL(&handoff_lock);

    if (matched) {
        xSemaphoreGive(static_cast<SemaphoreHandle_t>(this->reply_ready));
    } else {
        this->totals.stale_replies++;
    }
}

bool Ag32Link::request(std::uint8_t type,
                       const std::uint8_t* payload,
                       std::size_t payload_bytes,
                       std::uint32_t timeout_ms,
                       ControlFrame& reply) {
    if (payload_bytes > CONTROL_MAX_PAYLOAD_BYTES) return false;

    const SemaphoreHandle_t mutex = static_cast<SemaphoreHandle_t>(this->request_mutex);
    const SemaphoreHandle_t ready = static_cast<SemaphoreHandle_t>(this->reply_ready);

    xSemaphoreTake(mutex, portMAX_DELAY);

    // Transaction 0 belongs to unsolicited frames.
    if (this->transaction == 0U) this->transaction = 1U;

    ControlFrame frame;
    std::uint8_t encoded[CONTROL_ENCODED_MAX_BYTES + 1U];

    frame.type = type;
    frame.transaction = this->transaction++;
    frame.payload_bytes = (std::uint16_t) payload_bytes;
    if (payload_bytes > 0U && payload != nullptr) std::memcpy(frame.payload, payload, payload_bytes);

    const std::size_t encoded_bytes = encode_control_frame(frame, encoded);

    if (encoded_bytes == 0U) {
        xSemaphoreGive(mutex);
        return false;
    }

    const std::int64_t start_us = esp_timer_get_time();
    bool               answered = false;

    // A retransmission reuses the transaction, so the AG32 finishes or replays its
    // reply instead of running the command again.
    for (std::uint32_t attempt = 0U; attempt <= REQUEST_RETRANSMISSIONS && !answered; attempt++) {
        // A reply that lost the race with an earlier timeout may have left a give behind.
        xSemaphoreTake(ready, 0);

        portENTER_CRITICAL(&handoff_lock);
        this->waiting_transaction = frame.transaction;
        portEXIT_CRITICAL(&handoff_lock);

        uart_write_bytes(CONTROL_UART, encoded, encoded_bytes);
        this->totals.requests++;

        answered = xSemaphoreTake(ready, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;

        if (!answered) {
            bool claimed = false;

            // Withdraw the wait. If the reader claimed the slot just before, the reply
            // is complete and only its give is pending.
            portENTER_CRITICAL(&handoff_lock);
            claimed = this->waiting_transaction == 0U;
            this->waiting_transaction = 0U;
            portEXIT_CRITICAL(&handoff_lock);

            if (claimed) answered = xSemaphoreTake(ready, LATE_GIVE_TICKS) == pdTRUE;
        }

        if (!answered) {
            this->totals.timeouts++;
            ESP_LOGW(TAG, "transaction %u attempt %u timed out (type 0x%02x)", (unsigned) frame.transaction, (unsigned) attempt + 1U,
                     (unsigned) type);
        }
    }

    if (answered) {
        // Nobody writes reply_slot while waiting is clear, so no lock is needed.
        reply = this->reply_slot;
        this->totals.replies++;
        this->totals.round_trip_us = (std::uint32_t) (esp_timer_get_time() - start_us);
    }

    xSemaphoreGive(mutex);

    return answered;
}

void Ag32Link::reset_ag32() {
    gpio_config_t config = {};

    // Open drain, so the pin only ever pulls the line low and never drives the
    // AG32's own pull-up.
    config.pin_bit_mask = 1ULL << AG32_NRST;
    config.mode = GPIO_MODE_OUTPUT_OD;
    config.pull_up_en = GPIO_PULLUP_DISABLE;
    config.pull_down_en = GPIO_PULLDOWN_DISABLE;
    config.intr_type = GPIO_INTR_DISABLE;

    ESP_ERROR_CHECK(gpio_set_level(AG32_NRST, 0));
    ESP_ERROR_CHECK(gpio_config(&config));
    ESP_ERROR_CHECK(gpio_set_level(AG32_NRST, 0));

    vTaskDelay(pdMS_TO_TICKS(RESET_PULSE_MS));

    // High impedance: the AG32 board pulls the line up and the debugger may drive it.
    ESP_ERROR_CHECK(gpio_set_direction(AG32_NRST, GPIO_MODE_DISABLE));

    ESP_LOGI(TAG, "AG32 reset");
}

} // namespace c5

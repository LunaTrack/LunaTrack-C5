#include "spi_receiver.hpp"

// The standard headers come first: hal/assert.h (through hal/gpio_ll.h)
// redefines __noreturn as [[noreturn]], which breaks <atomic> included after it.
#include <atomic>
#include <cstdio>

#include <driver/gpio.h>
#include <driver/spi_slave_hd.h>
#include <esp_err.h>
#include <esp_intr_alloc.h>
#include <esp_memory_utils.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <hal/gpio_ll.h>
#include <lwip/netbuf.h>
#include <lwip/pbuf.h>
#include <soc/gpio_struct.h>
#include <soc/spi_struct.h>

#include "board_pins.hpp"

// The driver allocates a table its interrupt reads with MALLOC_CAP_DEFAULT,
// which the C5 serves from PSRAM first once PSRAM is part of the heap. The
// interrupt also runs during a flash write, when PSRAM cannot be read.
#if CONFIG_SPIRAM && !CONFIG_SPIRAM_USE_MEMMAP
    #error "PSRAM must stay out of the heap: set CONFIG_SPIRAM_USE_MEMMAP (delete an old sdkconfig)"
#endif

namespace c5 {

namespace {

constexpr spi_host_device_t SPI_HOST = SPI2_HOST;

// Eight word-aligned receive buffers, as the transport contract asks. Each is
// longer than a record so that extra bytes on the wire show up in the received
// length instead of being cut off at 1,418. The DMA needs the address and the
// length to be multiples of 4.
constexpr std::uint32_t BUFFER_COUNT = 8U;
constexpr std::size_t   BUFFER_BYTES = 1440U;
constexpr std::uint32_t MIN_POSTED_FOR_READY = 2U;

// The ESP32 slave half-duplex protocol: 8-bit command, 8-bit address, 8 dummy
// clocks. The IDF driver keeps the hardware defaults; these document the format.
constexpr std::uint32_t COMMAND_BITS = 8U;
constexpr std::uint32_t ADDRESS_BITS = 8U;
constexpr std::uint32_t DUMMY_BITS = 8U;

netbuf*             buffers[BUFFER_COUNT];
spi_slave_hd_data_t transactions[BUFFER_COUNT];

// A netbuf for one receive buffer. netbuf_alloc() reserves room in front of
// the payload for the UDP, IP and link headers, so lwIP sends the record in
// place. With 4-byte lwIP memory alignment the payload lands on a word
// boundary; checked here because the SPI DMA needs it. Returns nullptr when the
// heap is short, which can happen while the Wi-Fi driver holds many records.
netbuf* allocate_buffer() {
    netbuf* const buffer = netbuf_new();
    void* const   payload = buffer != nullptr ? netbuf_alloc(buffer, BUFFER_BYTES) : nullptr;

    if (payload == nullptr) {
        if (buffer != nullptr) netbuf_delete(buffer);
        return nullptr;
    }

    const bool aligned = (std::uintptr_t) payload % 4U == 0U;

    ESP_ERROR_CHECK(aligned && esp_ptr_dma_capable(payload) ? ESP_OK : ESP_ERR_INVALID_STATE);
    return buffer;
}

// Error flags of the slave's DMA interrupt register (bit positions from
// soc/spi_struct.h): RX FIFO full (0), segment magic (14), buffer address (15)
// and command (16) errors. The driver never clears them.
constexpr std::uint32_t ERROR_FLAGS = (1U << 0U) | (1U << 14U) | (1U << 15U) | (1U << 16U);

std::atomic<std::uint32_t> cs_falling_edges { 0U };

void IRAM_ATTR on_cs_falling(void*) {
    cs_falling_edges.fetch_add(1U, std::memory_order_relaxed);
}

// READY state, shared by the receiver task and the driver's receive callback,
// which runs in the SPI interrupt. posted counts the buffers the driver holds.
// The callback drops READY the moment fewer than two remain, so a blocked task
// (a long console print) can never leave READY high with no buffer to fill.
portMUX_TYPE               ready_lock = portMUX_INITIALIZER_UNLOCKED;
std::atomic<std::uint32_t> posted { 0U };
std::atomic<std::uint32_t> ready_drops { 0U };
std::atomic<bool>          ready_held { false };

// Called with ready_lock taken.
void IRAM_ATTR drive_ready() {
    const bool high
        = !ready_held.load(std::memory_order_relaxed) && posted.load(std::memory_order_relaxed) >= MIN_POSTED_FOR_READY;

    gpio_ll_set_level(&GPIO, READY, high ? 1U : 0U);
}

// Driver receive callback (SPI interrupt, IRAM): one buffer left the driver.
bool IRAM_ATTR on_record_received(void*, spi_slave_hd_event_t*, int*) {
    portENTER_CRITICAL_ISR(&ready_lock);

    if (posted.fetch_sub(1U, std::memory_order_relaxed) - 1U < MIN_POSTED_FOR_READY) {
        ready_drops.fetch_add(1U, std::memory_order_relaxed);
    }

    drive_ready();
    portEXIT_CRITICAL_ISR(&ready_lock);

    // Keep the driver's default: queue the result for spi_slave_hd_get_trans_res().
    return true;
}

void update_ready() {
    portENTER_CRITICAL(&ready_lock);
    drive_ready();
    portEXIT_CRITICAL(&ready_lock);
}

} // namespace

void SpiReceiver::start(RecordSink& sink, bool count_cs_edges) {
    this->sink = &sink;

    // READY stays low until receive buffers are posted.
    gpio_config_t ready_config = {};

    ready_config.pin_bit_mask = 1ULL << READY;
    ready_config.mode = GPIO_MODE_OUTPUT;
    ESP_ERROR_CHECK(gpio_set_level(READY, 0));
    ESP_ERROR_CHECK(gpio_config(&ready_config));

    spi_bus_config_t bus_config = {};

    bus_config.data0_io_num = SPI_IO0;
    bus_config.data1_io_num = SPI_IO1;
    bus_config.data2_io_num = SPI_IO2;
    bus_config.data3_io_num = SPI_IO3;
    bus_config.sclk_io_num = SPI_SCK;
    bus_config.data4_io_num = -1;
    bus_config.data5_io_num = -1;
    bus_config.data6_io_num = -1;
    bus_config.data7_io_num = -1;
    bus_config.max_transfer_sz = BUFFER_BYTES;
    bus_config.flags = SPICOMMON_BUSFLAG_QUAD;

    // The interrupt loads the DMA for the next record and drives READY, so it
    // must also run while a flash write (an NVS save, a log erase) has the cache
    // off. Everything it calls and reads then has to be in internal RAM:
    // linker.lf moves the part of the driver that ESP-IDF leaves in flash, and
    // the check at the top of this file keeps its tables out of PSRAM.
    bus_config.intr_flags = ESP_INTR_FLAG_IRAM;

    spi_slave_hd_slot_config_t slot_config = {};

    slot_config.mode = 0;
    slot_config.spics_io_num = SPI_CSN;
    slot_config.command_bits = COMMAND_BITS;
    slot_config.address_bits = ADDRESS_BITS;
    slot_config.dummy_bits = DUMMY_BITS;
    slot_config.queue_size = BUFFER_COUNT;
    slot_config.dma_chan = SPI_DMA_CH_AUTO;
    slot_config.cb_config.cb_recv = on_record_received;

    ESP_ERROR_CHECK(spi_slave_hd_init(SPI_HOST, &bus_config, &slot_config));

    // Count CS edges through the GPIO interrupt. It only adds an interrupt on the
    // pin's input path; the IO_MUX keeps routing CS to the SPI peripheral.
    if (count_cs_edges) {
        ESP_ERROR_CHECK(gpio_install_isr_service(0));
        ESP_ERROR_CHECK(gpio_set_intr_type(SPI_CSN, GPIO_INTR_NEGEDGE));
        ESP_ERROR_CHECK(gpio_isr_handler_add(SPI_CSN, on_cs_falling, nullptr));
        ESP_ERROR_CHECK(gpio_intr_enable(SPI_CSN));
    }

    // Start the error report from a clean state, before the AG32 sends anything.
    std::printf("SPI2 slave after init:\n");
    this->print_slave_state();

    for (std::uint32_t index = 0U; index < BUFFER_COUNT; index++) {
        // Nothing streams yet, so waiting for memory costs nothing here.
        while ((buffers[index] = allocate_buffer()) == nullptr) vTaskDelay(1);
        this->post(index);
    }
}

void SpiReceiver::run() {
    while (true) {
        spi_slave_hd_data_t* done = nullptr;

        ESP_ERROR_CHECK(spi_slave_hd_get_trans_res(SPI_HOST, SPI_SLAVE_CHAN_RX, &done, portMAX_DELAY));

        // The receive callback has already counted this buffer out and updated READY.
        const std::uint32_t index = (std::uint32_t) (std::uintptr_t) done->arg;

        // The replacement comes first. Waiting for memory after the record is gone
        // would keep READY low until the AG32 overruns its queues, so without a
        // replacement the record is dropped and its buffer posted again.
        netbuf* const fresh = allocate_buffer();

        if (fresh == nullptr) this->unbuffered++;
        else if (this->sink->on_record(buffers[index], done->trans_len)) buffers[index] = fresh;
        else netbuf_delete(fresh);

        this->post(index);
    }
}

void SpiReceiver::post(std::uint32_t buffer_index) {
    spi_slave_hd_data_t& transaction = transactions[buffer_index];

    transaction = {};
    transaction.data = static_cast<std::uint8_t*>(buffers[buffer_index]->p->payload);
    transaction.len = BUFFER_BYTES;
    transaction.arg = (void*) (std::uintptr_t) buffer_index;

    // Count the buffer before the driver can complete it, then raise READY if it may.
    portENTER_CRITICAL(&ready_lock);
    posted.fetch_add(1U, std::memory_order_relaxed);
    portEXIT_CRITICAL(&ready_lock);

    ESP_ERROR_CHECK(spi_slave_hd_queue_trans(SPI_HOST, SPI_SLAVE_CHAN_RX, &transaction, portMAX_DELAY));
    update_ready();
}

void SpiReceiver::print_slave_state() const {
    // The driver owns these registers and clears the flags it handles (CMD7, DMA
    // done), so those may already read 0. It never handles the error flags, so
    // they are cleared here after printing: each line shows only new errors.
    const std::uint32_t raw = GPSPI2.dma_int_raw.val;

    std::printf("  SPI2 slave: last command 0x%02X, last address 0x%02X, data bits %u | raw interrupts 0x%08X: "
                "infifo_full_err %u cmd_err %u seg_magic_err %u buf_addr_err %u wr_dma_done %u trans_done %u\n",
                (unsigned) GPSPI2.slave1.slv_last_command,
                (unsigned) GPSPI2.slave1.slv_last_addr,
                (unsigned) GPSPI2.slave1.slv_data_bitlen,
                (unsigned) raw,
                (unsigned) GPSPI2.dma_int_raw.dma_infifo_full_err_int_raw,
                (unsigned) GPSPI2.dma_int_raw.slv_cmd_err_int_raw,
                (unsigned) GPSPI2.dma_int_raw.seg_magic_err_int_raw,
                (unsigned) GPSPI2.dma_int_raw.slv_buf_addr_err_int_raw,
                (unsigned) GPSPI2.dma_int_raw.slv_wr_dma_done_int_raw,
                (unsigned) GPSPI2.dma_int_raw.trans_done_int_raw);

    GPSPI2.dma_int_clr.val = ERROR_FLAGS;
}

std::uint32_t SpiReceiver::cs_edges() const {
    return cs_falling_edges.load(std::memory_order_relaxed);
}

std::uint32_t SpiReceiver::unbuffered_records() const {
    return this->unbuffered.load(std::memory_order_relaxed);
}

std::uint32_t SpiReceiver::ready_low_events() const {
    return ready_drops.load(std::memory_order_relaxed);
}

void SpiReceiver::hold_ready(bool held) {
    ready_held.store(held, std::memory_order_relaxed);
    update_ready();
}

} // namespace c5

#include "udp_forwarder.hpp"

#include <esp_err.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lwip/api.h>
#include <lwip/netbuf.h>
#include <lwip/pbuf.h>

#include <cstddef>

namespace c5 {

namespace {

// While the Wi-Fi driver has no free TX buffer, retry every tick (1 ms) for up
// to 100 ms. The receiver task waits meanwhile, its buffers run out and READY
// drops, so the AG32 holds the next records instead of losing them.
constexpr std::uint32_t MAX_SEND_RETRIES = 100U;

// The PC endpoint, written by the session's task and read by the receiver task
// for every record.
struct Destination {
    bool          active = false;
    ip_addr_t     address = {};
    std::uint16_t port = 0U;
};

portMUX_TYPE destination_lock = portMUX_INITIALIZER_UNLOCKED;
Destination  destination;

Destination read_destination() {
    portENTER_CRITICAL(&destination_lock);
    const Destination copy = destination;
    portEXIT_CRITICAL(&destination_lock);

    return copy;
}

} // namespace

void UdpForwarder::start() {
    this->data = netconn_new(NETCONN_UDP);
    ESP_ERROR_CHECK(this->data != nullptr ? ESP_OK : ESP_ERR_NO_MEM);
}

void UdpForwarder::set_destination(const ip_addr_t& address, std::uint16_t port) {
    portENTER_CRITICAL(&destination_lock);
    destination.active = true;
    destination.address = address;
    destination.port = port;
    portEXIT_CRITICAL(&destination_lock);
}

void UdpForwarder::clear_destination() {
    portENTER_CRITICAL(&destination_lock);
    destination.active = false;
    portEXIT_CRITICAL(&destination_lock);
}

bool UdpForwarder::active() const {
    return read_destination().active;
}

bool UdpForwarder::forward(netbuf* record) {
    pbuf* const         packet = record->p;
    std::uint8_t* const payload = static_cast<std::uint8_t*>(packet->payload);

    for (std::uint32_t attempt = 0U;; attempt++) {
        const Destination target = read_destination();

        if (!target.active) {
            this->totals.dropped++;
            return false;
        }

        const err_t result = netconn_sendto(this->data, record, &target.address, target.port);

        if (result == ERR_OK) {
            this->totals.forwarded++;
            this->totals.forwarded_bytes += packet->tot_len;
            return true;
        }

        // lwIP leaves the headers it wrote in front of the record: remove them
        // so a retry starts from the record again.
        pbuf_remove_header(packet, (std::size_t) (payload - static_cast<std::uint8_t*>(packet->payload)));

        if (result != ERR_MEM || attempt >= MAX_SEND_RETRIES) {
            this->totals.dropped++;
            return false;
        }

        this->totals.retries++;
        vTaskDelay(1);
    }
}

} // namespace c5

#include "udp_forwarder.hpp"

#include <esp_err.h>
#include <esp_mac.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lwip/api.h>
#include <lwip/netbuf.h>
#include <lwip/pbuf.h>

#include <cstdio>
#include <cstring>

namespace hw_test {

namespace {

constexpr std::uint16_t DISCOVERY_PORT = 47530U;
constexpr std::uint16_t CONTROL_PORT = 47531U;
constexpr std::uint32_t STREAM_TIMEOUT_MS = 5000U;
constexpr std::uint32_t DISCOVERY_PERIOD_MS = 1000U;

// While the Wi-Fi driver has no free TX buffer, retry every tick (1 ms) for up
// to 100 ms. The receiver task waits meanwhile, its buffers run out and READY
// drops, so the AG32 holds the next records instead of losing them.
constexpr std::uint32_t MAX_SEND_RETRIES = 100U;

// Control v2 header: magic, version, type, flags, attempt, txid, body length.
constexpr std::uint16_t CONTROL_MAGIC = 0xC543U;
constexpr std::uint8_t  CONTROL_VERSION = 2U;
constexpr std::uint8_t  TYPE_DISCOVERY = 0x20U;
constexpr std::size_t   CONTROL_HEADER_BYTES = 12U;
constexpr char          DEVICE_NAME[] = "facial_v2 hw-test";

constexpr std::uint8_t STREAM_MAGIC[] = { 'F', 'V', '2', 'T' };
constexpr std::size_t  STREAM_REQUEST_BYTES = 7U;
constexpr std::uint8_t COMMAND_STOP = 0U;
constexpr std::uint8_t COMMAND_STREAM = 1U;
constexpr std::uint8_t COMMAND_CAPTURE = 2U;

// The PC endpoint, written by the control task and read by the receiver task
// for every record.
struct Endpoint {
    bool          active = false;
    bool          capture = false;
    ip_addr_t     address = {};
    std::uint16_t port = 0U;
    std::uint32_t last_request_ms = 0U;
};

portMUX_TYPE endpoint_lock = portMUX_INITIALIZER_UNLOCKED;
Endpoint     endpoint;

std::uint32_t now_ms() {
    return (std::uint32_t) (esp_timer_get_time() / 1000);
}

void write_le16(std::uint8_t* target, std::uint16_t value) {
    target[0] = (std::uint8_t) value;
    target[1] = (std::uint8_t) (value >> 8U);
}

void write_le32(std::uint8_t* target, std::uint32_t value) {
    write_le16(target, (std::uint16_t) value);
    write_le16(target + 2, (std::uint16_t) (value >> 16U));
}

Endpoint read_endpoint() {
    portENTER_CRITICAL(&endpoint_lock);
    const Endpoint copy = endpoint;
    portEXIT_CRITICAL(&endpoint_lock);

    return copy;
}

} // namespace

void UdpForwarder::start() {
    this->control = netconn_new(NETCONN_UDP);
    this->data = netconn_new(NETCONN_UDP);
    ESP_ERROR_CHECK(this->control != nullptr && this->data != nullptr ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(netconn_bind(this->control, IP4_ADDR_ANY, CONTROL_PORT) == ERR_OK ? ESP_OK : ESP_FAIL);

    // Wake up at least every discovery period even when no request arrives.
    netconn_set_recvtimeout(this->control, (int) DISCOVERY_PERIOD_MS);
}

void UdpForwarder::run(bool (*wifi_connected)()) {
    std::uint32_t last_discovery_ms = 0U;

    while (true) {
        netbuf* request = nullptr;

        if (netconn_recv(this->control, &request) == ERR_OK) {
            this->handle_request(request);
            netbuf_delete(request);
        }

        const std::uint32_t now = now_ms();
        bool                ended = false;

        portENTER_CRITICAL(&endpoint_lock);
        if (endpoint.active && now - endpoint.last_request_ms > STREAM_TIMEOUT_MS) {
            endpoint.active = false;
            ended = true;
        }
        portEXIT_CRITICAL(&endpoint_lock);

        if (ended) std::printf("UDP: no STREAM request for %u s, stream ended\n", (unsigned) (STREAM_TIMEOUT_MS / 1000U));

        if (!this->streaming() && wifi_connected() && now - last_discovery_ms >= DISCOVERY_PERIOD_MS) {
            last_discovery_ms = now;
            this->send_discovery();
        }
    }
}

bool UdpForwarder::streaming() const {
    return read_endpoint().active;
}

bool UdpForwarder::capture_requested() const {
    const Endpoint target = read_endpoint();

    return target.active && target.capture;
}

void UdpForwarder::handle_request(netbuf* request) {
    std::uint8_t bytes[STREAM_REQUEST_BYTES];

    if (netbuf_len(request) != STREAM_REQUEST_BYTES || netbuf_copy(request, bytes, sizeof(bytes)) != sizeof(bytes)) return;
    if (std::memcmp(bytes, STREAM_MAGIC, sizeof(STREAM_MAGIC)) != 0 || !IP_IS_V4(netbuf_fromaddr(request))) return;

    const std::uint8_t  command = bytes[4];
    const std::uint16_t port = (std::uint16_t) (bytes[5] | (bytes[6] << 8U));
    const ip_addr_t     address = *netbuf_fromaddr(request);

    this->totals.requests++;

    if (command == COMMAND_STOP) {
        portENTER_CRITICAL(&endpoint_lock);
        const bool was_active = endpoint.active;
        endpoint.active = false;
        portEXIT_CRITICAL(&endpoint_lock);

        if (was_active) std::printf("UDP: PC stopped the stream\n");
        return;
    }

    if ((command != COMMAND_STREAM && command != COMMAND_CAPTURE) || port == 0U) return;

    const bool capture = command == COMMAND_CAPTURE;

    portENTER_CRITICAL(&endpoint_lock);
    const bool changed
        = !endpoint.active || !ip_addr_cmp(&address, &endpoint.address) || port != endpoint.port || capture != endpoint.capture;
    endpoint.active = true;
    endpoint.capture = capture;
    endpoint.address = address;
    endpoint.port = port;
    endpoint.last_request_ms = now_ms();
    portEXIT_CRITICAL(&endpoint_lock);

    if (changed) {
        std::printf("UDP: streaming records to %s:%u%s\n",
                    ipaddr_ntoa(&address),
                    (unsigned) port,
                    capture ? ", with camera capture" : "");
    }
}

bool UdpForwarder::forward(netbuf* record) {
    pbuf* const         packet = record->p;
    std::uint8_t* const payload = static_cast<std::uint8_t*>(packet->payload);

    for (std::uint32_t attempt = 0U;; attempt++) {
        const Endpoint target = read_endpoint();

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

void UdpForwarder::send_discovery() {
    // Body: device_id (8), c5_nonce (16), active (1), name (1 + L).
    constexpr std::size_t NAME_BYTES = sizeof(DEVICE_NAME) - 1U;
    constexpr std::size_t BODY_BYTES = 8U + 16U + 1U + 1U + NAME_BYTES;
    constexpr std::size_t DATAGRAM_BYTES = CONTROL_HEADER_BYTES + BODY_BYTES;

    netbuf* const discovery = netbuf_new();

    if (discovery == nullptr) return;

    auto* const datagram = static_cast<std::uint8_t*>(netbuf_alloc(discovery, DATAGRAM_BYTES));

    if (datagram == nullptr) {
        netbuf_delete(discovery);
        return;
    }

    write_le16(datagram, CONTROL_MAGIC);
    datagram[2] = CONTROL_VERSION;
    datagram[3] = TYPE_DISCOVERY;
    datagram[4] = 0U;
    datagram[5] = 1U;
    write_le32(datagram + 6, this->discovery_txid++);
    write_le16(datagram + 10, (std::uint16_t) BODY_BYTES);

    std::uint8_t* const body = datagram + CONTROL_HEADER_BYTES;

    // device_id is the factory base MAC followed by two zero bytes.
    std::memset(body, 0, 8U);
    esp_efuse_mac_get_default(body);
    esp_fill_random(body + 8, 16U);
    body[24] = 0U;
    body[25] = (std::uint8_t) NAME_BYTES;
    std::memcpy(body + 26, DEVICE_NAME, NAME_BYTES);

    netconn_sendto(this->control, discovery, IP_ADDR_BROADCAST, DISCOVERY_PORT);
    netbuf_delete(discovery);
}

} // namespace hw_test

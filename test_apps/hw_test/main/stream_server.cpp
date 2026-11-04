#include "stream_server.hpp"

#include <esp_err.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <lwip/api.h>
#include <lwip/netbuf.h>

#include <cstdio>
#include <cstring>

#include "discovery.hpp"

namespace hw_test {

namespace {

constexpr std::uint32_t STREAM_TIMEOUT_MS = 5000U;
constexpr std::uint32_t DISCOVERY_PERIOD_MS = 1000U;
constexpr char          DEVICE_NAME[] = "LunaTrack hw-test";

constexpr std::uint8_t STREAM_MAGIC[] = { 'F', 'V', '2', 'T' };
constexpr std::size_t  STREAM_REQUEST_BYTES = 7U;
constexpr std::uint8_t COMMAND_STOP = 0U;
constexpr std::uint8_t COMMAND_STREAM = 1U;
constexpr std::uint8_t COMMAND_CAPTURE = 2U;
constexpr std::uint8_t COMMAND_CONFIGURE = 3U;
constexpr std::uint8_t CONFIGURE_REPLY = 0x83U;
constexpr std::size_t  CONFIGURE_HEADER_BYTES = 5U;

// The streaming PC, written by the control task and read by the report and
// capture control tasks.
struct Stream {
    bool          active = false;
    bool          capture = false;
    ip_addr_t     address = {};
    std::uint16_t port = 0U;
    std::uint32_t last_request_ms = 0U;
};

portMUX_TYPE stream_lock = portMUX_INITIALIZER_UNLOCKED;
Stream       stream;

std::uint32_t now_ms() {
    return (std::uint32_t) (esp_timer_get_time() / 1000);
}

Stream read_stream() {
    portENTER_CRITICAL(&stream_lock);
    const Stream copy = stream;
    portEXIT_CRITICAL(&stream_lock);

    return copy;
}

} // namespace

void StreamServer::start(c5::UdpForwarder& forwarder, ControlClient& control_client) {
    this->forwarder = &forwarder;
    this->control_client = &control_client;
    this->control = netconn_new(NETCONN_UDP);
    ESP_ERROR_CHECK(this->control != nullptr ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(netconn_bind(this->control, IP4_ADDR_ANY, c5::CONTROL_PORT) == ERR_OK ? ESP_OK : ESP_FAIL);

    // Wake up at least every discovery period even when no request arrives.
    netconn_set_recvtimeout(this->control, (int) DISCOVERY_PERIOD_MS);
}

void StreamServer::run(bool (*wifi_connected)()) {
    std::uint32_t last_discovery_ms = 0U;

    while (true) {
        netbuf* request = nullptr;

        if (netconn_recv(this->control, &request) == ERR_OK) {
            this->handle_request(request);
            netbuf_delete(request);
        }

        const std::uint32_t now = now_ms();
        const Stream        current = read_stream();

        if (current.active && now - current.last_request_ms > STREAM_TIMEOUT_MS) {
            this->stop();
            std::printf("UDP: no STREAM request for %u s, stream ended\n", (unsigned) (STREAM_TIMEOUT_MS / 1000U));
        }

        if (!this->streaming() && wifi_connected() && now - last_discovery_ms >= DISCOVERY_PERIOD_MS) {
            std::uint8_t nonce[c5::DISCOVERY_NONCE_BYTES];

            last_discovery_ms = now;
            esp_fill_random(nonce, sizeof(nonce));
            c5::send_discovery(this->control,
                               IP_ADDR_BROADCAST,
                               c5::DISCOVERY_PORT,
                               this->discovery_txid++,
                               nonce,
                               false,
                               DEVICE_NAME);
        }
    }
}

bool StreamServer::streaming() const {
    return read_stream().active;
}

bool StreamServer::capture_requested() const {
    const Stream current = read_stream();

    return current.active && current.capture;
}

void StreamServer::stop() {
    // The stream ends first, so the capture control stops asking for data
    // before the forwarder starts dropping it.
    portENTER_CRITICAL(&stream_lock);
    stream.active = false;
    portEXIT_CRITICAL(&stream_lock);

    this->forwarder->clear_destination();
}

void StreamServer::handle_configure(netbuf* request) {
    std::uint8_t      bytes[CONFIGURE_HEADER_BYTES + c5::CONTROL_MAX_PAYLOAD_BYTES];
    const std::size_t length = netbuf_len(request);

    if (length < CONFIGURE_HEADER_BYTES || length > sizeof(bytes) || netbuf_copy(request, bytes, length) != length) return;
    if (!IP_IS_V4(netbuf_fromaddr(request))) return;

    // One request at a time; a PC that asks again while one runs gets no answer.
    // Only this task queues requests, so the address of the running one is not
    // overwritten between the check and the queueing.
    if (this->control_client->configure_busy()) {
        std::printf("UDP: CONFIGURE request dropped, another one is pending\n");
        return;
    }
    this->configure_address = *netbuf_fromaddr(request);
    this->configure_port = netbuf_fromport(request);
    this->control_client->request_configure(bytes + CONFIGURE_HEADER_BYTES,
                                            length - CONFIGURE_HEADER_BYTES,
                                            send_configure_reply,
                                            this);
}

void StreamServer::send_configure_reply(const c5::ControlFrame* reply, void* context) {
    auto* const  server = static_cast<StreamServer*>(context);
    std::uint8_t bytes[7U + c5::CONTROL_MAX_PAYLOAD_BYTES];
    std::size_t  length = 0U;

    std::memcpy(bytes, STREAM_MAGIC, sizeof(STREAM_MAGIC));
    bytes[4] = CONFIGURE_REPLY;
    bytes[5] = reply != nullptr ? 0U : 1U;
    bytes[6] = reply != nullptr ? reply->type : 0U;
    length = 7U;
    if (reply != nullptr) {
        std::memcpy(bytes + 7U, reply->payload, reply->payload_bytes);
        length += reply->payload_bytes;
    }

    netbuf* datagram = netbuf_new();
    if (datagram == nullptr) return;
    if (netbuf_ref(datagram, bytes, (u16_t) length) == ERR_OK) {
        netconn_sendto(server->control, datagram, &server->configure_address, server->configure_port);
    }
    netbuf_delete(datagram);
}

void StreamServer::handle_request(netbuf* request) {
    std::uint8_t bytes[STREAM_REQUEST_BYTES];

    // The configure hook has its own length.
    std::uint8_t head[CONFIGURE_HEADER_BYTES];
    if (netbuf_copy(request, head, sizeof(head)) == sizeof(head) && std::memcmp(head, STREAM_MAGIC, sizeof(STREAM_MAGIC)) == 0
        && head[4] == COMMAND_CONFIGURE) {
        this->handle_configure(request);
        return;
    }

    if (netbuf_len(request) != STREAM_REQUEST_BYTES || netbuf_copy(request, bytes, sizeof(bytes)) != sizeof(bytes)) return;
    if (std::memcmp(bytes, STREAM_MAGIC, sizeof(STREAM_MAGIC)) != 0 || !IP_IS_V4(netbuf_fromaddr(request))) return;

    const std::uint8_t  command = bytes[4];
    const std::uint16_t port = (std::uint16_t) (bytes[5] | (bytes[6] << 8U));
    const ip_addr_t     address = *netbuf_fromaddr(request);

    this->request_count++;

    if (command == COMMAND_STOP) {
        const bool was_active = this->streaming();

        this->stop();
        if (was_active) std::printf("UDP: PC stopped the stream\n");
        return;
    }

    if ((command != COMMAND_STREAM && command != COMMAND_CAPTURE) || port == 0U) return;

    const bool capture = command == COMMAND_CAPTURE;

    // The forwarder gets the destination before the stream counts as active, so
    // every record forwarded while streaming has somewhere to go.
    this->forwarder->set_destination(address, port);

    portENTER_CRITICAL(&stream_lock);
    const bool changed
        = !stream.active || !ip_addr_cmp(&address, &stream.address) || port != stream.port || capture != stream.capture;
    stream.active = true;
    stream.capture = capture;
    stream.address = address;
    stream.port = port;
    stream.last_request_ms = now_ms();
    portEXIT_CRITICAL(&stream_lock);

    if (changed) {
        std::printf("UDP: streaming records to %s:%u%s\n",
                    ipaddr_ntoa(&address),
                    (unsigned) port,
                    capture ? ", with camera capture" : "");
    }
}

} // namespace hw_test

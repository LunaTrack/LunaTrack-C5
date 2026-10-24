#pragma once

#include <cstdint>

struct netbuf;
struct netconn;

namespace hw_test {

// Stage 6 UDP path to the PC on the lwIP netconn API. A record goes from the
// SPI DMA buffer to the Wi-Fi driver without a copy: each receive buffer is the
// payload of a netbuf from netbuf_alloc(), which reserves room in front for the
// UDP, IP and link headers, so lwIP writes the headers in place and the Wi-Fi
// driver takes the single pbuf by reference (esp_wifi_internal_tx_by_ref).
// netbuf_ref() would not do: lwIP would chain a header pbuf in front, and the
// Wi-Fi netif copies every chained packet.
//
// Discovery uses the control v2 DISCOVERY datagram (facial_v2_hdl
// protocol/v2/CONTROL_UDP.md), broadcast every second to port 47530 while no
// PC streams. The handshake and session control of v2 are not implemented
// here; a PC asks for the records with the hw-test STREAM request instead:
//
//   offset 0  "FV2T" (4 bytes)   4  command: 0 stop, 1 stream, 2 stream and capture
//          5  data port, u16 little-endian, nonzero for commands 1 and 2
//
// sent to the C5 control port 47531, repeated as a keep-alive. The C5 then sends
// every record as one datagram to the request's source address at the data
// port, and stops after 5 s without a request or on command 0. Command 1
// forwards whatever the AG32 sends (stage 6: its synthetic bursts); command 2
// also has the C5 start the AG32 camera capture and stop it when the stream
// ends (stage 7).
struct ForwardCounters {
    std::uint32_t forwarded = 0U;
    std::uint64_t forwarded_bytes = 0U;
    std::uint32_t retries = 0U;
    std::uint32_t dropped = 0U;
    std::uint32_t requests = 0U;
};

class UdpForwarder {
public:
    // Opens the control and data connections. Call after WifiLink::start().
    void start();

    // Control task body: serves STREAM requests, broadcasts DISCOVERY every
    // second while no PC streams and ends a stream whose PC went quiet.
    // wifi_connected tells whether the station has an address.
    [[noreturn]] void run(bool (*wifi_connected)());

    // True while a PC streams.
    bool streaming() const;

    // True while a PC streams with command 2: the AG32 should capture.
    bool capture_requested() const;

    // Sends one record, a netbuf from netbuf_alloc() trimmed to the record. The
    // caller keeps the netbuf and deletes it afterwards; the Wi-Fi driver holds
    // its own pbuf reference until the frame is on the air. Waits while the
    // Wi-Fi driver has no free TX buffer, which stalls the receiver and so drops
    // READY. Returns false when the record was dropped. Receiver task only.
    bool forward(netbuf* record);

    // Counters written by the receiver and control tasks; a torn read only
    // skews one report line.
    const ForwardCounters& counters() const {
        return this->totals;
    }

private:
    void handle_request(netbuf* request);
    void send_discovery();

    netconn* control = nullptr;
    netconn* data = nullptr;

    std::uint32_t   discovery_txid = 1U;
    ForwardCounters totals {};
};

} // namespace hw_test

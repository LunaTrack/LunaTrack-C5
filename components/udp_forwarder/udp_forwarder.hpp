#pragma once

#include <lwip/ip_addr.h>

#include <cstdint>

struct netbuf;
struct netconn;

namespace c5 {

// UDP data path to the PC on the lwIP netconn API. A record goes from the SPI
// DMA buffer to the Wi-Fi driver without a copy: each receive buffer is the
// payload of a netbuf from netbuf_alloc(), which reserves room in front for the
// UDP, IP and link headers, so lwIP writes the headers in place and the Wi-Fi
// driver takes the single pbuf by reference (esp_wifi_internal_tx_by_ref).
// netbuf_ref() would not do: lwIP would chain a header pbuf in front, and the
// Wi-Fi netif copies every chained packet.
//
// The destination is set and cleared by whoever controls the session (another
// task); forward() reads it for every record.
struct ForwardCounters {
    std::uint32_t forwarded = 0U;
    std::uint64_t forwarded_bytes = 0U;
    std::uint32_t retries = 0U;
    std::uint32_t dropped = 0U;
};

class UdpForwarder {
public:
    // Opens the data connection. Call after WifiLink::start().
    void start();

    // Sends the following records to address:port, until clear_destination().
    void set_destination(const ip_addr_t& address, std::uint16_t port);
    void clear_destination();

    // True while a destination is set.
    bool active() const;

    // Sends one record, a netbuf from netbuf_alloc() trimmed to the record. The
    // caller keeps the netbuf and deletes it afterwards; the Wi-Fi driver holds
    // its own pbuf reference until the frame is on the air. Waits while the
    // Wi-Fi driver has no free TX buffer, which stalls the receiver and so drops
    // READY. Returns false when the record was dropped. Receiver task only.
    bool forward(netbuf* record);

    // Written by the receiver task; a torn read only skews one report line.
    const ForwardCounters& counters() const {
        return this->totals;
    }

private:
    netconn*        data = nullptr;
    ForwardCounters totals {};
};

} // namespace c5

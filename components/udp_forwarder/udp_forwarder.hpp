#pragma once

#include <aes/esp_aes.h>
#include <lwip/ip_addr.h>

#include <cstdint>

#include "wait_budget.hpp"

struct netbuf;
struct netconn;

namespace c5 {

struct ForwardDestination;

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
    std::uint32_t encrypted = 0U;
    std::uint64_t forwarded_bytes = 0U;
    std::uint32_t retries = 0U;
    std::uint32_t dropped = 0U;
};

class UdpForwarder {
public:
    // Opens the data connection. Call after WifiLink::start().
    void start();

    // Sends the following records to address:port, until clear_destination().
    // With data_key, every record is encrypted with AES-128-CTR as the hdl repo's
    // protocol/v2/DATA_RECORD.md describes, in place just before it is sent.
    // owner tags the destination with its connection's generation.
    void set_destination(const ip_addr_t&    address,
                         std::uint16_t       port,
                         const std::uint8_t* data_key = nullptr,
                         std::uint32_t       owner = 0U);
    void clear_destination();

    // Clears the destination only if it was set with this owner; returns true
    // when it did. For a task that wants the stream to stop at once but may
    // have seen a connection that a newer one has replaced since.
    bool clear_destination_if(std::uint32_t owner);

    // True while a destination is set.
    bool active() const;

    // True once an encrypted destination saw a stream reach the last sequence
    // number: its next record would repeat a counter block under the key, so the
    // forwarder drops every record until the next set_destination(), and the
    // connection must end.
    bool key_exhausted() const;

    // Encrypts the golden record of protocol/v2/golden_vectors.json with the
    // test data key and compares header and payload start with the vector.
    // Touches no live state, so it may run beside the receiver.
    static bool self_test();

    // Sends one record, a netbuf from netbuf_alloc() trimmed to the record. The
    // caller keeps the netbuf and deletes it afterwards; the Wi-Fi driver holds
    // its own pbuf reference until the frame is on the air. Waits while the
    // Wi-Fi driver has no free TX buffer, but only as long as WaitBudget allows,
    // so that the AG32 never overruns its queues. Returns false when the record
    // was dropped. Receiver task only.
    bool forward(netbuf* record);

    // Written by the receiver task; a torn read only skews one report line.
    const ForwardCounters& counters() const {
        return this->totals;
    }

private:
    // Encrypts record in place for target; false when it must be dropped.
    bool encrypt(std::uint8_t* record, std::size_t length, const ForwardDestination& target);

    netconn*        data = nullptr;
    ForwardCounters totals {};

    // Receiver task only.
    WaitBudget      wait_budget {};
    esp_aes_context cipher {};
    bool            cipher_ready = false;
    std::uint32_t   cipher_generation = 0U;
};

} // namespace c5

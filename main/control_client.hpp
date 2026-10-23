#pragma once

#include <cstddef>
#include <cstdint>

namespace hw_test {

// Control link to the AG32 on UART1 (facial_v2_hdl docs/AG32_ESP32C5_TRANSPORT.md,
// "COBS UART control messages"). The C5 is the requester: it sends HELLO and
// STATUS alternately, and the AG32's production ControlChannel answers each with
// ACK and its 8-byte status (epoch, records sent, capture active, ready).
struct ControlCounters {
    std::uint32_t requests = 0U;
    std::uint32_t replies = 0U;
    std::uint32_t timeouts = 0U;
    std::uint32_t bad_frames = 0U;
    std::uint32_t last_records_sent = 0U;
    std::uint32_t round_trip_us = 0U;
};

class ControlClient {
public:
    void start();

    // Control task body: one request every period, forever.
    [[noreturn]] void run();

    const ControlCounters& counters() const {
        return this->totals;
    }

private:
    // Sends one request and waits for its reply. Returns true for a valid ACK
    // with the same transaction ID.
    bool exchange(std::uint8_t type);

    // Reads one 0x00-terminated frame into encoded. Returns its length, or 0 on timeout.
    std::size_t read_frame(std::uint8_t* encoded, std::size_t capacity);

    ControlCounters totals {};
    std::uint16_t   transaction = 1U;
    std::uint32_t   reports = 0U;
};

} // namespace hw_test

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace hw_test {

// Control link to the AG32 on UART1 (facial_v2_hdl docs/AG32_ESP32C5_TRANSPORT.md,
// "COBS UART control messages"). The C5 is the requester: it sends HELLO and
// STATUS alternately, and the AG32's production ControlChannel answers each with
// ACK and its 8-byte status (epoch, records sent, capture active, ready).
//
// Stage 7: while a PC asks for camera data, the client sends START_CAPTURE and
// the AG32 transport service sends the real camera chunks; when the PC stops,
// it sends STOP_CAPTURE. A STATUS that shows the capture inactive while it
// should run (the service latched FAULT, for example after a queue overrun)
// gets a RESTART_CAPTURE, which starts a new epoch.
struct ControlCounters {
    std::uint32_t requests = 0U;
    std::uint32_t replies = 0U;
    std::uint32_t timeouts = 0U;
    std::uint32_t bad_frames = 0U;
    std::uint32_t last_records_sent = 0U;
    std::uint32_t round_trip_us = 0U;

    // Stage 7 capture control.
    bool          capturing = false;
    std::uint16_t capture_epoch = 0U;
    std::uint32_t starts = 0U;
    std::uint32_t restarts = 0U;
    std::uint32_t refused = 0U;
};

class ControlClient {
public:
    void start();

    // Control task body, forever: one request every period, plus the capture
    // commands that capture_wanted() calls for.
    [[noreturn]] void run(bool (*capture_wanted)());

    const ControlCounters& counters() const {
        return this->totals;
    }

private:
    // One decoded reply: its type and payload.
    struct Reply {
        std::uint8_t  type = 0U;
        std::uint8_t  payload[8] = {};
        std::uint16_t payload_bytes = 0U;
    };

    // Sends one request and waits up to timeout_ms for the reply with the same
    // transaction ID. Returns false on a timeout or a malformed reply.
    bool exchange(std::uint8_t type, std::uint32_t timeout_ms, Reply& reply);

    // HELLO or STATUS. Returns true for a valid ACK with the 8-byte status, and
    // sets capture_active from it.
    bool query(std::uint8_t type, bool& capture_active);

    // START, RESTART or STOP. Returns true when the AG32 confirmed it.
    bool command(std::uint8_t type);

    // Reads one 0x00-terminated frame into encoded. Returns its length, or 0 on timeout.
    std::size_t read_frame(std::uint8_t* encoded, std::size_t capacity, std::uint32_t timeout_ms);

    ControlCounters totals {};
    std::uint16_t   transaction = 1U;
    std::uint32_t   reports = 0U;
};

} // namespace hw_test

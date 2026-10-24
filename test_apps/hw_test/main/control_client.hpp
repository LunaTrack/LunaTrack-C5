#pragma once

#include <cstdint>

#include "control_link.hpp"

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
    std::uint32_t last_records_sent = 0U;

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

    // Requests, replies, timeouts and bad frames on the link.
    const c5::ControlLinkCounters& link_counters() const {
        return this->link.counters();
    }

private:
    // Sends one request without a payload and waits up to timeout_ms for the
    // reply. Returns false on a timeout or a malformed reply.
    bool exchange(std::uint8_t type, std::uint32_t timeout_ms, c5::ControlFrame& reply);

    // HELLO or STATUS. Returns true for a valid ACK with the 8-byte status, and
    // sets capture_active from it.
    bool query(std::uint8_t type, bool& capture_active);

    // START, RESTART or STOP. Returns true when the AG32 confirmed it.
    bool command(std::uint8_t type);

    c5::ControlLink link {};
    ControlCounters totals {};
    std::uint32_t   reports = 0U;
};

} // namespace hw_test

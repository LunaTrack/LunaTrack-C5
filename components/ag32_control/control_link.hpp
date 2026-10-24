#pragma once

#include <cstddef>
#include <cstdint>

#include "control_codec.hpp"

namespace c5 {

struct ControlLinkCounters {
    std::uint32_t requests = 0U;
    std::uint32_t replies = 0U;
    std::uint32_t timeouts = 0U;
    std::uint32_t bad_frames = 0U;
    std::uint32_t round_trip_us = 0U;
};

// The C5 end of the AG32 control link on UART1 at 921600 baud. The C5 is the
// requester and keeps one request outstanding: it sends a frame and waits for
// the AG32's reply with the same transaction ID. The AG32 defers the reply to
// START and RESTART until the cameras are armed and to STOP until the FPGA
// acknowledged it; it ignores a retransmission meanwhile, then replays its
// answer.
class ControlLink {
public:
    void start();

    // Sends request (type and payload) with the next transaction ID, which it
    // writes into request, and waits up to timeout_ms for the reply. Returns
    // false on a timeout or a malformed reply, both printed on the console.
    // One task only.
    bool exchange(ControlFrame& request, std::uint32_t timeout_ms, ControlFrame& reply);

    // A torn read only skews one report line.
    const ControlLinkCounters& counters() const {
        return this->totals;
    }

private:
    // Reads one 0x00-terminated frame into encoded. Returns its length, or 0 on timeout.
    std::size_t read_frame(std::uint8_t* encoded, std::size_t capacity, std::uint32_t timeout_ms);

    ControlLinkCounters totals {};
    std::uint16_t       transaction = 1U;
};

} // namespace c5

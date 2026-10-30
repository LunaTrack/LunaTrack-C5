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
    std::uint32_t unsolicited = 0U;
    std::uint32_t stale_replies = 0U;
    std::uint32_t round_trip_us = 0U;
};

// The C5 end of the AG32 control link on UART1 at 921600 baud (UART control v2).
// The C5 is the requester and keeps one request outstanding: it sends a frame and
// waits for the AG32's reply with the same transaction ID. The AG32 defers the
// reply to START and RESTART until the cameras are armed, to STOP until the FPGA
// acknowledged it and to CONFIGURE_CAPTURE until the sensors are written; it
// ignores a retransmission meanwhile, then replays its answer. LOG and EVENT
// frames can arrive at any time, also between a request and its reply; they go
// to the unsolicited handler.
class ControlLink {
public:
    using UnsolicitedHandler = void (*)(const ControlFrame& frame);

    void start();

    // Receives every LOG and EVENT frame, from exchange() and drain(). Optional.
    void set_unsolicited_handler(UnsolicitedHandler handler) {
        this->unsolicited = handler;
    }

    // Sends request (type and payload) with the next transaction ID, which it
    // writes into request, and waits up to timeout_ms for the reply; without one
    // it retransmits with the same transaction up to three times. Returns false
    // when no attempt got a reply, printed on the console. One task only.
    bool exchange(ControlFrame& request, std::uint32_t timeout_ms, ControlFrame& reply);

    // Handles the frames that arrive within timeout_ms while no request is
    // outstanding: LOG and EVENT go to the handler, late replies are dropped.
    void drain(std::uint32_t timeout_ms);

    // A torn read only skews one report line.
    const ControlLinkCounters& counters() const {
        return this->totals;
    }

private:
    // Reads one 0x00-terminated frame into encoded until deadline_us. Returns its
    // length, or 0 on timeout.
    std::size_t read_frame(std::uint8_t* encoded, std::size_t capacity, std::int64_t deadline_us);

    // Decodes one frame; hands an unsolicited one to the handler. Returns true for
    // a frame that is not unsolicited, now in frame.
    bool receive(const std::uint8_t* encoded, std::size_t bytes, ControlFrame& frame);

    ControlLinkCounters totals {};
    UnsolicitedHandler  unsolicited = nullptr;
    std::uint16_t       transaction = 1U;
};

} // namespace c5

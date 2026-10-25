#pragma once

#include <cstddef>
#include <cstdint>

#include "control_codec.hpp"

namespace c5 {

struct Ag32LinkCounters {
    std::uint32_t requests = 0U;     // transmissions, retransmissions included
    std::uint32_t replies = 0U;
    std::uint32_t timeouts = 0U;     // attempts without a reply
    std::uint32_t bad_frames = 0U;   // COBS, length, version or CRC errors
    std::uint32_t unsolicited = 0U;  // LOG and EVENT frames
    std::uint32_t stale_replies = 0U;
    std::uint32_t round_trip_us = 0U; // of the last answered request
};

// The production C5 end of the AG32 control link on UART1 at 921600 baud
// (facial_v2_hdl protocol/uart/CONTROL_UART.md, UART control v2). Unlike
// ControlLink, which the hw-test uses, it is asynchronous: a reader task of its
// own decodes every frame, hands replies to the waiting request() by
// transaction ID, and passes LOG and EVENT frames (transaction 0) to the
// unsolicited handler. The UART input is never flushed before a request.
class Ag32Link {
public:
    // Called from the reader task for every LOG and EVENT frame; must return
    // quickly (push to a ring, post to a queue).
    using UnsolicitedHandler = void (*)(const ControlFrame& frame, void* context);

    // Installs the UART driver and starts the reader task.
    void start(UnsolicitedHandler handler, void* context);

    // Sends a request with the next nonzero transaction ID and waits up to
    // timeout_ms for the reply with that ID; without one it retransmits with the
    // same ID up to three times. Returns false when no attempt was answered.
    // Callers are serialised by a mutex, so only one request is outstanding.
    bool request(std::uint8_t type,
                 const std::uint8_t* payload,
                 std::size_t payload_bytes,
                 std::uint32_t timeout_ms,
                 ControlFrame& reply);

    // Resets the AG32: pulls AG32_nRST (GPIO9) low as an open-drain output for
    // 10 ms, then releases it to high impedance. The AG32 restarts and sends
    // EVENT BOOTED once its cameras are up, about 2 s later.
    void reset_ag32();

    // A torn read only skews one report line.
    const Ag32LinkCounters& counters() const {
        return this->totals;
    }

private:
    static void reader_task(void* self);
    void        read_forever();
    void        dispatch(const std::uint8_t* encoded, std::size_t bytes);

    Ag32LinkCounters   totals {};
    UnsolicitedHandler unsolicited = nullptr;
    void*              unsolicited_context = nullptr;
    std::uint16_t      transaction = 1U;

    // The outstanding request, shared with the reader task. Opaque FreeRTOS
    // handles keep the header free of FreeRTOS includes.
    void*                  request_mutex = nullptr; // SemaphoreHandle_t
    void*                  reply_ready = nullptr;   // SemaphoreHandle_t (binary)
    volatile std::uint16_t waiting_transaction = 0U; // 0 while nothing waits
    ControlFrame           reply_slot {};
};

} // namespace c5

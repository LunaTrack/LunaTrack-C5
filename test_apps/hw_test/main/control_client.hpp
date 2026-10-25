#pragma once

#include <freertos/FreeRTOS.h>

#include <cstddef>
#include <cstdint>

#include "control_link.hpp"

namespace hw_test {

// Control link to the AG32 on UART1 (facial_v2_hdl protocol/uart/CONTROL_UART.md,
// UART control v2). The C5 is the requester: it sends HELLO and STATUS
// alternately and prints the AG32's LOG and EVENT frames as they arrive.
// CONFIGURE_CAPTURE requests from the PC (request_configure()) are forwarded one
// at a time.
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

    // Called from the control task with the AG32's reply, or nullptr when it did
    // not answer.
    using ConfigureDone = void (*)(const c5::ControlFrame* reply, void* context);

    // Queues one CONFIGURE_CAPTURE payload (op, count, entries) for the AG32.
    // Returns false while another one is pending. Any task.
    bool request_configure(const std::uint8_t* payload, std::size_t bytes, ConfigureDone done, void* context);

    // True while a CONFIGURE_CAPTURE request is queued or running.
    bool configure_busy() const {
        return this->configure_pending;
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

    // Runs a queued CONFIGURE_CAPTURE, if any.
    void run_configure();

    c5::ControlLink link {};

    // The queued CONFIGURE_CAPTURE request, written by request_configure().
    portMUX_TYPE    configure_lock = portMUX_INITIALIZER_UNLOCKED;
    volatile bool   configure_pending = false;
    std::size_t     configure_bytes = 0U;
    std::uint8_t    configure_payload[c5::CONTROL_MAX_PAYLOAD_BYTES] = {};
    ConfigureDone   configure_done = nullptr;
    void*           configure_context = nullptr;
    ControlCounters totals {};
    std::uint32_t   reports = 0U;
};

} // namespace hw_test

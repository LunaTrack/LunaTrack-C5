#pragma once

#include <cstdint>

#include "control_client.hpp"
#include "udp_forwarder.hpp"

struct netbuf;
struct netconn;

namespace hw_test {

// Stage 6 and 7 control of the PC stream. Discovery uses the control v2
// DISCOVERY datagram (facial_v2_hdl protocol/v2/CONTROL_UDP.md), broadcast
// every second to port 47530 while no PC streams. The handshake and session
// control of v2 are not implemented here; a PC asks for the records with the
// hw-test STREAM request instead:
//
//   offset 0  "FV2T" (4 bytes)   4  command: 0 stop, 1 stream, 2 stream and capture
//          5  data port, u16 little-endian, nonzero for commands 1 and 2
//
// sent to the C5 control port 47531, repeated as a keep-alive. Command 3 is a
// bench hook for the AG32 camera parameters:
//
//   offset 0  "FV2T"   4  command 3   5  UART CONFIGURE_CAPTURE payload (op, count, entries)
//
// The C5 forwards the payload to the AG32 and answers the request's source with
// "FV2T", 0x83, 0 (answered) or 1 (no reply), the reply type and its payload. The C5 then sends
// every record as one datagram to the request's source address at the data
// port, and stops after 5 s without a request or on command 0. Command 1
// forwards whatever the AG32 sends (stage 6: its synthetic bursts); command 2
// also has the C5 start the AG32 camera capture and stop it when the stream
// ends (stage 7).
class StreamServer {
public:
    // Opens the control connection. Call after WifiLink::start().
    void start(c5::UdpForwarder& forwarder, ControlClient& control_client);

    // Control task body: serves STREAM requests, broadcasts DISCOVERY every
    // second while no PC streams and ends a stream whose PC went quiet.
    // wifi_connected tells whether the station has an address.
    [[noreturn]] void run(bool (*wifi_connected)());

    // True while a PC streams.
    bool streaming() const;

    // True while a PC streams with command 2: the AG32 should capture.
    bool capture_requested() const;

    std::uint32_t requests() const {
        return this->request_count;
    }

private:
    void handle_request(netbuf* request);
    void handle_configure(netbuf* request);
    void stop();

    // Sends the AG32's CONFIGURE reply to the PC that asked; runs in the control task.
    static void send_configure_reply(const c5::ControlFrame* reply, void* context);

    c5::UdpForwarder* forwarder = nullptr;
    ControlClient*    control_client = nullptr;
    ip_addr_t         configure_address = {};
    std::uint16_t     configure_port = 0U;
    netconn*          control = nullptr;
    std::uint32_t     discovery_txid = 1U;
    std::uint32_t     request_count = 0U;
};

} // namespace hw_test

#pragma once

#include <cstddef>
#include <cstdint>

#include "control_backend.hpp"

namespace c5 {

class ConfigStore;
class UdpForwarder;

struct ControlServerCounters {
    std::uint32_t datagrams = 0U;       // received on the control port
    std::uint32_t dropped = 0U;         // failed validation, silently dropped
    std::uint32_t handshakes = 0U;      // accepted
    std::uint32_t rejected = 0U;        // rejected handshakes
    std::uint32_t replayed = 0U;        // duplicates answered from the cache
    std::uint32_t connections_ended = 0U;
    std::uint32_t logs_sent = 0U;
    std::uint32_t events_sent = 0U;
};

// PC control v2 on UDP port 47531 (hdl repo protocol/v2/CONTROL_UDP.md):
// DISCOVERY broadcasts and PROBE answers, key and session handshakes with the
// HMAC-SHA256 trailers, the 8 stored sessions, one active connection with its
// replay window and 16-entry response cache, the session requests, LOG
// forwarding from the log ring and EVENT messages. Data records go out through
// the UdpForwarder, which gets the connection's destination and data key.
//
// Everything protocol-related runs in the server task (run()); the other
// public functions only post to it and are safe from any task.
class ControlServer {
public:
    // Opens the control socket; call once the station has started. key is the
    // device key (UTF-8, at most 63 bytes), copied; nullptr or empty refuses
    // every handshake with BAD_PROOF and logs why.
    void start(ConfigStore& store, ControlBackend& backend, UdpForwarder& forwarder, const char* key);

    // Server task body.
    [[noreturn]] void run();

    // Reports the outcome of ControlBackend::submit(token, ...). A result for a
    // connection that has ended since is discarded.
    void complete(std::uint32_t token, const CommandResult& result);

    // Sends EVENT event with data to the connected PC, if any.
    void send_event(std::uint8_t event, const std::uint8_t* data, std::size_t data_bytes);

    // Ends the active connection, if any: an encrypted one that must not go on
    // under its data key (the AG32 rebooted, epochs or the key ran out), so the
    // PC gets CONNECTION_ENDING REKEY. The data stream stops at once; the rest
    // follows in the server task. Ends only the connection that is active when
    // called, never a newer one.
    void end_connection(const char* why);

    bool connected() const;
    bool encrypted() const;

    // The low 16 bits of the connection generation, which a submit token carries
    // in its upper half. A token whose generation differs belongs to a connection
    // that has ended.
    std::uint32_t generation() const;

    const ControlServerCounters& counters() const {
        return this->totals;
    }

private:
    ControlServerCounters totals {};
};

} // namespace c5

#pragma once

#include <lwip/ip_addr.h>

#include <cstddef>
#include <cstdint>

struct netconn;

namespace c5 {

// Control v2 DISCOVERY datagram (facial_v2_hdl protocol/v2/CONTROL_UDP.md),
// broadcast to DISCOVERY_PORT, or sent unicast as the answer to a PROBE. It
// goes out from the control connection, so its source port tells the PC where
// to send control requests.
constexpr std::uint16_t DISCOVERY_PORT = 47530U;
constexpr std::uint16_t CONTROL_PORT = 47531U;
constexpr std::size_t   DISCOVERY_NONCE_BYTES = 16U;

// Sends one DISCOVERY to address:port with the given free-running txid. nonce
// is the fresh c5_nonce for this DISCOVERY, which the caller draws and keeps for
// the handshake check. active tells whether the C5 has a PC connection; name is
// cut to 32 bytes. Failures are ignored: the next DISCOVERY follows.
void send_discovery(netconn*         control,
                    const ip_addr_t* address,
                    std::uint16_t    port,
                    std::uint32_t    txid,
                    const std::uint8_t (&nonce)[DISCOVERY_NONCE_BYTES],
                    bool        active,
                    const char* name);

} // namespace c5

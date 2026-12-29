#include "discovery.hpp"

#include <esp_mac.h>
#include <lwip/api.h>
#include <lwip/netbuf.h>

#include <cstddef>
#include <cstring>

namespace c5 {

namespace {

// Control v2 header: magic, version, type, flags, attempt, txid, body length.
constexpr std::uint16_t CONTROL_MAGIC = 0xC543U;
constexpr std::uint8_t  CONTROL_VERSION = 2U;
constexpr std::uint8_t  TYPE_DISCOVERY = 0x20U;
constexpr std::size_t   CONTROL_HEADER_BYTES = 12U;
constexpr std::size_t   MAX_NAME_BYTES = 32U;

void write_le16(std::uint8_t* target, std::uint16_t value) {
    target[0] = (std::uint8_t) value;
    target[1] = (std::uint8_t) (value >> 8U);
}

void write_le32(std::uint8_t* target, std::uint32_t value) {
    write_le16(target, (std::uint16_t) value);
    write_le16(target + 2, (std::uint16_t) (value >> 16U));
}

} // namespace

void send_discovery(netconn*         control,
                    const ip_addr_t* address,
                    std::uint16_t    port,
                    std::uint32_t    txid,
                    const std::uint8_t (&nonce)[DISCOVERY_NONCE_BYTES],
                    bool        active,
                    const char* name) {
    // Body: device_id (8), c5_nonce (16), active (1), name (1 + L).
    const std::size_t name_bytes = strnlen(name, MAX_NAME_BYTES);
    const std::size_t body_bytes = 8U + DISCOVERY_NONCE_BYTES + 1U + 1U + name_bytes;
    const std::size_t datagram_bytes = CONTROL_HEADER_BYTES + body_bytes;

    netbuf* const discovery = netbuf_new();

    if (discovery == nullptr) return;

    auto* const datagram = static_cast<std::uint8_t*>(netbuf_alloc(discovery, (u16_t) datagram_bytes));

    if (datagram == nullptr) {
        netbuf_delete(discovery);
        return;
    }

    write_le16(datagram, CONTROL_MAGIC);
    datagram[2] = CONTROL_VERSION;
    datagram[3] = TYPE_DISCOVERY;
    datagram[4] = 0U;
    datagram[5] = 1U;
    write_le32(datagram + 6, txid);
    write_le16(datagram + 10, (std::uint16_t) body_bytes);

    std::uint8_t* const body = datagram + CONTROL_HEADER_BYTES;

    // device_id is the factory EUI-64: on the C5 this call writes 8 bytes, the
    // base MAC with the two MAC extension bytes in the middle.
    std::memset(body, 0, 8U);
    esp_efuse_mac_get_default(body);
    std::memcpy(body + 8, nonce, DISCOVERY_NONCE_BYTES);
    body[24] = active ? 1U : 0U;
    body[25] = (std::uint8_t) name_bytes;
    std::memcpy(body + 26, name, name_bytes);

    netconn_sendto(control, discovery, address, port);
    netbuf_delete(discovery);
}

} // namespace c5

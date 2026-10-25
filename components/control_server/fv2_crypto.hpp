#pragma once

#include <cstddef>
#include <cstdint>

namespace c5::fv2_crypto {

// The control v2 keys and trailers (facial_v2_hdl protocol/v2/CONTROL_UDP.md,
// "Keys and trailers"), all HMAC-SHA256 with an ASCII label in front:
//
//   session_key = HMAC(key,         "FV2SK" || device_id || session_id)
//   conn_key    = HMAC(session_key, "FV2CK" || c5_nonce || pc_nonce)
//   data_key    = HMAC(conn_key,    "FV2DK")[:16]
//   handshake trailer = HMAC(credential, "FV2HS" || header || body)[:16]
//   message trailer   = HMAC(conn_key,   "FV2MS" || header || body)[:16]
//
// Every function returns false when PSA crypto failed; the output is then
// zero. psa_crypto_init() must have run first.

constexpr std::size_t KEY_BYTES = 32U;
constexpr std::size_t DATA_KEY_BYTES = 16U;
constexpr std::size_t TRAILER_BYTES = 16U;
constexpr std::size_t DEVICE_ID_BYTES = 8U;
constexpr std::size_t ID_BYTES = 8U;
constexpr std::size_t NONCE_BYTES = 16U;

// The signed part of a datagram: the 12-byte header and the body.
constexpr std::size_t MAX_MESSAGE_BYTES = 12U + 256U;

bool session_key(const std::uint8_t* key,
                 std::size_t         key_bytes,
                 const std::uint8_t (&device_id)[DEVICE_ID_BYTES],
                 const std::uint8_t (&session_id)[ID_BYTES],
                 std::uint8_t (&out)[KEY_BYTES]);

bool conn_key(const std::uint8_t (&session_key)[KEY_BYTES],
              const std::uint8_t (&c5_nonce)[NONCE_BYTES],
              const std::uint8_t (&pc_nonce)[NONCE_BYTES],
              std::uint8_t (&out)[KEY_BYTES]);

bool data_key(const std::uint8_t (&conn_key)[KEY_BYTES], std::uint8_t (&out)[DATA_KEY_BYTES]);

// message is the header followed by the body, at most MAX_MESSAGE_BYTES.
bool handshake_trailer(const std::uint8_t* credential,
                       std::size_t         credential_bytes,
                       const std::uint8_t* message,
                       std::size_t         message_bytes,
                       std::uint8_t (&out)[TRAILER_BYTES]);

bool message_trailer(const std::uint8_t (&conn_key)[KEY_BYTES],
                     const std::uint8_t* message,
                     std::size_t         message_bytes,
                     std::uint8_t (&out)[TRAILER_BYTES]);

// Compares in time independent of the contents, so a forged trailer cannot be
// found byte by byte from response timing.
bool equal(const std::uint8_t* a, const std::uint8_t* b, std::size_t bytes);

// Overwrites secret bytes in a way the compiler does not drop as a dead store.
void wipe(void* target, std::size_t bytes);

// Recomputes session_key, conn_key_1, conn_key_2, data_key_2 and the ping_1
// trailer of control_golden_vectors.json and compares them with the expected
// values. Logs the first mismatch.
bool self_test();

} // namespace c5::fv2_crypto

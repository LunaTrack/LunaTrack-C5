#pragma once

#include <cstddef>
#include <cstdint>

namespace c5 {

// AG32 control v2 frames on UART1 (hdl repo protocol/uart/CONTROL_UART.md).
// Decoded, a frame is
//   0 version 2   1 type   2 transaction (u16)   4 payload length N (u16)
//   6 payload     6+N CRC-16/CCITT-FALSE of bytes 0 to 5+N (u16)
// all little-endian, then COBS-encoded and terminated with 0x00 on the wire.
// Every reply payload starts with the request type; LOG and EVENT come
// unsolicited with transaction 0.
constexpr std::uint8_t CONTROL_VERSION = 2U;

// Request types (C5 to AG32).
constexpr std::uint8_t CONTROL_HELLO = 0x01U;
constexpr std::uint8_t CONTROL_STATUS = 0x02U;
constexpr std::uint8_t CONTROL_CONFIGURE_CAPTURE = 0x03U;
constexpr std::uint8_t CONTROL_START_CAPTURE = 0x04U;
constexpr std::uint8_t CONTROL_STOP_CAPTURE = 0x05U;
constexpr std::uint8_t CONTROL_RESTART_CAPTURE = 0x06U;
constexpr std::uint8_t CONTROL_SET_LOG_LEVEL = 0x10U;

// Reply types (AG32 to C5).
constexpr std::uint8_t CONTROL_ACK = 0x80U;
constexpr std::uint8_t CONTROL_NACK = 0x81U;
constexpr std::uint8_t CONTROL_EPOCH_STARTED = 0x82U;

// Unsolicited frames (AG32 to C5), transaction 0.
constexpr std::uint8_t CONTROL_LOG = 0x83U;
constexpr std::uint8_t CONTROL_EVENT = 0x84U;
constexpr std::uint8_t CONTROL_EVENT_BOOTED = 1U;
constexpr std::uint8_t CONTROL_EVENT_CAPTURE_STATE = 2U;
constexpr std::uint8_t CONTROL_EVENT_CAPTURE_FAULT = 3U;
constexpr std::uint8_t CONTROL_EVENT_CAMERA_FAULT = 4U;
constexpr std::uint8_t CONTROL_EVENT_CAMERA_TIMING_MARGIN = 5U;
constexpr std::uint8_t CONTROL_EVENT_CAMERA_RECONNECT = 6U;

// The AG32's ControlChannel limits (transport_types.hpp): payload bytes, and
// encoded bytes without the 0x00 terminator.
constexpr std::size_t CONTROL_MAX_PAYLOAD_BYTES = 240U;
constexpr std::size_t CONTROL_HEADER_BYTES = 6U;
constexpr std::size_t CONTROL_CRC_BYTES = 2U;
constexpr std::size_t CONTROL_DECODED_MAX_BYTES = CONTROL_HEADER_BYTES + CONTROL_MAX_PAYLOAD_BYTES + CONTROL_CRC_BYTES;
constexpr std::size_t CONTROL_ENCODED_MAX_BYTES = CONTROL_DECODED_MAX_BYTES + 1U;
// A request on the wire, between its two 0x00 delimiters.
constexpr std::size_t CONTROL_REQUEST_MAX_BYTES = CONTROL_ENCODED_MAX_BYTES + 2U;

struct ControlFrame {
    std::uint8_t  type = 0U;
    std::uint16_t transaction = 0U;
    std::uint16_t payload_bytes = 0U;
    std::uint8_t  payload[CONTROL_MAX_PAYLOAD_BYTES] = {};
};

// CRC-16/CCITT-FALSE: polynomial 0x1021, initial 0xFFFF, no reflection, no
// final XOR. The check value of "123456789" is 0x29B1.
std::uint16_t crc16_ccitt(const std::uint8_t* data, std::size_t bytes);

// COBS without the 0x00 terminator. output needs bytes + bytes / 254 + 1
// bytes. Returns the encoded length.
std::size_t cobs_encode(const std::uint8_t* input, std::size_t bytes, std::uint8_t* output);

// Returns the decoded length, or 0 for a malformed frame or one longer than
// capacity.
std::size_t cobs_decode(const std::uint8_t* input, std::size_t bytes, std::uint8_t* output, std::size_t capacity);

// Encodes a request for the wire into output, which needs
// CONTROL_REQUEST_MAX_BYTES: a 0x00, the COBS frame and its 0x00 terminator. The
// first 0x00 ends a request that lost its terminator on the way, which would
// otherwise spoil this one too; the AG32 ignores the empty frame it makes after
// an intact one. Returns the length on the wire, or 0 when the payload is
// longer than CONTROL_MAX_PAYLOAD_BYTES.
std::size_t encode_control_request(const ControlFrame& frame, std::uint8_t* output);

// Decodes one frame as read from the wire, without its 0x00 terminator, into
// frame and decoded, which keeps the raw decoded bytes for diagnostics and
// needs CONTROL_DECODED_MAX_BYTES. Returns the decoded length, or 0 for a
// malformed frame: bad COBS, length, version or CRC.
std::size_t decode_control_frame(const std::uint8_t* encoded, std::size_t bytes, ControlFrame& frame, std::uint8_t* decoded);

} // namespace c5

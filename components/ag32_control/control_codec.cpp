#include "control_codec.hpp"

#include <cstring>

namespace c5 {

namespace {

std::uint16_t read_le16(const std::uint8_t* source) {
    return (std::uint16_t) (source[0] | (source[1] << 8U));
}

void write_le16(std::uint8_t* target, std::uint16_t value) {
    target[0] = (std::uint8_t) value;
    target[1] = (std::uint8_t) (value >> 8U);
}

} // namespace

std::uint16_t crc16_ccitt(const std::uint8_t* data, std::size_t bytes) {
    std::uint16_t crc = 0xFFFFU;

    for (std::size_t index = 0U; index < bytes; index++) {
        crc ^= (std::uint16_t) (data[index] << 8U);

        for (int bit = 0; bit < 8; bit++)
            crc = (crc & 0x8000U) != 0U ? (std::uint16_t) ((crc << 1U) ^ 0x1021U) : (std::uint16_t) (crc << 1U);
    }

    return crc;
}

std::size_t cobs_encode(const std::uint8_t* input, std::size_t bytes, std::uint8_t* output) {
    std::size_t  code_index = 0U;
    std::size_t  write_index = 1U;
    std::uint8_t code = 1U;

    for (std::size_t index = 0U; index < bytes; index++) {
        if (input[index] == 0U) {
            output[code_index] = code;
            code_index = write_index++;
            code = 1U;
        } else {
            output[write_index++] = input[index];
            code++;

            if (code == 0xFFU) {
                output[code_index] = code;
                code_index = write_index++;
                code = 1U;
            }
        }
    }

    output[code_index] = code;
    return write_index;
}

std::size_t cobs_decode(const std::uint8_t* input, std::size_t bytes, std::uint8_t* output, std::size_t capacity) {
    std::size_t read_index = 0U;
    std::size_t write_index = 0U;

    while (read_index < bytes) {
        const std::uint8_t code = input[read_index++];

        if (code == 0U || read_index + code - 1U > bytes) return 0U;

        for (std::uint8_t step = 1U; step < code; step++) {
            if (write_index >= capacity) return 0U;
            output[write_index++] = input[read_index++];
        }

        if (code != 0xFFU && read_index < bytes) {
            if (write_index >= capacity) return 0U;
            output[write_index++] = 0U;
        }
    }

    return write_index;
}

std::size_t encode_control_request(const ControlFrame& frame, std::uint8_t* output) {
    if (frame.payload_bytes > CONTROL_MAX_PAYLOAD_BYTES) return 0U;

    std::uint8_t decoded[CONTROL_DECODED_MAX_BYTES];

    decoded[0] = CONTROL_VERSION;
    decoded[1] = frame.type;
    write_le16(decoded + 2, frame.transaction);
    write_le16(decoded + 4, frame.payload_bytes);
    std::memcpy(decoded + CONTROL_HEADER_BYTES, frame.payload, frame.payload_bytes);

    const std::size_t crc_offset = CONTROL_HEADER_BYTES + frame.payload_bytes;

    write_le16(decoded + crc_offset, crc16_ccitt(decoded, crc_offset));

    std::size_t wire_bytes = 0U;

    output[wire_bytes++] = 0U;
    wire_bytes += cobs_encode(decoded, crc_offset + CONTROL_CRC_BYTES, output + wire_bytes);
    output[wire_bytes++] = 0U;
    return wire_bytes;
}

std::size_t decode_control_frame(const std::uint8_t* encoded, std::size_t bytes, ControlFrame& frame, std::uint8_t* decoded) {
    const std::size_t decoded_bytes = cobs_decode(encoded, bytes, decoded, CONTROL_DECODED_MAX_BYTES);

    // The payload length must account for every byte between header and CRC.
    if (decoded_bytes < CONTROL_HEADER_BYTES + CONTROL_CRC_BYTES) return 0U;

    const std::uint16_t payload_bytes = read_le16(decoded + 4);

    if (decoded_bytes != CONTROL_HEADER_BYTES + payload_bytes + CONTROL_CRC_BYTES) return 0U;

    const std::size_t crc_offset = decoded_bytes - CONTROL_CRC_BYTES;

    if (decoded[0] != CONTROL_VERSION || crc16_ccitt(decoded, crc_offset) != read_le16(decoded + crc_offset)) return 0U;

    frame.type = decoded[1];
    frame.transaction = read_le16(decoded + 2);
    frame.payload_bytes = payload_bytes;
    std::memcpy(frame.payload, decoded + CONTROL_HEADER_BYTES, payload_bytes);

    return decoded_bytes;
}

} // namespace c5

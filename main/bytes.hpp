#pragma once

#include <cstdint>

namespace app {

// Little-endian field access for the UART and UDP protocol bodies, which are
// byte arrays without alignment.
inline std::uint16_t read_le16(const std::uint8_t* source) {
    return (std::uint16_t) (source[0] | (source[1] << 8U));
}

inline std::uint32_t read_le32(const std::uint8_t* source) {
    return (std::uint32_t) source[0] | ((std::uint32_t) source[1] << 8U) | ((std::uint32_t) source[2] << 16U)
           | ((std::uint32_t) source[3] << 24U);
}

inline void write_le16(std::uint8_t* target, std::uint16_t value) {
    target[0] = (std::uint8_t) value;
    target[1] = (std::uint8_t) (value >> 8U);
}

inline void write_le32(std::uint8_t* target, std::uint32_t value) {
    target[0] = (std::uint8_t) value;
    target[1] = (std::uint8_t) (value >> 8U);
    target[2] = (std::uint8_t) (value >> 16U);
    target[3] = (std::uint8_t) (value >> 24U);
}

} // namespace app

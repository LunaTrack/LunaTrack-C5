#pragma once

#include <cstddef>

namespace c5::device_key {

// The device key authenticates PC pairing and is the setup access point's
// WPA2 passphrase (facial_v2_hdl protocol/v2/CONTROL_UDP.md, Device key).
constexpr std::size_t MIN_BYTES = 16U;
constexpr std::size_t MAX_BYTES = 63U;

// Eight words of the EFF large wordlist (7776 words, about 12.9 bits each),
// each capitalised, concatenated: about 103 bits.
constexpr std::size_t WORDS = 8U;
constexpr std::size_t WORDLIST_SIZE = 7776U;

// Draws a new key with the hardware random number generator, uniformly over
// the wordlist, and draws again while the key is longer than 63 bytes. The
// Wi-Fi or Bluetooth radio must be on, or the bootloader's entropy source
// still enabled, for esp_random() to be truly random; the caller starts the
// radio first or accepts the bootloader seed.
void generate(char (&key)[MAX_BYTES + 1U]);

// True for a key that can serve as both: 16 to 63 bytes of printable ASCII,
// which WPA2 requires of a passphrase (the protocol allows any UTF-8, the
// access point does not).
bool valid(const char* key);

} // namespace c5::device_key

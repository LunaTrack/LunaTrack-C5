#include "build_identity.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>

namespace app {

namespace {

// "." and 8 hexadecimal digits: the first 4 bytes of the ELF SHA-256, as
// esp_app_get_elf_sha256() prints them.
constexpr std::size_t HASH_TEXT_BYTES = 9U;

} // namespace

void image_identity(const esp_app_desc_t& description, char (&identity)[FIRMWARE_IDENTITY_MAX_BYTES + 1U]) {
    const std::uint8_t* const hash = description.app_elf_sha256;
    char                      hash_text[HASH_TEXT_BYTES + 1U] = {};

    std::snprintf(hash_text, sizeof(hash_text), ".%02x%02x%02x%02x", hash[0], hash[1], hash[2], hash[3]);

    // The version gives way to the hash should it ever be longer than 23 bytes.
    const std::size_t version_bytes = strnlen(description.version, FIRMWARE_IDENTITY_MAX_BYTES - HASH_TEXT_BYTES);

    std::memcpy(identity, description.version, version_bytes);
    std::memcpy(identity + version_bytes, hash_text, sizeof(hash_text));
}

const char* firmware_identity() {
    static char identity[FIRMWARE_IDENTITY_MAX_BYTES + 1U] = {};

    if (identity[0] == '\0') image_identity(*esp_app_get_description(), identity);
    return identity;
}

} // namespace app

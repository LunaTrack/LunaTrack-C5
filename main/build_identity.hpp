#pragma once

#include <esp_app_desc.h>

#include <cstddef>

namespace app {

// The C5 firmware identity reported in DEVICE_INFO, the log and the setup
// page: the build version (PROJECT_VER, the release number and git describe
// --dirty, see CMakeLists.txt) and the first 8 hexadecimal digits of the app
// ELF SHA-256 that ESP-IDF stores in every image, for example
// "0.1.0+gd6d159b-dirty.3fa81c02". The hash names the exact binary, so two
// builds of one modified tree differ, as the AG32 identity does. The C5 makes
// no decision on it; OTA images are checked by their SHA-256.
const char* firmware_identity();

// The DEVICE_INFO version field holds 32 bytes.
constexpr std::size_t FIRMWARE_IDENTITY_MAX_BYTES = 32U;

// The same identity for any image, from its app description, such as the one
// esp_ota_get_partition_description() reads from an update slot.
void image_identity(const esp_app_desc_t& description, char (&identity)[FIRMWARE_IDENTITY_MAX_BYTES + 1U]);

} // namespace app

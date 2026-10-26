#include "ag32_images.hpp"

#include <esp_log.h>
#include <psa/crypto.h>

#include <cstddef>
#include <cstring>

namespace c5 {

namespace {

constexpr const char* TAG = "ag32_images";

#include "ag32_manifest.inc"

extern "C" const std::uint8_t ag32_firmware_start[] asm("_binary_ag32_firmware_bin_start");
extern "C" const std::uint8_t ag32_firmware_end[] asm("_binary_ag32_firmware_bin_end");
extern "C" const std::uint8_t ag32_bitstream_start[] asm("_binary_ag32_bitstream_bin_start");
extern "C" const std::uint8_t ag32_bitstream_end[] asm("_binary_ag32_bitstream_bin_end");
extern "C" const std::uint8_t ag32_loader_start[] asm("_binary_ag32_loader_bin_start");
extern "C" const std::uint8_t ag32_loader_end[] asm("_binary_ag32_loader_bin_end");

Ag32Image make_image(const std::uint8_t* start,
                     const std::uint8_t* end,
                     std::uint32_t       address,
                     const std::uint8_t (&sha256)[32]) {
    Ag32Image image;

    image.data = start;
    image.bytes = static_cast<std::uint32_t>(end - start);
    image.address = address;
    std::memcpy(image.sha256, sha256, sizeof(image.sha256));
    return image;
}

Ag32Images make_images() {
    Ag32Images images;

    images.firmware = make_image(ag32_firmware_start, ag32_firmware_end, MANIFEST_FIRMWARE_ADDRESS, MANIFEST_FIRMWARE_SHA256);
    images.bitstream
        = make_image(ag32_bitstream_start, ag32_bitstream_end, MANIFEST_BITSTREAM_ADDRESS, MANIFEST_BITSTREAM_SHA256);
    images.loader = make_image(ag32_loader_start, ag32_loader_end, MANIFEST_LOADER_ADDRESS, MANIFEST_LOADER_SHA256);
    images.firmware_version = MANIFEST_FIRMWARE_VERSION;
    return images;
}

bool intact(const char* name, const Ag32Image& image, std::uint32_t manifest_bytes) {
    std::uint8_t digest[32] = {};
    std::size_t  digest_bytes = 0U;

    if (image.bytes != manifest_bytes) {
        ESP_LOGE(TAG, "%s is %u bytes, the manifest says %u", name, (unsigned) image.bytes, (unsigned) manifest_bytes);
        return false;
    }

    const psa_status_t status = psa_hash_compute(PSA_ALG_SHA_256, image.data, image.bytes, digest, sizeof(digest), &digest_bytes);
    if (status != PSA_SUCCESS || digest_bytes != sizeof(digest)) {
        ESP_LOGE(TAG, "hashing %s failed (%d)", name, (int) status);
        return false;
    }
    if (std::memcmp(digest, image.sha256, sizeof(digest)) != 0) {
        ESP_LOGE(TAG, "%s does not match its SHA-256 in the manifest", name);
        return false;
    }
    return true;
}

} // namespace

const Ag32Images& ag32_images() {
    static const Ag32Images images = make_images();

    return images;
}

bool ag32_images_intact() {
    const Ag32Images& images = ag32_images();

    if (psa_crypto_init() != PSA_SUCCESS) {
        ESP_LOGE(TAG, "PSA crypto init failed");
        return false;
    }

    // Every item is checked, so the log names each damaged one.
    bool ok = intact("firmware", images.firmware, MANIFEST_FIRMWARE_BYTES);
    ok = intact("bitstream", images.bitstream, MANIFEST_BITSTREAM_BYTES) && ok;
    ok = intact("loader", images.loader, MANIFEST_LOADER_BYTES) && ok;

    if (ok)
        ESP_LOGI(TAG,
                 "embedded AG32 firmware %s (%u bytes), bitstream %02x%02x%02x%02x (%u bytes), loader %u bytes",
                 images.firmware_version,
                 (unsigned) images.firmware.bytes,
                 images.bitstream.sha256[0],
                 images.bitstream.sha256[1],
                 images.bitstream.sha256[2],
                 images.bitstream.sha256[3],
                 (unsigned) images.bitstream.bytes,
                 (unsigned) images.loader.bytes);
    return ok;
}

} // namespace c5

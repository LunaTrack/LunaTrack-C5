#pragma once

#include <cstdint>

namespace c5 {

// One embedded AG32 image and where it belongs in AG32 memory.
struct Ag32Image {
    const std::uint8_t* data = nullptr;
    std::uint32_t       bytes = 0U;
    std::uint32_t       address = 0U;
    std::uint8_t        sha256[32] = {};
};

// The AG32 images this C5 application carries (hdl repo
// docs/FIRMWARE_UPDATE.md). The C5 and AG32 firmware are paired: at every
// boot the AG32 must report firmware_version and the bitstream SHA-256 in its
// HELLO, or the C5 programs these images.
struct Ag32Images {
    Ag32Image   firmware;  // flash, from 0x80000000
    Ag32Image   bitstream; // flash, at the address the option bytes hold
    Ag32Image   loader;    // SRAM flash loader
    const char* firmware_version = "";
};

const Ag32Images& ag32_images();

// Hashes every image and compares it with the manifest; about 20 ms. A
// mismatch means this application image is damaged: the C5 must not program
// the AG32 from it.
bool ag32_images_intact();

} // namespace c5

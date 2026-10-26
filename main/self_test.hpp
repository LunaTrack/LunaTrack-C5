#pragma once

#include <cstdint>

#include "ag32_manager.hpp"
#include "config_store.hpp"
#include "ota_update.hpp"

namespace app {

// The self-test of an updated image (hdl repo docs/FIRMWARE_UPDATE.md,
// "Self-test"). Before rebooting into a verified update the old image records
// a baseline with the same checks; the new image runs them at its first boot
// and must pass every check the baseline passed. The AG32 images and the
// pairing are always required, since they do not depend on the hardware.
constexpr std::uint8_t SELF_TEST_FORMAT = 1U;

constexpr std::uint16_t CHECK_IMAGES = 1U << 0U;
constexpr std::uint16_t CHECK_AG32 = 1U << 1U;
constexpr std::uint16_t CHECK_CAMERA0 = 1U << 2U; // shifted by the camera, 0-2
constexpr std::uint16_t CHECK_STREAM0 = 1U << 5U; // shifted by the stream, 0-2
constexpr std::uint16_t CHECK_WIFI = 1U << 8U;
constexpr std::uint16_t ALWAYS_REQUIRED = CHECK_IMAGES | CHECK_AG32;

// The capture check runs this long; a stream passes with at least one valid record.
constexpr std::uint32_t SELF_TEST_CAPTURE_MS = 2000U;

// The whole self-test of a new image, from the start of its supervisor.
constexpr std::uint32_t SELF_TEST_LIMIT_MS = 60000U;

// The result of the checks. wifi_tested is false where the station does not
// run (setup mode); the check then counts as not made.
c5::SelfTestResult make_result(const Ag32SelfTest& ag32, bool wifi_tested, bool wifi_up);

// The checks a new image must pass against this baseline.
std::uint16_t required_checks(const c5::SelfTestResult& baseline);

// The first required check the result failed, as the UPDATE_STATUS error with
// its detail (camera or stream, else 0xFF); NONE when every one passed.
c5::UpdateError judge(const c5::SelfTestResult& baseline,
                      const c5::SelfTestResult& result,
                      bool                      programming_failed,
                      std::uint8_t&             detail);

// True when a verified update waits for the next restart.
bool update_waiting();

// Runs the checks on this, the old image, and saves them as the baseline of
// the waiting update, with the update's identity; call right before the
// restart into it. Does nothing when no update waits. Blocks a few seconds.
void record_baseline(c5::ConfigStore& store, Ag32Manager& manager, RecordProbe* probe, bool wifi_tested, bool wifi_up);

} // namespace app

#include "self_test.hpp"

#include <esp_log.h>
#include <esp_ota_ops.h>

#include <cstring>

#include "build_identity.hpp"

namespace app {

namespace {

constexpr const char* TAG = "self_test";

// The AG32 worker may be in a bring-up when the baseline is asked for.
constexpr std::uint32_t BASELINE_TIMEOUT_MS = 15000U;

void set(c5::SelfTestResult& result, std::uint16_t check, bool passed) {
    result.tested |= check;
    if (passed) result.passed |= check;
}

} // namespace

c5::SelfTestResult make_result(const Ag32SelfTest& ag32, bool wifi_tested, bool wifi_up) {
    c5::SelfTestResult result;

    result.format = SELF_TEST_FORMAT;
    set(result, CHECK_IMAGES, ag32.answered && ag32.images_intact);
    set(result, CHECK_AG32, ag32.answered && ag32.paired);
    for (std::uint16_t camera = 0U; camera < 3U; camera++)
        set(result, (std::uint16_t) (CHECK_CAMERA0 << camera), ag32.answered && ag32.camera_ok[camera]);
    if (ag32.capture_ran) {
        for (std::uint16_t stream = 0U; stream < 3U; stream++)
            set(result, (std::uint16_t) (CHECK_STREAM0 << stream), ag32.valid_records[stream] > 0U);
    }
    if (wifi_tested) set(result, CHECK_WIFI, wifi_up);
    return result;
}

std::uint16_t required_checks(const c5::SelfTestResult& baseline) {
    // A check that did not pass before, or that the old image did not know,
    // cannot fail the update.
    const std::uint16_t from_baseline = baseline.format == SELF_TEST_FORMAT ? baseline.passed : 0U;

    return from_baseline | ALWAYS_REQUIRED;
}

c5::UpdateError judge(const c5::SelfTestResult& baseline,
                      const c5::SelfTestResult& result,
                      bool                      programming_failed,
                      std::uint8_t&             detail) {
    const std::uint16_t failed = required_checks(baseline) & ~result.passed;

    detail = 0xFFU;
    if ((failed & CHECK_IMAGES) != 0U) return c5::UpdateError::IMAGES_DAMAGED;
    if ((failed & CHECK_AG32) != 0U)
        return programming_failed ? c5::UpdateError::AG32_PROGRAMMING : c5::UpdateError::AG32_NOT_PAIRED;
    for (std::uint8_t camera = 0U; camera < 3U; camera++) {
        if ((failed & (CHECK_CAMERA0 << camera)) == 0U) continue;
        detail = camera;
        return c5::UpdateError::CAMERA_REGRESSION;
    }
    for (std::uint8_t stream = 0U; stream < 3U; stream++) {
        if ((failed & (CHECK_STREAM0 << stream)) == 0U) continue;
        detail = stream;
        return c5::UpdateError::CAPTURE_REGRESSION;
    }
    if ((failed & CHECK_WIFI) != 0U) return c5::UpdateError::WIFI_REGRESSION;
    return c5::UpdateError::NONE;
}

bool update_waiting() {
    return esp_ota_get_boot_partition() != esp_ota_get_running_partition();
}

void record_baseline(c5::ConfigStore& store, Ag32Manager& manager, RecordProbe* probe, bool wifi_tested, bool wifi_up) {
    const esp_partition_t* const target = esp_ota_get_boot_partition();
    esp_app_desc_t               description {};

    if (!update_waiting() || target == nullptr || esp_ota_get_partition_description(target, &description) != ESP_OK) return;

    c5::UpdateRecord record;

    image_identity(description, record.target);
    record.state = c5::UPDATE_RECORD_SELF_TEST;
    record.baseline = make_result(manager.self_test(probe, SELF_TEST_CAPTURE_MS, BASELINE_TIMEOUT_MS), wifi_tested, wifi_up);
    store.save_update(record);

    ESP_LOGI(TAG,
             "baseline for %s: tested 0x%03X, passed 0x%03X",
             record.target,
             (unsigned) record.baseline.tested,
             (unsigned) record.baseline.passed);
}

} // namespace app

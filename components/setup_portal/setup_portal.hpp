#pragma once

#include <cstddef>
#include <cstdint>

namespace c5 {

class ConfigStore;
class WifiLink;

// What the setup page shows that only the application knows. Filled on every
// GET /api/status.
struct SetupStatus {
    std::uint8_t  fault_code = 0U; // 0: entered on request (SW3 or ENTER_SETUP)
    std::uint16_t fault_total = 0U;
    std::uint32_t fault_uptime_s = 0U;
    std::uint32_t boots = 0U; // boots without a healthy run
    std::int32_t  reset_reason = 0;
    std::uint32_t timeout_s = 0U; // until the restart into RUN; 0 when setup mode does not time out
    char          c5_version[33] = {};

    bool         ag32_ready = false;
    char         ag32_version[33] = {};
    std::uint8_t bitstream[8] = {};
    std::uint8_t camera_status[3] = {}; // HELLO bits: 1 present, 2 configured, 4 faulted
    std::uint8_t camera_chip_id[3] = {};

    // The last update, when it was rolled back: UPDATE_STATUS's error and detail.
    bool         update_rolled_back = false;
    std::uint8_t update_error = 0U;
    std::uint8_t update_detail = 0xFFU;
};

// The application behind the setup page. Called from the HTTP server task.
class SetupBackend {
public:
    virtual void status(SetupStatus& status) = 0;

    // Restarts into BOOT about 500 ms later, so the HTTP reply leaves first.
    // The supervisor clears its crash-loop count: a person has intervened.
    virtual void restart() = 0;

protected:
    ~SetupBackend() = default;
};

// Setup mode (docs/SUPERVISOR.md, Setup mode and Setup page API): the access
// point, a captive DNS on UDP 53 that answers every A query with 192.168.4.1
// (the page is served as SETUP_URL),
// and esp_http_server on port 80 serving the embedded gzip page and the JSON
// API under /api/. It reads and writes the Wi-Fi credentials, the device
// name, the device key and the sessions in the store directly; it never logs
// the Wi-Fi password or the device key.
class SetupPortal {
public:
    // Starts the access point (the device name with a -Setup suffix, WPA2 with
    // key), the DNS and the HTTP server. default_name stands in for a device
    // with no stored name. Returns false, with the cause logged, if any of them
    // fails; the supervisor then enters FAILSAFE. default_name and key are copied.
    bool start(ConfigStore& store, WifiLink& wifi, SetupBackend& backend, const char* default_name, const char* key);

    // The access point's SSID, once started.
    const char* ssid() const;

    // esp_timer time in microseconds of the last moment a station was joined
    // (now while one is), or of start() if none ever joined; for the 10 min
    // timeout. Any task.
    std::int64_t last_station_us() const;
};

} // namespace c5

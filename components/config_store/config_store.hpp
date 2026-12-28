#pragma once

#include <cstddef>
#include <cstdint>

namespace c5 {

// What the radio holds across every rate of a band: 19 dBm on 2.4 GHz and 18 dBm
// on 5 GHz. A station on both bands can land on either, so it gets the lower.
constexpr std::int8_t TX_POWER_MIN_DBM = 2;
constexpr std::int8_t TX_POWER_MAX_DBM = 19;

// The highest WIFI_TX_POWER of a WIFI_BAND value (1 is 2.4 GHz only).
constexpr std::int8_t tx_power_limit_dbm(std::uint8_t band) {
    return band == 1U ? TX_POWER_MAX_DBM : 18;
}

// Device settings of the CONFIGURE_DEVICE domain (hdl repo
// protocol/v2/CONFIG_PARAMS.md), with their factory defaults. DEVICE_NAME is
// empty for the default, LunaTrack-XXXX from the device_id.
struct DeviceSettings {
    std::uint8_t data_encryption = 1U;
    std::uint8_t log_forward = 0U;
    std::uint8_t log_level_c5 = 2U;
    std::uint8_t log_level_ag32 = 2U;
    std::uint8_t discovery_enable = 1U;
    std::int8_t  wifi_tx_power_dbm = 18;
    std::uint8_t wifi_band = 0U;
    std::uint8_t status_led_brightness = 32U;
    std::uint8_t status_led_capture_off = 0U;
    std::uint8_t debug_enable = 0U;
    char         device_name[33] = {};
};

constexpr std::size_t SESSION_ID_BYTES = 8U;
constexpr std::size_t MAX_SESSIONS = 8U;
constexpr std::size_t PC_NAME_BYTES = 32U;

// One issued pairing session. use is a counter that grows with every handshake,
// so the smallest is the least recently used. pc_name is the name in its last
// handshake, empty when that gave none.
struct StoredSession {
    std::uint8_t  id[SESSION_ID_BYTES] = {};
    std::uint32_t use = 0U;
    char          pc_name[PC_NAME_BYTES + 1U] = {};
};

// The fault record shared with DEVICE_INFO and the setup page (docs/SUPERVISOR.md).
struct FaultRecord {
    std::uint8_t  last_code = 0U;
    std::uint16_t total = 0U;
    std::uint32_t uptime_s = 0U;
};

// What one self-test found (hdl repo docs/FIRMWARE_UPDATE.md, "Self-test"):
// a bit per check in tested and passed. format 0 means no result; a result of
// another format than the reader's counts as none.
struct SelfTestResult {
    std::uint8_t  format = 0U;
    std::uint16_t tested = 0U;
    std::uint16_t passed = 0U;
};

// The state of the last C5 update, which survives the reboot into it and a
// rollback out of it, so the PC can learn how the update ended.
struct UpdateRecord {
    std::uint8_t   state = 0U;      // UpdateRecordState
    std::uint8_t   reason = 0U;     // the UPDATE_STATUS error of a rollback
    std::uint8_t   detail = 0xFFU;  // the camera or stream of a regression
    char           target[33] = {}; // the C5 identity of the updated image
    SelfTestResult baseline {};     // the old image's self-test before the reboot
    SelfTestResult result {};       // the new image's self-test
};

enum UpdateRecordState : std::uint8_t {
    UPDATE_RECORD_NONE = 0U,
    UPDATE_RECORD_SELF_TEST = 1U, // rebooted into the image, self-test not finished
    UPDATE_RECORD_CONFIRMED = 2U,
    UPDATE_RECORD_ROLLED_BACK = 3U,
};

// One saved capture parameter, pushed to the AG32 after each of its boots.
struct CaptureEntry {
    std::uint8_t param = 0U;
    std::uint8_t target = 0U;
    std::int32_t value = 0;
};

// Every capture parameter of the global target and three cameras fits.
constexpr std::size_t MAX_CAPTURE_ENTRIES = 128U;

constexpr std::size_t WIFI_SSID_MAX_BYTES = 32U;
constexpr std::size_t WIFI_PASSWORD_MAX_BYTES = 64U;
constexpr std::size_t DEVICE_KEY_MAX_BYTES = 63U;

// Persistent configuration in the NVS namespace "fv2". The C5 owns all
// settings; the AG32 has none. Values are written only by explicit saves
// (SAVE, a new session, a recorded fault), never by the volatile SET path, so
// tuning does not wear the flash. Thread-safe: NVS serialises access itself.
//
// Every write returns false, with the cause logged, when the flash did not take
// it. What was stored before may then still be there. A caller that answers a
// person or a PC must pass the failure on.
class ConfigStore {
public:
    // Initialises the NVS partition, erasing it when its layout is from another
    // IDF version, and opens the namespace. Must succeed before anything else.
    void open();

    // The Wi-Fi station credentials, false when none are stored.
    bool load_wifi(char (&ssid)[WIFI_SSID_MAX_BYTES + 1U], char (&password)[WIFI_PASSWORD_MAX_BYTES + 1U]);
    bool save_wifi(const char* ssid, const char* password);

    // The device key, false when none is stored.
    bool load_device_key(char (&key)[DEVICE_KEY_MAX_BYTES + 1U]);
    bool save_device_key(const char* key);

    // Factory defaults when nothing is stored or the stored layout is older.
    DeviceSettings load_device();
    bool           save_device(const DeviceSettings& settings);

    // Returns the number of sessions copied into sessions.
    std::size_t load_sessions(StoredSession (&sessions)[MAX_SESSIONS]);
    bool        save_sessions(const StoredSession* sessions, std::size_t count);

    // Returns the number of saved capture entries, 0 for the factory profile.
    std::size_t load_capture(CaptureEntry (&entries)[MAX_CAPTURE_ENTRIES]);
    bool        save_capture(const CaptureEntry* entries, std::size_t count);
    bool        erase_capture();

    FaultRecord load_fault();
    bool        save_fault(const FaultRecord& record);

    UpdateRecord load_update();
    bool         save_update(const UpdateRecord& record);

    // Erases the Wi-Fi credentials, sessions, settings, capture profile and
    // fault record. The device key stays.
    bool factory_reset();

private:
    std::uint32_t handle = 0U;
};

} // namespace c5

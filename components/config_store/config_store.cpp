#include "config_store.hpp"

#include <esp_err.h>
#include <esp_log.h>
#include <nvs.h>
#include <nvs_flash.h>

#include <cstring>

namespace c5 {

namespace {

constexpr char TAG[] = "config";
constexpr char NAMESPACE[] = "fv2";

constexpr char KEY_WIFI_SSID[] = "wifi_ssid";
constexpr char KEY_WIFI_PASSWORD[] = "wifi_pass";
constexpr char KEY_DEVICE_KEY[] = "device_key";
constexpr char KEY_DEVICE[] = "device";
constexpr char KEY_SESSIONS[] = "sessions";
constexpr char KEY_CAPTURE[] = "capture";
constexpr char KEY_FAULT[] = "fault";
constexpr char KEY_UPDATE[] = "update";

// Each blob starts with its layout version; a blob of another version reads as
// absent, so a firmware with a changed struct falls back to the defaults
// instead of misreading old bytes.
constexpr std::uint8_t DEVICE_LAYOUT = 1U;
constexpr std::uint8_t SESSIONS_LAYOUT = 2U;
constexpr std::uint8_t SESSIONS_LAYOUT_UNNAMED = 1U;
constexpr std::uint8_t CAPTURE_LAYOUT = 1U;
constexpr std::uint8_t FAULT_LAYOUT = 1U;
constexpr std::uint8_t UPDATE_LAYOUT = 1U;

template <typename T> struct Versioned {
    std::uint8_t layout;
    T            value;
};

nvs_handle_t as_nvs(std::uint32_t handle) {
    return (nvs_handle_t) handle;
}

// Reads a blob of exactly bytes bytes. Returns false when it is absent or has
// another size.
bool read_blob(std::uint32_t handle, const char* key, void* target, std::size_t bytes) {
    std::size_t length = bytes;

    if (nvs_get_blob(as_nvs(handle), key, target, &length) != ESP_OK) return false;
    return length == bytes;
}

// Reads the sessions of the layout before PC names, so that PCs paired then stay
// paired. Their names stay empty until their next handshake.
std::size_t load_unnamed_sessions(std::uint32_t handle, StoredSession (&sessions)[MAX_SESSIONS]) {
    struct Unnamed {
        std::uint8_t  id[SESSION_ID_BYTES];
        std::uint32_t use;
    };
    struct Table {
        std::uint8_t count;
        Unnamed      sessions[MAX_SESSIONS];
    };
    Versioned<Table> stored {};

    if (!read_blob(handle, KEY_SESSIONS, &stored, sizeof(stored)) || stored.layout != SESSIONS_LAYOUT_UNNAMED) return 0U;

    const std::size_t count = stored.value.count <= MAX_SESSIONS ? stored.value.count : MAX_SESSIONS;

    for (std::size_t index = 0U; index < count; index++) {
        sessions[index] = StoredSession {};
        std::memcpy(sessions[index].id, stored.value.sessions[index].id, SESSION_ID_BYTES);
        sessions[index].use = stored.value.sessions[index].use;
    }
    return count;
}

bool write_blob(std::uint32_t handle, const char* key, const void* source, std::size_t bytes) {
    esp_err_t result = nvs_set_blob(as_nvs(handle), key, source, bytes);

    if (result == ESP_OK) result = nvs_commit(as_nvs(handle));
    if (result != ESP_OK) ESP_LOGE(TAG, "writing %s failed: %s", key, esp_err_to_name(result));
    return result == ESP_OK;
}

bool read_string(std::uint32_t handle, const char* key, char* target, std::size_t capacity) {
    std::size_t length = capacity;

    if (nvs_get_str(as_nvs(handle), key, target, &length) != ESP_OK) {
        target[0] = '\0';
        return false;
    }
    return target[0] != '\0';
}

bool write_string(std::uint32_t handle, const char* key, const char* value) {
    esp_err_t result = nvs_set_str(as_nvs(handle), key, value);

    if (result == ESP_OK) result = nvs_commit(as_nvs(handle));
    if (result != ESP_OK) ESP_LOGE(TAG, "writing %s failed: %s", key, esp_err_to_name(result));
    return result == ESP_OK;
}

// A key that is not there counts as erased.
bool erase_key(std::uint32_t handle, const char* key) {
    esp_err_t result = nvs_erase_key(as_nvs(handle), key);

    if (result == ESP_ERR_NVS_NOT_FOUND) return true;

    if (result == ESP_OK) result = nvs_commit(as_nvs(handle));
    if (result != ESP_OK) ESP_LOGE(TAG, "erasing %s failed: %s", key, esp_err_to_name(result));
    return result == ESP_OK;
}

} // namespace

void ConfigStore::open() {
    esp_err_t result = nvs_flash_init();

    if (result == ESP_ERR_NVS_NO_FREE_PAGES || result == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS layout changed, erasing it");
        ESP_ERROR_CHECK(nvs_flash_erase());
        result = nvs_flash_init();
    }
    ESP_ERROR_CHECK(result);

    nvs_handle_t opened = 0;

    ESP_ERROR_CHECK(nvs_open(NAMESPACE, NVS_READWRITE, &opened));
    this->handle = (std::uint32_t) opened;
}

bool ConfigStore::load_wifi(char (&ssid)[WIFI_SSID_MAX_BYTES + 1U], char (&password)[WIFI_PASSWORD_MAX_BYTES + 1U]) {
    if (!read_string(this->handle, KEY_WIFI_SSID, ssid, sizeof(ssid))) return false;

    // An open network has no password.
    read_string(this->handle, KEY_WIFI_PASSWORD, password, sizeof(password));
    return true;
}

bool ConfigStore::save_wifi(const char* ssid, const char* password) {
    return write_string(this->handle, KEY_WIFI_SSID, ssid) && write_string(this->handle, KEY_WIFI_PASSWORD, password);
}

bool ConfigStore::load_device_key(char (&key)[DEVICE_KEY_MAX_BYTES + 1U]) {
    if (!read_string(this->handle, KEY_DEVICE_KEY, key, sizeof(key))) return false;

    // Firmware built from a checkout with CR LF line ends saved keys with a CR
    // in them. Nobody can type one and the access point refuses it, so it reads
    // as no key at all, which leads to the seed or a new key.
    for (const char* cursor = key; *cursor != '\0'; cursor++) {
        if ((std::uint8_t) *cursor < 0x20U) {
            key[0] = '\0';
            return false;
        }
    }
    return true;
}

bool ConfigStore::save_device_key(const char* key) {
    return write_string(this->handle, KEY_DEVICE_KEY, key);
}

DeviceSettings ConfigStore::load_device() {
    Versioned<DeviceSettings> stored {};

    if (!read_blob(this->handle, KEY_DEVICE, &stored, sizeof(stored)) || stored.layout != DEVICE_LAYOUT) return DeviceSettings {};

    stored.value.device_name[sizeof(stored.value.device_name) - 1U] = '\0';

    // Older firmware could save more than the band's limit.
    if (stored.value.wifi_tx_power_dbm > tx_power_limit_dbm(stored.value.wifi_band))
        stored.value.wifi_tx_power_dbm = tx_power_limit_dbm(stored.value.wifi_band);

    return stored.value;
}

bool ConfigStore::save_device(const DeviceSettings& settings) {
    const Versioned<DeviceSettings> stored { DEVICE_LAYOUT, settings };

    return write_blob(this->handle, KEY_DEVICE, &stored, sizeof(stored));
}

std::size_t ConfigStore::load_sessions(StoredSession (&sessions)[MAX_SESSIONS]) {
    struct Table {
        std::uint8_t  count;
        StoredSession sessions[MAX_SESSIONS];
    };
    Versioned<Table> stored {};

    if (!read_blob(this->handle, KEY_SESSIONS, &stored, sizeof(stored)) || stored.layout != SESSIONS_LAYOUT) {
        return load_unnamed_sessions(this->handle, sessions);
    }

    const std::size_t count = stored.value.count <= MAX_SESSIONS ? stored.value.count : MAX_SESSIONS;

    for (std::size_t index = 0U; index < count; index++) {
        sessions[index] = stored.value.sessions[index];
        sessions[index].pc_name[PC_NAME_BYTES] = '\0';
    }
    return count;
}

bool ConfigStore::save_sessions(const StoredSession* sessions, std::size_t count) {
    struct Table {
        std::uint8_t  count;
        StoredSession sessions[MAX_SESSIONS];
    };
    Versioned<Table> stored {};

    stored.layout = SESSIONS_LAYOUT;
    stored.value.count = (std::uint8_t) (count <= MAX_SESSIONS ? count : MAX_SESSIONS);
    for (std::size_t index = 0U; index < stored.value.count; index++) stored.value.sessions[index] = sessions[index];
    return write_blob(this->handle, KEY_SESSIONS, &stored, sizeof(stored));
}

std::size_t ConfigStore::load_capture(CaptureEntry (&entries)[MAX_CAPTURE_ENTRIES]) {
    // Variable length: the layout byte, then whole entries.
    std::uint8_t buffer[1U + sizeof(entries)];
    std::size_t  length = sizeof(buffer);

    if (nvs_get_blob(as_nvs(this->handle), KEY_CAPTURE, buffer, &length) != ESP_OK) return 0U;
    if (length < 1U || buffer[0] != CAPTURE_LAYOUT || (length - 1U) % sizeof(CaptureEntry) != 0U) return 0U;

    const std::size_t count = (length - 1U) / sizeof(CaptureEntry);

    std::memcpy(entries, buffer + 1, count * sizeof(CaptureEntry));
    return count;
}

bool ConfigStore::save_capture(const CaptureEntry* entries, std::size_t count) {
    std::uint8_t buffer[1U + MAX_CAPTURE_ENTRIES * sizeof(CaptureEntry)];

    if (count > MAX_CAPTURE_ENTRIES) count = MAX_CAPTURE_ENTRIES;
    buffer[0] = CAPTURE_LAYOUT;
    std::memcpy(buffer + 1, entries, count * sizeof(CaptureEntry));
    return write_blob(this->handle, KEY_CAPTURE, buffer, 1U + count * sizeof(CaptureEntry));
}

bool ConfigStore::erase_capture() {
    return erase_key(this->handle, KEY_CAPTURE);
}

FaultRecord ConfigStore::load_fault() {
    Versioned<FaultRecord> stored {};

    if (!read_blob(this->handle, KEY_FAULT, &stored, sizeof(stored)) || stored.layout != FAULT_LAYOUT) return FaultRecord {};
    return stored.value;
}

bool ConfigStore::save_fault(const FaultRecord& record) {
    const Versioned<FaultRecord> stored { FAULT_LAYOUT, record };

    return write_blob(this->handle, KEY_FAULT, &stored, sizeof(stored));
}

UpdateRecord ConfigStore::load_update() {
    Versioned<UpdateRecord> stored {};

    if (!read_blob(this->handle, KEY_UPDATE, &stored, sizeof(stored)) || stored.layout != UPDATE_LAYOUT) return UpdateRecord {};
    stored.value.target[sizeof(stored.value.target) - 1U] = '\0';
    return stored.value;
}

bool ConfigStore::save_update(const UpdateRecord& record) {
    const Versioned<UpdateRecord> stored { UPDATE_LAYOUT, record };

    return write_blob(this->handle, KEY_UPDATE, &stored, sizeof(stored));
}

bool ConfigStore::factory_reset() {
    const char* const keys[] = { KEY_WIFI_SSID, KEY_WIFI_PASSWORD, KEY_DEVICE, KEY_SESSIONS, KEY_CAPTURE, KEY_FAULT };

    bool erased = true;

    // One that fails must not keep the others.
    for (const char* key : keys) erased = erase_key(this->handle, key) && erased;

    if (erased) ESP_LOGW(TAG, "factory reset: settings, sessions and Wi-Fi credentials erased");
    return erased;
}

} // namespace c5

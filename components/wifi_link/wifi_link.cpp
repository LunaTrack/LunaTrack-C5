#include "wifi_link.hpp"

#include <esp_err.h>
#include <esp_event.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_wifi.h>
#include <nvs_flash.h>

#include <atomic>
#include <cstring>

// secrets.hpp is an optional development seed; production boards are
// provisioned through NVS. A secrets.hpp without DEVICE_KEY falls back to the
// declaration below: qualified lookup finds a member of secrets itself first
// and searches the using-directive only when there is none.
#if __has_include("secrets.hpp")
#include "secrets.hpp"
#define FV2_HAS_SECRETS 1
#else
#define FV2_HAS_SECRETS 0
#endif

namespace secrets {
namespace fallback {
constexpr const char* DEVICE_KEY = nullptr;
} // namespace fallback
using namespace fallback;
} // namespace secrets

namespace c5 {

namespace {

constexpr char TAG[] = "wifi";

std::atomic<std::uint32_t> station_address { 0U };
std::atomic<std::uint32_t> disconnects { 0U };
std::atomic<std::uint32_t> failed_authentications { 0U };

bool is_auth_failure(std::uint8_t reason) {
    return reason == WIFI_REASON_AUTH_FAIL || reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT
           || reason == WIFI_REASON_HANDSHAKE_TIMEOUT || reason == WIFI_REASON_AUTH_EXPIRE
           || reason == WIFI_REASON_CONNECTION_FAIL;
}

std::uint8_t phy_code(wifi_phy_mode_t mode) {
    switch (mode) {
    case WIFI_PHY_MODE_11A:
        return 0U;
    case WIFI_PHY_MODE_HT20:
        return 1U;
    case WIFI_PHY_MODE_HT40:
        return 2U;
    case WIFI_PHY_MODE_VHT20:
        return 3U;
    case WIFI_PHY_MODE_HE20:
        return 4U;
    case WIFI_PHY_MODE_11B:
    case WIFI_PHY_MODE_11G:
        return 5U;
    default:
        return 255U;
    }
}

const char* phy_name(std::uint8_t code) {
    static const char* const NAMES[] = { "11a", "HT20", "HT40", "VHT20", "HE20", "11b/g" };

    return code < sizeof(NAMES) / sizeof(NAMES[0]) ? NAMES[code] : "other";
}

void on_wifi_event(void*, esp_event_base_t base, std::int32_t id, void* data) {
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const auto* event = static_cast<const wifi_event_sta_disconnected_t*>(data);

        station_address.store(0U, std::memory_order_relaxed);
        disconnects.fetch_add(1U, std::memory_order_relaxed);
        if (is_auth_failure(event->reason)) failed_authentications.fetch_add(1U, std::memory_order_relaxed);
        ESP_LOGW(TAG, "disconnected (reason %u), reconnecting", (unsigned) event->reason);
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const auto* event = static_cast<const ip_event_got_ip_t*>(data);

        failed_authentications.store(0U, std::memory_order_relaxed);
        station_address.store(event->ip_info.ip.addr, std::memory_order_relaxed);
        ESP_LOGI(TAG, "got address " IPSTR, IP2STR(&event->ip_info.ip));
    }
}

// The band mode and the protocols can only be set while the driver runs.
// On the C5, 11ac and 11ax run at 20 MHz, so the bandwidth stays at its
// default; HE20 gives the highest rate. Returns the first driver error.
esp_err_t apply_band(WifiBand band) {
    wifi_band_mode_t mode = WIFI_BAND_MODE_5G_ONLY;

    if (band == WifiBand::TWO_GHZ) mode = WIFI_BAND_MODE_2G_ONLY;
    if (band == WifiBand::BOTH) mode = WIFI_BAND_MODE_AUTO;

    const esp_err_t band_result = esp_wifi_set_band_mode(mode);

    if (band_result != ESP_OK) return band_result;

    wifi_protocols_t protocols = {};

    protocols.ghz_2g = WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N | WIFI_PROTOCOL_11AX;
    protocols.ghz_5g = WIFI_PROTOCOL_11A | WIFI_PROTOCOL_11N | WIFI_PROTOCOL_11AC | WIFI_PROTOCOL_11AX;
    return esp_wifi_set_protocols(WIFI_IF_STA, &protocols);
}

} // namespace

void WifiLink::start(const WifiSettings& settings) {
    // The PHY keeps its calibration data in NVS; a second init is harmless.
    esp_err_t result = nvs_flash_init();

    if (result == ESP_ERR_NVS_NO_FREE_PAGES || result == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        result = nvs_flash_init();
    }

    ESP_ERROR_CHECK(result);
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    const wifi_init_config_t init_config = WIFI_INIT_CONFIG_DEFAULT();

    ESP_ERROR_CHECK(esp_wifi_init(&init_config));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, nullptr));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_wifi_event, nullptr));

    wifi_config_t config = {};

    std::memcpy(config.sta.ssid, settings.ssid, strnlen(settings.ssid, sizeof(config.sta.ssid)));
    std::memcpy(config.sta.password, settings.password, strnlen(settings.password, sizeof(config.sta.password)));
    config.sta.threshold.authmode = settings.password[0] != '\0' ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    config.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
    config.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    config.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;

    // With both bands, a 5 GHz access point wins unless it is more than 10 dB
    // weaker than the 2.4 GHz one.
    config.sta.threshold.rssi_5g_adjustment = 10U;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &config));
    ESP_ERROR_CHECK(esp_wifi_start());

    // The station connects here, after the band is set, and not on
    // WIFI_EVENT_STA_START.
    ESP_ERROR_CHECK(apply_band(settings.band));
    this->set_tx_power(settings.tx_power_dbm);

    // Modem sleep would add latency and cut throughput between beacons.
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    ESP_ERROR_CHECK(esp_wifi_connect());
}

bool WifiLink::set_band(WifiBand band) {
    // At runtime a driver error is logged and the station keeps its band: the
    // device must not restart for a setting.
    const esp_err_t result = apply_band(band);

    if (result != ESP_OK) {
        ESP_LOGE(TAG, "switching the band failed: %s", esp_err_to_name(result));
        return false;
    }

    // The disconnect handler reconnects on the new band.
    const esp_err_t disconnect = esp_wifi_disconnect();

    if (disconnect != ESP_OK) ESP_LOGW(TAG, "disconnect for the band switch failed: %s", esp_err_to_name(disconnect));
    return true;
}

std::int8_t WifiLink::set_tx_power(std::int8_t dbm) {
    // The driver works in quarter dBm.
    std::int8_t quarters = 0;

    esp_wifi_set_max_tx_power((std::int8_t) (dbm * 4));
    if (esp_wifi_get_max_tx_power(&quarters) != ESP_OK) return dbm;
    return (std::int8_t) ((quarters + 2) / 4);
}

bool WifiLink::connected() const {
    return this->address() != 0U;
}

std::uint32_t WifiLink::address() const {
    return station_address.load(std::memory_order_relaxed);
}

WifiInfo WifiLink::info() const {
    WifiInfo         info;
    wifi_ap_record_t access_point = {};
    wifi_phy_mode_t  mode = WIFI_PHY_MODE_11A;

    if (!this->connected() || esp_wifi_sta_get_ap_info(&access_point) != ESP_OK) return info;

    info.connected = true;
    info.rssi = access_point.rssi;
    info.channel = access_point.primary;
    if (esp_wifi_sta_get_negotiated_phymode(&mode) == ESP_OK) info.phy = phy_code(mode);
    return info;
}

std::uint32_t WifiLink::auth_failures() const {
    return failed_authentications.load(std::memory_order_relaxed);
}

void WifiLink::print_state() const {
    const WifiInfo link = this->info();

    if (!link.connected) {
        ESP_LOGI(TAG, "not connected, %u disconnects", (unsigned) disconnects.load(std::memory_order_relaxed));
        return;
    }

    esp_ip4_addr_t address = {};

    address.addr = this->address();
    // The heap holds every record still queued in the Wi-Fi driver, so its
    // minimum shows how close the driver came to running the buffers out.
    ESP_LOGI(TAG,
             IPSTR ", channel %u, %s, RSSI %d dBm, %u disconnects | heap free %u, minimum %u, largest %u",
             IP2STR(&address),
             (unsigned) link.channel,
             phy_name(link.phy),
             (int) link.rssi,
             (unsigned) disconnects.load(std::memory_order_relaxed),
             (unsigned) heap_caps_get_free_size(MALLOC_CAP_DEFAULT),
             (unsigned) heap_caps_get_minimum_free_size(MALLOC_CAP_DEFAULT),
             (unsigned) heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT));
}

bool dev_seed_wifi(WifiSettings& settings) {
#if FV2_HAS_SECRETS
    static_assert(sizeof(secrets::WIFI_SSID) <= sizeof(settings.ssid), "SSID longer than 32 bytes");
    static_assert(sizeof(secrets::WIFI_PASSWORD) <= sizeof(settings.password), "password longer than 64 bytes");

    std::memcpy(settings.ssid, secrets::WIFI_SSID, sizeof(secrets::WIFI_SSID));
    std::memcpy(settings.password, secrets::WIFI_PASSWORD, sizeof(secrets::WIFI_PASSWORD));
    return settings.ssid[0] != '\0';
#else
    (void) settings;
    return false;
#endif
}

const char* dev_seed_device_key() {
    return secrets::DEVICE_KEY;
}

} // namespace c5

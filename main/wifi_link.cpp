#include "wifi_link.hpp"

#include <esp_err.h>
#include <esp_event.h>
#include <esp_heap_caps.h>
#include <esp_netif.h>
#include <esp_wifi.h>
#include <nvs_flash.h>

#include <atomic>
#include <cstdio>
#include <cstring>

#if !__has_include("secrets.hpp")
#error "main/secrets.hpp is missing: copy main/secrets.hpp.example to main/secrets.hpp and fill in the Wi-Fi credentials"
#endif
#include "secrets.hpp"

namespace hw_test {

namespace {

static_assert(sizeof(secrets::WIFI_SSID) <= sizeof(wifi_sta_config_t::ssid), "SSID longer than 32 bytes");
static_assert(sizeof(secrets::WIFI_PASSWORD) <= sizeof(wifi_sta_config_t::password), "password longer than 63 bytes");

std::atomic<std::uint32_t> station_address { 0U };
std::atomic<std::uint32_t> disconnects { 0U };

const char* phy_mode_name(wifi_phy_mode_t mode) {
    switch (mode) {
    case WIFI_PHY_MODE_11A:
        return "11a";
    case WIFI_PHY_MODE_HT20:
        return "HT20";
    case WIFI_PHY_MODE_HT40:
        return "HT40";
    case WIFI_PHY_MODE_HE20:
        return "HE20";
    case WIFI_PHY_MODE_VHT20:
        return "VHT20";
    default:
        return "other";
    }
}

void on_wifi_event(void*, esp_event_base_t base, std::int32_t id, void* data) {
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const auto* event = static_cast<const wifi_event_sta_disconnected_t*>(data);

        station_address.store(0U, std::memory_order_relaxed);
        disconnects.fetch_add(1U, std::memory_order_relaxed);
        std::printf("Wi-Fi: disconnected (reason %u), reconnecting\n", (unsigned) event->reason);
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const auto* event = static_cast<const ip_event_got_ip_t*>(data);

        station_address.store(event->ip_info.ip.addr, std::memory_order_relaxed);
        std::printf("Wi-Fi: got address " IPSTR "\n", IP2STR(&event->ip_info.ip));
    }
}

} // namespace

void WifiLink::start() {
    // The PHY keeps its calibration data in NVS.
    esp_err_t result = nvs_flash_init();

    if (result == ESP_ERR_NVS_NO_FREE_PAGES || result == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        result = nvs_flash_init();
    }

    ESP_ERROR_CHECK(result);
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    // CONFIG_ESP_WIFI_NVS_ENABLED is off, so the driver never writes the
    // credentials to flash; they exist only in the firmware image.
    const wifi_init_config_t init_config = WIFI_INIT_CONFIG_DEFAULT();

    ESP_ERROR_CHECK(esp_wifi_init(&init_config));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, nullptr));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_wifi_event, nullptr));

    wifi_config_t config = {};

    std::memcpy(config.sta.ssid, secrets::WIFI_SSID, sizeof(secrets::WIFI_SSID));
    std::memcpy(config.sta.password, secrets::WIFI_PASSWORD, sizeof(secrets::WIFI_PASSWORD));
    config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    config.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
    config.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    config.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &config));

    ESP_ERROR_CHECK(esp_wifi_start());

    // The band mode can only be set once the driver runs, so the station
    // connects here, after it, and not on WIFI_EVENT_STA_START.
    // 5 GHz only, up to 802.11ax. On the C5, 11ac and 11ax run at 20 MHz, so the
    // bandwidth stays at its default; HE20 gives the highest rate.
    ESP_ERROR_CHECK(esp_wifi_set_band_mode(WIFI_BAND_MODE_5G_ONLY));

    wifi_protocols_t protocols = {};

    protocols.ghz_5g = WIFI_PROTOCOL_11A | WIFI_PROTOCOL_11N | WIFI_PROTOCOL_11AC | WIFI_PROTOCOL_11AX;
    ESP_ERROR_CHECK(esp_wifi_set_protocols(WIFI_IF_STA, &protocols));

    // Modem sleep would add latency and cut throughput between beacons.
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    ESP_ERROR_CHECK(esp_wifi_connect());
}

bool WifiLink::connected() const {
    return this->address() != 0U;
}

std::uint32_t WifiLink::address() const {
    return station_address.load(std::memory_order_relaxed);
}

void WifiLink::print_state() const {
    wifi_ap_record_t access_point = {};
    wifi_phy_mode_t  mode = WIFI_PHY_MODE_11A;

    if (!this->connected() || esp_wifi_sta_get_ap_info(&access_point) != ESP_OK) {
        std::printf("Wi-Fi: not connected, %u disconnects\n", (unsigned) disconnects.load(std::memory_order_relaxed));
        return;
    }

    esp_wifi_sta_get_negotiated_phymode(&mode);

    esp_ip4_addr_t address = {};

    address.addr = this->address();
    // The heap holds every record still queued in the Wi-Fi driver, so its
    // minimum shows how close the driver came to running the buffers out.
    std::printf("Wi-Fi: " IPSTR ", channel %u, %s, RSSI %d dBm, %u disconnects | heap free %u, minimum %u, largest %u\n",
                IP2STR(&address),
                (unsigned) access_point.primary,
                phy_mode_name(mode),
                (int) access_point.rssi,
                (unsigned) disconnects.load(std::memory_order_relaxed),
                (unsigned) heap_caps_get_free_size(MALLOC_CAP_DEFAULT),
                (unsigned) heap_caps_get_minimum_free_size(MALLOC_CAP_DEFAULT),
                (unsigned) heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT));
}

} // namespace hw_test

#include "wifi_link.hpp"

#include <esp_err.h>
#include <esp_event.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <nvs_flash.h>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <new>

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
std::atomic<bool>          auth_failures_paused { false };
std::atomic<std::uint32_t> disconnects { 0U };
std::atomic<std::uint32_t> failed_authentications { 0U };

// watch_connection: the main loop's own view, so these need no atomics.
std::uint32_t watched_disconnects = 0U;
std::int64_t  watched_since_us = 0;

// SETUP: the access point's station count, and the test connection. The test
// result is read by the HTTP task and written by the test task and the event
// loop, so it sits behind a spinlock; the flags are single values.
std::atomic<bool>          setup_mode { false };
std::atomic<std::uint32_t> access_point_joined { 0U };
std::atomic<std::uint8_t>  test_last_reason { 0U };
std::atomic<bool>          test_disconnected { false };
portMUX_TYPE               test_lock = portMUX_INITIALIZER_UNLOCKED;
TestResult                 test;
char                       test_ssid[33] = {};
char                       test_password[65] = {};
esp_netif_t*               access_point_netif = nullptr;

constexpr std::size_t   SCAN_LIMIT = 32U;
constexpr std::uint32_t TEST_TIMEOUT_MS = 20000U;
constexpr std::uint32_t TEST_POLL_MS = 100U;

// A router that restarts refuses stations for a while. One or two refusals can
// also come at a power-on, probably while the access point still holds the last
// connection, so the station tries again at once; from the third one on it
// pauses before each try.
constexpr std::uint32_t REFUSALS_BEFORE_PAUSE = 3U;
constexpr std::uint64_t RETRY_PAUSE_US = 5ULL * 1000 * 1000;

esp_timer_handle_t retry_timer = nullptr;

// Longer than the pause, a scan of both bands and a failed association, which
// ends in a disconnect event.
constexpr std::int64_t SILENT_LIMIT_US = 20LL * 1000 * 1000;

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

void wipe(void* secret, std::size_t bytes) {
    volatile std::uint8_t* target = static_cast<std::uint8_t*>(secret);

    for (std::size_t index = 0U; index < bytes; index++) target[index] = 0U;
}

bool test_running() {
    taskENTER_CRITICAL(&test_lock);

    const bool running = test.state == TestState::RUNNING;

    taskEXIT_CRITICAL(&test_lock);
    return running;
}

void publish_test(TestState state, std::uint8_t reason, std::uint32_t address, std::uint8_t channel) {
    taskENTER_CRITICAL(&test_lock);
    test.state = state;
    test.reason = reason;
    test.address = address;
    test.channel = channel;
    taskEXIT_CRITICAL(&test_lock);
}

void on_wifi_event(void*, esp_event_base_t base, std::int32_t id, void* data) {
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const auto* event = static_cast<const wifi_event_sta_disconnected_t*>(data);

        station_address.store(0U, std::memory_order_relaxed);
        disconnects.fetch_add(1U, std::memory_order_relaxed);

        // SETUP connects only for a test and never retries: the test task reads
        // the reason and decides the outcome.
        if (setup_mode.load(std::memory_order_relaxed)) {
            if (test_running()) {
                test_last_reason.store(event->reason, std::memory_order_relaxed);
                test_disconnected.store(true, std::memory_order_relaxed);
            }

            ESP_LOGW(TAG, "disconnected (reason %u)", (unsigned) event->reason);
            return;
        }

        std::uint32_t refusals = 0U;

        if (is_auth_failure(event->reason) && !auth_failures_paused.load(std::memory_order_relaxed))
            refusals = failed_authentications.fetch_add(1U, std::memory_order_relaxed) + 1U;

        if (refusals >= REFUSALS_BEFORE_PAUSE && esp_timer_start_once(retry_timer, RETRY_PAUSE_US) == ESP_OK) {
            ESP_LOGW(TAG,
                     "disconnected (reason %u), refused %u times, reconnecting in %u s",
                     (unsigned) event->reason,
                     (unsigned) refusals,
                     (unsigned) (RETRY_PAUSE_US / 1000000U));
            return;
        }

        ESP_LOGW(TAG, "disconnected (reason %u), reconnecting", (unsigned) event->reason);
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const auto* event = static_cast<const ip_event_got_ip_t*>(data);

        failed_authentications.store(0U, std::memory_order_relaxed);
        station_address.store(event->ip_info.ip.addr, std::memory_order_relaxed);
        ESP_LOGI(TAG, "got address " IPSTR, IP2STR(&event->ip_info.ip));
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STACONNECTED) {
        const std::uint32_t joined = access_point_joined.fetch_add(1U, std::memory_order_relaxed) + 1U;

        ESP_LOGI(TAG, "station joined the access point (%u joined)", (unsigned) joined);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STADISCONNECTED) {
        // The handlers run on the one event loop task, so the load and the
        // store cannot interleave; the guard keeps a stray event from wrapping.
        std::uint32_t joined = access_point_joined.load(std::memory_order_relaxed);

        if (joined > 0U) joined--;
        access_point_joined.store(joined, std::memory_order_relaxed);
        ESP_LOGI(TAG, "station left the access point (%u joined)", (unsigned) joined);
    }
}

void retry_connection(void*) {
    if (station_address.load(std::memory_order_relaxed) == 0U) esp_wifi_connect();
}

// The driver, the network interfaces and the event handlers, shared by RUN and
// SETUP. Returns the first error so SETUP can fall back instead of aborting.
esp_err_t init_driver(bool access_point) {
    // The PHY keeps its calibration data in NVS; a second init is harmless.
    esp_err_t result = nvs_flash_init();

    if (result == ESP_ERR_NVS_NO_FREE_PAGES || result == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        result = nvs_flash_erase();
        if (result != ESP_OK) return result;
        result = nvs_flash_init();
    }

    if (result != ESP_OK) return result;

    result = esp_netif_init();
    if (result != ESP_OK) return result;

    result = esp_event_loop_create_default();
    if (result != ESP_OK) return result;

    if (esp_netif_create_default_wifi_sta() == nullptr) return ESP_ERR_NO_MEM;

    if (access_point) {
        access_point_netif = esp_netif_create_default_wifi_ap();
        if (access_point_netif == nullptr) return ESP_ERR_NO_MEM;
    }

    const wifi_init_config_t init_config = WIFI_INIT_CONFIG_DEFAULT();

    result = esp_wifi_init(&init_config);
    if (result != ESP_OK) return result;

    result = esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, nullptr);
    if (result != ESP_OK) return result;
    return esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_wifi_event, nullptr);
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

// True, after logging, when a SETUP step failed.
bool failed(const char* call, esp_err_t result) {
    if (result == ESP_OK) return false;

    ESP_LOGE(TAG, "%s failed: %s", call, esp_err_to_name(result));
    return true;
}

// A phone shows its captive portal sheet when DHCP names the portal (RFC 8910)
// and DNS answers with the device, which the DHCP server offers as resolver.
// The options can be set only while the server is not started; the access point
// netif starts it with the access point.
esp_err_t configure_dhcp_server() {
    esp_netif_dns_info_t dns = {};
    std::uint8_t         offer_dns = 1U;

    dns.ip.type = ESP_IPADDR_TYPE_V4;
    dns.ip.u_addr.ip4.addr = ESP_IP4TOADDR(192, 168, 4, 1);

    esp_err_t result = esp_netif_dhcps_stop(access_point_netif);

    if (result != ESP_OK && result != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
        ESP_LOGE(TAG, "esp_netif_dhcps_stop failed: %s", esp_err_to_name(result));
        return result;
    }

    result = esp_netif_set_dns_info(access_point_netif, ESP_NETIF_DNS_MAIN, &dns);
    if (failed("esp_netif_set_dns_info", result)) return result;

    result = esp_netif_dhcps_option(access_point_netif,
                                    ESP_NETIF_OP_SET,
                                    ESP_NETIF_DOMAIN_NAME_SERVER,
                                    &offer_dns,
                                    sizeof(offer_dns));
    if (failed("esp_netif_dhcps_option (DNS)", result)) return result;

    // No captive-portal option (114): RFC 8910 makes it the URL of an RFC 8908
    // JSON API that must be HTTPS, which this server cannot offer. Phones find
    // the portal by their connectivity probes instead, as in the Espressif
    // captive_portal example, which leaves the option off by default.

    result = esp_netif_dhcps_start(access_point_netif);
    failed("esp_netif_dhcps_start", result);
    return result;
}

// The power to go back to when a test ends, in the driver's quarter dBm.
std::int8_t test_previous_tx_quarters = 80;

void test_task(void*) {
    wifi_config_t config = {};

    std::memcpy(config.sta.ssid, test_ssid, strnlen(test_ssid, sizeof(config.sta.ssid)));
    std::memcpy(config.sta.password, test_password, strnlen(test_password, sizeof(config.sta.password)));
    config.sta.threshold.authmode = test_password[0] != '\0' ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    config.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
    config.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    config.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;

    esp_err_t result = esp_wifi_set_config(WIFI_IF_STA, &config);

    wipe(&config, sizeof(config));
    if (result == ESP_OK) result = esp_wifi_connect();

    std::uint32_t address = 0U;

    if (result != ESP_OK) {
        ESP_LOGE(TAG, "test connection could not start: %s", esp_err_to_name(result));
    } else {
        // Nothing reconnects in SETUP, so a disconnect ends the attempt early.
        for (std::uint32_t waited = 0U; waited < TEST_TIMEOUT_MS; waited += TEST_POLL_MS) {
            address = station_address.load(std::memory_order_relaxed);
            if (address != 0U || test_disconnected.load(std::memory_order_relaxed)) break;
            vTaskDelay(pdMS_TO_TICKS(TEST_POLL_MS));
        }
    }

    wifi_ap_record_t   access_point = {};
    std::uint8_t       channel = 0U;
    const std::uint8_t reason = test_last_reason.load(std::memory_order_relaxed);

    if (address != 0U && esp_wifi_sta_get_ap_info(&access_point) == ESP_OK) channel = access_point.primary;

    // The result is published last: a new test may start as soon as it leaves
    // RUNNING, and must find the buffers wiped and the station idle.
    esp_wifi_disconnect();
    station_address.store(0U, std::memory_order_relaxed);
    esp_wifi_set_max_tx_power(test_previous_tx_quarters);

    if (address != 0U) {
        esp_ip4_addr_t shown = {};

        shown.addr = address;
        ESP_LOGI(TAG,
                 "test connection to \"%s\" succeeded: " IPSTR ", channel %u",
                 test_ssid,
                 IP2STR(&shown),
                 (unsigned) channel);
    } else {
        ESP_LOGW(TAG, "test connection to \"%s\" failed (reason %u)", test_ssid, (unsigned) reason);
    }

    wipe(test_ssid, sizeof(test_ssid));
    wipe(test_password, sizeof(test_password));

    if (address != 0U) {
        publish_test(TestState::CONNECTED, 0U, address, channel);
    } else {
        publish_test(TestState::FAILED, reason, 0U, 0U);
    }

    vTaskDelete(nullptr);
}

} // namespace

void WifiLink::start(const WifiSettings& settings) {
    setup_mode.store(false, std::memory_order_relaxed);

    esp_timer_create_args_t retry = {};

    retry.callback = retry_connection;
    retry.name = "wifi_retry";
    ESP_ERROR_CHECK(esp_timer_create(&retry, &retry_timer));

    ESP_ERROR_CHECK(init_driver(false));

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

int WifiLink::start_access_point(const char* ssid, const char* password) {
    if (ssid == nullptr || password == nullptr) return ESP_ERR_INVALID_ARG;

    setup_mode.store(true, std::memory_order_relaxed);

    esp_err_t result = init_driver(true);

    if (failed("driver init", result)) return result;

    result = configure_dhcp_server();
    if (result != ESP_OK) return result;

    wifi_config_t config = {};

    config.ap.ssid_len = (std::uint8_t) strnlen(ssid, sizeof(config.ap.ssid));
    std::memcpy(config.ap.ssid, ssid, config.ap.ssid_len);
    std::memcpy(config.ap.password, password, strnlen(password, sizeof(config.ap.password)));
    config.ap.channel = 1U;
    config.ap.authmode = WIFI_AUTH_WPA2_PSK;
    config.ap.pairwise_cipher = WIFI_CIPHER_TYPE_CCMP;
    config.ap.max_connection = 4U;
    config.ap.pmf_cfg.required = false;

    result = esp_wifi_set_mode(WIFI_MODE_APSTA);
    if (failed("esp_wifi_set_mode", result)) {
        wipe(&config, sizeof(config));
        return result;
    }

    result = esp_wifi_set_config(WIFI_IF_AP, &config);
    wipe(&config, sizeof(config));
    if (failed("esp_wifi_set_config", result)) return result;

    result = esp_wifi_start();
    if (failed("esp_wifi_start", result)) return result;

    // Both bands for the test station, whatever the band setting of RUN is.
    result = apply_band(WifiBand::BOTH);
    if (failed("band mode", result)) return result;

    result = esp_wifi_set_ps(WIFI_PS_NONE);
    if (failed("esp_wifi_set_ps", result)) return result;

    ESP_LOGI(TAG, "access point \"%s\" up on channel 1, 192.168.4.1", ssid);
    return ESP_OK;
}

int WifiLink::scan(ScanRecord* records, std::size_t capacity) {
    if (records == nullptr || capacity == 0U) return 0;

    wifi_scan_config_t config = {};

    config.channel = 0U;
    config.show_hidden = false;
    config.scan_type = WIFI_SCAN_TYPE_ACTIVE;

    esp_err_t result = esp_wifi_scan_start(&config, true);

    if (failed("esp_wifi_scan_start", result)) return -1;

    std::uint16_t found = 0U;

    result = esp_wifi_scan_get_ap_num(&found);
    if (failed("esp_wifi_scan_get_ap_num", result)) {
        esp_wifi_clear_ap_list();
        return -1;
    }

    // On the heap: the caller is the HTTP server task, whose stack is small.
    std::unique_ptr<wifi_ap_record_t[]> found_records(new (std::nothrow) wifi_ap_record_t[SCAN_LIMIT]);

    if (!found_records) {
        ESP_LOGE(TAG, "no memory for the scan records");
        esp_wifi_clear_ap_list();
        return -1;
    }

    std::uint16_t number = found < SCAN_LIMIT ? found : (std::uint16_t) SCAN_LIMIT;

    // Frees the driver's list, even for the records it does not hand out.
    result = esp_wifi_scan_get_ap_records(&number, found_records.get());
    if (failed("esp_wifi_scan_get_ap_records", result)) {
        esp_wifi_clear_ap_list();
        return -1;
    }

    // Strongest first, so the first of a duplicate pair is the one to keep and
    // a short capacity drops the weakest.
    std::sort(found_records.get(), found_records.get() + number, [](const wifi_ap_record_t& left, const wifi_ap_record_t& right) {
        return left.rssi > right.rssi;
    });

    std::size_t count = 0U;

    for (std::uint16_t index = 0U; index < number && count < capacity; index++) {
        const wifi_ap_record_t& found_record = found_records[index];

        if (found_record.ssid[0] == '\0') continue;

        ScanRecord  record;
        const char* name = reinterpret_cast<const char*>(found_record.ssid);

        std::memcpy(record.ssid, name, strnlen(name, sizeof(found_record.ssid)));
        record.rssi = found_record.rssi;
        record.channel = found_record.primary;
        record.auth = (std::uint8_t) found_record.authmode;
        record.five_ghz = found_record.primary > 14U;

        // One entry per network and band; an access point on both bands shows
        // twice, since the user may pick the band.
        bool duplicate = false;

        for (std::size_t kept = 0U; kept < count; kept++) {
            if (records[kept].five_ghz == record.five_ghz && std::strcmp(records[kept].ssid, record.ssid) == 0) {
                duplicate = true;
                break;
            }
        }

        if (!duplicate) records[count++] = record;
    }

    return (int) count;
}

bool WifiLink::begin_test(const WifiSettings& settings) {
    taskENTER_CRITICAL(&test_lock);

    const bool refused = !setup_mode.load(std::memory_order_relaxed) || test.state == TestState::RUNNING;

    if (!refused) test = TestResult { TestState::RUNNING, 0U, 0U, 0U };
    taskEXIT_CRITICAL(&test_lock);
    if (refused) return false;

    // The state is RUNNING, so nothing else touches the buffers and the flags.
    wipe(test_ssid, sizeof(test_ssid));
    wipe(test_password, sizeof(test_password));
    std::memcpy(test_ssid, settings.ssid, strnlen(settings.ssid, sizeof(test_ssid) - 1U));
    std::memcpy(test_password, settings.password, strnlen(settings.password, sizeof(test_password) - 1U));
    station_address.store(0U, std::memory_order_relaxed);
    test_last_reason.store(0U, std::memory_order_relaxed);
    test_disconnected.store(false, std::memory_order_relaxed);

    // The radio is shared, so the access point follows the tested power until
    // the test ends. A power too low to connect has to show here, not after a save.
    esp_wifi_get_max_tx_power(&test_previous_tx_quarters);
    this->set_tx_power(settings.tx_power_dbm);

    if (xTaskCreate(test_task, "wifi_test", 4096U, nullptr, 4U, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "no memory for the test task");
        esp_wifi_set_max_tx_power(test_previous_tx_quarters);
        wipe(test_ssid, sizeof(test_ssid));
        wipe(test_password, sizeof(test_password));
        publish_test(TestState::IDLE, 0U, 0U, 0U);
        return false;
    }

    return true;
}

TestResult WifiLink::test_result() const {
    taskENTER_CRITICAL(&test_lock);

    const TestResult result = test;

    taskEXIT_CRITICAL(&test_lock);
    return result;
}

std::uint32_t WifiLink::access_point_stations() const {
    return access_point_joined.load(std::memory_order_relaxed);
}

bool WifiLink::set_band(WifiBand band) {
    // At runtime a driver error is logged and the station keeps its band: the
    // device must not restart for a setting.
    const esp_err_t result = apply_band(band);

    if (result != ESP_OK) {
        ESP_LOGE(TAG, "switching the band failed: %s", esp_err_to_name(result));
        return false;
    }

    // A retry that waits belongs to the old band.
    esp_timer_stop(retry_timer);

    // The disconnect event comes later; until then connected() must not vouch
    // for the new band with the old address.
    const bool had_address = station_address.exchange(0U, std::memory_order_relaxed) != 0U;

    // The disconnect handler reconnects on the new band.
    const esp_err_t disconnect = esp_wifi_disconnect();

    if (disconnect != ESP_OK) ESP_LOGW(TAG, "disconnect for the band switch failed: %s", esp_err_to_name(disconnect));

    // Without a connection to end, no event need follow, and the handler is all
    // that would connect again.
    if (!had_address) esp_wifi_connect();
    return true;
}

void WifiLink::watch_connection(std::int64_t now_us) {
    if (setup_mode.load(std::memory_order_relaxed)) return;

    const std::uint32_t seen = disconnects.load(std::memory_order_relaxed);

    if (this->connected() || seen != watched_disconnects) {
        watched_disconnects = seen;
        watched_since_us = now_us;
        return;
    }

    if (now_us - watched_since_us < SILENT_LIMIT_US) return;

    watched_since_us = now_us;
    ESP_LOGW(TAG, "no address and no attempt ending, connecting again");
    esp_wifi_connect();
}

void WifiLink::pause_auth_failures(bool paused) {
    auth_failures_paused.store(paused, std::memory_order_relaxed);
    failed_authentications.store(0U, std::memory_order_relaxed);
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
             "connected as " IPSTR ", channel %u, %s, RSSI %d dBm, %u disconnects so far",
             IP2STR(&address),
             (unsigned) link.channel,
             phy_name(link.phy),
             (int) link.rssi,
             (unsigned) disconnects.load(std::memory_order_relaxed));
    ESP_LOGI(TAG,
             "heap: %u KB free, lowest %u KB, largest block %u KB",
             (unsigned) (heap_caps_get_free_size(MALLOC_CAP_DEFAULT) / 1024U),
             (unsigned) (heap_caps_get_minimum_free_size(MALLOC_CAP_DEFAULT) / 1024U),
             (unsigned) (heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT) / 1024U));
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

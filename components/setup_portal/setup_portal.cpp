#include "setup_portal.hpp"

#include <esp_http_server.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_wifi_types.h>
#include <mdns.h>
#include <sdkconfig.h>
#include <strings.h>

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <utility>

#include "captive_dns.hpp"
#include "config_store.hpp"
#include "device_key.hpp"
#include "diag_log.hpp"
#include "log_ring.hpp"
#include "ota_update.hpp"
#include "wifi_link.hpp"

extern const std::uint8_t page_start[] asm("_binary_index_html_gz_start");
extern const std::uint8_t page_end[] asm("_binary_index_html_gz_end");

namespace c5 {

namespace {

constexpr char TAG[] = "setup";

constexpr std::size_t BODY_MAX_BYTES = 512U;
constexpr int         BODY_RECV_RETRIES = 3;

// The firmware upload streams its body in chunks of this size; the buffer is
// static because the server task's stack is only 8 KiB.
constexpr std::size_t FIRMWARE_CHUNK_BYTES = 4096U;

// An encoded field value is at most three bytes per decoded byte of the
// longest field (a 64-character password).
constexpr std::size_t ENCODED_FIELD_BYTES = 3U * 64U + 1U;

constexpr std::size_t SCAN_MAX = 24U;

// Transmit power the page may ask for, in dBm.

// /api/sessions: each entry's fixed text, and a name where every byte is a
// control character, which JSON writes as six.
constexpr char SSID_SUFFIX[] = "-Setup";

constexpr std::size_t SESSIONS_JSON_BYTES = 16U + MAX_SESSIONS * (48U + 6U * PC_NAME_BYTES);
constexpr std::size_t LOG_LINES_MAX = 32U;

// /logs.txt: the HTTP chunk, the longest rendered line (a 512-byte text and
// its prefix), and the record stream buffer, which holds a cut record (at
// most 524 bytes) plus one read.
constexpr std::size_t TEXT_CHUNK_BYTES = 1400U;
constexpr std::size_t TEXT_LINE_MAX_BYTES = 560U;
constexpr std::size_t LOG_STREAM_BUFFER_BYTES = 2048U;

// 3 sockets are the server's own and one is the DNS socket. A phone opens
// several connections at once right after joining (probes, the page and
// its polls), so the server takes all the rest, up to 12.
constexpr std::uint16_t HTTP_MAX_SOCKETS = (std::uint16_t) std::min<int>(12, CONFIG_LWIP_MAX_SOCKETS - 4);

struct Portal {
    ConfigStore*  store = nullptr;
    WifiLink*     wifi = nullptr;
    SetupBackend* backend = nullptr;

    char default_name[sizeof DeviceSettings::device_name] = {};
    char ssid[WIFI_SSID_MAX_BYTES + 1U] = {};
    char key[DEVICE_KEY_MAX_BYTES + 1U] = {};

    std::atomic<std::int64_t> last_station_us { 0 };
};

Portal portal;

void wipe(void* data, std::size_t length) {
    volatile std::uint8_t* bytes = (volatile std::uint8_t*) data;

    while (length-- > 0U) *bytes++ = 0U;
}

// Wipes a buffer that held a password or key on every way out of a handler.
struct Wiper {
    void*       data;
    std::size_t length;

    Wiper(void* data_, std::size_t length_) : data(data_), length(length_) {}
    ~Wiper() {
        wipe(this->data, this->length);
    }

    Wiper(const Wiper&) = delete;
    Wiper& operator=(const Wiper&) = delete;
};

// A bounded JSON writer: a failed append only sets overflow, and the buffer
// stays NUL-terminated.
struct Json {
    char*       buffer;
    std::size_t capacity;
    std::size_t length = 0U;
    bool        overflow = false;

    Json(char* buffer_, std::size_t capacity_) : buffer(buffer_), capacity(capacity_) {
        this->buffer[0] = '\0';
    }

    void append_raw(const char* text, std::size_t count) {
        if (this->overflow || this->length + count >= this->capacity) {
            this->overflow = true;
            return;
        }

        std::memcpy(this->buffer + this->length, text, count);
        this->length += count;
        this->buffer[this->length] = '\0';
    }

    void append_raw(const char* text) {
        this->append_raw(text, std::strlen(text));
    }

    void append_string(const char* text, std::size_t count) {
        this->append_raw("\"", 1U);

        for (std::size_t index = 0U; index < count; index++) {
            const std::uint8_t byte = (std::uint8_t) text[index];

            if (byte == '"' || byte == '\\') {
                const char pair[2] = { '\\', (char) byte };

                this->append_raw(pair, 2U);
            } else if (byte < 0x20U) {
                char escaped[7];

                std::snprintf(escaped, sizeof escaped, "\\u%04x", (unsigned) byte);
                this->append_raw(escaped, 6U);
            } else {
                this->append_raw(text + index, 1U);
            }
        }

        this->append_raw("\"", 1U);
    }

    void append_string(const char* text) {
        this->append_string(text, std::strlen(text));
    }

    void append_uint(std::uint32_t value) {
        char      text[12];
        const int count = std::snprintf(text, sizeof text, "%" PRIu32, value);

        this->append_raw(text, (std::size_t) count);
    }

    void append_int(std::int32_t value) {
        char      text[13];
        const int count = std::snprintf(text, sizeof text, "%" PRId32, value);

        this->append_raw(text, (std::size_t) count);
    }

    void append_bool(bool value) {
        this->append_raw(value ? "true" : "false");
    }
};

// Every response, including errors and redirects, must not be cached: the
// captive-portal check and the status poll need fresh answers.
void begin_response(httpd_req_t* request, const char* status, const char* type) {
    if (status != nullptr) httpd_resp_set_status(request, status);

    httpd_resp_set_type(request, type);
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
}

esp_err_t send_json(httpd_req_t* request, const char* status, const Json& json) {
    if (json.overflow) {
        begin_response(request, "500 Internal Server Error", "application/json");
        httpd_resp_send(request, "{\"error\":\"response too large\"}", HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }

    begin_response(request, status, "application/json");
    httpd_resp_send(request, json.buffer, (ssize_t) json.length);
    return ESP_OK;
}

esp_err_t send_error(httpd_req_t* request, const char* status, const char* text) {
    char buffer[96];
    Json json(buffer, sizeof buffer);

    json.append_raw("{\"error\":");
    json.append_string(text);
    json.append_raw("}");

    return send_json(request, status, json);
}

esp_err_t send_bad_request(httpd_req_t* request, const char* text) {
    return send_error(request, "400 Bad Request", text);
}

// A setting that did not reach the flash; the store logged the cause.
esp_err_t send_flash_error(httpd_req_t* request) {
    return send_error(request, "500 Internal Server Error", "flash error");
}

esp_err_t send_ok(httpd_req_t* request) {
    begin_response(request, nullptr, "application/json");
    httpd_resp_send(request, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

// Reads the whole form body. On failure the error reply is already sent.
bool read_body(httpd_req_t* request, char (&body)[BODY_MAX_BYTES + 1U]) {
    body[0] = '\0';

    if (request->content_len > BODY_MAX_BYTES) {
        send_bad_request(request, "body too large");
        return false;
    }

    std::size_t received = 0U;
    int         retries = 0;

    while (received < request->content_len) {
        const int count = httpd_req_recv(request, body + received, request->content_len - received);

        if (count == HTTPD_SOCK_ERR_TIMEOUT && ++retries <= BODY_RECV_RETRIES) continue;

        if (count <= 0) {
            send_bad_request(request, "malformed body");
            return false;
        }

        received += (std::size_t) count;
    }

    body[received] = '\0';
    return true;
}

int hex_value(char digit) {
    if (digit >= '0' && digit <= '9') return digit - '0';
    if (digit >= 'a' && digit <= 'f') return digit - 'a' + 10;
    if (digit >= 'A' && digit <= 'F') return digit - 'A' + 10;

    return -1;
}

enum class Field : std::uint8_t {
    ABSENT,
    OK,
    INVALID, // bad escape, an encoded NUL, or longer than the destination
};

// httpd_query_key_value does not decode, so %XX and '+' are handled here.
// out holds the decoded value and its NUL; length is the decoded byte count.
Field get_field(const char* body, const char* name, char* out, std::size_t out_size, std::size_t& length) {
    char  encoded[ENCODED_FIELD_BYTES];
    Wiper wiper(encoded, sizeof encoded);

    length = 0U;
    out[0] = '\0';

    const esp_err_t found = httpd_query_key_value(body, name, encoded, sizeof encoded);

    if (found == ESP_ERR_NOT_FOUND) return Field::ABSENT;
    if (found != ESP_OK) return Field::INVALID;

    std::size_t count = 0U;

    for (const char* cursor = encoded; *cursor != '\0'; cursor++) {
        char decoded = *cursor;

        if (decoded == '+') {
            decoded = ' ';
        } else if (decoded == '%') {
            const int high = cursor[1] != '\0' ? hex_value(cursor[1]) : -1;
            const int low = (high >= 0 && cursor[2] != '\0') ? hex_value(cursor[2]) : -1;

            if (low < 0) return Field::INVALID;

            decoded = (char) ((high << 4) | low);
            cursor += 2;
        }

        if (decoded == '\0' || count + 1U >= out_size) {
            wipe(out, out_size);
            return Field::INVALID;
        }

        out[count++] = decoded;
    }

    out[count] = '\0';
    length = count;
    return Field::OK;
}

bool is_confirmed(const char* body, const char* word) {
    char        value[16];
    std::size_t length = 0U;

    return get_field(body, "confirm", value, sizeof value, length) == Field::OK && std::strcmp(value, word) == 0;
}

// WPA2 passphrase of 8 to 63 characters, or the 64 hex digit PSK; empty is an
// open network.
bool password_valid(const char* password, std::size_t length) {
    if (length == 0U) return true;
    if (length >= 8U && length <= 63U) return true;
    if (length != 64U) return false;

    for (std::size_t index = 0U; index < length; index++) {
        if (hex_value(password[index]) < 0) return false;
    }

    return true;
}

// Fills the SSID and password of settings from the form. Returns an error text,
// or nullptr. keep_password reuses the stored password of the same SSID.
const char* read_credentials(const char* body, ConfigStore& store, WifiSettings& settings) {
    std::size_t length = 0U;

    const Field ssid = get_field(body, "ssid", settings.ssid, sizeof settings.ssid, length);

    if (ssid == Field::ABSENT) return "missing ssid";
    if (ssid != Field::OK || length == 0U) return "invalid ssid";

    char        keep[4];
    std::size_t keep_length = 0U;

    if (get_field(body, "keep_password", keep, sizeof keep, keep_length) == Field::OK && std::strcmp(keep, "1") == 0) {
        char  stored_ssid[WIFI_SSID_MAX_BYTES + 1U];
        char  stored_password[WIFI_PASSWORD_MAX_BYTES + 1U];
        Wiper wiper(stored_password, sizeof stored_password);

        if (!store.load_wifi(stored_ssid, stored_password) || std::strcmp(stored_ssid, settings.ssid) != 0) {
            return "no stored password for this network";
        }

        std::memcpy(settings.password, stored_password, sizeof settings.password);
        return nullptr;
    }

    const Field password = get_field(body, "password", settings.password, sizeof settings.password, length);

    if (password == Field::INVALID || !password_valid(settings.password, length)) return "invalid password";

    return nullptr;
}

bool read_band(const char* body, std::uint8_t& band) {
    char        value[4];
    std::size_t length = 0U;

    if (get_field(body, "band", value, sizeof value, length) != Field::OK) return false;
    if (length != 1U || value[0] < '0' || value[0] > '2') return false;

    band = (std::uint8_t) (value[0] - '0');
    return true;
}

// Reads the optional tx_power field into dbm, which keeps its value when the
// field is absent. Returns false when the field is not a power the device takes.
bool read_tx_power(const char* body, std::int8_t& dbm) {
    char        value[4];
    std::size_t length = 0U;
    const Field field = get_field(body, "tx_power", value, sizeof value, length);

    if (field == Field::ABSENT) return true;
    if (field != Field::OK || length == 0U || length > 2U) return false;

    int parsed = 0;

    for (std::size_t index = 0U; index < length; index++) {
        if (value[index] < '0' || value[index] > '9') return false;
        parsed = parsed * 10 + (value[index] - '0');
    }

    if (parsed < TX_POWER_MIN_DBM || parsed > TX_POWER_MAX_DBM) return false;

    dbm = (std::int8_t) parsed;
    return true;
}

const char* auth_name(std::uint8_t auth) {
    switch ((wifi_auth_mode_t) auth) {
    case WIFI_AUTH_OPEN:
        return "open";
    case WIFI_AUTH_WEP:
        return "wep";
    case WIFI_AUTH_WPA_PSK:
        return "wpa";
    case WIFI_AUTH_WPA2_PSK:
    case WIFI_AUTH_WPA_WPA2_PSK:
    case WIFI_AUTH_WPA2_ENTERPRISE:
        return "wpa2";
    case WIFI_AUTH_WPA3_PSK:
    case WIFI_AUTH_WPA2_WPA3_PSK:
    case WIFI_AUTH_WPA3_ENTERPRISE:
    case WIFI_AUTH_WPA2_WPA3_ENTERPRISE:
    case WIFI_AUTH_WPA3_ENT_192:
        return "wpa3";
    default:
        return "other";
    }
}

const char* test_state_name(TestState state) {
    switch (state) {
    case TestState::RUNNING:
        return "running";
    case TestState::CONNECTED:
        return "connected";
    case TestState::FAILED:
        return "failed";
    default:
        return "idle";
    }
}

// The device name in effect: the stored one, or the default.
const char* effective_name(const DeviceSettings& device) {
    return device.device_name[0] != '\0' ? device.device_name : portal.default_name;
}

// An SSID holds 32 bytes, so a long name gives way to the suffix. A name from
// the PC can be UTF-8, and the cut must not land inside a character.
void setup_ssid(const char* name, char (&ssid)[WIFI_SSID_MAX_BYTES + 1U]) {
    std::size_t length = strnlen(name, WIFI_SSID_MAX_BYTES - (sizeof SSID_SUFFIX - 1U));

    while (length > 0U && ((std::uint8_t) name[length] & 0xC0U) == 0x80U) length--;

    std::memcpy(ssid, name, length);
    std::memcpy(ssid + length, SSID_SUFFIX, sizeof SSID_SUFFIX);
}

// iOS opens its portal sheet only for a redirect with a body; an empty one
// reads as a working network (the Espressif captive_portal example). The
// debug log line shows whether a phone's probe arrived at all.
esp_err_t send_redirect(httpd_req_t* request) {
    char host[48] = {};

    httpd_req_get_hdr_value_str(request, "Host", host, sizeof host);
    ESP_LOGD(TAG, "redirect http://%s%s", host, request->uri);

    char body[96];

    std::snprintf(body, sizeof body, "<!DOCTYPE html><a href=\"%s\">LunaTrack setup</a>", SETUP_URL);

    begin_response(request, "302 Found", "text/html");
    httpd_resp_set_hdr(request, "Location", SETUP_URL);
    httpd_resp_send(request, body, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

// True when host, with or without a port, is SETUP_HOST or the bare address.
// The address stays served for clients whose own DNS bypasses the captive one.
bool is_portal_name(const char* host) {
    const std::size_t length = std::strcspn(host, ":");

    auto names = [host, length](const char* name) { return length == std::strlen(name) && strncasecmp(host, name, length) == 0; };

    return names(SETUP_HOST) || names(SETUP_ADDRESS);
}

// True when the request names the setup page, or names nothing (HTTP/1.0).
bool is_portal_host(httpd_req_t* request) {
    char host[48];

    const esp_err_t found = httpd_req_get_hdr_value_str(request, "Host", host, sizeof host);

    if (found == ESP_ERR_NOT_FOUND) return true;
    return found == ESP_OK && is_portal_name(host);
}

// True when the request comes from the setup page itself, or from no page at
// all: a browser names the page behind every POST in Origin.
bool is_portal_origin(httpd_req_t* request) {
    static constexpr char SCHEME[] = "http://";

    char origin[56];

    const esp_err_t found = httpd_req_get_hdr_value_str(request, "Origin", origin, sizeof origin);

    if (found == ESP_ERR_NOT_FOUND) return true;
    if (found != ESP_OK || std::strncmp(origin, SCHEME, sizeof SCHEME - 1U) != 0) return false;

    return is_portal_name(origin + sizeof SCHEME - 1U);
}

// "/" under any other name is a connectivity probe or a typed address. It is
// redirected so that the portal sheet and the address bar show SETUP_HOST.
esp_err_t handle_page(httpd_req_t* request) {
    if (!is_portal_host(request)) return send_redirect(request);

    begin_response(request, nullptr, "text/html; charset=utf-8");
    httpd_resp_set_hdr(request, "Content-Encoding", "gzip");
    httpd_resp_send(request, (const char*) page_start, (ssize_t) (page_end - page_start));
    return ESP_OK;
}

esp_err_t handle_status(httpd_req_t* request) {
    SetupStatus status;

    portal.backend->status(status);

    const DeviceSettings device = portal.store->load_device();

    char  ssid[WIFI_SSID_MAX_BYTES + 1U];
    char  password[WIFI_PASSWORD_MAX_BYTES + 1U];
    Wiper wiper(password, sizeof password);

    const bool stored = portal.store->load_wifi(ssid, password);

    if (!stored) ssid[0] = '\0';

    char buffer[1536];
    Json json(buffer, sizeof buffer);

    json.append_raw("{\"mode\":\"setup\",\"fault\":{\"code\":");
    json.append_uint(status.fault_code);
    json.append_raw(",\"total\":");
    json.append_uint(status.fault_total);
    json.append_raw(",\"uptime_s\":");
    json.append_uint(status.fault_uptime_s);
    json.append_raw("},\"uptime_s\":");
    json.append_uint((std::uint32_t) (esp_timer_get_time() / 1000000));
    json.append_raw(",\"boots\":");
    json.append_uint(status.boots);
    json.append_raw(",\"reset_reason\":");
    json.append_int(status.reset_reason);
    json.append_raw(",\"timeout_s\":");
    json.append_uint(status.timeout_s);
    json.append_raw(",\"c5_version\":");
    json.append_string(status.c5_version);

    json.append_raw(",\"ag32\":{\"ready\":");
    json.append_bool(status.ag32_ready);
    json.append_raw(",\"version\":");
    json.append_string(status.ag32_version);
    json.append_raw(",\"bitstream\":\"");

    for (const std::uint8_t byte : status.bitstream) {
        char hex[3];

        std::snprintf(hex, sizeof hex, "%02x", (unsigned) byte);
        json.append_raw(hex, 2U);
    }

    json.append_raw("\",\"cameras\":[");

    for (std::size_t camera = 0U; camera < 3U; camera++) {
        if (camera > 0U) json.append_raw(",");

        json.append_raw("{\"status\":");
        json.append_uint(status.camera_status[camera]);
        json.append_raw(",\"chip_id\":");
        json.append_uint(status.camera_chip_id[camera]);
        json.append_raw("}");
    }

    json.append_raw("]},\"device_name\":");
    json.append_string(effective_name(device));
    json.append_raw(",\"ap_ssid\":");
    json.append_string(portal.ssid);

    // A new name reaches the access point at the next restart.
    char next_ssid[WIFI_SSID_MAX_BYTES + 1U];

    setup_ssid(effective_name(device), next_ssid);
    json.append_raw(",\"ap_ssid_next\":");
    json.append_string(next_ssid);
    json.append_raw(",\"wifi\":{\"stored\":");
    json.append_bool(stored);
    json.append_raw(",\"ssid\":");
    json.append_string(ssid);
    json.append_raw(",\"band\":");
    json.append_uint(device.wifi_band);
    json.append_raw(",\"tx_power\":");
    json.append_int(device.wifi_tx_power_dbm);
    json.append_raw("},\"update\":{\"trial\":");
    json.append_bool(!UpdateWriter::running_confirmed());
    json.append_raw(",\"rolled_back\":");
    json.append_bool(status.update_rolled_back);
    json.append_raw(",\"error\":");
    json.append_uint(status.update_error);
    json.append_raw(",\"detail\":");
    json.append_uint(status.update_detail);
    json.append_raw("},\"stations\":");
    json.append_uint(portal.wifi->access_point_stations());
    json.append_raw(",\"logs\":{\"boot\":");
    json.append_uint(diag_log::boot_number());
    json.append_raw(",\"flags\":");
    json.append_uint(diag_log::flags());
    json.append_raw("}}");

    return send_json(request, nullptr, json);
}

esp_err_t handle_scan_get(httpd_req_t* request) {
    ScanRecord* const records = new (std::nothrow) ScanRecord[SCAN_MAX];

    if (records == nullptr) return send_error(request, "500 Internal Server Error", "out of memory");

    const int count = portal.wifi->scan(records, SCAN_MAX);

    if (count < 0) {
        delete[] records;
        return send_error(request, "500 Internal Server Error", "scan failed");
    }

    begin_response(request, nullptr, "application/json");
    httpd_resp_send_chunk(request, "{\"networks\":[", HTTPD_RESP_USE_STRLEN);

    bool sent = true;

    for (int index = 0; index < count && sent; index++) {
        const ScanRecord& record = records[index];

        char buffer[256];
        Json json(buffer, sizeof buffer);

        if (index > 0) json.append_raw(",");

        json.append_raw("{\"ssid\":");
        json.append_string(record.ssid);
        json.append_raw(",\"rssi\":");
        json.append_int(record.rssi);
        json.append_raw(",\"channel\":");
        json.append_uint(record.channel);
        json.append_raw(",\"band\":");
        json.append_raw(record.five_ghz ? "\"5\"" : "\"2.4\"");
        json.append_raw(",\"auth\":\"");
        json.append_raw(auth_name(record.auth));
        json.append_raw("\"}");

        if (!json.overflow) sent = httpd_resp_send_chunk(request, json.buffer, (ssize_t) json.length) == ESP_OK;
    }

    delete[] records;

    if (sent) {
        httpd_resp_send_chunk(request, "]}", HTTPD_RESP_USE_STRLEN);
        httpd_resp_send_chunk(request, nullptr, 0);
    }

    return ESP_OK;
}

esp_err_t handle_wifi_post(httpd_req_t* request) {
    char  body[BODY_MAX_BYTES + 1U];
    Wiper body_wiper(body, sizeof body);

    if (!read_body(request, body)) return ESP_OK;

    WifiSettings settings;
    Wiper        password_wiper(settings.password, sizeof settings.password);

    const char* const problem = read_credentials(body, *portal.store, settings);

    if (problem != nullptr) return send_bad_request(request, problem);

    std::uint8_t band = 0U;

    if (!read_band(body, band)) return send_bad_request(request, "invalid band");

    DeviceSettings device = portal.store->load_device();

    if (!read_tx_power(body, device.wifi_tx_power_dbm)) return send_bad_request(request, "invalid transmit power");

    device.wifi_band = band;

    // The saved power may be above the limit of the band chosen now.
    device.wifi_tx_power_dbm = std::min(device.wifi_tx_power_dbm, tx_power_limit_dbm(band));

    // Without a restart, so the page can show the error and save again.
    if (!portal.store->save_wifi(settings.ssid, settings.password) || !portal.store->save_device(device)) {
        return send_flash_error(request);
    }

    ESP_LOGI(TAG, "Wi-Fi settings saved (SSID %s, band %u)", settings.ssid, (unsigned) band);

    send_ok(request);
    portal.backend->restart();
    return ESP_OK;
}

esp_err_t handle_wifi_test_post(httpd_req_t* request) {
    char  body[BODY_MAX_BYTES + 1U];
    Wiper body_wiper(body, sizeof body);

    if (!read_body(request, body)) return ESP_OK;

    WifiSettings settings;
    Wiper        password_wiper(settings.password, sizeof settings.password);

    const char* const problem = read_credentials(body, *portal.store, settings);

    if (problem != nullptr) return send_bad_request(request, problem);

    // The test always allows both bands; the band setting applies in RUN. The
    // page warns when the test connects on a band that setting excludes.
    settings.band = WifiBand::BOTH;
    settings.tx_power_dbm = portal.store->load_device().wifi_tx_power_dbm;

    if (!read_tx_power(body, settings.tx_power_dbm)) return send_bad_request(request, "invalid transmit power");

    if (!portal.wifi->begin_test(settings)) return send_error(request, "409 Conflict", "a test is running");

    return send_ok(request);
}

esp_err_t handle_wifi_test_get(httpd_req_t* request) {
    const TestResult result = portal.wifi->test_result();

    // The address is in network byte order: the first octet is the low byte.
    char address[16];

    std::snprintf(address,
                  sizeof address,
                  "%u.%u.%u.%u",
                  (unsigned) (result.address & 0xFFU),
                  (unsigned) ((result.address >> 8) & 0xFFU),
                  (unsigned) ((result.address >> 16) & 0xFFU),
                  (unsigned) ((result.address >> 24) & 0xFFU));

    char buffer[128];
    Json json(buffer, sizeof buffer);

    json.append_raw("{\"state\":\"");
    json.append_raw(test_state_name(result.state));
    json.append_raw("\",\"reason\":");
    json.append_uint(result.reason);
    json.append_raw(",\"address\":");
    json.append_string(address);
    json.append_raw(",\"channel\":");
    json.append_uint(result.channel);
    json.append_raw("}");

    return send_json(request, nullptr, json);
}

esp_err_t handle_device_post(httpd_req_t* request) {
    char body[BODY_MAX_BYTES + 1U];

    if (!read_body(request, body)) return ESP_OK;

    DeviceSettings device = portal.store->load_device();

    std::size_t length = 0U;

    const Field field = get_field(body, "name", device.device_name, sizeof device.device_name, length);

    if (field == Field::ABSENT) return send_bad_request(request, "missing name");
    if (field != Field::OK) return send_bad_request(request, "invalid name");

    for (std::size_t index = 0U; index < length; index++) {
        const std::uint8_t byte = (std::uint8_t) device.device_name[index];

        if (byte < 0x20U || byte > 0x7EU) return send_bad_request(request, "invalid name");
    }

    if (!portal.store->save_device(device)) return send_flash_error(request);

    ESP_LOGI(TAG, "device name set to \"%s\"", effective_name(device));

    char buffer[128];
    Json json(buffer, sizeof buffer);

    json.append_raw("{\"ok\":true,\"name\":");
    json.append_string(effective_name(device));
    json.append_raw("}");

    return send_json(request, nullptr, json);
}

esp_err_t send_key(httpd_req_t* request, const char* key) {
    char  buffer[96];
    Wiper wiper(buffer, sizeof buffer);
    Json  json(buffer, sizeof buffer);

    json.append_raw("{\"key\":");
    json.append_string(key);
    json.append_raw("}");

    return send_json(request, nullptr, json);
}

esp_err_t handle_key_get(httpd_req_t* request) {
    char  key[DEVICE_KEY_MAX_BYTES + 1U];
    Wiper wiper(key, sizeof key);

    // Without a stored key the access point runs on the key given to start(),
    // which may be a development seed.
    if (!portal.store->load_device_key(key)) std::memcpy(key, portal.key, sizeof key);

    return send_key(request, key);
}

esp_err_t handle_key_post(httpd_req_t* request) {
    char body[BODY_MAX_BYTES + 1U];

    if (!read_body(request, body)) return ESP_OK;
    if (!is_confirmed(body, "regenerate")) return send_bad_request(request, "confirmation required");

    char  key[DEVICE_KEY_MAX_BYTES + 1U];
    Wiper wiper(key, sizeof key);

    device_key::generate(key);

    // The sessions first: a new key must never leave an old session valid. If
    // the key then fails, the old one stays and the PCs pair with it again.
    if (!portal.store->save_sessions(nullptr, 0U) || !portal.store->save_device_key(key)) return send_flash_error(request);

    ESP_LOGI(TAG, "device key regenerated, every session revoked");

    return send_key(request, key);
}

esp_err_t handle_sessions_get(httpd_req_t* request) {
    StoredSession     sessions[MAX_SESSIONS];
    const std::size_t count = portal.store->load_sessions(sessions);

    // The store keeps them in no order; a larger use is a later handshake. An
    // insertion sort, since std::sort here fails GCC's array bounds check.
    for (std::size_t index = 1U; index < count; index++) {
        const StoredSession session = sessions[index];
        std::size_t         slot = index;

        for (; slot > 0U && sessions[slot - 1U].use < session.use; slot--) sessions[slot] = sessions[slot - 1U];
        sessions[slot] = session;
    }

    char buffer[SESSIONS_JSON_BYTES];
    Json json(buffer, sizeof buffer);

    json.append_raw("{\"sessions\":[");

    for (std::size_t index = 0U; index < count; index++) {
        if (index > 0U) json.append_raw(",");

        json.append_raw("{\"id\":\"");

        for (const std::uint8_t byte : sessions[index].id) {
            char hex[3];

            std::snprintf(hex, sizeof hex, "%02x", (unsigned) byte);
            json.append_raw(hex, 2U);
        }

        json.append_raw("\",\"pc_name\":");
        json.append_string(sessions[index].pc_name);
        json.append_raw("}");
    }

    json.append_raw("]}");

    return send_json(request, nullptr, json);
}

esp_err_t handle_sessions_remove_post(httpd_req_t* request) {
    char body[BODY_MAX_BYTES + 1U];

    if (!read_body(request, body)) return ESP_OK;

    char        all[4];
    std::size_t length = 0U;

    if (get_field(body, "all", all, sizeof all, length) == Field::OK && std::strcmp(all, "1") == 0) {
        if (!portal.store->save_sessions(nullptr, 0U)) return send_flash_error(request);

        ESP_LOGI(TAG, "every session removed");
        return send_ok(request);
    }

    char text[2U * SESSION_ID_BYTES + 1U];

    if (get_field(body, "id", text, sizeof text, length) != Field::OK || length != 2U * SESSION_ID_BYTES) {
        return send_bad_request(request, "invalid id");
    }

    std::uint8_t id[SESSION_ID_BYTES];

    for (std::size_t index = 0U; index < SESSION_ID_BYTES; index++) {
        const int high = hex_value(text[2U * index]);
        const int low = hex_value(text[2U * index + 1U]);

        if (high < 0 || low < 0) return send_bad_request(request, "invalid id");

        id[index] = (std::uint8_t) ((high << 4) | low);
    }

    StoredSession     sessions[MAX_SESSIONS];
    const std::size_t count = portal.store->load_sessions(sessions);
    std::size_t       kept = 0U;

    for (std::size_t index = 0U; index < count; index++) {
        if (std::memcmp(sessions[index].id, id, SESSION_ID_BYTES) != 0) sessions[kept++] = sessions[index];
    }

    // An unknown id is not an error, and needs no flash write.
    if (kept != count) {
        if (!portal.store->save_sessions(sessions, kept)) return send_flash_error(request);

        ESP_LOGI(TAG, "session removed, %u left", (unsigned) kept);
    }

    return send_ok(request);
}

esp_err_t handle_capture_reset_post(httpd_req_t* request) {
    char body[BODY_MAX_BYTES + 1U];

    if (!read_body(request, body)) return ESP_OK;
    if (!is_confirmed(body, "reset")) return send_bad_request(request, "confirmation required");

    if (!portal.store->erase_capture()) return send_flash_error(request);

    ESP_LOGI(TAG, "saved capture settings erased");

    return send_ok(request);
}

esp_err_t handle_logs_get(httpd_req_t* request) {
    log_ring::Cursor cursor {};
    bool             has_cursor = false;

    char query[64];

    // The cursor is "offset.index", as the last reply's next gave it.
    if (httpd_req_get_url_query_str(request, query, sizeof query) == ESP_OK) {
        char value[32];

        if (httpd_query_key_value(query, "cursor", value, sizeof value) == ESP_OK) {
            char*               end = nullptr;
            const unsigned long offset = std::strtoul(value, &end, 10);

            if (end == value || *end != '.') return send_bad_request(request, "invalid cursor");

            const char* const   index_text = end + 1;
            const unsigned long index = std::strtoul(index_text, &end, 10);

            if (end == index_text || *end != '\0') return send_bad_request(request, "invalid cursor");

            cursor = log_ring::Cursor { (std::uint32_t) offset, (std::uint32_t) index };
            has_cursor = true;
        }
    }

    // A reader without a cursor gets the whole boot from its first line, so the
    // page always shows the same start. A setup-mode boot is short; the part of
    // the ring already overwritten is skipped, which is not a loss for a reader
    // that asked for no particular line.

    begin_response(request, nullptr, "application/json");
    httpd_resp_send_chunk(request, "{\"lines\":[", HTTPD_RESP_USE_STRLEN);

    std::uint32_t skipped = 0U;
    bool          sent = true;
    bool          first = true;

    // Each line is sent as it is read, so next and skipped, which are known only
    // at the end, come last; a JSON object has no order.
    for (std::size_t count = 0U; count < LOG_LINES_MAX && sent; count++) {
        log_ring::Line line;
        std::uint32_t  line_skipped = 0U;

        if (!log_ring::read(cursor, line, line_skipped)) break;

        if (has_cursor || !first) skipped += line_skipped;

        char buffer[1400];
        Json json(buffer, sizeof buffer);

        if (!first) json.append_raw(",");

        first = false;

        json.append_raw("{\"seq\":");
        json.append_uint(line.at.offset);
        json.append_raw(",\"t\":");
        json.append_uint(line.uptime_ms);
        json.append_raw(",\"src\":");
        json.append_raw(line.source == log_ring::SOURCE_AG32 ? "\"AG32\"" : "\"C5\"");
        json.append_raw(",\"level\":");
        json.append_uint(line.level);
        json.append_raw(",\"text\":");
        json.append_string(line.text, line.length);
        json.append_raw("}");

        if (!json.overflow) sent = httpd_resp_send_chunk(request, json.buffer, (ssize_t) json.length) == ESP_OK;
    }

    if (sent) {
        char buffer[64];
        Json json(buffer, sizeof buffer);

        json.append_raw("],\"next\":\"");
        json.append_uint(cursor.offset);
        json.append_raw(".");
        json.append_uint(cursor.index);
        json.append_raw("\"");
        json.append_raw(",\"skipped\":");
        json.append_uint(skipped);
        json.append_raw("}");

        httpd_resp_send_chunk(request, json.buffer, (ssize_t) json.length);
        httpd_resp_send_chunk(request, nullptr, 0);
    }

    return ESP_OK;
}

// The image is a raw body of 1 MB or more, so it bypasses the form body limit
// and goes straight to flash. The access point is WPA2-protected, so no SHA-256
// is checked; esp_ota_end validates the image. Every failure after the body
// started returns ESP_FAIL, which closes the connection with the rest unread.
esp_err_t handle_firmware_post(httpd_req_t* request) {
    static std::atomic<bool> running { false };
    static std::uint8_t      chunk[FIRMWARE_CHUNK_BYTES];

    if (running.exchange(true)) {
        send_error(request, "409 Conflict", "upload running");
        return ESP_FAIL;
    }

    struct Release {
        ~Release() {
            running.store(false);
        }
    } release;

    const std::size_t image_bytes = request->content_len;

    // A trial image cannot be replaced: restarting it rolls back to the
    // previous firmware, which then takes the upload.
    if (!UpdateWriter::running_confirmed()) {
        send_error(request, "409 Conflict", "running firmware is on trial; restart to roll back, then upload");
        return ESP_FAIL;
    }

    if (image_bytes == 0U || image_bytes > UpdateWriter::capacity()) {
        send_bad_request(request, "image does not fit");
        return ESP_FAIL;
    }

    UpdateWriter writer;

    ESP_LOGI(TAG, "firmware upload of %u bytes", (unsigned) image_bytes);

    UpdateError error = writer.begin((std::uint32_t) image_bytes);

    std::size_t received = 0U;
    int         retries = 0;

    while (error == UpdateError::NONE && received < image_bytes) {
        const int count = httpd_req_recv(request, (char*) chunk, std::min(sizeof chunk, image_bytes - received));

        if (count == HTTPD_SOCK_ERR_TIMEOUT && ++retries <= BODY_RECV_RETRIES) continue;

        if (count <= 0) {
            error = UpdateError::WRONG_LENGTH;
            break;
        }

        retries = 0;
        received += (std::size_t) count;
        error = writer.write(chunk, (std::size_t) count);
    }

    if (error == UpdateError::NONE) error = writer.finish(nullptr);

    writer.abort();

    if (error != UpdateError::NONE) {
        ESP_LOGW(TAG, "firmware upload failed: error %u after %u bytes", (unsigned) error, (unsigned) received);

        if (error == UpdateError::FLASH_ERROR) {
            send_error(request, "500 Internal Server Error", "flash error");
        } else {
            send_bad_request(request, error == UpdateError::INVALID_IMAGE ? "invalid image" : "upload incomplete");
        }

        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "firmware upload done, %u bytes", (unsigned) image_bytes);

    char buffer[48];
    Json json(buffer, sizeof buffer);

    json.append_raw("{\"ok\":true,\"bytes\":");
    json.append_uint((std::uint32_t) image_bytes);
    json.append_raw("}");

    return send_json(request, nullptr, json);
}

// ---- Stored logs (docs/DIAGNOSTIC_LOGS.md in the hdl repo, "Export") ----

std::uint32_t read_le32(const std::uint8_t* bytes) {
    return (std::uint32_t) bytes[0] | ((std::uint32_t) bytes[1] << 8) | ((std::uint32_t) bytes[2] << 16)
           | ((std::uint32_t) bytes[3] << 24);
}

// Renders one record as a text line, newline included; returns its length.
std::size_t render_record(const std::uint8_t* record, std::size_t length, std::uint32_t boot, char* out, std::size_t capacity) {
    static constexpr char LEVELS[] = "EWID";

    const std::uint8_t kind = record[2];
    int                written = 0;

    auto text_at = [&](std::size_t offset, std::size_t& next) -> std::pair<const char*, int> {
        const std::size_t bytes = offset < length ? record[offset] : 0U;

        next = offset + 1U + bytes;
        return { (const char*) record + offset + 1U, (int) (next <= length ? bytes : 0U) };
    };

    if (kind == log_ring::KIND_LINE && length >= log_ring::LINE_HEADER_BYTES) {
        const std::uint32_t uptime_ms = read_le32(record + 4);

        written = std::snprintf(out,
                                capacity,
                                "[#%u +%u.%03u] %-4s %c %.*s\n",
                                (unsigned) boot,
                                (unsigned) (uptime_ms / 1000U),
                                (unsigned) (uptime_ms % 1000U),
                                record[8] == log_ring::SOURCE_AG32 ? "AG32" : "C5",
                                LEVELS[record[9] & 3U],
                                (int) (length - log_ring::LINE_HEADER_BYTES),
                                (const char*) record + log_ring::LINE_HEADER_BYTES);
    } else if (kind == log_ring::KIND_BOOT && length >= 13U) {
        std::size_t next = 0U;
        const auto  c5 = text_at(12U, next);

        written = std::snprintf(out,
                                capacity,
                                "== BOOT #%u, reset reason %u%s, C5 %.*s\n",
                                (unsigned) read_le32(record + 4),
                                (unsigned) record[8],
                                (record[9] & 0x01U) != 0U ? ", recorded to flash" : "",
                                c5.second,
                                c5.first);
    } else if (kind == log_ring::KIND_FAULT && length >= 29U) {
        std::size_t         next = 0U;
        const auto          c5 = text_at(28U, next);
        const std::uint32_t uptime_ms = read_le32(record + 8);

        written = std::snprintf(out,
                                capacity,
                                "== FAULT %u in boot #%u at %u.%03u s, pc 0x%08x mcause 0x%08x mtval 0x%08x, C5 %.*s\n",
                                (unsigned) record[12],
                                (unsigned) read_le32(record + 4),
                                (unsigned) (uptime_ms / 1000U),
                                (unsigned) (uptime_ms % 1000U),
                                (unsigned) read_le32(record + 16),
                                (unsigned) read_le32(record + 20),
                                (unsigned) read_le32(record + 24),
                                c5.second,
                                c5.first);
    } else if (kind == log_ring::KIND_GAP && length >= 12U) {
        written = std::snprintf(out, capacity, "== GAP: %u bytes lost here\n", (unsigned) read_le32(record + 8));
    } else {
        written = std::snprintf(out, capacity, "== record of kind %u, %u bytes\n", (unsigned) kind, (unsigned) length);
    }

    if (written < 0) return 0U;
    return (std::size_t) written < capacity ? (std::size_t) written : capacity - 1U;
}

// Collects text and sends it in HTTP chunks of up to TEXT_CHUNK_BYTES.
struct TextSender {
    httpd_req_t* request;
    char         buffer[TEXT_CHUNK_BYTES];
    std::size_t  length = 0U;
    bool         ok = true;

    void flush() {
        if (ok && length != 0U) ok = httpd_resp_send_chunk(request, buffer, (ssize_t) length) == ESP_OK;
        length = 0U;
    }

    // Room for one more line, sending what is collected when it would not fit.
    char* reserve(std::size_t bytes) {
        if (sizeof buffer - length < bytes) flush();
        return buffer + length;
    }
};

// One area as text: a heading, then every record, oldest first.
void send_area(TextSender& sender, std::uint8_t area, const char* name) {
    static std::uint8_t stream[LOG_STREAM_BUFFER_BYTES];

    std::uint32_t generation = 0U;
    std::uint32_t offset = 0U;
    std::size_t   held = 0U;
    bool          first = true;
    char*         line = nullptr;

    while (sender.ok) {
        diag_log::Chunk chunk;

        if (!diag_log::read_area(area, generation, offset, stream + held, sizeof stream - held, chunk)) {
            line = sender.reserve(64U);
            sender.length += (std::size_t) std::snprintf(line, 64U, "== %s changed while it was read\n", name);
            return;
        }
        if (first) {
            first = false;
            generation = chunk.generation;
            line = sender.reserve(96U);
            sender.length += (std::size_t) std::snprintf(line,
                                                         96U,
                                                         "\n=== %s, generation %u, %u bytes ===\n",
                                                         name,
                                                         (unsigned) generation,
                                                         (unsigned) chunk.total);
        }

        // The ring overwrote bytes before this chunk: what is held is cut.
        if (chunk.offset != offset) {
            line = sender.reserve(64U);
            sender.length += (std::size_t) std::snprintf(line, 64U, "== the ring overwrote lines here\n");
            if (held != 0U) {
                std::memmove(stream, stream + held, chunk.bytes);
                held = 0U;
            }
        }
        if (chunk.bytes == 0U) break;

        offset = chunk.offset + (std::uint32_t) chunk.bytes;
        held += chunk.bytes;

        // Whole records go out; a cut one waits for the next chunk.
        std::size_t used = 0U;

        while (used + log_ring::RECORD_HEADER_BYTES <= held) {
            const std::uint16_t length = (std::uint16_t) (stream[used] | (stream[used + 1U] << 8));

            if (length < log_ring::RECORD_HEADER_BYTES || used + length > held) break;
            line = sender.reserve(TEXT_LINE_MAX_BYTES);
            sender.length += render_record(stream + used, length, generation, line, TEXT_LINE_MAX_BYTES);
            used += length;
        }
        std::memmove(stream, stream + used, held - used);
        held -= used;

        if (offset >= chunk.total) break;
    }
}

esp_err_t handle_logs_text_get(httpd_req_t* request) {
    char disposition[64];

    std::snprintf(disposition,
                  sizeof disposition,
                  "attachment; filename=\"lunatrack-logs-%u.txt\"",
                  (unsigned) diag_log::boot_number());
    begin_response(request, nullptr, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(request, "Content-Disposition", disposition);

    static TextSender sender { nullptr, {}, 0U, true };

    sender = TextSender { request, {}, 0U, true };

    char* const line = sender.reserve(160U);

    sender.length += (std::size_t) std::snprintf(line,
                                                 160U,
                                                 "LunaTrack diagnostic logs, %s, boot #%u, uptime %u s\n",
                                                 portal.ssid,
                                                 (unsigned) diag_log::boot_number(),
                                                 (unsigned) (esp_timer_get_time() / 1000000));

    send_area(sender, diag_log::AREA_FAULTS, "fault history");
    send_area(sender, diag_log::AREA_PREVIOUS_BOOT, "previous boot");
    send_area(sender, diag_log::AREA_RECORDING, "recording");
    send_area(sender, diag_log::AREA_CURRENT_BOOT, "this boot");
    sender.flush();
    if (sender.ok) httpd_resp_send_chunk(request, nullptr, 0);
    return ESP_OK;
}

esp_err_t handle_logs_record_post(httpd_req_t* request) {
    char body[BODY_MAX_BYTES + 1U];

    if (!read_body(request, body)) return ESP_OK;

    char        value[4];
    std::size_t length = 0U;

    if (get_field(body, "arm", value, sizeof value, length) != Field::OK
        || (std::strcmp(value, "0") != 0 && std::strcmp(value, "1") != 0))
        return send_bad_request(request, "arm is 0 or 1");

    // Setup mode never captures, so the erase cannot stall a camera stream.
    if (!diag_log::arm(value[0] == '1')) return send_bad_request(request, "this boot is being recorded");
    return send_ok(request);
}

esp_err_t handle_logs_clear_post(httpd_req_t* request) {
    char body[BODY_MAX_BYTES + 1U];

    if (!read_body(request, body)) return ESP_OK;
    if (!is_confirmed(body, "clear")) return send_bad_request(request, "confirmation required");
    if (!diag_log::clear()) return send_bad_request(request, "this boot is being recorded");
    return send_ok(request);
}

esp_err_t handle_restart_post(httpd_req_t* request) {
    send_ok(request);
    portal.backend->restart();
    return ESP_OK;
}

esp_err_t handle_factory_reset_post(httpd_req_t* request) {
    char body[BODY_MAX_BYTES + 1U];

    if (!read_body(request, body)) return ESP_OK;
    if (!is_confirmed(body, "reset")) return send_bad_request(request, "confirmation required");

    ESP_LOGW(TAG, "factory reset on request");

    if (!portal.store->factory_reset()) return send_flash_error(request);

    send_ok(request);
    portal.backend->restart();
    return ESP_OK;
}

// Phones probe a known URL and open the portal when it does not answer as
// expected, so every unknown path redirects to the page. This answers the
// Android (/generate_204, /gen_204), Apple (/hotspot-detect.html,
// /library/test/success.html), Windows (/connecttest.txt, /ncsi.txt,
// /redirect) and Firefox (/canonical.html, /success.txt) probes without a
// route each.
esp_err_t handle_not_found(httpd_req_t* request, httpd_err_code_t) {
    send_redirect(request);

    // An unread body of another method would corrupt the next request.
    return request->method == HTTP_GET ? ESP_OK : ESP_FAIL;
}

const httpd_uri_t ROUTES[] = {
    { "/", HTTP_GET, handle_page, nullptr },
    { "/api/status", HTTP_GET, handle_status, nullptr },
    { "/api/scan", HTTP_GET, handle_scan_get, nullptr },
    { "/api/wifi", HTTP_POST, handle_wifi_post, nullptr },
    { "/api/wifi/test", HTTP_POST, handle_wifi_test_post, nullptr },
    { "/api/wifi/test", HTTP_GET, handle_wifi_test_get, nullptr },
    { "/api/device", HTTP_POST, handle_device_post, nullptr },
    { "/api/key", HTTP_GET, handle_key_get, nullptr },
    { "/api/key", HTTP_POST, handle_key_post, nullptr },
    { "/api/sessions", HTTP_GET, handle_sessions_get, nullptr },
    { "/api/sessions/remove", HTTP_POST, handle_sessions_remove_post, nullptr },
    { "/api/capture/reset", HTTP_POST, handle_capture_reset_post, nullptr },
    { "/api/logs", HTTP_GET, handle_logs_get, nullptr },
    { "/logs.txt", HTTP_GET, handle_logs_text_get, nullptr },
    { "/api/logs/record", HTTP_POST, handle_logs_record_post, nullptr },
    { "/api/logs/clear", HTTP_POST, handle_logs_clear_post, nullptr },
    { "/api/firmware", HTTP_POST, handle_firmware_post, nullptr },
    { "/api/restart", HTTP_POST, handle_restart_post, nullptr },
    { "/api/factory_reset", HTTP_POST, handle_factory_reset_post, nullptr },
};

// Stands in front of every route but the page. The captive DNS gives any name
// the device's address, so a web page opened on a joined phone could otherwise
// reach the API under its own name and read the device key, or post a form to
// it. The route is in user_ctx.
esp_err_t handle_guarded(httpd_req_t* request) {
    if (is_portal_host(request) && (request->method == HTTP_GET || is_portal_origin(request))) {
        return ((const httpd_uri_t*) request->user_ctx)->handler(request);
    }

    ESP_LOGW(TAG, "refused %s, it came from another site", request->uri);
    send_error(request, "403 Forbidden", "not from the setup page");

    // An unread body would corrupt the next request.
    return request->method == HTTP_GET ? ESP_OK : ESP_FAIL;
}

} // namespace

bool SetupPortal::start(ConfigStore& store, WifiLink& wifi, SetupBackend& backend, const char* default_name, const char* key) {
    portal.store = &store;
    portal.wifi = &wifi;
    portal.backend = &backend;

    std::strncpy(portal.default_name, default_name, sizeof portal.default_name - 1U);
    std::strncpy(portal.key, key, sizeof portal.key - 1U);
    setup_ssid(effective_name(store.load_device()), portal.ssid);

    portal.last_station_us.store(esp_timer_get_time());

    const int started = wifi.start_access_point(portal.ssid, key);

    if (started != 0) {
        ESP_LOGE(TAG, "access point failed: %d", started);
        return false;
    }

    if (!captive_dns_start()) return false;

    // The page still works by address and through the captive DNS, so a
    // failed mDNS start is no reason for failsafe.
    const esp_err_t mdns_started = mdns_init();

    if (mdns_started == ESP_OK) {
        mdns_hostname_set(SETUP_MDNS_NAME);
        mdns_instance_name_set("LunaTrack setup");
        mdns_service_add(nullptr, "_http", "_tcp", 80U, nullptr, 0U);
    } else {
        ESP_LOGW(TAG, "mDNS failed: %s", esp_err_to_name(mdns_started));
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();

    config.server_port = 80U;
    config.stack_size = 8192U;
    config.max_uri_handlers = 20U;
    config.max_open_sockets = HTTP_MAX_SOCKETS;
    config.lru_purge_enable = true;

    httpd_handle_t server = nullptr;

    const esp_err_t result = httpd_start(&server, &config);

    if (result != ESP_OK) {
        ESP_LOGE(TAG, "web server failed: %s", esp_err_to_name(result));
        return false;
    }

    for (const httpd_uri_t& route : ROUTES) {
        httpd_uri_t entry = route;

        // The page redirects a request for another name itself.
        if (route.handler != handle_page) {
            entry.handler = handle_guarded;
            entry.user_ctx = (void*) &route;
        }

        const esp_err_t registered = httpd_register_uri_handler(server, &entry);

        if (registered != ESP_OK) {
            ESP_LOGE(TAG, "route %s failed: %s", route.uri, esp_err_to_name(registered));
            return false;
        }
    }

    httpd_register_err_handler(server, HTTPD_404_NOT_FOUND, handle_not_found);

    ESP_LOGI(TAG, "setup portal on %s", SETUP_URL);
    return true;
}

// Main polls this every 100 ms, which keeps the stored time current without a
// timer of its own.
const char* SetupPortal::ssid() const {
    return portal.ssid;
}

std::int64_t SetupPortal::last_station_us() const {
    if (portal.wifi != nullptr && portal.wifi->access_point_stations() > 0U) {
        portal.last_station_us.store(esp_timer_get_time());
    }

    return portal.last_station_us.load();
}

} // namespace c5

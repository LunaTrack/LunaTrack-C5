#pragma once

#include <cstddef>
#include <cstdint>

namespace c5 {

// The setup page's name, so that a phone shows a readable address instead of
// 192.168.4.1. Browsers accept .local as a name where they would search for
// an unknown top-level domain. Phones resolve .local by mDNS (the setup
// portal answers for SETUP_MDNS_NAME); a few send it to the DHCP DNS server
// instead, and the captive DNS answers every name with the access point's
// address.
constexpr char SETUP_MDNS_NAME[] = "lunatrack";
constexpr char SETUP_HOST[] = "lunatrack.local";
constexpr char SETUP_URL[] = "http://lunatrack.local/";
constexpr char SETUP_ADDRESS[] = "192.168.4.1";

// Station band, as the device setting WIFI_BAND (hdl repo
// protocol/v2/CONFIG_PARAMS.md).
enum class WifiBand : std::uint8_t {
    FIVE_GHZ = 0U,
    TWO_GHZ = 1U,
    BOTH = 2U, // 5 GHz preferred
};

struct WifiSettings {
    char        ssid[33] = {};
    char        password[65] = {};
    WifiBand    band = WifiBand::FIVE_GHZ;
    std::int8_t tx_power_dbm = 18;
};

// The link as STATUS reports it. phy uses the STATUS codes: 0 11a, 1 HT20,
// 2 HT40, 3 VHT20, 4 HE20, 5 11b/g, 255 other.
struct WifiInfo {
    bool         connected = false;
    std::int8_t  rssi = 0;
    std::uint8_t channel = 0U;
    std::uint8_t phy = 255U;
};

// One access point found by scan(). auth is the driver's wifi_auth_mode_t.
struct ScanRecord {
    char         ssid[33] = {};
    std::int8_t  rssi = 0;
    std::uint8_t channel = 0U;
    std::uint8_t auth = 0U;
    bool         five_ghz = false;
};

// The setup page's test connection.
enum class TestState : std::uint8_t {
    IDLE, // none started
    RUNNING,
    CONNECTED, // got an address; the station has disconnected again since
    FAILED,    // reason holds the last disconnect reason, 0 for the timeout
};

struct TestResult {
    TestState     state = TestState::IDLE;
    std::uint8_t  reason = 0U;  // wifi_err_reason_t
    std::uint32_t address = 0U; // IPv4, network byte order, when CONNECTED
    std::uint8_t  channel = 0U; // of the access point, when CONNECTED
};

// Wi-Fi station for RUN, or the setup access point with a station beside it
// for SETUP (docs/SUPERVISOR.md); one of start() and start_access_point() is
// called once per boot. Power save is off so the radio never sleeps between
// records. In RUN the station reconnects by itself after a disconnect; in
// SETUP it connects only for a test. The driver never stores the credentials
// (CONFIG_ESP_WIFI_NVS_ENABLED is off); they come from the caller.
class WifiLink {
public:
    // Starts the station and returns at once; the connection comes up in the
    // background and connected() reports it.
    void start(const WifiSettings& settings);

    // SETUP: starts the driver in AP+STA mode with a WPA2-PSK access point on
    // 2.4 GHz channel 1 at 192.168.4.1, its DHCP server handing out that
    // address as DNS server and as the captive portal URI (RFC 8910). Returns
    // the first driver error instead of aborting, so the supervisor can fall
    // back to FAILSAFE. password must satisfy device_key::valid().
    int start_access_point(const char* ssid, const char* password);

    // SETUP: a blocking scan of both bands (a few seconds; the access point
    // leaves its channel meanwhile, which joined phones tolerate). Fills at
    // most capacity records, strongest first, hidden networks left out, and
    // returns their number, or -1 when the driver refuses.
    int scan(ScanRecord* records, std::size_t capacity);

    // SETUP: starts a test connection with settings in the background and
    // returns false if one is running or the driver refuses. The station
    // tries for up to 20 s, then disconnects either way. The test always
    // allows both bands; the band setting applies in RUN. In AP+STA mode the
    // access point follows the station's channel, so a phone joined to it may
    // drop off and rejoin while the test runs on another channel.
    bool       begin_test(const WifiSettings& settings);
    TestResult test_result() const;

    // SETUP: the stations joined to the access point now.
    std::uint32_t access_point_stations() const;

    // Switches the band and reconnects. Returns false, with the station left as
    // it was, when the driver refuses.
    bool set_band(WifiBand band);

    // While paused, failed associations do not count towards the fault limit: a
    // band on trial has its own deadline. Either way the count starts again.
    void pause_auth_failures(bool paused);

    // Called regularly: starts a connection when the station has no address and
    // no attempt has ended for too long, since only that event reconnects.
    void watch_connection(std::int64_t now_us);

    // Sets the maximum transmit power and returns the value in effect, which the
    // driver rounds.
    std::int8_t set_tx_power(std::int8_t dbm);

    bool connected() const;

    // The station's IPv4 address in network byte order, 0 while disconnected.
    std::uint32_t address() const;

    WifiInfo info() const;

    // Authentication failures since the last address, for the supervisor's
    // station failure rule. A router that restarts causes them too, not only a
    // wrong password.
    std::uint32_t auth_failures() const;

    // Prints the link state on one line: address, channel, PHY mode, RSSI, the
    // number of disconnects so far and the heap.
    void print_state() const;
};

// Development seed from the git-ignored secrets.hpp next to this header (copy
// secrets.hpp.example), for boards without provisioned credentials. Returns
// false when secrets.hpp is absent or holds no such value. Never print them.
bool        dev_seed_wifi(WifiSettings& settings);
const char* dev_seed_device_key();

} // namespace c5

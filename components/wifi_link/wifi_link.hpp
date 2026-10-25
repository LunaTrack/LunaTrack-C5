#pragma once

#include <cstdint>

namespace c5 {

// Station band, as the device setting WIFI_BAND (facial_v2_hdl
// protocol/v2/CONFIG_PARAMS.md).
enum class WifiBand : std::uint8_t {
    FIVE_GHZ = 0U,
    TWO_GHZ = 1U,
    BOTH = 2U, // 5 GHz preferred
};

struct WifiSettings {
    char     ssid[33] = {};
    char     password[65] = {};
    WifiBand band = WifiBand::FIVE_GHZ;
    std::int8_t tx_power_dbm = 20;
};

// The link as STATUS reports it. phy uses the STATUS codes: 0 11a, 1 HT20,
// 2 HT40, 3 VHT20, 4 HE20, 5 11b/g, 255 other.
struct WifiInfo {
    bool         connected = false;
    std::int8_t  rssi = 0;
    std::uint8_t channel = 0U;
    std::uint8_t phy = 255U;
};

// Wi-Fi station. Power save is off so the radio never sleeps between records.
// The link reconnects by itself after a disconnect. The driver never stores the
// credentials (CONFIG_ESP_WIFI_NVS_ENABLED is off); they come from the caller.
class WifiLink {
public:
    // Starts the station and returns at once; the connection comes up in the
    // background and connected() reports it.
    void start(const WifiSettings& settings);

    // Switches the band and reconnects. Returns false, with the station left as
    // it was, when the driver refuses.
    bool set_band(WifiBand band);

    // Sets the maximum transmit power and returns the value in effect, which the
    // driver rounds.
    std::int8_t set_tx_power(std::int8_t dbm);

    bool connected() const;

    // The station's IPv4 address in network byte order, 0 while disconnected.
    std::uint32_t address() const;

    WifiInfo info() const;

    // Authentication failures since the last connection, for the supervisor's
    // station failure rule.
    std::uint32_t auth_failures() const;

    // Prints the link state on one line: address, channel, PHY mode, RSSI, the
    // number of disconnects so far and the heap.
    void print_state() const;
};

// Development seed from the git-ignored secrets.hpp next to this header (copy
// secrets.hpp.example), for boards without provisioned credentials. Returns
// false when secrets.hpp is absent or holds no such value. Never print them.
bool dev_seed_wifi(WifiSettings& settings);
const char* dev_seed_device_key();

} // namespace c5

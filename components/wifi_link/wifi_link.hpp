#pragma once

#include <cstdint>

namespace c5 {

// Wi-Fi station on the 5 GHz band only, with the credentials from the
// git-ignored secrets.hpp next to this header (copy secrets.hpp.example). Power save is off so the radio never sleeps between
// records. The link reconnects by itself after a disconnect.
class WifiLink {
public:
    // Starts the station and returns at once; the connection comes up in the
    // background and connected() reports it.
    void start();

    bool connected() const;

    // The station's IPv4 address in network byte order, 0 while disconnected.
    std::uint32_t address() const;

    // Prints the link state on one line: address, channel, PHY mode, RSSI and
    // the number of disconnects so far.
    void print_state() const;
};

} // namespace c5

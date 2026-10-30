#pragma once

#include <cstdint>

namespace c5 {

// Bit-banged SWD host on GPIO0 (SWDIO) and GPIO1 (SWCLK) with ADIv5 DP and AP
// register access. Outside begin()/end() both pins are high-impedance inputs
// so an external probe on J1 can use them.
class SwdLink {
public:
    // Takes over the pins: SWCLK push-pull low, SWDIO driven high with the pull-up on.
    void begin();

    // Gives the pins back as plain inputs without pulls.
    void end();

    // Line reset, JTAG-to-SWD switch and DPIDR read. Retries a few times.
    bool connect(std::uint32_t& dpidr);

    // Requests system and debug power and selects AP 0, bank 0.
    bool power_up();

    bool dp_read(std::uint32_t reg, std::uint32_t& value);
    bool dp_write(std::uint32_t reg, std::uint32_t value);

    // AP reads are posted: this reads the AP register and then DP RDBUFF.
    bool ap_read(std::uint32_t reg, std::uint32_t& value);
    bool ap_write(std::uint32_t reg, std::uint32_t value);

private:
    bool transfer(bool ap, bool read, std::uint32_t reg, std::uint32_t& data, bool abort_on_fault);

    void          line_reset();
    void          write_bits(std::uint32_t value, int count);
    std::uint32_t read_bits(int count);
    bool          read_bit();
    void          release_swdio();
    void          claim_swdio();
};

} // namespace c5

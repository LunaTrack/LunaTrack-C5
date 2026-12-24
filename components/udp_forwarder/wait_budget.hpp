#pragma once

#include <cstdint>

namespace c5 {

// Limits how long the receiver task waits for a free Wi-Fi TX buffer.
//
// While it waits, the receive buffers run out, READY drops and the AG32 holds
// the next chunks. Its queues take 14 chunks per stream, 20 ms at 93 fps, and
// one more ends the capture epoch with QUEUE_OVERRUN. A lost record costs only
// the frames it touches, so a stall that lasts longer has to lose records here.
//
// The limit covers all records together and not each one: with a radio that is
// merely too slow, every record would wait a little and the queues would still
// fill up. Each waited tick (1 ms) therefore spends one unit, and one unit
// comes back every REFILL_TICKS.
class WaitBudget {
public:
    static constexpr std::uint32_t LIMIT_TICKS = 10U;
    static constexpr std::uint32_t REFILL_TICKS = 8U;

    // Spends one tick of waiting. False when none is left: do not wait.
    bool take(std::uint32_t now_ticks) {
        // Unsigned arithmetic, so the tick counter may wrap.
        const std::uint32_t refilled = (now_ticks - this->refilled_at) / REFILL_TICKS;

        this->refilled_at += refilled * REFILL_TICKS;
        this->spent = refilled >= this->spent ? 0U : this->spent - refilled;

        if (this->spent >= LIMIT_TICKS) return false;

        this->spent++;
        return true;
    }

private:
    std::uint32_t spent = 0U;
    std::uint32_t refilled_at = 0U;
};

} // namespace c5

#pragma once

#include <cstdint>

namespace app {

// Restarts into setup mode (docs/SUPERVISOR.md). code is the supervisor fault
// code that caused it, 0 for a request (SW3 or DEVICE_ACTION ENTER_SETUP); it
// survives the restart in RTC memory. Supervisor task only.
[[noreturn]] void restart_into_setup(std::uint8_t code);

} // namespace app

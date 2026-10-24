#include <cstdio>

// facial_v2 C5 production firmware. It will own the PC control v2 endpoint
// (facial_v2_hdl protocol/v2/CONTROL_UDP.md), forward control to the AG32 over
// UART1, receive the AG32 records over SPI2 and forward them to the session's
// data port. The shared modules are in components/; the bring-up hw-test that
// proved them on the board is test_apps/hw_test.
extern "C" void app_main() {
    std::printf("\n===== facial_v2 C5 =====\n");
}

#include <cstdio>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "control_client.hpp"
#include "record_check.hpp"
#include "spi_receiver.hpp"
#include "udp_forwarder.hpp"
#include "wifi_link.hpp"

// facial_v2 C5 hw-test, stages 5 and 6 of the board bring-up (facial_v2_hdl
// docs/HW_TEST_BRINGUP.md): receives AG32 records over SPI QIO, exchanges
// control frames over UART1 and prints a report every second on the console
// (UART0 and USB Serial/JTAG). While a PC streams (stage 6), each record goes to
// it over 5 GHz Wi-Fi as one UDP datagram and the PC checks it; otherwise the C5
// checks each record itself (stage 5).

namespace {

constexpr std::uint32_t RECEIVER_STACK_BYTES = 4096U;
constexpr std::uint32_t CONTROL_STACK_BYTES = 4096U;
constexpr std::uint32_t FORWARDER_STACK_BYTES = 4096U;
constexpr UBaseType_t   RECEIVER_PRIORITY = 10U;
constexpr UBaseType_t   CONTROL_PRIORITY = 5U;
constexpr UBaseType_t   FORWARDER_PRIORITY = 6U;
constexpr std::uint32_t REPORT_PERIOD_MS = 1000U;
constexpr std::uint32_t READY_TEST_PERIOD_S = 10U;
constexpr std::uint32_t MAX_RECORDS_WHILE_HELD = 1U;
constexpr std::uint32_t WIFI_REPORT_PERIOD_S = 10U;

hw_test::SpiReceiver   receiver;
hw_test::ControlClient control;
hw_test::WifiLink      wifi;
hw_test::UdpForwarder  forwarder;

void receiver_task(void*) {
    receiver.run();
}

bool wifi_connected() {
    return wifi.connected();
}

bool capture_wanted() {
    return forwarder.capture_requested();
}

void control_task(void*) {
    control.run(capture_wanted);
}

void forwarder_task(void*) {
    forwarder.run(wifi_connected);
}

} // namespace

extern "C" void app_main() {
    std::printf("\n===== facial_v2 C5 hw-test: stages 5 and 6 (AG32 link, Wi-Fi to the PC) =====\n");

    // CRC-32 check value for "123456789" is 0xCBF43926.
    const std::uint8_t check[] = { '1', '2', '3', '4', '5', '6', '7', '8', '9' };
    std::printf("CRC-32 self-test: 0x%08X (expect 0xCBF43926)\n",
                (unsigned) hw_test::crc32_final(hw_test::crc32_update(hw_test::CRC32_INITIAL, check, sizeof(check))));

    wifi.start();
    forwarder.start();
    receiver.start(forwarder);
    control.start();
    std::printf("SPI2 slave HD QIO ready, READY high; UART1 control at 921600; Wi-Fi 5 GHz station started\n");

    xTaskCreate(receiver_task, "spi_rx", RECEIVER_STACK_BYTES, nullptr, RECEIVER_PRIORITY, nullptr);
    xTaskCreate(control_task, "control", CONTROL_STACK_BYTES, nullptr, CONTROL_PRIORITY, nullptr);
    xTaskCreate(forwarder_task, "udp_ctrl", FORWARDER_STACK_BYTES, nullptr, FORWARDER_PRIORITY, nullptr);

    hw_test::RecordCounters  previous {};
    hw_test::ForwardCounters previous_forward {};
    std::uint32_t            previous_cs_edges = 0U;
    std::uint32_t            seconds = 0U;
    bool                     holding = false;
    std::uint32_t            held_start = 0U;
    std::uint32_t            hold_tests = 0U;
    std::uint32_t            hold_failures = 0U;

    while (true) {
        vTaskDelay(pdMS_TO_TICKS(REPORT_PERIOD_MS));
        seconds++;

        const hw_test::RecordCounters   records = receiver.counters();
        const hw_test::ControlCounters& link = control.counters();
        const hw_test::ForwardCounters  forward = forwarder.counters();

        const std::uint32_t rate = records.received - previous.received;
        const std::uint64_t bits = (records.bytes - previous.bytes) * 8U;
        const std::uint32_t cs_edges = receiver.cs_edges();

        std::printf(
            "[%5us] CS %5u/s | %4u rec/s %2u.%02u Mbps | ok %u len %u hdr %u crc %u seq %u pat %u | behind %u | READY hold %u/%u "
            "ok | control ok %u timeout %u bad %u | capture %s epoch %u starts %u restarts %u refused %u\n",
            (unsigned) seconds,
            (unsigned) (cs_edges - previous_cs_edges),
            (unsigned) rate,
            (unsigned) (bits / 1000000U),
            (unsigned) (bits / 10000U % 100U),
            (unsigned) records.valid,
            (unsigned) records.bad_length,
            (unsigned) records.bad_header,
            (unsigned) records.bad_crc,
            (unsigned) records.sequence_gaps,
            (unsigned) records.bad_pattern,
            (unsigned) receiver.ready_low_events(),
            (unsigned) (hold_tests - hold_failures),
            (unsigned) hold_tests,
            (unsigned) link.replies,
            (unsigned) link.timeouts,
            (unsigned) link.bad_frames,
            link.capturing ? "on" : "off",
            (unsigned) link.capture_epoch,
            (unsigned) link.starts,
            (unsigned) link.restarts,
            (unsigned) link.refused);

        if (forwarder.streaming() || forward.forwarded != previous_forward.forwarded) {
            const std::uint64_t udp_bits = (forward.forwarded_bytes - previous_forward.forwarded_bytes) * 8U;

            std::printf("        UDP %4u rec/s %2u.%02u Mbps | sent %u retry %u drop %u\n",
                        (unsigned) (forward.forwarded - previous_forward.forwarded),
                        (unsigned) (udp_bits / 1000000U),
                        (unsigned) (udp_bits / 10000U % 100U),
                        (unsigned) forward.forwarded,
                        (unsigned) forward.retries,
                        (unsigned) forward.dropped);
        }

        if (seconds % WIFI_REPORT_PERIOD_S == 1U) wifi.print_state();

        // CS toggles but no record completes: show what the slave latched.
        if (rate == 0U && cs_edges != previous_cs_edges) receiver.print_slave_state();

        previous = records;
        previous_forward = forward;
        previous_cs_edges = cs_edges;

        // READY line test: hold READY low for one report period every ten. The
        // AG32 checks READY before each record, so at most the one record already
        // started may still arrive. Skipped while a PC streams, so the stall does
        // not count against the Wi-Fi throughput.
        if (!holding && seconds % READY_TEST_PERIOD_S == 0U && !forwarder.streaming()) {
            receiver.hold_ready(true);
            held_start = receiver.counters().received;
            holding = true;
        } else if (holding) {
            const std::uint32_t arrived = receiver.counters().received - held_start;

            receiver.hold_ready(false);
            holding = false;
            hold_tests++;

            if (arrived > MAX_RECORDS_WHILE_HELD) hold_failures++;

            std::printf("READY hold: %u records arrived while READY was low (at most %u allowed)\n",
                        (unsigned) arrived,
                        (unsigned) MAX_RECORDS_WHILE_HELD);
        }
    }
}

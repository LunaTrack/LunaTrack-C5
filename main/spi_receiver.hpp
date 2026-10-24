#pragma once

#include <atomic>
#include <cstdint>

#include "record_check.hpp"

struct netbuf;

namespace hw_test {

class UdpForwarder;

// SPI2 half-duplex QIO slave in segment mode. The AG32 writes each record with
// one WRDMA (0xA3) transaction and closes it with WR_DONE (0x07), which
// completes the posted receive buffer. READY goes high only while at least two
// receive buffers are posted, as the transport contract requires. The driver's
// receive callback updates READY in the SPI interrupt, so a slow receiver task
// cannot leave it high.
//
// Every receive buffer is the payload of a lwIP netbuf (stage 6). While a PC
// streams, a completed record goes to the UdpForwarder as it is, with no copy,
// and a fresh netbuf takes its place; otherwise the record is checked here as
// in stage 5 and its netbuf is posted again.
class SpiReceiver {
public:
    // Configures READY (low), the SPI2 slave and posts every receive buffer.
    void start(UdpForwarder& forwarder);

    // Receiver task body: waits for records, forwards or checks them and posts
    // the buffers again.
    [[noreturn]] void run();

    const RecordCounters& counters() const {
        return this->checker.counters();
    }

    // Times a completed record left fewer than two buffers with the driver, so
    // the receive callback dropped READY: the receiver task fell behind.
    std::uint32_t ready_low_events() const;

    // READY line test: while held, READY stays low even with buffers posted, so
    // the AG32 must stop starting records.
    void hold_ready(bool held);

    // CS falling edges seen by a GPIO interrupt on the CS pin, independent of the
    // SPI peripheral: one per WRDMA and one per WR_DONE when the AG32 is sending.
    std::uint32_t cs_edges() const;

    // Prints the slave's latched view of the last transaction (command, address,
    // received bit count) and its raw interrupt flags, to diagnose transactions
    // that toggle CS but never complete a record.
    void print_slave_state() const;

private:
    void post(std::uint32_t buffer_index);

    RecordChecker checker {};
    UdpForwarder* forwarder = nullptr;
};

} // namespace hw_test

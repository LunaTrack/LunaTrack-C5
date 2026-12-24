#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

struct netbuf;

namespace c5 {

// Receives each completed record from SpiReceiver::run(). The record is the
// payload of a netbuf from netbuf_alloc(), still at its full buffer size, with
// length bytes received; netbuf_alloc() left room in front for the UDP, IP and
// link headers, so the record can go to lwIP as it is (UdpForwarder).
class RecordSink {
public:
    // Returns true when the sink took the netbuf (it deletes it, possibly after
    // trimming and sending it) and the receiver posts a fresh one, or false to
    // have the same buffer posted again. Receiver task only.
    virtual bool on_record(netbuf* record, std::size_t length) = 0;

protected:
    ~RecordSink() = default;
};

// SPI2 half-duplex QIO slave in segment mode. The AG32 writes each record with
// one WRDMA (0xA3) transaction and closes it with WR_DONE (0x07), which
// completes the posted receive buffer. READY goes high only while at least two
// receive buffers are posted, as the transport contract requires. The driver's
// receive callback updates READY in the SPI interrupt, so a slow receiver task
// cannot leave it high.
//
// Every receive buffer is the payload of a lwIP netbuf, so a record can be sent
// on to the PC without a copy.
class SpiReceiver {
public:
    // Configures READY (low), the SPI2 slave and posts every receive buffer.
    // count_cs_edges adds a GPIO interrupt on CS for cs_edges(), a bring-up
    // diagnostic that costs two interrupts per record; it installs the GPIO ISR
    // service.
    void start(RecordSink& sink, bool count_cs_edges = false);

    // Receiver task body: waits for records, hands them to the sink and posts
    // the buffers again.
    [[noreturn]] void run();

    // Times a completed record left fewer than two buffers with the driver, so
    // the receive callback dropped READY: the receiver task fell behind.
    std::uint32_t ready_low_events() const;

    // Records dropped before they reached the sink, because the heap had no room
    // for a buffer to replace theirs.
    std::uint32_t unbuffered_records() const;

    // While held, READY stays low even with buffers posted, so the AG32 stops
    // starting records.
    void hold_ready(bool held);

    // CS falling edges seen by a GPIO interrupt on the CS pin, independent of the
    // SPI peripheral: one per WRDMA and one per WR_DONE when the AG32 is sending.
    // Stays 0 unless start() was asked to count them.
    std::uint32_t cs_edges() const;

    // Prints the slave's latched view of the last transaction (command, address,
    // received bit count) and its raw interrupt flags, to diagnose transactions
    // that toggle CS but never complete a record.
    void print_slave_state() const;

private:
    void post(std::uint32_t buffer_index);

    RecordSink*                sink = nullptr;
    std::atomic<std::uint32_t> unbuffered { 0U };
};

} // namespace c5

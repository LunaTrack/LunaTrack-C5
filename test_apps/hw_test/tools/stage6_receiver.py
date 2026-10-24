#!/usr/bin/env python3
"""Stage 6 PC receiver for the facial_v2 C5 hw-test firmware.

Finds the C5 by its control v2 DISCOVERY broadcast (UDP port 47530), or takes
its address from --c5, asks it for the AG32 records with the hw-test STREAM
request (port 47531) and checks every record: length, header, CRC-32,
per-stream sequence within an epoch and, unless --no-pattern, the hw-test
payload pattern (payload byte i = i + sequence, modulo 256). Prints a report
every second. Python standard library only.

    python test_apps/hw_test/tools/stage6_receiver.py [--c5 ADDRESS] [--seconds N] [--no-pattern]

The record layout is facial_v2_hdl protocol/v2/DATA_RECORD.md; the STREAM
request is described in test_apps/hw_test/main/stream_server.hpp.
"""

import argparse
import socket
import struct
import sys
import time
import zlib

DISCOVERY_PORT = 47530
CONTROL_PORT = 47531

RECORD_HEADER_BYTES = 18
RECORD_PAYLOAD_BYTES = 1400
RECORD_BYTES = RECORD_HEADER_BYTES + RECORD_PAYLOAD_BYTES
RECORD_METADATA_BYTES = 14
RECORD_MAGIC = 0xC532
RECORD_VERSION = 2
RECORD_STREAMS = 3

CONTROL_MAGIC = 0xC543
TYPE_DISCOVERY = 0x20

STREAM_REQUEST_PERIOD_S = 1.0
RECEIVE_BUFFER_BYTES = 8 * 1024 * 1024

# magic, version, stream, epoch, flags, sequence, payload bytes, CRC
HEADER = struct.Struct("<HBBHHIHI")


def stream_request(command, data_port):
    return b"FV2T" + struct.pack("<BH", command, data_port)


def discover(timeout_s):
    """Waits for a DISCOVERY broadcast and returns (address, name)."""
    listener = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    listener.bind(("", DISCOVERY_PORT))
    listener.settimeout(0.5)

    deadline = time.monotonic() + timeout_s

    try:
        while time.monotonic() < deadline:
            try:
                datagram, (address, _) = listener.recvfrom(2048)
            except socket.timeout:
                continue

            if len(datagram) < 12 + 26:
                continue

            magic, version, kind = struct.unpack_from("<HBB", datagram)
            body_bytes = struct.unpack_from("<H", datagram, 10)[0]

            if magic != CONTROL_MAGIC or version != 2 or kind != TYPE_DISCOVERY or len(datagram) != 12 + body_bytes:
                continue

            body = datagram[12:]
            name = body[26 : 26 + body[25]].decode("utf-8", "replace")
            print(f"DISCOVERY from {address}: device {body[:8].hex()}, name '{name}'")
            return address, name
    finally:
        listener.close()

    return None, None


class Checker:
    def __init__(self, check_pattern):
        self.check_pattern = check_pattern
        self.patterns = [bytes((index + offset) & 0xFF for index in range(RECORD_PAYLOAD_BYTES)) for offset in range(256)]

        self.received = 0
        self.valid = 0
        self.bytes = 0
        self.bad_length = 0
        self.bad_header = 0
        self.bad_crc = 0
        self.bad_pattern = 0
        self.lost = 0
        self.out_of_order = 0
        self.epochs = 0

        self.epoch = None
        self.next_sequence = [None] * RECORD_STREAMS
        self.reports = 0

    def check(self, record):
        self.received += 1
        self.bytes += len(record)

        if len(record) != RECORD_BYTES:
            self.bad_length += 1
            self.report_failure("length", f"{len(record)} bytes")
            return

        magic, version, stream, epoch, flags, sequence, payload_bytes, crc = HEADER.unpack_from(record)

        if (
            magic != RECORD_MAGIC
            or version != RECORD_VERSION
            or stream >= RECORD_STREAMS
            or flags != 0
            or payload_bytes != RECORD_PAYLOAD_BYTES
        ):
            self.bad_header += 1
            self.report_failure("header", bytes(record[:RECORD_HEADER_BYTES]).hex(" "))
            return

        # A new epoch restarts every stream's sequence.
        if epoch != self.epoch:
            self.epoch = epoch
            self.epochs += 1
            self.next_sequence = [None] * RECORD_STREAMS

        expected = self.next_sequence[stream]

        if expected is not None and sequence != expected:
            missing = (sequence - expected) & 0xFFFFFFFF

            # A small backward step is a duplicate or reordered datagram; a
            # forward step counts the records lost in between.
            if missing >= 0x80000000:
                self.out_of_order += 1
            else:
                self.lost += missing

        if expected is None or ((sequence - expected) & 0xFFFFFFFF) < 0x80000000:
            self.next_sequence[stream] = (sequence + 1) & 0xFFFFFFFF

        payload = record[RECORD_HEADER_BYTES:]

        if zlib.crc32(payload, zlib.crc32(record[:RECORD_METADATA_BYTES])) != crc:
            self.bad_crc += 1
            self.report_failure("CRC", f"stream {stream} sequence {sequence}")
            return

        if self.check_pattern and payload != self.patterns[sequence & 0xFF]:
            self.bad_pattern += 1
            self.report_failure("pattern", f"stream {stream} sequence {sequence}")
            return

        self.valid += 1

    def report_failure(self, kind, detail):
        # The first failures are printed in full; later only counted.
        if self.reports < 10:
            self.reports += 1
            print(f"  bad {kind}: {detail}")


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--c5", help="C5 address; without it, wait for its DISCOVERY broadcast")
    parser.add_argument("--data-port", type=int, default=0, help="local UDP port for the records (default: any)")
    parser.add_argument("--seconds", type=float, default=0, help="stop after this many seconds (default: run until Ctrl+C)")
    parser.add_argument("--no-pattern", action="store_true", help="skip the hw-test payload pattern check (camera data)")
    parser.add_argument("--discovery-timeout", type=float, default=30, help="seconds to wait for DISCOVERY")
    arguments = parser.parse_args()

    c5_address = arguments.c5

    if c5_address is None:
        print(f"waiting for a C5 DISCOVERY on UDP port {DISCOVERY_PORT}...")
        c5_address, _ = discover(arguments.discovery_timeout)

        if c5_address is None:
            print("no DISCOVERY received; check the Wi-Fi link and the firewall, or pass --c5 ADDRESS")
            return 1

    data = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    data.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, RECEIVE_BUFFER_BYTES)
    data.bind(("", arguments.data_port))
    data.settimeout(0.1)

    data_port = data.getsockname()[1]
    receive_buffer = data.getsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF)
    print(f"receiving records on UDP port {data_port} (socket buffer {receive_buffer // 1024} KiB) from {c5_address}")

    checker = Checker(not arguments.no_pattern)
    buffer = bytearray(2048)
    view = memoryview(buffer)

    start = time.monotonic()
    next_request = start
    next_report = start + 1.0
    previous_received = 0
    previous_bytes = 0
    previous_lost = 0

    try:
        while arguments.seconds <= 0 or time.monotonic() - start < arguments.seconds:
            now = time.monotonic()

            if now >= next_request:
                data.sendto(stream_request(1, data_port), (c5_address, CONTROL_PORT))
                next_request = now + STREAM_REQUEST_PERIOD_S

            if now >= next_report:
                rate = checker.received - previous_received
                megabits = (checker.bytes - previous_bytes) * 8 / 1e6
                lost = checker.lost - previous_lost

                print(
                    f"[{now - start:6.0f}s] {rate:5d} rec/s {megabits:6.2f} Mbps | ok {checker.valid} lost {checker.lost} "
                    f"(+{lost}) order {checker.out_of_order} len {checker.bad_length} hdr {checker.bad_header} "
                    f"crc {checker.bad_crc} pat {checker.bad_pattern} | epochs {checker.epochs}"
                )

                previous_received = checker.received
                previous_bytes = checker.bytes
                previous_lost = checker.lost
                next_report += 1.0

            try:
                length, (address, _) = data.recvfrom_into(buffer)
            except socket.timeout:
                continue
            except ConnectionResetError:
                # Windows reports an ICMP port unreachable for an earlier send this way.
                continue

            if address == c5_address:
                checker.check(view[:length])
    except KeyboardInterrupt:
        pass
    finally:
        data.sendto(stream_request(0, data_port), (c5_address, CONTROL_PORT))
        data.close()

    elapsed = time.monotonic() - start
    print(
        f"total: {checker.received} records in {elapsed:.1f} s, {checker.bytes * 8 / elapsed / 1e6:.2f} Mbps average | "
        f"ok {checker.valid} lost {checker.lost} order {checker.out_of_order} len {checker.bad_length} "
        f"hdr {checker.bad_header} crc {checker.bad_crc} pat {checker.bad_pattern}"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())

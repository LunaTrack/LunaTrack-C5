#!/usr/bin/env python3
"""Bench client for the AG32 camera parameters through the C5 hw-test.

Sends one hw-test configure request (FV2T command 3) to the C5 control port; the
C5 forwards its payload to the AG32 as a UART CONFIGURE_CAPTURE request and returns
the reply (test_apps/hw_test/main/stream_server.hpp). Parameters and entry
encoding: facial_v2_hdl protocol/v2/CONFIG_PARAMS.md.

Examples:
    python configure.py 192.168.1.50 get 0xff:0           # every parameter of camera 0
    python configure.py 192.168.1.50 set flip_x:2=1 led_duty:2=200
    python configure.py 192.168.1.50 set aec_enable:1=0 exposure_us:1=8000
    python configure.py 192.168.1.50 reset
"""

import argparse
import socket
import struct
import sys

CONTROL_PORT = 47531
OPS = {"get": 0, "set": 1, "save": 2, "reset": 3}
PARAMS = {
    "xclk_khz": 0x01, "led_pwm_hz": 0x02, "led_policy": 0x03, "led_duty": 0x10, "flip_x": 0x11,
    "flip_y": 0x12, "roi_scale": 0x13, "roi_x": 0x14, "roi_y": 0x15, "aec_enable": 0x16,
    "aec_target": 0x17, "exposure_us": 0x18, "gain": 0x19, "brightness": 0x1A, "contrast": 0x1B,
    "sharpness": 0x1C, "denoise": 0x1D, "anti_banding": 0x1E, "vblank_rows": 0x1F,
    "hblank_pixels": 0x20, "test_pattern": 0x21, "raw_reg": 0x30, "actual_exposure_us": 0x40,
    "actual_gain": 0x41, "chip_id": 0x42,
}
NAMES = {number: name for name, number in PARAMS.items()}
REASONS = {5: "UNSUPPORTED", 6: "BUSY", 7: "FAILED", 9: "INVALID_STATE", 10: "INVALID_PARAM"}


def parse_entry(text):
    """name_or_number:target[=value]; target 'g' is global (0xFF)."""
    key, _, value = text.partition("=")
    name, _, target = key.partition(":")
    param = PARAMS[name] if name in PARAMS else int(name, 0)
    target_number = 0xFF if target in ("", "g") else int(target, 0)
    return struct.pack("<BBi", param, target_number, int(value, 0) if value else 0)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("c5", help="C5 address")
    parser.add_argument("op", choices=OPS)
    parser.add_argument("entries", nargs="*", help="name:target[=value], target 0-2 or g")
    parser.add_argument("--timeout", type=float, default=3.0)
    args = parser.parse_args()

    entries = [parse_entry(entry) for entry in args.entries]
    payload = bytes([OPS[args.op], len(entries)]) + b"".join(entries)

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.settimeout(args.timeout)
    sock.sendto(b"FV2T\x03" + payload, (args.c5, CONTROL_PORT))
    try:
        reply, _ = sock.recvfrom(512)
    except socket.timeout:
        sys.exit("no answer from the C5")

    if len(reply) < 7 or reply[:5] != b"FV2T\x83":
        sys.exit(f"unexpected answer: {reply.hex()}")
    if reply[5] != 0:
        sys.exit("the AG32 did not answer")

    kind, body = reply[6], reply[7:]
    if kind == 0x81:
        reason = REASONS.get(body[1], body[1]) if len(body) > 1 else "?"
        detail = body[2] if len(body) > 2 else 0xFF
        sys.exit(f"NACK {reason}, entry {detail if detail != 0xFF else '-'}")
    if kind != 0x80 or len(body) < 3:
        sys.exit(f"unexpected reply type 0x{kind:02X}: {body.hex()}")

    count = body[2]
    print(f"ACK op {body[1]}, {count} entries")
    for index in range(count):
        param, target, value = struct.unpack_from("<BBi", body, 3 + 6 * index)
        target_text = "g" if target == 0xFF else str(target)
        print(f"  {NAMES.get(param, hex(param)):>20}:{target_text} = {value}")


if __name__ == "__main__":
    main()

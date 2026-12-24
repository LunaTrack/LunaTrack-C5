#!/usr/bin/env python3
"""Bench client for the LunaTrack PC-to-C5 control protocol v2.

Plays the PC side of hdl repo protocol/v2 (CONTROL_UDP.md, CONFIG_PARAMS.md,
DATA_RECORD.md) so the C5 production firmware can be tested before the real PC
application speaks v2. Needs Python 3 and the `cryptography` package.

The device key is read from the FV2_DEVICE_KEY environment variable or from
--key-file and is never printed or stored. Sessions (not keys) are kept in
.fv2ctl_sessions.json next to this script, so later commands connect in session
mode without the key.

Examples:
    python fv2ctl.py --selftest                         # offline, against the golden vectors
    python fv2ctl.py discover --seconds 3
    python fv2ctl.py pair --c5 192.168.1.50             # key mode, stores the session
    python fv2ctl.py info
    python fv2ctl.py status
    python fv2ctl.py capture get 0xff:0                 # every parameter of camera 0
    python fv2ctl.py capture set aec_enable:2=0 exposure_us:2=8000 gain:2=32
    python fv2ctl.py capture save                       # every capture parameter
    python fv2ctl.py capture save 0xff:2 roi_x:1        # camera 2, and the window of camera 1
    python fv2ctl.py device set data_encryption=0 confirm
    python fv2ctl.py device set device_name=bench-c5
    python fv2ctl.py start
    python fv2ctl.py stream --seconds 10 --encrypt
    python fv2ctl.py logs --seconds 30
    python fv2ctl.py revoke others
    python fv2ctl.py action reboot-ag32
    python fv2ctl.py disconnect                         # frees the device at once
    python fv2ctl.py --c5 192.168.1.50 --takeover status  # take the device over from another PC
"""

import argparse
import hashlib
import hmac
import json
import os
import select
import socket
import struct
import sys
import time
import zlib
from collections import namedtuple
from pathlib import Path

from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes

# --- Protocol constants (CONTROL_UDP.md) ---------------------------------------------------------

MAGIC = 0xC543
VERSION = 2
HEADER_BYTES = 12
TRAILER_BYTES = 16
MAX_BODY_BYTES = 256
DISCOVERY_PORT = 47530
CONTROL_PORT = 47531
FALLBACK_DATA_PORT = 47533  # announced when the command does not receive data; must be nonzero

FLAG_RESPONSE = 0x01
FLAG_NACK = 0x02
FLAG_MODE = 0x04  # session mode
FLAG_ENCRYPT_DATA = 0x08
FLAG_TAKEOVER = 0x10  # HANDSHAKE only: end another PC's connection instead of being rejected IN_USE
FLAGS_VALID_MASK = 0x1F

T_STATUS, T_CONFIGURE_CAPTURE, T_START_CAPTURE, T_STOP_CAPTURE, T_RESTART_CAPTURE = 0x02, 0x03, 0x04, 0x05, 0x06
T_CONFIGURE_DEVICE, T_DEVICE_INFO, T_DEVICE_ACTION, T_UPDATE_BEGIN, T_UPDATE_STATUS = 0x07, 0x08, 0x09, 0x0A, 0x0B
T_LOG_READ = 0x0C
T_DISCONNECT = 0x0D
T_DISCOVERY, T_HANDSHAKE, T_PING, T_PROBE = 0x20, 0x21, 0x22, 0x23
T_ACK, T_NACK, T_EPOCH_STARTED, T_LOG, T_EVENT, T_LOG_DATA = 0x80, 0x81, 0x82, 0x83, 0x84, 0x85
TYPE_NAMES = {
    T_STATUS: "STATUS", T_CONFIGURE_CAPTURE: "CONFIGURE_CAPTURE", T_START_CAPTURE: "START_CAPTURE",
    T_STOP_CAPTURE: "STOP_CAPTURE", T_RESTART_CAPTURE: "RESTART_CAPTURE", T_CONFIGURE_DEVICE: "CONFIGURE_DEVICE",
    T_DEVICE_INFO: "DEVICE_INFO", T_DEVICE_ACTION: "DEVICE_ACTION", T_UPDATE_BEGIN: "UPDATE_BEGIN",
    T_UPDATE_STATUS: "UPDATE_STATUS", T_LOG_READ: "LOG_READ", T_DISCOVERY: "DISCOVERY", T_HANDSHAKE: "HANDSHAKE", T_PING: "PING",
    T_PROBE: "PROBE", T_ACK: "ACK", T_NACK: "NACK", T_EPOCH_STARTED: "EPOCH_STARTED", T_LOG: "LOG", T_EVENT: "EVENT",
    T_LOG_DATA: "LOG_DATA", T_DISCONNECT: "DISCONNECT",
}
LOG_PART_MORE = 0x80
LOG_PART_INDEX = 0x7F

# Stored logs (hdl repo docs/DIAGNOSTIC_LOGS.md): areas, the log chunk of
# LOG_READ and LOG_DATA, and the record kinds of the stream.
LOG_AREAS = {"faults": 0, "recording": 1, "previous": 2, "current": 3}
LOG_AREA_NAMES = {number: name for name, number in LOG_AREAS.items()}
A_LOG_DELIVERED = 7
LOG_CHUNK_END = 0x01
LOG_CHUNK_HEADER = struct.Struct("<BBIII")  # area, flags, generation, offset, total
RECORD_LINE = 1
RECORD_NAMES = {1: "LINE", 2: "BOOT", 3: "FAULT", 4: "GAP"}
NO_TRAILER_TYPES = (T_DISCOVERY, T_PROBE)

OP_GET, OP_SET, OP_SAVE, OP_RESET = 0, 1, 2, 3
OPS = {"get": OP_GET, "set": OP_SET, "save": OP_SAVE, "reset": OP_RESET}
TARGET_GLOBAL = 0xFF
TARGET_STRING = 0xFE
PARAM_WILDCARD = 0xFF
PARAM_CONFIRM = 0x7F
CONFIRM_VALUE = 0x4D524643  # "CFRM" as a little-endian u32

A_REBOOT, A_REBOOT_AG32, A_ENTER_SETUP, A_FACTORY_RESET, A_LIST_SESSIONS, A_REVOKE_SESSION = 1, 2, 3, 4, 5, 6
ACTIONS = {"reboot": A_REBOOT, "reboot-ag32": A_REBOOT_AG32, "enter-setup": A_ENTER_SETUP,
           "factory-reset": A_FACTORY_RESET, "record-next-boot": 8, "cancel-recording": 8, "clear-logs": 9,
           "test-panic": 10, "test-watchdog": 10}

REASONS = {
    0: "OK", 1: "BAD_PROOF", 2: "UNKNOWN_SESSION", 3: "STALE_NONCE", 4: "WRONG_DEVICE", 5: "UNSUPPORTED",
    6: "BUSY", 7: "FAILED", 8: "TIMEOUT", 9: "INVALID_STATE", 10: "INVALID_PARAM", 11: "DENIED",
    12: "UPDATE_ACTIVE", 13: "IN_USE",
}
# Why the C5 ends a connection (EVENT 8, CONNECTION_ENDING); only TAKEN_OVER names the other PC.
ENDING_REASONS = {1: "TAKEN_OVER", 2: "RESTART", 3: "REKEY", 4: "IDLE", 5: "REPLACED"}
CAPTURE_STATES = {0: "STOPPED", 1: "STARTING", 2: "RUNNING", 3: "STOPPING", 4: "FAULT"}
PHY_MODES = {0: "11a", 1: "HT20", 2: "HT40", 3: "VHT20", 4: "HE20", 5: "11b/g", 255: "other"}
LOG_SOURCES = {0: "C5", 1: "AG32"}
LOG_LEVELS = {0: "ERROR", 1: "WARN", 2: "INFO", 3: "DEBUG"}
FAULT_CODES = {0: "none", 1: "crash loop", 2: "Wi-Fi station failure", 3: "AG32 unreachable",
               4: "AG32 programming failed", 5: "camera fault", 6: "capture fault loop", 7: "no Wi-Fi credentials",
               8: "panic", 9: "watchdog reset", 10: "brownout"}
LOG_FLAGS = ("recording armed for the next boot", "this boot is being recorded", "a recording of an earlier boot is stored",
             "recording area full", "recording area being erased")

LABEL_SESSION_KEY = b"FV2SK"
LABEL_CONN_KEY = b"FV2CK"
LABEL_DATA_KEY = b"FV2DK"
LABEL_HANDSHAKE = b"FV2HS"
LABEL_MESSAGE = b"FV2MS"

RETRANSMIT_WAITS_MS = (100, 200, 400, 800, 1600)  # five transmissions per request
PING_INTERVAL_S = 1.0
PINGS_LOST_LIMIT = 3
HANDSHAKE_TXID = 1
# The ACK is the only answer to DISCONNECT; a retransmission after the end is dropped, so it is sent once.
DISCONNECT_WAIT_S = 0.3

# --- Parameter tables (CONFIG_PARAMS.md) ---------------------------------------------------------

CAPTURE_PARAMS = {
    "xclk_khz": 0x01, "led_pwm_hz": 0x02, "led_policy": 0x03, "turbo_enable": 0x04, "led_duty": 0x10,
    "flip_x": 0x11, "flip_y": 0x12, "roi_scale": 0x13, "roi_x": 0x14, "roi_y": 0x15, "aec_enable": 0x16,
    "aec_target": 0x17, "exposure_us": 0x18, "gain": 0x19, "brightness": 0x1A, "contrast": 0x1B,
    "sharpness": 0x1C, "denoise": 0x1D, "anti_banding": 0x1E, "vblank_rows": 0x1F,
    "hblank_pixels": 0x20, "test_pattern": 0x21, "fps_target": 0x22, "fps_unlock": 0x23, "raw_reg": 0x30,
    "actual_exposure_us": 0x40, "actual_gain": 0x41, "chip_id": 0x42, "frame_rate": 0x43,
    "frame_rate_max": 0x44, "readout_mode": 0x45,
}
DEVICE_PARAMS = {
    "data_encryption": 0x01, "log_forward": 0x02, "log_level_c5": 0x03, "log_level_ag32": 0x04,
    "discovery_enable": 0x05, "wifi_tx_power": 0x06, "wifi_band": 0x07, "status_led_brightness": 0x08,
    "status_led_capture_off": 0x09, "debug_enable": 0x0A, "device_name": 0x20,
}
DEVICE_NAME_PARAM = DEVICE_PARAMS["device_name"]
DOMAINS = {
    "capture": (T_CONFIGURE_CAPTURE, CAPTURE_PARAMS),
    "device": (T_CONFIGURE_DEVICE, DEVICE_PARAMS),
}

# --- Data record constants (DATA_RECORD.md) ------------------------------------------------------

RECORD_MAGIC = 0xC532
RECORD_VERSION = 2
RECORD_HEADER_BYTES = 18
RECORD_PAYLOAD_BYTES = 1400
RECORD_BYTES = RECORD_HEADER_BYTES + RECORD_PAYLOAD_BYTES
RECORD_PLAIN_HEADER_BYTES = 14  # bytes 0-13 stay plaintext; the CRC and payload are encrypted
RECORD_FLAG_ENCRYPTED = 0x0001
RECV_BUFFER_BYTES = 4 * 1024 * 1024
# Baseline, restart, AG32 programming and the self-test take well under this.
UPDATE_OUTCOME_TIMEOUT_S = 180

# --- Local files ---------------------------------------------------------------------------------

SCRIPT_DIR = Path(__file__).resolve().parent
SESSIONS_PATH = SCRIPT_DIR / ".fv2ctl_sessions.json"
# The golden vectors live in the hdl repo's protocol/v2. Its location is named by the environment
# variable FV2_PROTOCOL_DIR (or --vectors), so no layout of the two checkouts is assumed.
PROTOCOL_DIR_VARIABLE = "FV2_PROTOCOL_DIR"
CONTROL_VECTORS_NAME = "control_golden_vectors.json"
RECORD_VECTORS_NAME = "golden_vectors.json"


class Fv2Error(Exception):
    """Base class for errors reported to the user without a traceback."""


class NackError(Fv2Error):
    pass


class RequestTimeout(Fv2Error):
    pass


class HandshakeRejected(Fv2Error):
    pass


class LinkLost(Fv2Error):
    pass


# --- Wire encoding -------------------------------------------------------------------------------

Packet = namedtuple("Packet", "type flags attempt txid body header trailer")
Discovery = namedtuple("Discovery", "device_id c5_nonce active name addr")


def encode_str(text):
    raw = text.encode("utf-8")
    if len(raw) > 255:
        raise Fv2Error("string too long")
    return bytes([len(raw)]) + raw


def read_str(buf, offset):
    """Returns (text, next offset) of the length-prefixed string at `offset`."""
    if offset >= len(buf) or offset + 1 + buf[offset] > len(buf):
        raise Fv2Error("truncated string in body")
    end = offset + 1 + buf[offset]
    return buf[offset + 1:end].decode("utf-8", errors="replace"), end


def hmac_sha256(key, *parts):
    return hmac.new(key, b"".join(parts), hashlib.sha256).digest()


ZERO_TRAILER = "zero"  # a rejected HANDSHAKE response is unauthenticated


def build_packet(ptype, flags, attempt, txid, body, auth=None):
    """auth: None (no trailer), ZERO_TRAILER, or (key, label) for an HMAC trailer."""
    if len(body) > MAX_BODY_BYTES:
        raise Fv2Error(f"body of {len(body)} bytes exceeds the {MAX_BODY_BYTES} byte limit")
    header = struct.pack("<HBBBBIH", MAGIC, VERSION, ptype, flags, attempt, txid, len(body))
    if auth is None:
        return header + body
    if auth == ZERO_TRAILER:
        return header + body + bytes(TRAILER_BYTES)
    key, label = auth
    return header + body + hmac_sha256(key, label, header, body)[:TRAILER_BYTES]


def parse_datagram(data):
    """Applies the framing checks of CONTROL_UDP.md Validation 1-3; returns a Packet or None."""
    if len(data) < HEADER_BYTES:
        return None
    magic, version, ptype, flags, attempt, txid, body_len = struct.unpack_from("<HBBBBIH", data, 0)
    if magic != MAGIC or version != VERSION or attempt == 0 or flags & ~FLAGS_VALID_MASK:
        return None
    if body_len > MAX_BODY_BYTES:
        return None
    trailer_len = 0 if ptype in NO_TRAILER_TYPES else TRAILER_BYTES
    if len(data) != HEADER_BYTES + body_len + trailer_len:
        return None
    body_end = HEADER_BYTES + body_len
    return Packet(ptype, flags, attempt, txid, bytes(data[HEADER_BYTES:body_end]), bytes(data[:HEADER_BYTES]),
                  bytes(data[body_end:]) if trailer_len else None)


def verify_packet(packet, key, label=LABEL_MESSAGE):
    if packet.trailer is None:
        return False
    expected = hmac_sha256(key, label, packet.header, packet.body)[:TRAILER_BYTES]
    return hmac.compare_digest(expected, packet.trailer)


def parse_discovery(packet, addr):
    if packet.type != T_DISCOVERY or packet.flags != 0 or len(packet.body) < 26:
        return None
    try:
        name, end = read_str(packet.body, 25)
    except Fv2Error:
        return None
    if end != len(packet.body):
        return None
    return Discovery(packet.body[:8], packet.body[8:24], packet.body[24], name, addr)


# --- Keys ----------------------------------------------------------------------------------------

def derive_session_key(key, device_id, session_id):
    return hmac_sha256(key, LABEL_SESSION_KEY, device_id, session_id)


def derive_conn_key(session_key, c5_nonce, pc_nonce):
    return hmac_sha256(session_key, LABEL_CONN_KEY, c5_nonce, pc_nonce)


def derive_data_key(conn_key):
    return hmac_sha256(conn_key, LABEL_DATA_KEY)[:16]


# --- Data records --------------------------------------------------------------------------------

def counter_block(stream, epoch, sequence):
    """Initial AES-CTR counter block; the big-endian block index starts at 0 at record byte 14."""
    return struct.pack("<BHI5x", stream, epoch, sequence) + bytes(4)


def aes_ctr(data_key, stream, epoch, sequence, data):
    """CTR is symmetric, so this both encrypts and decrypts record bytes 14..1417."""
    cipher = Cipher(algorithms.AES(data_key), modes.CTR(counter_block(stream, epoch, sequence)))
    return cipher.encryptor().update(data)


RecordResult = namedtuple("RecordResult", "error stream epoch sequence payload")


def decode_record(data, data_key, encrypted):
    """Validates one record; error is None, 'format', 'flags' or 'crc'."""
    if len(data) != RECORD_BYTES:
        return RecordResult("format", 0, 0, 0, None)
    magic, version, stream, epoch, flags, sequence, payload_len = struct.unpack_from("<HBBHHIH", data, 0)
    if magic != RECORD_MAGIC or version != RECORD_VERSION or payload_len != RECORD_PAYLOAD_BYTES or stream > 2:
        return RecordResult("format", stream, epoch, sequence, None)
    # The record must match what this connection negotiated, and bits 1-15 are always zero.
    if flags & ~RECORD_FLAG_ENCRYPTED or bool(flags & RECORD_FLAG_ENCRYPTED) != encrypted:
        return RecordResult("flags", stream, epoch, sequence, None)
    tail = data[RECORD_PLAIN_HEADER_BYTES:]
    if encrypted:
        tail = aes_ctr(data_key, stream, epoch, sequence, tail)
    # The AG32 computed the CRC with every flag bit zero.
    header = data[:6] + b"\x00\x00" + data[8:RECORD_PLAIN_HEADER_BYTES]
    crc = zlib.crc32(tail[4:], zlib.crc32(header))
    if crc != int.from_bytes(tail[:4], "little"):
        return RecordResult("crc", stream, epoch, sequence, None)
    return RecordResult(None, stream, epoch, sequence, tail[4:])


# --- Session store -------------------------------------------------------------------------------

def load_sessions():
    try:
        return json.loads(SESSIONS_PATH.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return {}


def save_sessions(sessions):
    SESSIONS_PATH.write_text(json.dumps(sessions, indent=2) + "\n", encoding="utf-8")


def load_device_key(args):
    """The key comes from the environment or a file; it is never echoed or stored."""
    text = None
    if args.key_file:
        try:
            text = Path(args.key_file).read_text(encoding="utf-8")
        except OSError as error:
            raise Fv2Error(f"cannot read key file: {error.strerror}")
    elif os.environ.get("FV2_DEVICE_KEY"):
        text = os.environ["FV2_DEVICE_KEY"]
    key = (text or "").strip()
    if not key:
        raise Fv2Error("device key needed: set FV2_DEVICE_KEY or pass --key-file")
    return key.encode("utf-8")


# --- Notification formatting ---------------------------------------------------------------------

def parse_log(body):
    """A LOG body: the line fields (source, level, dropped, uptime), the part byte and the raw text bytes."""
    conn_id, source, level, dropped, uptime_ms, part = struct.unpack_from("<IBBHIB", body, 0)
    length = body[13]
    if len(body) != 14 + length:
        raise Fv2Error("LOG length mismatch")
    return (source, level, dropped, uptime_ms), part, body[14:]


def format_log_line(fields, text, note=""):
    source, level, dropped, uptime_ms = fields
    return (f"LOG   {LOG_SOURCES.get(source, source):<4} {LOG_LEVELS.get(level, level):<5} "
            f"up={uptime_ms / 1000:.3f}s dropped={dropped}  {text.decode('utf-8', 'replace')}{note}")


def format_log(body):
    fields, part, text = parse_log(body)
    note = "" if part == 0 else f"  [part {part & LOG_PART_INDEX}{', more' if part & LOG_PART_MORE else ''}]"
    return format_log_line(fields, text, note)


def parse_log_records(stream):
    """Yields (kind, body) for each whole record of a record stream; a cut record at the end is left out."""
    offset = 0
    while offset + 4 <= len(stream):
        length, kind = struct.unpack_from("<HB", stream, offset)
        if length < 4 or offset + length > len(stream):
            return
        yield kind, stream[offset + 4:offset + length]
        offset += length


def format_log_record(kind, body):
    try:
        if kind == RECORD_LINE:
            uptime_ms, source, level, dropped = struct.unpack_from("<IBBH", body, 0)
            return format_log_line((source, level, dropped, uptime_ms), body[8:])
        if kind == 2:  # BOOT
            boot, reason, flags = struct.unpack_from("<IBB", body, 0)
            c5_version, offset = read_str(body, 8)
            ag32_version, offset = read_str(body, offset)
            device_id = body[offset:offset + 8].hex()
            recorded = ", recorded to flash" if flags & 1 else ""
            return (f"==    BOOT #{boot}, reset reason {reason}{recorded}, C5 {c5_version}"
                    f"{', AG32 ' + ag32_version if ag32_version else ''}, device {device_id}")
        if kind == 3:  # FAULT
            boot, uptime_ms, code, reason, pc, cause, value = struct.unpack_from("<IIBBxxIII", body, 0)
            version, _ = read_str(body, 24)
            panic = f", pc 0x{pc:08X} mcause 0x{cause:08X} mtval 0x{value:08X}" if pc or cause or value else ""
            return (f"==    FAULT {code} ({FAULT_CODES.get(code, '?')}) in boot #{boot} at {uptime_ms / 1000:.3f} s"
                    f"{panic}, C5 {version}")
        if kind == 4:  # GAP
            lines, lost = struct.unpack_from("<II", body, 0)
            return f"==    GAP: {lost} bytes{f', {lines} lines' if lines else ''} lost here"
    except (struct.error, Fv2Error):
        pass
    return f"==    {RECORD_NAMES.get(kind, kind)} {body.hex()}"


def read_log_area(conn, area):
    """Reads a stored log area with LOG_READ. Returns the generation and the stream as segments: the C5
    skips bytes its ring overwrote, and each skip starts a new segment at a record boundary."""
    generation, offset, segments = 0, 0, [bytearray()]
    while True:
        result = conn.result(T_LOG_READ, struct.pack("<BII", area, generation, offset))
        _, flags, generation, start, _total = LOG_CHUNK_HEADER.unpack_from(result, 0)
        data = result[LOG_CHUNK_HEADER.size:]
        if start != offset and segments[-1]:
            segments.append(bytearray())
        segments[-1] += data
        offset = start + len(data)
        if flags & LOG_CHUNK_END or not data:
            return generation, [bytes(segment) for segment in segments]


def print_full_boot_log(conn, area_name="current"):
    """Prints a stored log area (this boot from its first line by default), then lets the live LOG stream go on
    without repeating it."""
    held = []
    conn.on_notify = held.append
    generation, segments = read_log_area(conn, LOG_AREAS[area_name])
    printed = set()
    print(f"--- {area_name} log, generation {generation} ---")
    for index, segment in enumerate(segments):
        if index:
            print("==    the ring overwrote lines here")
        for kind, body in parse_log_records(segment):
            line = format_log_record(kind, body)
            printed.add(line)
            print(line)
    print("--- live ---", flush=True)

    # Lines logged since the connection came both ways.
    def show(line):
        if line not in printed:
            print(line, flush=True)

    for line in held:
        show(line)
    conn.on_notify = show


class PushCollector:
    """Collects the stored logs the C5 pushes with LOG_DATA after a handshake (hdl repo
    docs/DIAGNOSTIC_LOGS.md, "On connection"), by area and generation."""

    def __init__(self):
        self.areas = {}  # (area, generation) -> {"chunks": {offset: bytes}, "total": int}
        self.finished = []  # areas whose last chunk arrived, in order

    def add(self, body):
        """Takes one LOG_DATA body; returns a progress line for the first chunk of an area, else None."""
        area, flags, generation, offset, total = LOG_CHUNK_HEADER.unpack_from(body, 4)
        key = (area, generation)
        first = key not in self.areas
        entry = self.areas.setdefault(key, {"chunks": {}, "total": total})
        entry["chunks"][offset] = body[4 + LOG_CHUNK_HEADER.size:]
        entry["total"] = total
        if flags & LOG_CHUNK_END and key not in self.finished:
            self.finished.append(key)
        if first:
            return f"LOG_DATA  receiving {LOG_AREA_NAMES.get(area, area)} log, generation {generation}, {total} bytes"
        return None


def complete_pushed_area(conn, key, save_dir):
    """Joins a pushed area, fetches lost chunks with LOG_READ, prints it and, when it is saved,
    confirms it with LOG_DELIVERED so the C5 stops pushing it."""
    area, generation = key
    entry = conn.pushed.areas.pop(key)
    chunks, total = entry["chunks"], entry["total"]
    name = LOG_AREA_NAMES.get(area, str(area))
    stream, offset, fetched = bytearray(), 0, 0
    try:
        while offset < total:
            data = chunks.get(offset)
            if data is None:
                result = conn.result(T_LOG_READ, struct.pack("<BII", area, generation, offset))
                start = LOG_CHUNK_HEADER.unpack_from(result, 0)[3]
                data = result[LOG_CHUNK_HEADER.size:]
                fetched += 1
                if start != offset or not data:
                    break  # the C5 no longer holds these bytes
            stream += data
            offset += len(data)
    except (NackError, RequestTimeout) as error:
        print(f"LOG_DATA  {name} log, generation {generation}: incomplete ({error})", flush=True)
        return

    complete = offset >= total
    print(f"--- pushed {name} log, generation {generation}, {len(stream)} of {total} bytes"
          f"{f', {fetched} lost chunks read again' if fetched else ''} ---")
    lines = [format_log_record(kind, body) for kind, body in parse_log_records(bytes(stream))]
    for line in lines:
        print(line)

    if not save_dir:
        print("--- not confirmed: with --save DIR it is kept and the C5 stops pushing it ---", flush=True)
        return
    if not complete:
        print("--- not confirmed: incomplete ---", flush=True)
        return
    folder = Path(save_dir)
    folder.mkdir(parents=True, exist_ok=True)
    stem = folder / f"{conn.device_hex or 'c5'}-{name}-{generation}"
    stem.with_suffix(".bin").write_bytes(bytes(stream))
    stem.with_suffix(".txt").write_text("\n".join(lines) + "\n", encoding="utf-8")
    conn.result(T_DEVICE_ACTION, struct.pack("<BBI", A_LOG_DELIVERED, area, generation))
    print(f"--- saved as {stem}.bin and .txt, confirmed with LOG_DELIVERED ---", flush=True)


class LogJoiner:
    """Joins the parts of a long LOG line (protocol/v2/CONTROL_UDP.md); a gap shows the line as incomplete."""

    def __init__(self):
        self.fields = None
        self.text = b""
        self.next_part = 0

    def flush_incomplete(self):
        if self.fields is None:
            return []
        line = format_log_line(self.fields, self.text, "  [incomplete]")
        self.fields = None
        return [line]

    def add(self, body):
        """Returns the lines that are complete after this LOG."""
        fields, part, text = parse_log(body)
        index, more = part & LOG_PART_INDEX, bool(part & LOG_PART_MORE)
        out = []
        if index == 0 or index != self.next_part or fields != self.fields:
            out += self.flush_incomplete()
            if index != 0:
                return out  # the start of this line was lost
            self.fields, self.text = fields, b""
        self.text += text
        self.next_part = index + 1
        if not more:
            out.append(format_log_line(self.fields, self.text))
            self.fields = None
        return out


def format_event(body):
    event, data = body[4], body[5:]
    try:
        if event == 1:
            boot_id, cause = struct.unpack("<IB", data)
            detail = f"AG32_REBOOTED boot_id=0x{boot_id:08X} reset_cause={cause}"
        elif event == 2:
            state, epoch = struct.unpack("<BH", data)
            detail = f"CAPTURE_STATE {CAPTURE_STATES.get(state, state)} epoch=0x{epoch:04X}"
        elif event == 3:
            code, epoch = struct.unpack("<BH", data)
            detail = f"CAPTURE_FAULT ag32_fault={code} epoch=0x{epoch:04X}"
        elif event == 4:
            camera, code = struct.unpack("<BB", data)
            detail = f"CAMERA_FAULT camera={camera} code={code}"
        elif event == 5:
            detail = f"CONFIG_CHANGED domain={'device' if data[0] else 'capture'}"
        elif event == 6:
            detail = f"UPDATE_PROGRESS {format_update_status(data)}"
        elif event == 7:
            detail = f"ENCRYPTION_POLICY {data[0]} -> {data[1]}"
        elif event == 8:
            reason = data[0]
            name = read_str(data, 1)[0]
            detail = f"CONNECTION_ENDING {ENDING_REASONS.get(reason, reason)}"
            if reason == 1:  # TAKEN_OVER: pc_name is the PC that took the device over (not authenticated here)
                detail += f" by {name!r}"
        elif event == 9:
            camera, hblank, steps = struct.unpack("<BHB", data)
            detail = f"CAMERA_TIMING_MARGIN camera={camera} hb={hblank} steps={steps}"
        elif event == 10:
            camera, state = struct.unpack("<BB", data)
            detail = f"CAMERA_RECONNECT camera={camera} {'reconnecting' if state else 'back'}"
        else:
            detail = f"event {event} data={data.hex()}"
    except (struct.error, IndexError, Fv2Error):
        detail = f"event {event} malformed data={data.hex()}"
    return f"EVENT {detail}"


UPDATE_STATES = ("idle", "waiting for TCP", "receiving", "verifying", "ready", "failed", "self-test", "confirmed",
                 "rolled back")
UPDATE_ERRORS = ("none", "timeout", "wrong token", "wrong length", "SHA-256 mismatch", "invalid image",
                 "flash error", "cancelled", "AG32 images damaged", "AG32 programming failed", "AG32 not paired",
                 "camera regression", "capture regression", "Wi-Fi regression", "self-test timeout",
                 "reset during self-test")
U_SELF_TEST, U_CONFIRMED, U_ROLLED_BACK = 6, 7, 8

# ESP-IDF app image: a 24-byte image header and an 8-byte segment header, then esp_app_desc_t.
APP_DESC_OFFSET = 32
APP_DESC_MAGIC = 0xABCD5432


def image_identity(image):
    """The C5 identity the image will report: its version and 8 hex digits of its ELF SHA-256."""
    magic, = struct.unpack_from("<I", image, APP_DESC_OFFSET)
    if magic != APP_DESC_MAGIC:
        raise Fv2Error("not an ESP-IDF application image (no app description)")
    version = image[APP_DESC_OFFSET + 16:APP_DESC_OFFSET + 48].split(b"\0")[0].decode(errors="replace")
    elf_sha256 = image[APP_DESC_OFFSET + 144:APP_DESC_OFFSET + 148]
    return f"{version[:23]}.{elf_sha256.hex()}"


def decode_update_status(data):
    """state, received, total, error, detail, target (the extended fields default for a 10-byte result)."""
    state, received, total, error = struct.unpack("<BIIB", data[:10])
    detail = data[10] if len(data) > 10 else 0xFF
    target, _ = read_str(data, 11) if len(data) > 11 else ("", 0)
    return state, received, total, error, detail, target


def format_update_status(data):
    state, received, total, error, detail, target = decode_update_status(data)
    text = (f"{UPDATE_STATES[state] if state < len(UPDATE_STATES) else state} {received}/{total} bytes, "
            f"error {UPDATE_ERRORS[error] if error < len(UPDATE_ERRORS) else error}")
    if detail != 0xFF:
        text += f" (camera/stream {detail})"
    return text + (f", image {target}" if target else "")


def decode_nack(body):
    """body = conn_id, request_type, reason, detail, reason_text."""
    request_type, reason, detail = body[4], body[5], body[6]
    text, _ = read_str(body, 7)
    where = "" if detail == 0xFF else f", entry {detail}"
    return (f"NACK {REASONS.get(reason, reason)} ({reason}) for {TYPE_NAMES.get(request_type, hex(request_type))}"
            f"{where}: {text}")


# --- Configure entries ---------------------------------------------------------------------------

def parse_param(name, table):
    key = name.strip().lower()
    if key in ("all", "*"):
        return PARAM_WILDCARD
    return table[key] if key in table else int(key, 0)


def parse_entry(text, table):
    """name:target[=value]; target 0-2 or g (default); `confirm`; `device_name=TEXT` is a string entry."""
    if text.lower() == "confirm":
        return struct.pack("<BBi", PARAM_CONFIRM, TARGET_GLOBAL, CONFIRM_VALUE)
    key, _, value = text.partition("=")
    name, _, target = key.partition(":")
    try:
        param = parse_param(name, table)
        if table is DEVICE_PARAMS and param == DEVICE_NAME_PARAM:
            return bytes([param, TARGET_STRING]) + encode_str(value)
        target_number = TARGET_GLOBAL if target in ("", "g") else int(target, 0)
        return struct.pack("<BBi", param, target_number, int(value, 0) if value else 0)
    except (ValueError, struct.error):
        raise Fv2Error(f"bad entry {text!r}; use name:target[=value]")


def decode_configure_result(result, names):
    """result = op, count, entries (numeric or string form). Returns (op, [(param, target, value)])."""
    op, count = result[0], result[1]
    offset, entries = 2, []
    for _ in range(count):
        param, target = result[offset], result[offset + 1]
        if target == TARGET_STRING:
            value, offset = read_str(result, offset + 2)
        else:
            value = struct.unpack_from("<i", result, offset + 2)[0]
            offset += 6
        entries.append((param, target, value))
    if offset != len(result):
        raise Fv2Error("configure result has trailing bytes")
    return op, entries


def format_entry(param, target, value, names):
    target_text = {TARGET_GLOBAL: "g", TARGET_STRING: "s"}.get(target, str(target))
    return f"  {names.get(param, hex(param)):>24}:{target_text} = {value}"


# --- Connection ----------------------------------------------------------------------------------

class Connection:
    """An accepted control connection: sends authenticated requests and dispatches C5 packets."""

    def __init__(self, sock, addr, conn_id, conn_key, data_flags):
        self.sock = sock
        self.addr = addr
        self.conn_id = conn_id
        self.conn_id_bytes = struct.pack("<I", conn_id)
        self.conn_key = conn_key
        self.data_flags = data_flags
        self.data_key = derive_data_key(conn_key)
        self.next_txid = 2  # the handshake used txid 1
        self.responses = {}  # txid -> None while waiting, Packet once answered
        self.pending_pings = {}  # txid -> send time
        self.last_pong = None  # (rtt_s, capture_state, epoch)
        self.last_notify_txid = 0
        self.log_joiner = LogJoiner()
        self.pushed = PushCollector()
        self.device_hex = ""
        self.on_notify = lambda text: print(text, flush=True)
        self.closed = False  # set once DISCONNECT is sent or the connection is known to be ending

    @property
    def encrypted(self):
        return bool(self.data_flags & 1)

    def _send(self, ptype, attempt, txid, extra=b""):
        body = self.conn_id_bytes + extra
        self.sock.sendto(build_packet(ptype, 0, attempt, txid, body, (self.conn_key, LABEL_MESSAGE)), self.addr)

    def _take_txid(self):
        txid = self.next_txid
        self.next_txid += 1
        return txid

    def poll(self, timeout):
        """Handles at most one datagram from the C5; returns True if one arrived."""
        ready, _, _ = select.select([self.sock], [], [], max(timeout, 0))
        if not ready:
            return False
        try:
            data, src = self.sock.recvfrom(2048)
        except ConnectionResetError:  # Windows reports an earlier ICMP port-unreachable here
            return True
        self.handle(data, src)
        return True

    def handle(self, data, src):
        packet = parse_datagram(data)
        if (packet is None or src != self.addr or packet.trailer is None or len(packet.body) < 4
                or packet.body[:4] != self.conn_id_bytes or not verify_packet(packet, self.conn_key)):
            return  # silently dropped, as the spec requires
        if packet.type in (T_LOG, T_EVENT, T_LOG_DATA) and not packet.flags & FLAG_RESPONSE:
            # Only increasing txids: a replayed or reordered copy is dropped.
            if packet.txid > self.last_notify_txid:
                self.last_notify_txid = packet.txid
                try:
                    if packet.type == T_LOG:
                        for line in self.log_joiner.add(packet.body):
                            self.on_notify(line)
                    elif packet.type == T_LOG_DATA:
                        progress = self.pushed.add(packet.body)
                        if progress:
                            self.on_notify(progress)
                    else:
                        if len(packet.body) > 4 and packet.body[4] == 8:
                            # CONNECTION_ENDING: the C5 is ending this connection, so no DISCONNECT is due and the
                            # next PING reports it.
                            self.closed = True
                        self.on_notify(format_event(packet.body))
                except (struct.error, Fv2Error):
                    self.on_notify(f"{TYPE_NAMES[packet.type]} malformed body {packet.body.hex()}")
        elif packet.flags & FLAG_RESPONSE:
            if packet.type == T_PING and packet.txid in self.pending_pings:
                self._on_pong(packet)
            elif self.responses.get(packet.txid, 0) is None:
                self.responses[packet.txid] = packet

    def _on_pong(self, packet):
        if len(packet.body) != 7:
            return
        sent = self.pending_pings[packet.txid]
        # A PONG proves liveness, so older unanswered pings no longer count as missing.
        for txid in [t for t in self.pending_pings if t <= packet.txid]:
            del self.pending_pings[txid]
        state, epoch = struct.unpack_from("<BH", packet.body, 4)
        self.last_pong = (time.monotonic() - sent, state, epoch)

    def request(self, ptype, extra=b""):
        """Sends a request with the 100..1600 ms retransmission schedule; returns the response Packet."""
        txid = self._take_txid()
        self.responses[txid] = None
        try:
            for attempt, wait_ms in enumerate(RETRANSMIT_WAITS_MS, 1):
                self._send(ptype, attempt, txid, extra)
                deadline = time.monotonic() + wait_ms / 1000
                while self.responses[txid] is None and time.monotonic() < deadline:
                    self.poll(deadline - time.monotonic())
                if self.responses[txid] is not None:
                    break
            response = self.responses[txid]
        finally:
            self.responses.pop(txid, None)
        name = TYPE_NAMES.get(ptype, hex(ptype))
        if response is None:
            raise RequestTimeout(f"{name}: no answer after {len(RETRANSMIT_WAITS_MS)} transmissions")
        if response.type == T_NACK:
            raise NackError(decode_nack(response.body))
        if len(response.body) < 5 or response.body[4] != ptype:
            raise Fv2Error(f"{name}: response does not match the request: {response.body.hex()}")
        return response

    def send_ping(self):
        """PING is never retransmitted; the next one supersedes it."""
        if self.closed:
            raise LinkLost("the C5 ended the connection")
        if len(self.pending_pings) >= PINGS_LOST_LIMIT:
            self.closed = True
            raise LinkLost(f"{PINGS_LOST_LIMIT} PINGs without a PONG; the C5 is offline")
        txid = self._take_txid()
        self.pending_pings[txid] = time.monotonic()
        self._send(T_PING, 1, txid)
        return txid

    def result(self, ptype, extra=b""):
        """Result bytes of the ACK for a request (after conn_id and request_type)."""
        return self.request(ptype, extra).body[5:]

    def disconnect(self):
        """DISCONNECT once, best effort: waits DISCONNECT_WAIT_S for the ACK, then the connection counts as ended."""
        if self.closed:
            return False
        self.closed = True
        txid = self._take_txid()
        self.responses[txid] = None
        try:
            self._send(T_DISCONNECT, 1, txid)
            end = time.monotonic() + DISCONNECT_WAIT_S
            while self.responses[txid] is None and time.monotonic() < end:
                self.poll(end - time.monotonic())
            response = self.responses[txid]
        except OSError:
            response = None
        finally:
            self.responses.pop(txid, None)
        return response is not None and response.type == T_ACK


# Connections made by this run; main() disconnects them on exit so the C5 frees the device at once.
OPEN_CONNECTIONS = []


# --- Discovery and handshake ---------------------------------------------------------------------

def parse_addr(text):
    host, _, port = text.partition(":")
    return host, int(port) if port else CONTROL_PORT


def device_filter(args):
    return bytes.fromhex(args.device) if args.device else bytes(8)


def matches_device(args, discovery):
    return not args.device or discovery.device_id == bytes.fromhex(args.device)


def listen_socket():
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
    sock.bind(("", DISCOVERY_PORT))
    return sock


def own_socket():
    """A socket with a port of its own, so unicast answers never reach another PC instance."""
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind(("", 0))
    return sock


def iter_discoveries(args, sock, seconds):
    """Yields Discovery objects received on `sock` for `seconds`; probes first when --c5 is given."""
    end = time.monotonic() + seconds
    next_probe = 0.0
    probe_addr = parse_addr(args.c5) if args.c5 else None
    while time.monotonic() < end:
        now = time.monotonic()
        if probe_addr and now >= next_probe:
            sock.sendto(build_packet(T_PROBE, 0, 1, 1, device_filter(args)), probe_addr)
            next_probe = now + 0.5
        ready, _, _ = select.select([sock], [], [], min(0.2, max(end - now, 0)))
        if not ready:
            continue
        try:
            data, src = sock.recvfrom(2048)
        except ConnectionResetError:
            continue
        packet = parse_datagram(data)
        discovery = packet and parse_discovery(packet, src)
        if discovery and matches_device(args, discovery) and (not probe_addr or src[0] == probe_addr[0]):
            yield discovery


def find_c5(args):
    """Returns (Discovery, control socket). The control socket is also the probe socket when probing."""
    sock = own_socket() if args.c5 else listen_socket()
    for discovery in iter_discoveries(args, sock, args.timeout):
        if not args.c5:
            sock.close()
            sock = own_socket()
        return discovery, sock
    sock.close()
    hint = "" if args.c5 else " (a C5 that already has a connection does not broadcast; try --c5 ADDR)"
    raise Fv2Error(f"no DISCOVERY received within {args.timeout:g} s{hint}")


def handshake(sock, discovery, mode_key, credential, session_id, data_port, pc_name, encrypt, takeover=False):
    """Sends the HANDSHAKE with retransmission; returns (response Packet, pc_nonce)."""
    pc_nonce = os.urandom(16)
    flags = ((0 if mode_key else FLAG_MODE) | (FLAG_ENCRYPT_DATA if encrypt else 0)
             | (FLAG_TAKEOVER if takeover else 0))
    body = (discovery.device_id + discovery.c5_nonce + pc_nonce + session_id
            + struct.pack("<H", data_port) + encode_str(pc_name))
    for attempt, wait_ms in enumerate(RETRANSMIT_WAITS_MS, 1):
        # Same pc_nonce and txid, so the C5 answers a retransmission from its cache.
        sock.sendto(build_packet(T_HANDSHAKE, flags, attempt, HANDSHAKE_TXID, body, (credential, LABEL_HANDSHAKE)),
                    discovery.addr)
        deadline = time.monotonic() + wait_ms / 1000
        while time.monotonic() < deadline:
            ready, _, _ = select.select([sock], [], [], max(deadline - time.monotonic(), 0))
            if not ready:
                break
            try:
                data, src = sock.recvfrom(2048)
            except ConnectionResetError:
                continue
            packet = parse_datagram(data)
            if (packet and src == discovery.addr and packet.type == T_HANDSHAKE
                    and packet.flags & FLAG_RESPONSE and packet.txid == HANDSHAKE_TXID):
                return packet, pc_nonce
    raise RequestTimeout("HANDSHAKE: no answer after 5 transmissions")


def connect(args, force_key=False, data_port=FALLBACK_DATA_PORT):
    """Discovers a C5, handshakes in key or session mode and returns a Connection."""
    discovery, sock = find_c5(args)
    device_hex = discovery.device_id.hex()
    sessions = load_sessions()
    stored = sessions.get(device_hex)
    key_mode = force_key or stored is None
    print(f"found {discovery.name!r} id {device_hex} at {discovery.addr[0]}:{discovery.addr[1]}"
          f"{' (has a connection)' if discovery.active else ''}; {'key' if key_mode else 'session'} mode"
          f"{' (takeover)' if args.takeover else ''}")

    if key_mode:
        key = load_device_key(args)
        credential, session_id = key, bytes(8)
    else:
        session_key = bytes.fromhex(stored["session_key"])
        credential, session_id = session_key, bytes.fromhex(stored["session_id"])

    response, pc_nonce = handshake(sock, discovery, key_mode, credential, session_id, data_port, args.name,
                                   args.encrypt, args.takeover)
    if response.flags & FLAG_NACK or not response.body or response.body[0] != 1:
        reason = response.body[1] if len(response.body) > 1 else 0
        text = read_str(response.body, 15)[0] if len(response.body) > 15 else ""
        if reason == 13:
            # The reject is unauthenticated (zero trailer), so the holder's name is shown as unverified.
            raise HandshakeRejected(f"HANDSHAKE rejected: IN_USE, held by {text!r} (unverified); "
                                    "rerun with --takeover to take it over")
        hint = ""
        if not key_mode and reason in (1, 2):
            hint = "; run `pair` to create a new session"
        raise HandshakeRejected(f"HANDSHAKE rejected: {REASONS.get(reason, reason)} ({text}){hint}")

    if len(response.body) < 16:
        raise Fv2Error("accepted HANDSHAKE response is too short")
    new_session_id = response.body[2:10]
    conn_id = struct.unpack_from("<I", response.body, 10)[0]
    data_flags = response.body[14]
    if key_mode:
        session_key = derive_session_key(credential, discovery.device_id, new_session_id)
    conn_key = derive_conn_key(session_key, discovery.c5_nonce, pc_nonce)
    # Rejections are advisory, but an accepted response must authenticate under the derived conn_key.
    if not verify_packet(response, conn_key):
        raise Fv2Error("accepted HANDSHAKE response failed trailer verification (wrong key or forged)")

    require = bool(stored and stored.get("require_encryption")) or args.encrypt
    if key_mode:
        sessions[device_hex] = {"session_id": new_session_id.hex(), "session_key": session_key.hex(),
                                "require_encryption": require}
        save_sessions(sessions)
    conn = Connection(sock, discovery.addr, conn_id, conn_key, data_flags)
    conn.device_hex = device_hex
    if require and not data_flags & 1:
        # Refused connections are not returned, so main() cannot clean them up: end this one now.
        conn.disconnect()
        raise Fv2Error("connection came up UNENCRYPTED but encryption is required "
                       "(stored device policy or --encrypt); refusing; sent DISCONNECT")

    OPEN_CONNECTIONS.append(conn)
    print(f"connected: conn_id 0x{conn_id:08X}, data {'encrypted' if conn.encrypted else 'plaintext'}")
    return conn


# --- Command implementations ---------------------------------------------------------------------

def cmd_discover(args):
    sock = own_socket() if args.c5 else listen_socket()
    seen = {}
    for discovery in iter_discoveries(args, sock, args.seconds):
        seen[discovery.device_id] = discovery
    for discovery in seen.values():
        print(f"{discovery.device_id.hex()}  {discovery.addr[0]}:{discovery.addr[1]}  "
              f"active={discovery.active}  name={discovery.name!r}")
    if not seen:
        print("no DISCOVERY seen")
        return 1


def cmd_pair(args):
    connect(args, force_key=True)
    print(f"session stored in {SESSIONS_PATH.name}")


def cmd_ping(args):
    conn = connect(args)
    txid = conn.send_ping()
    end = time.monotonic() + args.timeout
    while txid in conn.pending_pings and time.monotonic() < end:
        conn.poll(end - time.monotonic())
    if conn.last_pong is None:
        raise RequestTimeout("PING: no PONG")
    rtt, state, epoch = conn.last_pong
    print(f"PONG rtt {rtt * 1000:.1f} ms, capture {CAPTURE_STATES.get(state, state)}, epoch 0x{epoch:04X}")


def cmd_disconnect(args):
    conn = connect(args)
    acknowledged = conn.disconnect()
    print("DISCONNECT acknowledged" if acknowledged else "DISCONNECT sent, no ACK (the connection ends either way)")


def cmd_info(args):
    result = connect(args).result(T_DEVICE_INFO)
    (device_id, uptime, reset_reason, fault, fault_count, uart_version, boot_id,
     bitstream) = struct.unpack_from("<8sIBBHBI8s", result, 0)
    c5_version, offset = read_str(result, 29)
    ag32_version, offset = read_str(result, offset)
    name, offset = read_str(result, offset)
    flags = result[offset] if offset < len(result) else 0
    boot_number, log_flags = struct.unpack_from("<IB", result, offset + 1) if offset + 6 <= len(result) else (0, 0)
    logs = [text for bit, text in enumerate(LOG_FLAGS) if log_flags >> bit & 1]
    image = [text for bit, text in enumerate(("on trial (self-test)", "earlier image rolled back",
                                              "AG32 programmed this boot", "external debug probe active"))
             if flags >> bit & 1]
    print(f"device_id        {device_id.hex()}\nname             {name}\nC5 firmware      {c5_version}\n"
          f"AG32 firmware    {ag32_version}\nAG32 bitstream   {bitstream.hex()}\n"
          f"AG32 UART ctl    v{uart_version}, boot_id 0x{boot_id:08X}\nC5 uptime        {uptime} s\n"
          f"reset reason     {reset_reason}\n"
          f"last fault       {fault} ({FAULT_CODES.get(fault, '?')}), {fault_count} since factory reset\n"
          f"image            {', '.join(image) or 'confirmed'}\n"
          f"boot number      {boot_number}\nlogs             {', '.join(logs) or 'no recording'}")


STATUS_FORMAT = "<BHB12I3BbBBI"  # offsets 0..61 of the STATUS result, no padding
STATUS_COUNTERS = ("C5 records forwarded", "C5 records dropped", "C5 send retries", "C5 READY-low events",
                   "C5 UART link errors", "AG32 records sent", "AG32 SPI errors", "AG32 source overruns",
                   "AG32 queue overruns", "AG32 CRC errors", "AG32 DMA errors", "AG32 control errors")


def cmd_status(args):
    result = connect(args).result(T_STATUS)
    if len(result) != struct.calcsize(STATUS_FORMAT):
        raise Fv2Error(f"STATUS result is {len(result)} bytes, expected {struct.calcsize(STATUS_FORMAT)}")
    fields = struct.unpack(STATUS_FORMAT, result)
    state, epoch, data_flags = fields[0:3]
    counters, cameras = fields[3:15], fields[15:18]
    rssi, channel, phy, min_heap = fields[18:22]
    print(f"capture state    {CAPTURE_STATES.get(state, state)}, epoch 0x{epoch:04X}\n"
          f"data             {'encrypted' if data_flags & 1 else 'plaintext'}")
    for name, value in zip(STATUS_COUNTERS, counters):
        print(f"{name:<24} {value}")
    for index, bits in enumerate(cameras):
        flags = [n for bit, n in enumerate(("present", "configured", "fault")) if bits >> bit & 1]
        print(f"camera {index}         {', '.join(flags) or 'absent'}")
    print(f"Wi-Fi            RSSI {rssi} dBm, channel {channel}, PHY {PHY_MODES.get(phy, phy)}\n"
          f"C5 min free heap {min_heap} bytes")


def cmd_configure(args):
    ptype, table = DOMAINS[args.command]
    names = {number: name for name, number in table.items()}
    names[PARAM_CONFIRM] = "confirm"
    entries = [parse_entry(text, table) for text in args.entries]
    if args.op in ("get", "set") and not entries:
        raise Fv2Error(f"`{args.command} {args.op}` needs at least one entry")
    body = bytes([OPS[args.op], len(entries)]) + b"".join(entries)
    result = connect(args).result(ptype, body)
    op, decoded = decode_configure_result(result, names)
    print(f"ACK {args.command} op {args.op}, {len(decoded)} entries")
    for param, target, value in decoded:
        print(format_entry(param, target, value, names))


def cmd_capture_request(ptype, name):
    def run(args):
        response = connect(args).request(ptype)
        if ptype == T_STOP_CAPTURE:
            print(f"{name}: ACK")
        else:
            print(f"{name}: EPOCH_STARTED epoch 0x{struct.unpack_from('<H', response.body, 5)[0]:04X}")
    return run


def cmd_sessions(args):
    conn = connect(args)
    lines = []
    while True:
        result = conn.result(T_DEVICE_ACTION, bytes([A_LIST_SESSIONS, len(lines)]))
        total, count = result[0], result[1]
        offset = 2
        for _ in range(count):
            session_id, idle, current, name_bytes = struct.unpack_from("<8sIBB", result, offset)
            name = result[offset + 14 : offset + 14 + name_bytes].decode("utf-8", "replace")
            offset += 14 + name_bytes
            lines.append(f"  {session_id.hex()}  {name or 'unknown'}  idle {idle} s{'  (this connection)' if current else ''}")
        if count == 0 or len(lines) >= total:
            break
    print(f"{total} session(s)")
    for line in lines:
        print(line)


def cmd_revoke(args):
    target = args.session if args.session not in (None, "others") else None
    session_id = bytes.fromhex(target) if target else bytes(8)
    if len(session_id) != 8:
        raise Fv2Error("session id must be 16 hex digits, or `others`")
    conn = connect(args)
    conn.result(T_DEVICE_ACTION, bytes([A_REVOKE_SESSION]) + session_id)
    print("revoked " + (target if target else "every session except the current one"))


def cmd_action(args):
    extra = b""
    if args.action == "factory-reset":
        if not args.yes and input("Erase Wi-Fi credentials, sessions and settings? [y/N] ").strip().lower() != "y":
            print("cancelled")
            return 1
        extra = struct.pack("<I", CONFIRM_VALUE)
    elif args.action == "clear-logs":
        if not args.yes and input("Erase the fault history, the recording and the previous boot log? [y/N] ").strip().lower() != "y":
            print("cancelled")
            return 1
        extra = struct.pack("<I", CONFIRM_VALUE)
    elif args.action in ("record-next-boot", "cancel-recording"):
        extra = bytes([args.action == "record-next-boot"])
    elif args.action in ("test-panic", "test-watchdog"):
        # Needs DEBUG_ENABLE: fv2ctl device set debug_enable=1
        extra = bytes([args.action == "test-watchdog"])
    conn = connect(args)
    conn.result(T_DEVICE_ACTION, bytes([ACTIONS[args.action]]) + extra)
    print(f"{args.action}: ACK")
    if args.action in ("reboot", "enter-setup", "factory-reset", "test-panic", "test-watchdog"):
        conn.closed = True  # the C5 restarts or panics now and ends the connection itself; no DISCONNECT needed
    if args.action == "factory-reset":
        # The C5 erased its sessions, so the stored one is dead.
        sessions = load_sessions()
        if sessions.pop(conn.device_hex, None):
            save_sessions(sessions)


def cmd_update_status(args):
    print(format_update_status(connect(args).result(T_UPDATE_STATUS)))


def cmd_update(args):
    """UPDATE_BEGIN, then the token and the image over TCP (CONTROL_UDP.md), then UPDATE_STATUS."""
    image = Path(args.image).read_bytes()
    digest = hashlib.sha256(image).digest()
    if args.corrupt:
        # The announced SHA-256 stays that of the real image, so the C5 must reject the upload. A byte in
        # the middle, since the ESP image header is checked on the first write already.
        middle = len(image) // 2
        image = image[:middle] + bytes([image[middle] ^ 0xFF]) + image[middle + 1:]
        print(f"sending the image with byte {middle} flipped")
    version = Path(args.image).stem.encode()[:32]
    conn = connect(args)
    result = conn.result(T_UPDATE_BEGIN, struct.pack("<I", len(image)) + digest + bytes([len(version)]) + version)
    port, token = struct.unpack_from("<H16s", result, 0)
    print(f"UPDATE_BEGIN: ACK, TCP port {port}, {len(image)} bytes")

    started = time.monotonic()
    try:
        with socket.create_connection((conn.addr[0], port), timeout=30) as stream:
            stream.sendall(token)
            for offset in range(0, len(image), 16384):
                stream.sendall(image[offset:offset + 16384])
                print(f"\rsent {offset + min(16384, len(image) - offset)}/{len(image)} bytes", end="", flush=True)
            stream.shutdown(socket.SHUT_WR)
            print(f"\nwaiting for the C5 to verify ({time.monotonic() - started:.1f} s so far)")
            # The C5 closes the connection after the check.
            while stream.recv(1):
                pass
    except OSError as error:
        # The C5 drops the stream when it gives up; UPDATE_STATUS says why.
        print(f"\nTCP stream ended early: {error}")

    end = time.monotonic() + 10
    while True:
        status = conn.result(T_UPDATE_STATUS)
        if status[0] not in (1, 2, 3) or time.monotonic() > end:
            break
        time.sleep(0.2)
    print(f"UPDATE_STATUS: {format_update_status(status)} after {time.monotonic() - started:.1f} s")
    if status[0] != 4:
        return 1
    if not args.reboot:
        return 0
    conn.result(T_DEVICE_ACTION, bytes([A_REBOOT]))
    conn.closed = True  # the C5 reboots now and ends the connection itself
    print("reboot: ACK; the old image records its baseline, then the new one runs its self-test")
    return follow_update(args, image_identity(image))


def follow_update(args, expected):
    """After REBOOT: reconnect and poll UPDATE_STATUS until the update is confirmed or rolled back."""
    started = time.monotonic()
    deadline = started + UPDATE_OUTCOME_TIMEOUT_S
    args.takeover = False  # these reconnects are automatic, and an automatic connection never takes over
    time.sleep(5)  # baseline and restart
    last = None
    conn = None
    while time.monotonic() < deadline:
        try:
            if conn is not None:
                conn.closed = True  # lost with a restart; a DISCONNECT at exit would only wait for nothing
            conn = connect(args)
            while time.monotonic() < deadline:
                status = conn.result(T_UPDATE_STATUS)
                state, _, _, error, _, target = decode_update_status(status)
                text = format_update_status(status)
                if text != last:
                    print(f"[{time.monotonic() - started:5.1f} s] UPDATE_STATUS: {text}")
                    last = text
                if state == U_CONFIRMED and target == expected:
                    print(f"update confirmed: {expected}")
                    return 0
                if state == U_ROLLED_BACK and target == expected:
                    print(f"update rolled back: {UPDATE_ERRORS[error] if error < len(UPDATE_ERRORS) else error}")
                    return 1
                time.sleep(1)
        except Fv2Error as error:
            # The device restarts once more on a rollback; the connection drops meanwhile.
            print(f"[{time.monotonic() - started:5.1f} s] waiting for the device: {error}")
            time.sleep(2)
    print(f"no outcome for {expected} within {UPDATE_OUTCOME_TIMEOUT_S} s")
    return 1


def cmd_logs(args):
    conn = connect(args)
    if args.full or args.area != "current":
        print_full_boot_log(conn, args.area)
    end = time.monotonic() + args.seconds if args.seconds else float("inf")
    next_ping, last_state = 0.0, None
    try:
        while time.monotonic() < end:
            now = time.monotonic()
            if now >= next_ping:
                conn.send_ping()
                next_ping = now + PING_INTERVAL_S
            conn.poll(min(next_ping, end) - time.monotonic())
            # Outside poll(): completing an area may send LOG_READ requests.
            while conn.pushed.finished:
                complete_pushed_area(conn, conn.pushed.finished.pop(0), args.save)
            if conn.last_pong and conn.last_pong[1:] != last_state:
                last_state = conn.last_pong[1:]
                print(f"PONG  capture {CAPTURE_STATES.get(last_state[0], last_state[0])}, epoch 0x{last_state[1]:04X}")
    except KeyboardInterrupt:
        pass

    # An area whose last chunk was lost never finished; LOG_READ fills it in.
    for key in list(conn.pushed.areas):
        complete_pushed_area(conn, key, args.save)


class StreamState:
    """Sequence tracking of one stream."""

    def __init__(self):
        self.epoch = None
        self.expected = 0
        self.count = 0
        self.last_second = 0


class StreamStats:
    def __init__(self):
        self.streams = [StreamState() for _ in range(3)]
        self.bytes = 0
        self.records = 0
        self.crc_errors = 0
        self.bad = 0  # wrong length, magic, version, flags
        self.gaps = 0  # lost records
        self.reorders = 0  # duplicates and out-of-order records
        self.epoch_changes = 0
        self.latest_epoch = 0
        self.foreign = 0
        self.notes = 0

    def note(self, text):
        if self.notes < 10:  # enough to diagnose, without flooding the line rate
            print("  " + text, flush=True)
        self.notes += 1

    def record(self, size, result):
        self.bytes += size
        if result.error == "crc":
            self.crc_errors += 1
            return
        if result.error:
            self.bad += 1
            return
        self.records += 1
        state = self.streams[result.stream]
        state.count += 1
        self.latest_epoch = result.epoch
        if state.epoch is None:
            state.epoch, state.expected = result.epoch, result.sequence  # join mid-stream without a false gap
        elif result.epoch != state.epoch:
            # The first record of a new epoch has sequence zero.
            self.epoch_changes += 1
            state.epoch, state.expected = result.epoch, 0
        delta = (result.sequence - state.expected) & 0xFFFFFFFF
        if delta == 0:
            state.expected = (result.sequence + 1) & 0xFFFFFFFF
        elif delta < 0x80000000:
            self.gaps += delta
            self.note(f"gap on stream {result.stream}: epoch 0x{result.epoch:04X} expected seq {state.expected}, "
                      f"got {result.sequence} ({delta} lost)")
            state.expected = (result.sequence + 1) & 0xFFFFFFFF
        else:
            self.reorders += 1
            self.note(f"duplicate/reordered record on stream {result.stream}: seq {result.sequence}, "
                      f"expected {state.expected}")

    def summary(self):
        return (f"crc_err={self.crc_errors} gaps={self.gaps} reorder={self.reorders} bad={self.bad} "
                f"epoch=0x{self.latest_epoch:04X}")


def drain_data(data_sock, conn, stats):
    """Reads everything queued on the data socket, up to a bound so control traffic still runs."""
    for _ in range(512):
        try:
            data, src = data_sock.recvfrom(2048)
        except BlockingIOError:
            return
        except ConnectionResetError:
            continue
        if src[0] != conn.addr[0]:
            stats.foreign += 1
            continue
        stats.record(len(data), decode_record(data, conn.data_key, conn.encrypted))


def cmd_stream(args):
    data_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    # ~4000 records/s of 1418 bytes: a small default buffer drops bursts while Python is busy.
    data_sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, RECV_BUFFER_BYTES)
    data_sock.bind(("", 0))
    data_sock.setblocking(False)
    conn = connect(args, data_port=data_sock.getsockname()[1])
    stats = StreamStats()
    started = False
    if not args.no_start:
        response = conn.request(T_START_CAPTURE)
        started = True
        print(f"capture started, epoch 0x{struct.unpack_from('<H', response.body, 5)[0]:04X}")
    begin = time.monotonic()
    end = begin + args.seconds if args.seconds else float("inf")
    next_ping = next_report = begin
    last_records = 0
    try:
        while time.monotonic() < end:
            now = time.monotonic()
            if now >= next_ping:
                conn.send_ping()
                next_ping = now + PING_INTERVAL_S
            if now >= next_report:
                if now > begin:
                    report_second(stats, last_records, int(now - begin))
                    last_records = stats.records
                next_report += 1.0
            wait = min(next_ping, next_report, end) - time.monotonic()
            ready, _, _ = select.select([data_sock, conn.sock], [], [], max(wait, 0))
            if data_sock in ready:
                drain_data(data_sock, conn, stats)
            if conn.sock in ready:
                conn.poll(0)
    except KeyboardInterrupt:
        pass
    finally:
        # A connection the C5 already ended cannot answer, and its end stopped the capture.
        if started and not conn.closed:
            try:
                conn.request(T_STOP_CAPTURE)
                print("capture stopped")
            except Fv2Error as error:
                print(f"STOP_CAPTURE failed: {error}", file=sys.stderr)
    elapsed = max(time.monotonic() - begin, 1e-6)
    counts = "/".join(str(s.count) for s in stats.streams)
    print(f"total: {stats.records} records in {elapsed:.1f} s ({stats.records / elapsed:.0f}/s, "
          f"{stats.bytes * 8 / elapsed / 1e6:.1f} Mbps), per stream {counts}, {stats.summary()}, "
          f"epoch changes {stats.epoch_changes}, foreign {stats.foreign}")


def report_second(stats, last_records, second):
    counts = "/".join(str(s.count - s.last_second) for s in stats.streams)
    for s in stats.streams:
        s.last_second = s.count
    rate = stats.records - last_records
    print(f"t={second:>3}s {rate:>5} rec/s {rate * RECORD_BYTES * 8 / 1e6:6.1f} Mbps  streams {counts}  "
          f"{stats.summary()}", flush=True)


# --- Self test -----------------------------------------------------------------------------------

def entry_bytes(param, target, value):
    return struct.pack("<BBi", param, target, value)


def build_vector_messages(inputs):
    """Rebuilds every message of control_golden_vectors.json with this script's own encoders."""
    key = inputs["key_utf8"].encode()
    device_id = bytes.fromhex(inputs["device_id_hex"])
    session_id = bytes.fromhex(inputs["session_id_hex"])
    c5n1, pcn1 = bytes.fromhex(inputs["c5_nonce_1_hex"]), bytes.fromhex(inputs["pc_nonce_1_hex"])
    c5n2, pcn2 = bytes.fromhex(inputs["c5_nonce_2_hex"]), bytes.fromhex(inputs["pc_nonce_2_hex"])
    c5n3, pcn3 = bytes.fromhex(inputs["c5_nonce_3_hex"]), bytes.fromhex(inputs["pc_nonce_3_hex"])
    conn1, conn2 = struct.pack("<I", inputs["conn_id_1"]), struct.pack("<I", inputs["conn_id_2"])

    session_key = derive_session_key(key, device_id, session_id)
    conn_key1 = derive_conn_key(session_key, c5n1, pcn1)
    conn_key2 = derive_conn_key(session_key, c5n2, pcn2)
    derived = {"session_key_hex": session_key.hex(), "conn_key_1_hex": conn_key1.hex(),
               "conn_key_2_hex": conn_key2.hex(), "data_key_2_hex": derive_data_key(conn_key2).hex()}

    m1, m2 = (conn_key1, LABEL_MESSAGE), (conn_key2, LABEL_MESSAGE)
    port = struct.pack("<H", inputs["data_port"])
    hs_body = lambda c5n, pcn, sid, name=None: (
        device_id + c5n + pcn + sid + port + encode_str(name or inputs["pc_name"]))
    disc_body = lambda c5n: device_id + c5n + b"\x00" + encode_str(inputs["c5_name"])
    accept = lambda conn, flags: bytes([1, 0]) + session_id + conn + bytes([flags]) + encode_str("")
    configure = lambda entries: conn1 + bytes([OP_SET, len(entries)]) + b"".join(entries)
    requested = [entry_bytes(0x16, 2, 0), entry_bytes(0x18, 2, 8000), entry_bytes(0x19, 2, 32)]
    applied = [entry_bytes(0x16, 2, 0), entry_bytes(0x18, 2, 7963), entry_bytes(0x19, 2, 32)]
    R, RN = FLAG_RESPONSE, FLAG_RESPONSE | FLAG_NACK
    log_body = lambda source, level, uptime, part, text: (
        conn1 + struct.pack("<BBHIB", source, level, 0, uptime, part) + bytes([len(text)]) + text)
    long_line = bytes(0x41 + index % 26 for index in range(300))
    # A RECORDING of boot 12 holding one LINE record (hdl repo docs/DIAGNOSTIC_LOGS.md).
    text = b"wifi: beacon timeout"
    line_record = struct.pack("<HBBIBBH", 12 + len(text), 1, 0, 4567, 0, 1, 0) + text
    recording_chunk = struct.pack("<BBIII", 1, 1, 12, 0, len(line_record)) + line_record
    messages = {
        "discovery_1": build_packet(T_DISCOVERY, 0, 1, 7, disc_body(c5n1)),
        "probe_any": build_packet(T_PROBE, 0, 1, 1, bytes(8)),
        "handshake_key_request": build_packet(T_HANDSHAKE, 0, 1, 1, hs_body(c5n1, pcn1, bytes(8)),
                                              (key, LABEL_HANDSHAKE)),
        "handshake_key_accept": build_packet(T_HANDSHAKE, R, 1, 1, accept(conn1, 0), m1),
        "handshake_reject_bad_proof": build_packet(
            T_HANDSHAKE, RN, 1, 1, bytes([0, 1]) + bytes(8) + bytes(4) + b"\x00" + encode_str("bad proof"),
            ZERO_TRAILER),
        "ping_1": build_packet(T_PING, 0, 1, 2, conn1, m1),
        "pong_1": build_packet(T_PING, R, 1, 2, conn1 + b"\x00" + struct.pack("<H", 0), m1),
        "start_1": build_packet(T_START_CAPTURE, 0, 1, 3, conn1, m1),
        "start_1_retransmit": build_packet(T_START_CAPTURE, 0, 2, 3, conn1, m1),
        "epoch_started_1": build_packet(T_EPOCH_STARTED, R, 1, 3,
                                        conn1 + bytes([T_START_CAPTURE]) + struct.pack("<H", 0x1234), m1),
        "configure_1": build_packet(T_CONFIGURE_CAPTURE, 0, 1, 4, configure(requested), m1),
        "ack_configure_1": build_packet(
            T_ACK, R, 1, 4, conn1 + bytes([T_CONFIGURE_CAPTURE, OP_SET, len(applied)]) + b"".join(applied), m1),
        "stop_1": build_packet(T_STOP_CAPTURE, 0, 1, 5, conn1, m1),
        "ack_stop_1": build_packet(T_ACK, R, 1, 5, conn1 + bytes([T_STOP_CAPTURE]), m1),
        "configure_device_1": build_packet(T_CONFIGURE_DEVICE, 0, 1, 6,
                                           conn1 + bytes([OP_SET, 1]) + entry_bytes(0x01, 0xFF, 0), m1),
        "nack_configure_device_1": build_packet(
            T_NACK, RN, 1, 6, conn1 + bytes([T_CONFIGURE_DEVICE, 11, 0]) + encode_str("confirmation required"), m1),
        "log_1": build_packet(T_LOG, 0, 1, 1, log_body(1, 2, 123456, 0, b"camera 2 configured"), m1),
        "event_1": build_packet(T_EVENT, 0, 1, 2, conn1 + bytes([1]) + struct.pack("<IB", 0xDEADBEEF, 1), m1),
        "log_part_0": build_packet(T_LOG, 0, 1, 3, log_body(0, 1, 200000, LOG_PART_MORE, long_line[:242]), m1),
        "log_part_1": build_packet(T_LOG, 0, 1, 4, log_body(0, 1, 200000, 1, long_line[242:]), m1),
        "log_data_1": build_packet(T_LOG_DATA, 0, 1, 5, conn1 + recording_chunk, m1),
        "log_read_1": build_packet(T_LOG_READ, 0, 1, 7, conn1 + struct.pack("<BII", 1, 12, 0), m1),
        "ack_log_read_1": build_packet(T_ACK, R, 1, 7, conn1 + bytes([T_LOG_READ]) + recording_chunk, m1),
        "log_delivered_1": build_packet(T_DEVICE_ACTION, 0, 1, 8, conn1 + struct.pack("<BBI", 7, 1, 12), m1),
        "discovery_2": build_packet(T_DISCOVERY, 0, 1, 9, disc_body(c5n2)),
        "handshake_session_request": build_packet(
            T_HANDSHAKE, FLAG_MODE | FLAG_ENCRYPT_DATA, 1, 1, hs_body(c5n2, pcn2, session_id),
            (session_key, LABEL_HANDSHAKE)),
        "handshake_session_accept": build_packet(T_HANDSHAKE, R, 1, 1, accept(conn2, 1), m2),
        "ping_2": build_packet(T_PING, 0, 1, 2, conn2, m2),
        "save_2": build_packet(T_CONFIGURE_CAPTURE, 0, 1, 3,
                               conn2 + bytes([OP_SAVE, 2]) + struct.pack("<BBi", 0xFF, 2, 0)
                               + struct.pack("<BBi", 0x14, 1, 0), m2),
        "ack_save_2": build_packet(T_ACK, FLAG_RESPONSE, 1, 3, conn2 + bytes([T_CONFIGURE_CAPTURE, OP_SAVE, 0]), m2),
        "disconnect_1": build_packet(T_DISCONNECT, 0, 1, 9, conn1, m1),
        "ack_disconnect_1": build_packet(T_ACK, R, 1, 9, conn1 + bytes([T_DISCONNECT]), m1),
        # Connection 2 is taken over: the IN_USE reject to other-pc, then its TAKEOVER request, then the event.
        "handshake_reject_in_use": build_packet(
            T_HANDSHAKE, RN, 1, 1, bytes([0, 13]) + bytes(8) + bytes(4) + b"\x00" + encode_str(inputs["pc_name"]),
            ZERO_TRAILER),
        "handshake_takeover_request": build_packet(
            T_HANDSHAKE, FLAG_TAKEOVER, 1, 1, hs_body(c5n3, pcn3, bytes(8), inputs["other_pc_name"]),
            (key, LABEL_HANDSHAKE)),
        "event_connection_ending_2": build_packet(
            T_EVENT, 0, 1, 1, conn2 + bytes([8, 1]) + encode_str(inputs["other_pc_name"]), m2),
    }
    return messages, derived, {"key": key, "session_key": session_key, "conn_key_1": conn_key1,
                               "conn_key_2": conn_key2, "data_key_2": derive_data_key(conn_key2)}


class SelfTest:
    def __init__(self):
        self.failures = 0

    def check(self, name, ok, detail=""):
        print(f"{'PASS' if ok else 'FAIL'}  {name}{'' if ok else '  ' + detail}")
        self.failures += not ok


def run_selftest(vectors_arg):
    if not vectors_arg and not os.environ.get(PROTOCOL_DIR_VARIABLE):
        print(f"--selftest needs --vectors or {PROTOCOL_DIR_VARIABLE} (the hdl repo's protocol/v2)", file=sys.stderr)
        return 2
    path = Path(vectors_arg or os.environ[PROTOCOL_DIR_VARIABLE])
    control_path = path / CONTROL_VECTORS_NAME if path.is_dir() else path
    try:
        vectors = json.loads(control_path.read_text(encoding="utf-8"))
        record_vectors = json.loads((control_path.parent / RECORD_VECTORS_NAME).read_text(encoding="utf-8"))
    except (OSError, ValueError) as error:
        print(f"cannot load vectors from {control_path.parent}: {error}", file=sys.stderr)
        return 2

    test = SelfTest()
    messages, derived, keys = build_vector_messages(vectors["inputs"])
    for name, expected in vectors["derived"].items():
        test.check(f"derived {name}", derived[name] == expected, f"{derived[name]} != {expected}")

    golden = {m["name"]: m["hex"] for m in vectors["messages"]}
    test.check("message set matches the vector file", set(golden) == set(messages),
               f"missing {set(golden) - set(messages)}, extra {set(messages) - set(golden)}")
    for name, data in messages.items():
        if name in golden:
            test.check(f"message {name}", data.hex() == golden[name], f"{data.hex()} != {golden[name]}")

    # Parse and verify the golden bytes as the receiving side would.
    parsed = {name: parse_datagram(bytes.fromhex(h)) for name, h in golden.items()}
    test.check("all golden messages pass the framing checks", all(parsed.values()))
    test.check("key-mode handshake verifies under the device key",
               verify_packet(parsed["handshake_key_request"], keys["key"], LABEL_HANDSHAKE))
    test.check("session-mode handshake verifies under the session key",
               verify_packet(parsed["handshake_session_request"], keys["session_key"], LABEL_HANDSHAKE))
    conn1_names = ("handshake_key_accept", "ping_1", "pong_1", "start_1", "epoch_started_1", "ack_configure_1",
                   "nack_configure_device_1", "log_1", "event_1", "log_part_0", "log_part_1", "log_data_1",
                   "log_read_1", "ack_log_read_1", "log_delivered_1")
    test.check("connection 1 messages verify under conn_key_1",
               all(verify_packet(parsed[n], keys["conn_key_1"]) for n in conn1_names))
    test.check("connection 1 messages do not verify under conn_key_2",
               not any(verify_packet(parsed[n], keys["conn_key_2"]) for n in conn1_names))
    test.check("rejected handshake carries a zero trailer", parsed["handshake_reject_bad_proof"].trailer == bytes(16))
    disc = parse_discovery(parsed["discovery_1"], ("1.2.3.4", CONTROL_PORT))
    test.check("DISCOVERY parses", disc is not None and disc.name == "facial-c5" and disc.active == 0)

    # Decoders on golden bytes.
    nack = decode_nack(parsed["nack_configure_device_1"].body)
    test.check("NACK decodes with reason name and detail",
               "DENIED" in nack and "entry 0" in nack and "CONFIGURE_DEVICE" in nack, nack)
    _, entries = decode_configure_result(parsed["ack_configure_1"].body[5:], {})
    test.check("configure result decodes", entries == [(0x16, 2, 0), (0x18, 2, 7963), (0x19, 2, 32)], str(entries))
    log_text = format_log(parsed["log_1"].body)
    test.check("LOG decodes", "AG32" in log_text and "INFO" in log_text and "123.456" in log_text, log_text)
    joiner = LogJoiner()
    joined = joiner.add(parsed["log_part_0"].body) + joiner.add(parsed["log_part_1"].body)
    long_line = bytes(0x41 + index % 26 for index in range(300)).decode()
    test.check("LOG parts join into one line", len(joined) == 1 and joined[0].endswith("  " + long_line), str(joined))
    chunk = parsed["log_data_1"].body[4:]
    stored = [format_log_record(kind, body) for kind, body in parse_log_records(chunk[LOG_CHUNK_HEADER.size:])]
    test.check("a log chunk's records decode",
               len(stored) == 1 and "C5" in stored[0] and "WARN" in stored[0] and stored[0].endswith("wifi: beacon timeout"),
               str(stored))
    collector = PushCollector()
    progress = collector.add(parsed["log_data_1"].body)
    test.check("a pushed LOG_DATA chunk is collected by area and generation",
               collector.finished == [(1, 12)] and progress is not None and "recording" in progress
               and collector.areas[(1, 12)]["chunks"][0] == chunk[LOG_CHUNK_HEADER.size:], str(collector.areas))
    lost = LogJoiner()
    lost_lines = lost.add(parsed["log_part_0"].body) + lost.add(parsed["log_1"].body)
    test.check("a lost last part shows the line as incomplete",
               len(lost_lines) == 2 and lost_lines[0].endswith("[incomplete]"), str(lost_lines))
    event_text = format_event(parsed["event_1"].body)
    test.check("EVENT decodes", "AG32_REBOOTED" in event_text and "0xDEADBEEF" in event_text, event_text)
    entry = parse_entry("device_name=x", DEVICE_PARAMS)
    test.check("device_name uses the string form", entry == bytes([0x20, TARGET_STRING, 1]) + b"x", entry.hex())
    entry = parse_entry("exposure_us:2=8000", CAPTURE_PARAMS)
    test.check("numeric entry encodes", entry == bytes.fromhex("1802401f0000"), entry.hex())
    entry = parse_entry("confirm", DEVICE_PARAMS)
    test.check("confirm entry encodes", entry == bytes.fromhex("7fff4346524d"), entry.hex())

    # Encrypted data record (DATA_RECORD.md Encryption).
    rec = record_vectors["record"]
    plain = bytes.fromhex(rec["header_hex"]) + bytes(i & 0xFF for i in range(record_vectors["payload_bytes"]))
    encrypted = bytearray(plain)
    encrypted[6:8] = struct.pack("<H", RECORD_FLAG_ENCRYPTED)
    encrypted[14:] = aes_ctr(keys["data_key_2"], rec["stream_id"], rec["capture_epoch"], rec["sequence"], plain[14:])
    vec = vectors["encrypted_record"]
    test.check("encrypted record header", bytes(encrypted[:18]).hex() == vec["header_hex"])
    test.check("encrypted record payload start", bytes(encrypted[18:50]).hex() == vec["first_payload_bytes_hex"])
    test.check("encrypted record sha256", hashlib.sha256(encrypted).hexdigest() == vec["record_sha256_hex"])
    result = decode_record(bytes(encrypted), keys["data_key_2"], True)
    test.check("encrypted record decrypts and its CRC verifies",
               result.error is None and result.payload == plain[18:] and
               (result.stream, result.epoch, result.sequence) == (rec["stream_id"], rec["capture_epoch"],
                                                                  rec["sequence"]), str(result.error))
    test.check("plaintext record CRC matches the vector", int(rec["crc32_hex"], 16) == int.from_bytes(plain[14:18], "little"))
    test.check("plaintext record validates", decode_record(plain, b"", False).error is None)
    test.check("flag mismatch is rejected", decode_record(plain, b"", True).error == "flags")
    wrong = decode_record(bytes(encrypted), derive_data_key(keys["conn_key_1"]), True)
    test.check("wrong data key fails the CRC", wrong.error == "crc")

    # DISCONNECT, the IN_USE reject, the TAKEOVER request and CONNECTION_ENDING (CONTROL_UDP.md).
    ending = parsed["event_connection_ending_2"]
    ending_text = format_event(ending.body)
    test.check("event_connection_ending_2", verify_packet(ending, keys["conn_key_2"])
               and "CONNECTION_ENDING TAKEN_OVER" in ending_text and "other-pc" in ending_text, ending_text)
    reject = parsed["handshake_reject_in_use"]
    test.check("handshake_reject_in_use", reject.body[1] == 13 and read_str(reject.body, 15)[0] == "test-pc",
               reject.body.hex())
    test.check("handshake_takeover_request", parsed["handshake_takeover_request"].flags == FLAG_TAKEOVER,
               f"flags 0x{parsed['handshake_takeover_request'].flags:02X}")

    print("selftest: " + ("FAILED" if test.failures else "all passed"))
    return 1 if test.failures else 0


# --- Command line --------------------------------------------------------------------------------

def add_global_options(parser, nested):
    """Global options work before and after the subcommand; the nested copy must not reset them."""
    default = (lambda value: argparse.SUPPRESS) if nested else (lambda value: value)
    parser.add_argument("--c5", metavar="ADDR[:PORT]", default=default(None),
                        help="probe this C5 instead of waiting for the broadcast")
    parser.add_argument("--device", metavar="ID_HEX", default=default(None), help="only this device_id (16 hex digits)")
    parser.add_argument("--timeout", type=float, default=default(5.0), help="seconds to wait for DISCOVERY / PONG")
    parser.add_argument("--name", default=default("fv2ctl"), help="pc_name sent in the handshake")
    parser.add_argument("--key-file", metavar="PATH", default=default(None),
                        help="file holding the device key (else FV2_DEVICE_KEY)")
    parser.add_argument("--encrypt", action="store_true", default=default(False),
                        help="ask for encrypted data records and refuse a plaintext connection")
    parser.add_argument("--takeover", action="store_true", default=default(False),
                        help="take the device over from another PC (handshake TAKEOVER flag)")


def build_parser():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    add_global_options(parser, nested=False)
    parser.add_argument("--selftest", action="store_true", help="check the encoders against the golden vectors")
    parser.add_argument("--vectors", metavar="PATH", help="vector directory or control_golden_vectors.json")
    sub = parser.add_subparsers(dest="command", metavar="COMMAND")

    def command(name, func, help_text):
        p = sub.add_parser(name, help=help_text)
        add_global_options(p, nested=True)
        p.set_defaults(func=func)
        return p

    p = command("discover", cmd_discover, "list DISCOVERY broadcasts seen")
    p.add_argument("--seconds", type=float, default=3.0)
    command("pair", cmd_pair, "key-mode handshake; stores the session")
    command("info", cmd_info, "DEVICE_INFO")
    command("status", cmd_status, "STATUS")
    command("ping", cmd_ping, "PING / PONG round trip")
    command("disconnect", cmd_disconnect, "connect, then DISCONNECT at once (frees a device this session still holds)")
    for domain in DOMAINS:
        p = command(domain, cmd_configure, f"get/set/save/reset {domain} parameters")
        p.add_argument("op", choices=OPS)
        p.add_argument("entries", nargs="*", help="name:target[=value] (target 0-2 or g), confirm; "
                       "device_name=TEXT; use all:0 for the wildcard")
    command("start", cmd_capture_request(T_START_CAPTURE, "START_CAPTURE"), "START_CAPTURE")
    command("stop", cmd_capture_request(T_STOP_CAPTURE, "STOP_CAPTURE"), "STOP_CAPTURE")
    command("restart", cmd_capture_request(T_RESTART_CAPTURE, "RESTART_CAPTURE"), "RESTART_CAPTURE")
    command("sessions", cmd_sessions, "LIST_SESSIONS")
    p = command("revoke", cmd_revoke, "REVOKE_SESSION")
    p.add_argument("session", nargs="?", help="SESSION_ID_HEX, or `others` (default)")
    p = command("action", cmd_action, "DEVICE_ACTION")
    p.add_argument("action", choices=ACTIONS)
    p.add_argument("--yes", action="store_true", help="skip the factory-reset and clear-logs prompts")
    p = command("update", cmd_update, "send a C5 application image (UPDATE_BEGIN and TCP)")
    p.add_argument("image", help="the C5 build's lunatrack.bin")
    p.add_argument("--reboot", action="store_true", help="DEVICE_ACTION REBOOT once the image is ready")
    p.add_argument("--corrupt", action="store_true", help="flip one byte; the C5 must reject it")
    command("update-status", cmd_update_status, "UPDATE_STATUS")
    p = command("logs", cmd_logs, "stay connected and print LOG / EVENT")
    p.add_argument("--seconds", type=float, default=0.0, help="0 = until Ctrl-C")
    p.add_argument("--full", action="store_true", help="print this boot from its first line first (LOG_READ)")
    p.add_argument("--area", choices=("current", "previous", "recording", "faults"), default="current",
                   help="the stored log to print first (implies --full)")
    p.add_argument("--save", metavar="DIR",
                   help="keep the logs the C5 pushes on connection in DIR and confirm them (LOG_DELIVERED)")
    p = command("stream", cmd_stream, "receive camera data records")
    p.add_argument("--seconds", type=float, default=0.0, help="0 = until Ctrl-C")
    p.add_argument("--no-start", action="store_true", help="do not send START_CAPTURE / STOP_CAPTURE")
    return parser


def main(argv=None):
    parser = build_parser()
    args = parser.parse_args(argv)
    if args.selftest:
        return run_selftest(args.vectors)
    if not args.command:
        parser.print_help()
        return 2
    if args.device and len(bytes.fromhex(args.device)) != 8:
        parser.error("--device needs 16 hex digits")
    try:
        return args.func(args) or 0
    except Fv2Error as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        return 130
    finally:
        # Free the device at once rather than after the C5's 5 s timeout; a connection already ended is skipped.
        for conn in OPEN_CONNECTIONS:
            try:
                conn.disconnect()
            except BaseException:  # a second Ctrl-C must not skip the other connections
                pass


if __name__ == "__main__":
    sys.exit(main())

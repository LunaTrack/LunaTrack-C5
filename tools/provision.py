#!/usr/bin/env python3
"""Provision a LunaTrack ESP32-C5 board with its device key and optional Wi-Fi credentials.

Generates the device key (eight EFF large wordlist words, each capitalised, concatenated, at most
63 bytes; it is both the PC pairing key and the setup access point WPA2 passphrase), builds an NVS
partition image for namespace `fv2` with nvs_partition_gen.py, and flashes it over the NVS offset
read from partitions.csv. The key is printed once and is not stored on this PC.

Flashing replaces the whole NVS partition: stored Wi-Fi settings, paired sessions, device settings
and the saved capture profile are erased.

Needs Python 3 with esptool and the ESP-IDF NVS generator (run it from an ESP-IDF environment, with
IDF_PATH set). The Wi-Fi password is prompted for, or read from an environment variable; it is never
a command-line argument.

Examples:
    python provision.py --selftest                           # offline key generator check
    python provision.py --port COM4                          # new random key, no Wi-Fi
    python provision.py --port COM4 --wifi-ssid HomeNet      # also asks for the Wi-Fi password
    python provision.py --output nvs.bin --key-env FV2_KEY   # image only, existing key, no flashing

Exit codes: 0 ok, 1 user or validation error, 2 tool failure.
"""

import argparse
import csv
import getpass
import math
import os
import re
import secrets
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import List, Optional, Tuple

REPO_ROOT = Path(__file__).resolve().parent.parent
WORDLIST_PATH = REPO_ROOT / "components" / "device_key" / "eff_large_wordlist.txt"
PARTITIONS_PATH = REPO_ROOT / "partitions.csv"

NAMESPACE = "fv2"
KEY_DEVICE_KEY = "device_key"
KEY_WIFI_SSID = "wifi_ssid"
KEY_WIFI_PASSWORD = "wifi_pass"

KEY_WORDS = 8
KEY_MIN_BYTES = 16
KEY_MAX_BYTES = 63
SSID_MAX_BYTES = 32

EXIT_OK, EXIT_USER, EXIT_TOOL = 0, 1, 2


class UserError(Exception):
    """An invalid input or refused operation (exit code 1)."""


class ToolError(Exception):
    """A failure of the NVS generator or esptool (exit code 2)."""


# --- Key generation and validation ------------------------------------------------------------------

def load_wordlist() -> List[str]:
    words = [line.strip() for line in WORDLIST_PATH.read_text(encoding="ascii").splitlines() if line.strip()]
    if len(words) != 7776:
        raise UserError(f"{WORDLIST_PATH.name}: expected 7776 words, found {len(words)}")
    return words


def is_printable_ascii(text: str) -> bool:
    return all(0x20 <= ord(c) <= 0x7E for c in text)


def validate_key(key: str) -> str:
    if not is_printable_ascii(key):
        raise UserError("device key must be printable ASCII")
    if not KEY_MIN_BYTES <= len(key) <= KEY_MAX_BYTES:
        raise UserError(f"device key must be {KEY_MIN_BYTES}-{KEY_MAX_BYTES} bytes, got {len(key)}")
    return key


def generate_key(words: List[str]) -> str:
    rng = secrets.SystemRandom()
    while True:
        key = "".join(rng.choice(words).capitalize() for _ in range(KEY_WORDS))
        if len(key) <= KEY_MAX_BYTES:
            break
    return validate_key(key)


def validate_ssid(ssid: str) -> str:
    size = len(ssid.encode("utf-8"))
    if not 1 <= size <= SSID_MAX_BYTES:
        raise UserError(f"Wi-Fi SSID must be 1-{SSID_MAX_BYTES} bytes of UTF-8, got {size}")
    check_csv_safe("Wi-Fi SSID", ssid)
    return ssid


def validate_wifi_password(password: str) -> str:
    if password:
        if not is_printable_ascii(password):
            raise UserError("Wi-Fi password must be printable ASCII")
        if len(password) == 64:
            if not re.fullmatch(r"[0-9a-fA-F]{64}", password):
                raise UserError("a 64-character Wi-Fi password must be a hex PSK")
        elif not 8 <= len(password) <= 63:
            raise UserError("Wi-Fi password must be empty (open network), 8-63 printable ASCII, or 64 hex digits")
    check_csv_safe("Wi-Fi password", password)
    return password


def check_csv_safe(what: str, value: str) -> None:
    # csv.writer quotes commas and quotes correctly; line breaks and edge whitespace are refused
    # because the generator reads the file back line by line and may strip them.
    if "\n" in value or "\r" in value or "\x00" in value:
        raise UserError(f"{what} must not contain line breaks")
    if value != value.strip():
        raise UserError(f"{what} must not start or end with whitespace")


# --- Partition table and NVS image ------------------------------------------------------------------

def read_nvs_partition() -> Tuple[int, int]:
    """Offset and size of the `nvs` row of partitions.csv."""
    try:
        lines = PARTITIONS_PATH.read_text(encoding="utf-8").splitlines()
    except OSError as error:
        raise UserError(f"cannot read {PARTITIONS_PATH.name}: {error}") from error
    for row in csv.reader(line for line in lines if line.strip() and not line.lstrip().startswith("#")):
        cells = [cell.strip() for cell in row]
        if cells and cells[0] == "nvs":
            try:
                return int(cells[3], 0), int(cells[4], 0)
            except (IndexError, ValueError) as error:
                raise UserError(f"{PARTITIONS_PATH.name}: malformed nvs row") from error
    raise UserError(f"{PARTITIONS_PATH.name}: no partition named `nvs`")


def write_csv(path: Path, key: str, ssid: Optional[str], password: str) -> None:
    rows = [["key", "type", "encoding", "value"], [NAMESPACE, "namespace", "", ""],
            [KEY_DEVICE_KEY, "data", "string", key]]
    if ssid is not None:
        rows.append([KEY_WIFI_SSID, "data", "string", ssid])
        if password:  # an open network has no password row; the firmware accepts its absence
            rows.append([KEY_WIFI_PASSWORD, "data", "string", password])
    with open(path, "w", newline="", encoding="utf-8") as handle:
        csv.writer(handle).writerows(rows)


def scrub(path: Path) -> None:
    try:
        size = path.stat().st_size
        with open(path, "r+b") as handle:
            handle.write(b"\x00" * size)
            handle.flush()
            os.fsync(handle.fileno())
    except OSError:
        pass


def nvs_generator_command() -> List[str]:
    idf_path = os.environ.get("IDF_PATH")
    if idf_path:
        script = Path(idf_path) / "components" / "nvs_flash" / "nvs_partition_generator" / "nvs_partition_gen.py"
        if script.is_file():
            return [sys.executable, str(script)]
    return [sys.executable, "-m", "esp_idf_nvs_partition_gen"]


def build_image(key: str, ssid: Optional[str], password: str, size: int, directory: Path) -> Path:
    csv_path = directory / "nvs.csv"
    image_path = directory / "nvs.bin"
    write_csv(csv_path, key, ssid, password)
    try:
        command = nvs_generator_command() + ["generate", str(csv_path), str(image_path), hex(size)]
        result = subprocess.run(command, capture_output=True, text=True)
    except OSError as error:
        raise ToolError(f"cannot run the NVS generator: {error}") from error
    finally:
        scrub(csv_path)
    if result.returncode != 0 or not image_path.is_file():
        raise ToolError("NVS image generation failed (set IDF_PATH and use the ESP-IDF Python environment):\n"
                        + result.stdout + result.stderr)
    return image_path


def flash_image(port: str, offset: int, image: Path) -> None:
    command = [sys.executable, "-m", "esptool", "--chip", "esp32c5", "--port", port,
               "write-flash", hex(offset), str(image)]
    try:
        result = subprocess.run(command, capture_output=True, text=True)
    except OSError as error:
        raise ToolError(f"cannot run esptool: {error}") from error
    if result.returncode != 0:
        raise ToolError("esptool failed:\n" + result.stderr + result.stdout)


# --- CLI ----------------------------------------------------------------------------------------------

def read_wifi_password(env_name: Optional[str]) -> str:
    if env_name:
        value = os.environ.get(env_name)
        if value is None:
            raise UserError(f"environment variable {env_name} is not set")
        return value
    first = getpass.getpass("Wi-Fi password (empty for an open network): ")
    if first != getpass.getpass("Repeat Wi-Fi password: "):
        raise UserError("the Wi-Fi passwords do not match")
    return first


def print_key(key: str) -> None:
    line = f"  {key}"
    title = "Device key - write it on the board label; it is not stored on this PC:"
    width = max(len(title), len(line)) + 2
    print("+" + "-" * width + "+")
    print("| " + title.ljust(width - 1) + "|")
    print("| " + line.ljust(width - 1) + "|")
    print("+" + "-" * width + "+")
    print("Setup access point: LunaTrack-XXXX-Setup (XXXX = last two MAC bytes)")


def selftest() -> int:
    words = load_wordlist()
    allowed = set("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz-")
    for _ in range(1000):
        key = generate_key(words)
        assert KEY_MIN_BYTES <= len(key) <= KEY_MAX_BYTES, key
        assert set(key) <= allowed, key
    bits = KEY_WORDS * math.log2(len(words))
    assert bits >= 100
    print(f"selftest ok: 1000 keys, {KEY_MIN_BYTES}-{KEY_MAX_BYTES} bytes, entropy {bits:.1f} bits")
    return EXIT_OK


def run(args: argparse.Namespace) -> int:
    if not args.output and not args.port:
        raise UserError("--port is required unless --output is given")
    if args.wifi_password_env and args.wifi_ssid is None:
        raise UserError("--wifi-password-env needs --wifi-ssid")

    ssid = validate_ssid(args.wifi_ssid) if args.wifi_ssid is not None else None
    password = validate_wifi_password(read_wifi_password(args.wifi_password_env)) if ssid is not None else ""

    if args.key_env:
        value = os.environ.get(args.key_env)
        if value is None:
            raise UserError(f"environment variable {args.key_env} is not set")
        key = validate_key(value)
    else:
        key = generate_key(load_wordlist())

    offset, size = read_nvs_partition()

    if not args.output and not args.yes:
        print(f"WARNING: flashing replaces the whole NVS partition at {hex(offset)} ({size} bytes): stored Wi-Fi\n"
              "settings, paired sessions, device settings and the saved capture profile are erased.")
        if input("Proceed? [y/N] ").strip().lower() not in ("y", "yes"):
            print("aborted")
            return EXIT_USER

    with tempfile.TemporaryDirectory() as directory:
        image = build_image(key, ssid, password, size, Path(directory))
        if args.output:
            Path(args.output).write_bytes(image.read_bytes())
            print(f"NVS image written to {args.output} ({size} bytes, not flashed).")
            print("The file holds the device key and any Wi-Fi password in plain text: do not commit or share it.")
        else:
            flash_image(args.port, offset, image)
            print(f"NVS partition flashed to {args.port}.")
        scrub(image)

    print_key(key)
    return EXIT_OK


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--selftest", action="store_true", help="check the key generator offline")
    parser.add_argument("--port", metavar="PORT", help="serial port for flashing, e.g. COM4")
    parser.add_argument("--wifi-ssid", metavar="SSID", help="station Wi-Fi SSID to store (password is prompted for)")
    parser.add_argument("--wifi-password-env", metavar="VAR", help="read the Wi-Fi password from this environment variable")
    parser.add_argument("--key-env", metavar="VAR", help="use the existing device key in this environment variable")
    parser.add_argument("--output", metavar="FILE", help="only write the NVS image to FILE, do not flash")
    parser.add_argument("--yes", action="store_true", help="skip the confirmation prompt")
    args = parser.parse_args()

    if args.selftest:
        return selftest()
    try:
        return run(args)
    except UserError as error:
        print(f"error: {error}", file=sys.stderr)
        return EXIT_USER
    except ToolError as error:
        print(f"error: {error}", file=sys.stderr)
        return EXIT_TOOL
    except KeyboardInterrupt:
        print("aborted", file=sys.stderr)
        return EXIT_USER


if __name__ == "__main__":
    sys.exit(main())

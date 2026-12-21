#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Read-only Snowfox 61M v1.5 firmware release resolver (Phase 16).

The existing USB device descriptor is the firmware release source: QMK turns
``keyboards/kemove/snowfox/v1_5/keyboard.json`` ``usb.device_version`` into
``DEVICE_VER`` (generated ``info_config.h``) and the descriptor
``DeviceDescriptor.ReleaseNumber``. For v0.9.8 that is 0x0098, which decodes
to 0.9.8.

This tool resolves and cross-checks that metadata without device I/O, EEPROM
writes, builds, flashing, or network access. It is the documented local
fallback for the native VIA UI limitation (no verified read-only dynamic
version label; no new protocol was added).

Usage (from the repository root):
    python3 tools/snowfox/firmware_version.py
    python3 tools/snowfox/firmware_version.py --build-dir .build/snowfox-check
    python3 tools/snowfox/firmware_version.py --elf BUILD/kemove_snowfox_v1_5_via.elf
    python3 tools/snowfox/firmware_version.py --json report.json

Exit status: 0 = resolved and all supplied metadata agree, 1 = invalid or
mismatched metadata.
"""

import argparse
import json
from pathlib import Path
import re
import struct
import sys

ROOT = Path(__file__).resolve().parents[2]
KEYBOARD_JSON = ROOT / "keyboards/kemove/snowfox/v1_5/keyboard.json"
INFO_CONFIG_TARGETS = (
    "obj_kemove_snowfox_v1_5_default/src/info_config.h",
    "obj_kemove_snowfox_v1_5_via/src/info_config.h",
)


class VersionError(Exception):
    """The metadata is missing, malformed, or inconsistent."""


def parse_version(text):
    """Validate a QMK USB release string and return its numeric fields."""
    if not isinstance(text, str):
        raise VersionError(f"device release must be a string, got {text!r}")
    match = re.fullmatch(r"([0-9]{1,2})\.([0-9])\.([0-9])", text.strip())
    if not match:
        raise VersionError(
            f"invalid USB device release {text!r}; expected major(0-99).minor(0-9).patch(0-9)")
    major, minor, patch = [int(part) for part in match.groups()]
    return major, minor, patch


def version_to_bcd(text):
    """Encode a release string exactly like QMK's bcd_version generator."""
    major, minor, patch = parse_version(text)
    # QMK emits 0x{major.zfill(2)}{minor}{revision}; the validated fields are
    # BCD digits, so the hex literal equals the USB bcdDevice value.
    return int(f"{major:02d}{minor}{patch}", 16)


def decode_bcd(value):
    """Decode a USB bcdDevice value of the form 0xMMmn (BCD digits)."""
    if not isinstance(value, int) or not 0 <= value <= 0xFFFF:
        raise VersionError(f"invalid USB bcdDevice value {value!r}")
    digits = (
        ("major high", (value >> 12) & 0xF),
        ("major low", (value >> 8) & 0xF),
        ("minor", (value >> 4) & 0xF),
        ("patch", value & 0xF),
    )
    for name, digit in digits:
        if digit > 9:
            raise VersionError(f"USB bcdDevice 0x{value:04X} has non-BCD {name} digit {digit}")
    major = digits[0][1] * 10 + digits[1][1]
    return f"{major}.{digits[2][1]}.{digits[3][1]}"


def read_keyboard_json(path=KEYBOARD_JSON):
    """Resolve usb.device_version from keyboard.json."""
    path = Path(path)
    try:
        data = json.loads(path.read_text())
        text = data["usb"]["device_version"]
    except (OSError, json.JSONDecodeError, KeyError, TypeError) as error:
        raise VersionError(f"cannot read usb.device_version from {path}: {error}")
    bcd = version_to_bcd(text)
    decoded = decode_bcd(bcd)
    if decoded != text.strip():
        raise VersionError(f"version round trip failed for {text!r}: 0x{bcd:04X} decodes to {decoded!r}")
    return {
        "kind": "keyboard_json",
        "source": str(path),
        "version": decoded,
        "decoded": decoded,
        "bcd_device": bcd,
    }


def read_info_config(path):
    """Read DEVICE_VER from a QMK-generated info_config.h."""
    path = Path(path)
    try:
        text = path.read_text()
    except OSError as error:
        raise VersionError(f"cannot read {path}: {error}")
    match = re.search(r"^\s*#\s*define\s+DEVICE_VER\s+(0[xX][0-9a-fA-F]+|[0-9]+)\b",
                      text, re.MULTILINE)
    if not match:
        raise VersionError(f"DEVICE_VER not found in {path}")
    bcd = int(match.group(1), 0)
    decoded = decode_bcd(bcd)
    return {
        "kind": "info_config",
        "source": str(path),
        "version": decoded,
        "decoded": decoded,
        "bcd_device": bcd,
    }


def read_elf_device_descriptor(path):
    """Read DeviceDescriptor.ReleaseNumber from a built ELF image."""
    path = Path(path)
    tools_dir = str(Path(__file__).resolve().parent)
    if tools_dir not in sys.path:
        sys.path.insert(0, tools_dir)
    try:
        import usb_metadata_check as umc
        elf = umc.parse_elf(path)
        symbols = umc.global_object(elf, "DeviceDescriptor")
        if len(symbols) != 1:
            raise VersionError(
                f"{path}: expected one DeviceDescriptor symbol, found {len(symbols)}")
        descriptor = umc.symbol_bytes(elf, symbols[0])
        if descriptor is None or len(descriptor) < 18:
            raise VersionError(f"{path}: DeviceDescriptor is truncated or unreadable")
        if descriptor[0] != 18 or descriptor[1] != 1:
            raise VersionError(f"{path}: unexpected DeviceDescriptor header")
        bcd = struct.unpack_from("<H", descriptor, 12)[0]
        decoded = decode_bcd(bcd)
        return {
            "kind": "elf_device_descriptor",
            "source": str(path),
            "version": decoded,
            "decoded": decoded,
            "bcd_device": bcd,
        }
    except VersionError:
        raise
    except Exception as error:
        raise VersionError(f"cannot read DeviceDescriptor from {path}: {error}")


def resolve(keyboard_json=KEYBOARD_JSON, build_dir=None, elfs=()):
    """Resolve the release from source metadata and optional built artifacts."""
    source = read_keyboard_json(keyboard_json)
    checks = [{
        "kind": source["kind"],
        "source": source["source"],
        "version": source["version"],
        "bcd_device": source["bcd_device"],
    }]
    if build_dir is not None:
        build_dir = Path(build_dir)
        found = False
        for rel in INFO_CONFIG_TARGETS:
            path = build_dir / rel
            if not path.is_file():
                continue
            found = True
            info = read_info_config(path)
            if info["bcd_device"] != source["bcd_device"]:
                raise VersionError(
                    f"metadata mismatch: {path} has 0x{info['bcd_device']:04X} "
                    f"({info['decoded']}), keyboard.json has 0x{source['bcd_device']:04X} "
                    f"({source['decoded']})")
            checks.append({
                "kind": info["kind"],
                "source": info["source"],
                "version": info["version"],
                "bcd_device": info["bcd_device"],
            })
        if not found:
            raise VersionError(
                f"no generated info_config.h under {build_dir}; expected one of "
                + ", ".join(INFO_CONFIG_TARGETS))
    if isinstance(elfs, (str, Path)):
        elfs = (elfs,)
    for elf_path in elfs:
        info = read_elf_device_descriptor(elf_path)
        if info["bcd_device"] != source["bcd_device"]:
            raise VersionError(
                f"metadata mismatch: {elf_path} DeviceDescriptor.ReleaseNumber is "
                f"0x{info['bcd_device']:04X} ({info['decoded']}), keyboard.json has "
                f"0x{source['bcd_device']:04X} ({source['decoded']})")
        checks.append({
            "kind": info["kind"],
            "source": info["source"],
            "version": info["version"],
            "bcd_device": info["bcd_device"],
        })
    return {
        "version": source["decoded"],
        "decoded": source["decoded"],
        "bcd_device": source["bcd_device"],
        "bcd_device_hex": f"0x{source['bcd_device']:04X}",
        "source": source["source"],
        "verified": checks[1:],
        "checks": checks,
        "read_only": True,
        "native_via_ui_verified": False,
        "ui_limitation": (
            "Native VIA UI display of the USB bcdDevice release or a dynamic "
            "read-only version label was not verified offline; use this local "
            "read-only metadata resolver or the host OS USB descriptor view."
        ),
    }


def format_result(result):
    lines = [
        f"Snowfox 61M firmware {result['decoded']} "
        f"(USB bcdDevice {result['bcd_device_hex']})"
    ]
    lines.append(f"  source: {result['source']}")
    for check in result["verified"]:
        lines.append(
            f"  verified {check['kind']}: {check['source']} -> "
            f"{check['version']} (0x{check['bcd_device']:04X})")
    lines.append(f"  UI limitation: {result['ui_limitation']}")
    return "\n".join(lines)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--keyboard-json", default=str(KEYBOARD_JSON),
                        help="keyboard.json metadata path (default: board keyboard.json)")
    parser.add_argument("--build-dir", help="cross-check generated info_config.h files")
    parser.add_argument("--elf", action="append", default=[],
                        help="cross-check a built ELF's DeviceDescriptor (repeatable)")
    parser.add_argument("--json", type=Path, help="also write the machine-readable report")
    args = parser.parse_args(argv)
    try:
        result = resolve(args.keyboard_json, args.build_dir, args.elf)
    except VersionError as error:
        print(f"firmware version error: {error}", file=sys.stderr)
        return 1
    if args.json:
        args.json.write_text(json.dumps(result, indent=2) + "\n")
    print(format_result(result))
    return 0


if __name__ == "__main__":
    sys.exit(main())

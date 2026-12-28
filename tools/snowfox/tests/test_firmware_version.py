# SPDX-License-Identifier: GPL-2.0-or-later
"""Focused Phase 16 tests for the read-only firmware release fallback."""

import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

TOOLS = Path(__file__).resolve().parents[1]
REPO_ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(TOOLS))
import firmware_version as fv  # noqa: E402

BOARD_JSON = REPO_ROOT / "keyboards/kemove/snowfox/v1_5/keyboard.json"
# The release under test comes from the board metadata. The BCD form is checked
# against an independent digit-wise encoding rather than the tool under test.
RELEASE = json.loads(BOARD_JSON.read_text())["usb"]["device_version"]
MAJOR, MINOR, PATCH = (int(part) for part in RELEASE.split("."))
RELEASE_BCD = (MAJOR // 10 << 12) | (MAJOR % 10 << 8) | (MINOR << 4) | PATCH
VIA_JSON = REPO_ROOT / "via-userspace/snowfox-v1.5.json"


def device_descriptor(vid, pid, bcd):
    return (bytes([18, 1]) + struct.pack("<H", 0x0200) + bytes([0, 0, 0, 64])
            + struct.pack("<HHH", vid, pid, bcd) + bytes([0, 0, 0, 1]))


def make_device_descriptor_elf(descriptor, symbol_name=b"DeviceDescriptor"):
    """Minimal ELF32 LE with .rodata, .strtab, .symtab and .shstrtab."""
    rodata = bytes(descriptor)
    strtab = b"\0" + symbol_name + b"\0"
    symtab = b"\0" * 16 + struct.pack(
        "<IIIBBH", 1, 0x2000, len(rodata), (1 << 4) | 1, 0, 1)
    shstr = b"\0.rodata\0.strtab\0.symtab\0.shstrtab\0"
    name_rodata = shstr.index(b".rodata")
    name_strtab = shstr.index(b".strtab")
    name_symtab = shstr.index(b".symtab")
    name_shstr = shstr.index(b".shstrtab")

    rodata_off = 52
    strtab_off = rodata_off + len(rodata)
    symtab_off = strtab_off + len(strtab)
    shstr_off = symtab_off + len(symtab)
    shoff = (shstr_off + len(shstr) + 3) & ~3
    ident = b"\x7fELF" + bytes([1, 1, 1, 0]) + b"\0" * 8
    header = struct.pack(
        "<16sHHIIIIIHHHHHH", ident, 1, 40, 1, 0, 0, shoff, 0,
        52, 0, 0, 40, 5, 4)

    def section(name, kind, flags, addr, offset, size, link=0, info=0,
                align=1, entsize=0):
        return struct.pack("<10I", name, kind, flags, addr, offset, size,
                           link, info, align, entsize)

    sections = [
        b"\0" * 40,
        section(name_rodata, 1, 2, 0x2000, rodata_off, len(rodata), align=4),
        section(name_strtab, 3, 0, 0, strtab_off, len(strtab)),
        section(name_symtab, 2, 0, 0, symtab_off, len(symtab), link=2, info=1,
                align=4, entsize=16),
        section(name_shstr, 3, 0, 0, shstr_off, len(shstr)),
    ]
    image = bytearray(header + rodata + strtab + symtab + shstr)
    image.extend(b"\0" * (shoff - len(image)))
    image.extend(b"".join(sections))
    return bytes(image)


class FirmwareVersionTests(unittest.TestCase):
    def test_current_device_release_and_bcd_decode(self):
        result = fv.resolve(BOARD_JSON)
        self.assertEqual(result["decoded"], RELEASE)
        self.assertEqual(result["bcd_device"], RELEASE_BCD)
        self.assertEqual(result["bcd_device_hex"], f"0x{RELEASE_BCD:04X}")
        self.assertEqual(fv.decode_bcd(0x0098), "0.9.8")
        # A distributed build must never reuse the v0.9.8 stable number.
        self.assertGreater(result["bcd_device"], 0x0098)
        self.assertTrue(result["read_only"])
        self.assertFalse(result["native_via_ui_verified"])
        self.assertIn("not verified offline", result["ui_limitation"])

    def test_second_version_round_trip(self):
        self.assertEqual(fv.version_to_bcd("1.2.3"), 0x0123)
        self.assertEqual(fv.decode_bcd(0x0123), "1.2.3")
        self.assertEqual(fv.version_to_bcd("12.3.4"), 0x1234)
        self.assertEqual(fv.decode_bcd(0x1234), "12.3.4")
        for bad in ("0.10.0", "0.9.10", "1.2", "1.2.3.4", " 1.2.3x", ""):
            with self.subTest(bad=bad):
                with self.assertRaises(fv.VersionError):
                    fv.version_to_bcd(bad)
        for bad in (0x00A8, 0x0F00, 0xFFFF, -1, 0x10000):
            with self.subTest(bad=bad):
                with self.assertRaises(fv.VersionError):
                    fv.decode_bcd(bad)

    def test_second_version_metadata_files_and_mismatch(self):
        with tempfile.TemporaryDirectory(prefix="snowfox-version-") as tmp:
            work = Path(tmp)
            keyboard = work / "keyboard.json"
            data = json.loads(BOARD_JSON.read_text())
            data["usb"]["device_version"] = "1.2.3"
            keyboard.write_text(json.dumps(data, indent=2))
            info = work / "info_config.h"
            info.write_text("#define DEVICE_VER 0x0123\n")
            result = fv.resolve(keyboard)
            self.assertEqual(result["decoded"], "1.2.3")
            self.assertEqual(result["bcd_device"], 0x0123)
            self.assertEqual(fv.read_info_config(info)["decoded"], "1.2.3")
            # A built info_config.h mismatch must fail closed.
            built = work / "obj_kemove_snowfox_v1_5_via/src"
            built.mkdir(parents=True)
            (built / "info_config.h").write_text("#define DEVICE_VER 0x0124\n")
            with self.assertRaises(fv.VersionError):
                fv.resolve(keyboard, build_dir=work)
            (built / "info_config.h").write_text("#define DEVICE_VER 0x0123\n")
            checked = fv.resolve(keyboard, build_dir=work)
            self.assertEqual(len(checked["verified"]), 1)
            self.assertEqual(checked["verified"][0]["kind"], "info_config")

    def test_elf_device_descriptor_and_second_version(self):
        with tempfile.TemporaryDirectory(prefix="snowfox-version-elf-") as tmp:
            work = Path(tmp)
            elf = work / "fixture.elf"
            elf.write_bytes(make_device_descriptor_elf(
                device_descriptor(0x1EA7, 0x9005, 0x0123)))
            info = fv.read_elf_device_descriptor(elf)
            self.assertEqual(info["decoded"], "1.2.3")
            self.assertEqual(info["bcd_device"], 0x0123)
            # Mismatch against the real keyboard.json release fails.
            with self.assertRaises(fv.VersionError):
                fv.resolve(BOARD_JSON, elfs=[elf])
            # Matching keyboard.json metadata verifies cleanly.
            keyboard = work / "keyboard.json"
            data = json.loads(BOARD_JSON.read_text())
            data["usb"]["device_version"] = "1.2.3"
            keyboard.write_text(json.dumps(data, indent=2))
            checked = fv.resolve(keyboard, elfs=[elf])
            self.assertEqual(checked["verified"][0]["kind"], "elf_device_descriptor")
            self.assertEqual(checked["decoded"], "1.2.3")
            # Wrong descriptor header or missing symbol fails.
            bad = work / "bad.elf"
            bad.write_bytes(make_device_descriptor_elf(
                b"\x11\x01" + device_descriptor(0x1EA7, 0x9005, 0x0098)[2:]))
            with self.assertRaises(fv.VersionError):
                fv.read_elf_device_descriptor(bad)
            missing = work / "missing.elf"
            missing.write_bytes(make_device_descriptor_elf(
                device_descriptor(0x1EA7, 0x9005, 0x0098), b"OtherSymbol"))
            with self.assertRaises(fv.VersionError):
                fv.read_elf_device_descriptor(missing)

    def test_cli_default_and_second_version(self):
        proc = subprocess.run(
            [sys.executable, str(TOOLS / "firmware_version.py")],
            cwd=REPO_ROOT, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn(f"Snowfox 61M firmware {RELEASE} (USB bcdDevice 0x{RELEASE_BCD:04X})",
                      proc.stdout)
        self.assertIn("UI limitation:", proc.stdout)
        with tempfile.TemporaryDirectory(prefix="snowfox-version-cli-") as tmp:
            work = Path(tmp)
            keyboard = work / "keyboard.json"
            data = json.loads(BOARD_JSON.read_text())
            data["usb"]["device_version"] = "1.2.3"
            keyboard.write_text(json.dumps(data, indent=2))
            out = work / "report.json"
            proc = subprocess.run(
                [sys.executable, str(TOOLS / "firmware_version.py"),
                 "--keyboard-json", str(keyboard), "--json", str(out)],
                cwd=REPO_ROOT, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertIn("1.2.3 (USB bcdDevice 0x0123)", proc.stdout)
            report = json.loads(out.read_text())
            self.assertEqual(report["decoded"], "1.2.3")
            self.assertEqual(report["bcd_device_hex"], "0x0123")
            # Invalid metadata exits nonzero without writing a report.
            data["usb"]["device_version"] = "0.10.0"
            keyboard.write_text(json.dumps(data, indent=2))
            bad_out = work / "bad.json"
            proc = subprocess.run(
                [sys.executable, str(TOOLS / "firmware_version.py"),
                 "--keyboard-json", str(keyboard), "--json", str(bad_out)],
                cwd=REPO_ROOT, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            self.assertNotEqual(proc.returncode, 0)
            self.assertFalse(bad_out.exists())
            self.assertIn("firmware version error", proc.stderr)

    def test_via_definition_has_no_hardcoded_version_or_fake_control(self):
        raw = VIA_JSON.read_text()
        self.assertNotIn(RELEASE, raw)
        data = json.loads(raw)
        def walk(items):
            for item in items:
                content = item.get("content")
                if isinstance(content, list) and content and isinstance(content[0], str):
                    yield item
                elif isinstance(content, list):
                    yield from walk(content)
        controls = list(walk(data["menus"]))
        self.assertFalse(any("version" in item["label"].lower() or
                             "version" in item["content"][0].lower()
                             for item in controls))
        self.assertEqual(len(data["customKeycodes"]), 11)
        self.assertEqual([c["shortName"] for c in data["customKeycodes"]],
                         ["BT1", "BT2", "BT3", "Reset", "Link", "Battery",
                          "Shot", "Mac", "Win", "F Lock", "Update"])


if __name__ == "__main__":
    unittest.main()

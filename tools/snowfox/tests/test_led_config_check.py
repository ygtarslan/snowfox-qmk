# SPDX-License-Identifier: GPL-2.0-or-later
"""Fixture tests for tools/snowfox/led_config_check.py and the Phase 10
g_led_config const opt-in (generator + rgb_matrix.h).

Placement fixtures are tiny Cortex-M0 ELFs built by the discovered Arm
toolchain into temporary directories (never flashed). They carry the real
keyboard.json-derived 255-byte payload so the check's byte comparison,
section-flag inspection and residual-RAM-copy scan are exercised against
genuine ELF structure, including the weak-'V' nm case. Negative controls:
a symbol left in RAM, a changed map byte, a writable section flag patched
into a disposable ELF copy, and a residual RAM copy under another name.

Generation tests run the real QMK generator with the option on (Snowfox),
off (an unrelated keyboard) and toggled on a disposable copy of the board.

Run from the repository root:
    python3 -m unittest discover -s tools/snowfox/tests -v
"""

from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
import json
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from threading import Barrier
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import check  # noqa: E402
import led_config_check as lcc  # noqa: E402

FLASH_ORIGIN = 0x2000
RAM_ORIGIN = 0x10000200


def payload_directive(blob):
    return "\n".join("    .byte " + ", ".join(f"0x{b:02x}" for b in blob[i:i + 8])
                     for i in range(0, len(blob), 8))


def fixture_ld():
    return f"""
MEMORY {{
    flash0 : org = 0x{FLASH_ORIGIN:08x}, len = 56k
    ram0   : org = 0x{RAM_ORIGIN:08x}, len = 7648
}}
SECTIONS {{
    .text : {{ *(.text*) }} > flash0
    .rodata : {{ *(.rodata*) }} > flash0
    .data : {{ *(.data*) }} > ram0 AT> flash0
}}
"""


def fixture_asm(payload, placement, extra_ram_copy=False, symbol_name="g_led_config"):
    """placement: 'flash' (read-only) or 'ram' (writable .data, flash LMA)."""
    section = ('.rodata.g_led_config, "a", %progbits' if placement == "flash"
               else '.data.g_led_config, "aw", %progbits')
    copy = f"""
    .section .data.ram_copy, "aw", %progbits
    .global ram_copy_blob
    .type ram_copy_blob, %object
ram_copy_blob:
{payload_directive(payload)}
    .size ram_copy_blob, . - ram_copy_blob
""" if extra_ram_copy else ""
    return f"""
    .syntax unified
    .cpu cortex-m0
    .thumb
    .section .text, "ax", %progbits
    .thumb_func
    .global dummy_fn
    .type dummy_fn, %function
dummy_fn:
    bx lr
    .size dummy_fn, . - dummy_fn
    .section {section}
    .weak {symbol_name}
    .type {symbol_name}, %object
{symbol_name}:
{payload_directive(payload)}
    .size {symbol_name}, . - {symbol_name}
{copy}
"""


def build_led_fixture(work, toolchain, name, payload, placement,
                      extra_ram_copy=False, symbol_name="g_led_config"):
    work = Path(work) / name
    work.mkdir(parents=True, exist_ok=True)
    source = work / f"{name}.S"
    ldscript = work / f"{name}.ld"
    elf = work / "kemove_snowfox_v1_5_default.elf"
    binary = work / "kemove_snowfox_v1_5_default.bin"
    source.write_text(fixture_asm(payload, placement, extra_ram_copy, symbol_name))
    ldscript.write_text(fixture_ld())
    arm = toolchain["arm_bin"]
    env = {"PATH": str(arm)}
    proc = subprocess.run(
        [str(arm / "arm-none-eabi-gcc"), "-mcpu=cortex-m0", "-mthumb",
         "-nostdlib", "-ffreestanding", f"-Wl,-T,{ldscript}", str(source),
         "-o", str(elf)],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=env)
    if proc.returncode != 0:
        raise RuntimeError(f"led fixture link failed:\n{proc.stdout}")
    subprocess.run([str(arm / "arm-none-eabi-objcopy"), "-O", "binary",
                    str(elf), str(binary)], check=True, env=env)
    return {"elf": elf, "bin": binary}


def patch_section_writable(elf_path, section_name):
    """Disposable-copy mutation: set SHF_WRITE on one section header."""
    data = bytearray(elf_path.read_bytes())
    e_shoff, = struct.unpack_from("<I", data, 0x20)
    e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", data, 0x2E)
    headers = [struct.unpack_from("<10I", data, e_shoff + i * e_shentsize)
               for i in range(e_shnum)]
    strtab = headers[e_shstrndx]
    names = data[strtab[4]:strtab[4] + strtab[5]]
    for i, sh in enumerate(headers):
        end = names.index(b"\0", sh[0])
        if names[sh[0]:end].decode() == section_name:
            struct.pack_into("<I", data, e_shoff + i * e_shentsize + 8,
                             sh[2] | lcc.SHF_WRITE)
            elf_path.write_bytes(data)
            return
    raise RuntimeError(f"section {section_name} not found in {elf_path}")


def corrupt_payload_byte(elf_path, toolchain, offset_from_symbol):
    """Disposable-copy mutation: flip one payload byte in the ELF file image."""
    facts = lcc.placement_facts(toolchain, None, elf_path, None, None)
    sec = facts["section"]
    off = sec["offset"] + (facts["addr"] - sec["addr"]) + offset_from_symbol
    data = bytearray(elf_path.read_bytes())
    data[off] ^= 0x01
    elf_path.write_bytes(data)


class LayoutExpectationTests(unittest.TestCase):
    """keyboard.json remains the single layout source for the check."""

    @classmethod
    def setUpClass(cls):
        cls.root = check.repo_root()
        cls.layout = lcc.expected_layout(cls.root)

    def test_shape_matches_board(self):
        self.assertEqual((self.layout["rows"], self.layout["cols"]), (8, 9))
        self.assertEqual(self.layout["led_count"], 61)
        self.assertEqual(self.layout["holes"], 11)
        self.assertEqual(self.layout["matrix_bytes"], 72)
        self.assertEqual(self.layout["coordinate_bytes"], 122)
        self.assertEqual(self.layout["flag_bytes"], 61)
        self.assertEqual(self.layout["expected_size"], 255)
        self.assertEqual(len(self.layout["payload"]), 255)

    def test_every_region_byte_is_covered(self):
        payload = self.layout["payload"]
        self.assertTrue(all(r["match"] for r in
                            lcc.region_match(payload, self.layout).values()))
        # One changed byte in each region must be attributed to that region.
        offsets = {"matrix_co": 0, "point": 72, "flags": 72 + 122}
        for region, offset in offsets.items():
            mutated = bytearray(payload)
            mutated[offset] ^= 0x01
            result = lcc.region_match(bytes(mutated), self.layout)
            self.assertFalse(result[region]["match"], region)
            for other, r in result.items():
                if other != region:
                    self.assertTrue(r["match"], other)

    def test_holes_are_no_led(self):
        matrix = self.layout["regions"]["matrix_co"]
        self.assertEqual(matrix.count(255), 11)
        # Named v0.9.8 destinations still resolve through the matrix.
        self.assertEqual(matrix[0 * 9 + 1], 1)    # physical 1 / warning pixel
        self.assertEqual(matrix[2 * 9 + 0], 28)   # Caps Lock
        self.assertEqual(matrix[6 * 9 + 7], 60)   # F-row lock
        self.assertEqual(matrix[1 * 9 + 1], 15)   # Mac profile marker
        self.assertEqual(matrix[1 * 9 + 2], 16)   # Windows profile marker


class PlacementFixtureTests(unittest.TestCase):
    """Real-ELF placement checks on synthetic Snowfox-shaped fixtures."""

    @classmethod
    def setUpClass(cls):
        cls.root = check.repo_root()
        try:
            cls.toolchain = check.discover_toolchain(cls.root)
        except check.CheckError as error:
            raise unittest.SkipTest(str(error))
        cls.layout = lcc.expected_layout(cls.root)
        cls.payload = cls.layout["payload"]
        cls.work = tempfile.TemporaryDirectory(prefix="snowfox-ledcfg-")
        work = Path(cls.work.name)
        cls.flash = build_led_fixture(work, cls.toolchain, "flash",
                                      cls.payload, "flash")
        cls.ram = build_led_fixture(work, cls.toolchain, "ram",
                                    cls.payload, "ram")
        cls.copy = build_led_fixture(work, cls.toolchain, "ramcopy",
                                     cls.payload, "flash", extra_ram_copy=True)
        cls.absent = build_led_fixture(work, cls.toolchain, "absent",
                                       cls.payload, "flash",
                                       symbol_name="other_led_blob")
        # Disposable mutated copies (never the originals).
        cls.corrupt = build_led_fixture(work, cls.toolchain, "corrupt",
                                        cls.payload, "flash")
        corrupt_payload_byte(cls.corrupt["elf"], cls.toolchain, 0)  # matrix byte
        cls.corrupt_coord = build_led_fixture(work, cls.toolchain, "corrupt-coord",
                                              cls.payload, "flash")
        corrupt_payload_byte(cls.corrupt_coord["elf"], cls.toolchain, 72)
        cls.writable = build_led_fixture(work, cls.toolchain, "writable",
                                         cls.payload, "flash")
        patch_section_writable(cls.writable["elf"], ".rodata")

    @classmethod
    def tearDownClass(cls):
        cls.work.cleanup()

    def check_fixture(self, fixture, reference=None):
        return lcc.check_target(self.toolchain, self.root, fixture["elf"].parent,
                                "default", self.layout, reference)

    def codes(self, target):
        return {f["code"]: f["passed"] for f in target["findings"]}

    def test_flash_fixture_passes_every_check(self):
        target = self.check_fixture(self.flash)
        self.assertTrue(target["passed"], target["findings"])
        self.assertEqual(target["facts"]["nm_letters"], ["V"])
        self.assertEqual(target["facts"]["bind"], "WEAK")
        self.assertFalse(target["facts"]["section"]["writable"])

    def test_ram_fixture_fails_placement(self):
        target = self.check_fixture(self.ram)
        self.assertFalse(target["passed"])
        codes = self.codes(target)
        for failed in ("flash-address", "readonly-section", "no-ram-relocation",
                       "no-residual-ram-copy"):
            self.assertFalse(codes[failed], failed)
        # The bytes themselves are still the correct layout.
        self.assertTrue(codes["layout-matches-keyboard-json"])

    def test_changed_matrix_byte_fails(self):
        target = self.check_fixture(self.corrupt)
        self.assertFalse(target["passed"])
        codes = self.codes(target)
        self.assertFalse(codes["layout-matches-keyboard-json"])
        self.assertFalse(target["region_match"]["matrix_co"]["match"])
        self.assertTrue(target["region_match"]["point"]["match"])
        self.assertTrue(target["region_match"]["flags"]["match"])

    def test_changed_coordinate_byte_fails(self):
        target = self.check_fixture(self.corrupt_coord)
        self.assertFalse(target["passed"])
        self.assertFalse(target["region_match"]["point"]["match"])
        self.assertTrue(target["region_match"]["matrix_co"]["match"])

    def test_writable_section_flag_fails_even_in_flash(self):
        target = self.check_fixture(self.writable)
        self.assertFalse(target["passed"])
        codes = self.codes(target)
        self.assertTrue(codes["flash-address"])
        self.assertFalse(codes["readonly-section"])
        # nm still reports the weak object letter; flags decide.
        self.assertEqual(target["facts"]["nm_letters"], ["V"])

    def test_residual_ram_copy_fails(self):
        target = self.check_fixture(self.copy)
        self.assertFalse(target["passed"])
        self.assertFalse(self.codes(target)["no-residual-ram-copy"])
        self.assertIn(".data", target["facts"]["residual_writable_sections"])

    def test_missing_symbol_fails(self):
        target = self.check_fixture(self.absent)
        self.assertFalse(target["passed"])
        self.assertFalse(self.codes(target)["symbol-present"])

    def test_reference_bytes_match_and_ram_recovery(self):
        target = self.check_fixture(self.flash, reference=self.ram["elf"].parent)
        self.assertTrue(target["passed"], target["findings"])
        ref = target["reference"]
        self.assertTrue(ref["bytes_match"])
        self.assertTrue(ref["writable"])
        self.assertEqual(ref["ram_bytes_recovered"], 255)

    def test_reference_mismatch_fails(self):
        target = self.check_fixture(self.corrupt, reference=self.ram["elf"].parent)
        self.assertFalse(target["passed"])
        self.assertFalse(self.codes(target)["reference-bytes-match"])

    def test_cli_pass_and_fail_exit_codes(self):
        work = Path(self.work.name)
        for variant, fixture, expected in (("pass", self.flash, 0),
                                           ("fail", self.ram, 1)):
            build = work / f"cli-{variant}"
            build.mkdir(exist_ok=True)
            for keymap in ("default", "via"):
                for kind in ("elf", "bin"):
                    shutil.copyfile(fixture[kind],
                                    build / f"kemove_snowfox_v1_5_{keymap}.{kind}")
            json_out = build / "results.json"
            proc = subprocess.run(
                [sys.executable, str(self.root / "tools" / "snowfox" /
                                     "led_config_check.py"),
                 "--build-dir", str(build), "--json", str(json_out)],
                cwd=self.root, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                text=True)
            self.assertEqual(proc.returncode, expected, proc.stdout)
            results = json.loads(json_out.read_text())
            self.assertEqual(results["status"], "PASS" if expected == 0 else "FAIL")
            self.assertEqual(len(results["targets"]), 2)


@contextmanager
def disposable_keyboard(source, keyboards):
    with tempfile.TemporaryDirectory(prefix="snowfoxledgen", dir=keyboards) as name:
        board = Path(name)
        shutil.copytree(source, board, dirs_exist_ok=True)
        yield board


class GenerationOptInTests(unittest.TestCase):
    """The real generator with the option on, off and toggled."""

    @classmethod
    def setUpClass(cls):
        cls.root = check.repo_root()
        try:
            cls.toolchain = check.discover_toolchain(cls.root)
        except check.CheckError as error:
            raise unittest.SkipTest(str(error))
        cls.qmk = cls.toolchain["venv_bin"] / "qmk"
        if not cls.qmk.is_file():
            raise unittest.SkipTest("qmk CLI not found in the workspace venv")
        cls.env = check.build_env(cls.toolchain, None)

    def generate(self, keyboard):
        with tempfile.TemporaryDirectory(prefix="snowfox-ledgen-") as work:
            out = Path(work) / "keyboard.c"
            proc = subprocess.run(
                [str(self.qmk), "generate-keyboard-c", "--quiet",
                 "--keyboard", keyboard, "--output", str(out)],
                cwd=self.root, env=self.env, stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT, text=True)
            self.assertEqual(proc.returncode, 0, proc.stdout)
            return out.read_text()

    def test_snowfox_generation_is_weak_const(self):
        text = self.generate("kemove/snowfox/v1_5")
        self.assertIn("__attribute__ ((weak)) const led_config_t g_led_config = {",
                      text)
        self.assertIn('#ifdef RGB_MATRIX_ENABLE', text)
        # The matrix block must still carry the 11 NO_LED holes.
        block = text.split("g_led_config = {", 1)[1]
        lines = block.splitlines()
        start = next(i for i, l in enumerate(lines) if l.strip() == "{")
        end = next(i for i in range(start + 1, len(lines))
                   if lines[i].strip() == "},")
        rows = [re.fullmatch(r"\s*\{(.*)\},", l).group(1)
                for l in lines[start + 1:end]]
        self.assertEqual(len(rows), 8)
        entries = [v.strip() for row in rows for v in row.split(",")]
        self.assertEqual(len(entries), 72)
        self.assertEqual(entries.count("NO_LED"), 11)

    def test_unrelated_keyboard_generation_stays_mutable(self):
        text = self.generate("decent/numpad")
        self.assertIn("__attribute__ ((weak)) led_config_t g_led_config = {", text)
        self.assertNotIn("const led_config_t", text)

    def test_toggle_on_disposable_board_copy(self):
        with disposable_keyboard(self.root / check.BOARD_DIR, self.root / "keyboards") as board:
            config = board / "config.h"
            original = config.read_text()
            self.assertIn("#define RGB_MATRIX_LED_CONFIG_CONST", original)
            # Off: remove the opt-in from the disposable copy only.
            config.write_text(original.replace(
                "#define RGB_MATRIX_LED_CONFIG_CONST",
                "// #define RGB_MATRIX_LED_CONFIG_CONST"))
            off = self.generate(board.name)
            self.assertIn("__attribute__ ((weak)) led_config_t g_led_config = {",
                          off)
            self.assertNotIn("const led_config_t", off)
            # On: restore it; the same layout becomes weak const.
            config.write_text(original)
            on = self.generate(board.name)
            self.assertIn(
                "__attribute__ ((weak)) const led_config_t g_led_config = {", on)
            # Only the qualifier line differs; the layout is not duplicated.
            off_lines = [l for l in off.splitlines() if l.strip()]
            on_lines = [l for l in on.splitlines() if l.strip()]
            self.assertEqual(len(off_lines), len(on_lines))
            diffs = [(a, b) for a, b in zip(off_lines, on_lines) if a != b]
            self.assertEqual(len(diffs), 1)
            self.assertIn("g_led_config", diffs[0][0])

    def test_disposable_board_preserves_preexisting_fixture(self):
        with tempfile.TemporaryDirectory(prefix="snowfox-led-sentinel-") as work:
            keyboards = Path(work) / "keyboards"
            existing = keyboards / "snowfox10ledcfgfixture"
            existing.mkdir(parents=True)
            sentinel = existing / "keep.txt"
            sentinel.write_bytes(b"pre-existing fixture data\n")
            with disposable_keyboard(self.root / check.BOARD_DIR, keyboards) as board:
                self.assertNotEqual(board, existing)
                self.assertTrue((board / "keyboard.json").is_file())
            self.assertEqual(list(keyboards.iterdir()), [existing])
            self.assertEqual(sentinel.read_bytes(), b"pre-existing fixture data\n")

    def test_concurrent_disposable_boards_are_isolated(self):
        ready = Barrier(2, timeout=30)

        def generate_copy():
            with disposable_keyboard(self.root / check.BOARD_DIR, self.root / "keyboards") as board:
                ready.wait()
                text = self.generate(board.name)
                ready.wait()
                return board, text

        with ThreadPoolExecutor(max_workers=2) as pool:
            first = pool.submit(generate_copy)
            second = pool.submit(generate_copy)
            first_board, first_text = first.result()
            second_board, second_text = second.result()
        self.assertNotEqual(first_board, second_board)
        self.assertEqual(first_text, second_text)
        self.assertIn("const led_config_t g_led_config", first_text)
        self.assertFalse(first_board.exists())
        self.assertFalse(second_board.exists())

    def test_header_extern_matches_opt_in(self):
        header = (self.root / "quantum" / "rgb_matrix" / "rgb_matrix.h").read_text()
        self.assertIn("#ifdef RGB_MATRIX_LED_CONFIG_CONST", header)
        self.assertIn("extern const led_config_t g_led_config;", header)
        self.assertIn("extern led_config_t g_led_config;", header)
        board_config = (self.root / check.BOARD_DIR / "config.h").read_text()
        self.assertIn("#define RGB_MATRIX_LED_CONFIG_CONST", board_config)


if __name__ == "__main__":
    unittest.main()

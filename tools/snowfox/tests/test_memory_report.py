# SPDX-License-Identifier: GPL-2.0-or-later
"""Unit and fixture tests for tools/snowfox/memory_report.py.

No real firmware image or device is used.  The integration test builds the
synthetic Cortex-M0 fixtures from fixtures.py and renames them into the two
Snowfox target names in a temporary directory.
"""

import contextlib
import io
import json
from pathlib import Path
import shutil
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import check  # noqa: E402
import fixtures  # noqa: E402
import memory_report  # noqa: E402


class MapParsingTests(unittest.TestCase):
    def test_parse_map_handles_two_line_sections_fills_and_lma(self):
        text = """Linker script and memory map

.vectors        0x00002000       0x10
 .vectors       0x00002000       0x10 a.o
.text           0x00002010       0x20
 .text.foo      0x00002010       0x10 a.o
 .text.bar
                0x00002020       0x10 b.o
 *fill*         0x00002030        0x0
.data           0x10000e00       0x10 load address 0x00002030
 .data.x        0x10000e00        0x8 a.o
 *fill*         0x10000e08        0x8
.bss            0x10000e10       0x10
 .bss.y         0x10000e10       0x10 a.o
"""
        with tempfile.TemporaryDirectory() as work:
            path = Path(work) / "test.map"
            path.write_text(text)
            parsed = memory_report.parse_map_details(path)
        self.assertEqual(parsed["sections"][".data"]["lma"], 0x2030)
        self.assertEqual(parsed["sections"][".text"]["bytes"], 0x20)
        foo = next(e for e in parsed["entries"] if e["sec"] == ".text.foo")
        bar = next(e for e in parsed["entries"] if e["sec"] == ".text.bar")
        self.assertEqual(foo["obj"], "a.o")
        self.assertEqual(bar["addr"], 0x2020)
        self.assertEqual(bar["obj"], "b.o")
        data_fill = next(f for f in parsed["fills"] if f["out"] == ".data")
        self.assertEqual(data_fill["size"], 8)


class AttributionTests(unittest.TestCase):
    def test_overlapping_merged_string_sections_are_not_double_counted(self):
        entries = [
            {"out": ".rodata", "sec": ".rodata.a", "addr": 0x100, "size": 8, "obj": "a.o"},
            {"out": ".rodata", "sec": ".rodata.b", "addr": 0x100, "size": 4, "obj": "b.o"},
            {"out": ".rodata", "sec": ".rodata.c", "addr": 0x108, "size": 4, "obj": "c.o"},
        ]
        result = memory_report.attribute_interval(entries, ".rodata", 0x100, 0x110)
        self.assertEqual(result["covered"], 12)
        self.assertEqual(sum(result["subsystems"].values()), 12)
        self.assertEqual(sum(result["objects"].values()), 12)
        self.assertEqual(result["objects"]["a.o"], 8)
        self.assertEqual(result["objects"]["c.o"], 4)

    def test_empty_interval_has_stable_shape(self):
        result = memory_report.attribute_interval([], ".text", 0, 16)
        self.assertEqual(result, {"subsystems": {}, "objects": {}, "covered": 0})

    def test_subsystem_classification(self):
        cases = {
            "keyboards/kemove/snowfox/v1_5/v1_5.o": "board:v1_5",
            "radio.o": "board:radio",
            ".build/x/obj_kemove_snowfox_v1_5_via/.build/x/obj_kemove_snowfox_v1_5_via/src/default_keyboard.o":
                "board:keymap_led_config",
            "protocol/chibios/usb_endpoints.o": "QMK USB/ChibiOS glue",
            "usb_descriptor.o": "QMK USB/ChibiOS glue",
            "quantum/nvm/eeprom/nvm_dynamic_keymap.o": "QMK VIA/NVM",
            "quantum/rgb_matrix/rgb_matrix.o": "QMK RGB/color",
            "lib/chibios/os/rt/src/chsys.o": "ChibiOS RT",
            "./lib/chibios/os/common/startup/ARMCMx/compilers/GCC/crt0_v6m.o":
                "ChibiOS startup/port",
            "lib/chibios-contrib/os/hal/ports/LPC/LLD/USB/hal_usb_lld.o": "ChibiOS USB",
            "lib/chibios-contrib/os/hal/ports/LPC/LLD/UART/hal_serial_lld.o": "ChibiOS UART",
            "lib/chibios-contrib/os/hal/ports/LPC/LLD/SPI/hal_spi_lld.o": "ChibiOS SPI",
            "/toolchain/libc_nano.a(libc_a-memset.o)": "libc/libgcc",
            "eeprom_driver.o": "QMK VIA/NVM",
            "protocol/host.o": "QMK host/core",
        }
        for obj, expected in cases.items():
            self.assertEqual(memory_report.classify_subsystem(obj), expected, obj)

    def test_short_obj_strips_nested_build_prefix(self):
        path = (".build/snowfox-09/obj_kemove_snowfox_v1_5_via/.build/snowfox-09/"
                "obj_kemove_snowfox_v1_5_via/src/default_keyboard.o")
        self.assertEqual(memory_report.short_obj(path, "via"), "src/default_keyboard.o")


class StackUsageTests(unittest.TestCase):
    def test_parse_su_and_lookup_compiler_suffix(self):
        with tempfile.TemporaryDirectory() as work:
            obj_dir = Path(work) / "obj_kemove_snowfox_v1_5_via"
            (obj_dir / "keyboards/kemove/snowfox/v1_5").mkdir(parents=True)
            (obj_dir / "keyboards/kemove/snowfox/v1_5/indicators.su").write_text(
                "keyboards/kemove/snowfox/v1_5/indicators.c:92:16:"
                "indicator_release_level.constprop\t8\tstatic\n")
            (obj_dir / "eeprom_driver.su").write_text(
                "drivers/eeprom/eeprom_driver.c:52:6:eeprom_update_block\t24\tdynamic\n")
            frames, dynamic, stats = memory_report.parse_su_dir(obj_dir)
        self.assertEqual(stats, {"files": 2, "lines": 2})
        self.assertEqual(len(dynamic), 1)
        self.assertEqual(dynamic[0]["function"], "eeprom_update_block")
        found = memory_report.lookup_su_frame(
            frames, "keyboards/kemove/snowfox/v1_5/indicators.o",
            "indicator_release_level.constprop.0", ".text.indicator_release_level.constprop.0")
        self.assertEqual(found["bytes"], 8)
        self.assertIsNone(memory_report.lookup_su_frame(frames, "missing.o", "x", ".text.x"))

    def test_cycle_detection_and_longest_path(self):
        adjacency = {1: {2}, 2: {1, 3}, 3: set(), 4: {5}, 5: set(), 6: {6}}
        cycles = memory_report.detect_cycles(adjacency)
        names = {tuple(sorted(cycle)) for cycle in cycles}
        self.assertIn((1, 2), names)
        self.assertIn((6,), names)
        weights = {1: 10, 2: 20, 3: 30, 4: 4, 5: 5}
        paths = memory_report.longest_paths(adjacency, weights, [4, 1], {1, 2, 6})
        self.assertEqual(paths[4]["bytes"], 9)
        self.assertEqual(paths[4]["chain"], [4, 5])
        self.assertEqual(paths[1]["bytes"], 10)

    def test_manual_frames_and_board_priorities_are_present(self):
        self.assertEqual(memory_report.MANUAL_FRAMES["__port_switch"], 36)
        self.assertEqual(memory_report.MANUAL_FRAMES["memcpy"], 8)
        root = check.repo_root()
        priorities = memory_report.board_irq_priorities(root)
        self.assertEqual(priorities["LPC_USB_USB1_IRQ_PRIORITY"], 3)
        self.assertEqual(priorities["LPC_SPI_SPI1_IRQ_PRIORITY"], 2)
        self.assertEqual(priorities["LPC_UART_UART1_IRQ_PRIORITY"], 2)
        self.assertEqual(priorities["LPC_ST_IRQ_PRIORITY_default"], 8)
        self.assertEqual(priorities["cortex_priority_bits"], 2)


class ReportIntegrationTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.root = check.repo_root()
        try:
            cls.toolchain = check.discover_toolchain(cls.root)
        except check.CheckError as error:
            raise unittest.SkipTest(str(error))
        cls.work = tempfile.TemporaryDirectory(prefix="snowfox-memory-")
        work = Path(cls.work.name)
        cls.build_dir = work / "build"
        cls.build_dir.mkdir()
        for key, via, ram_free in (("default", False, 1048), ("via", True, 520)):
            paths = fixtures.build_fixture(work / f"fixture-{key}", cls.toolchain,
                                           via=via, ram_free=ram_free)
            for kind in ("elf", "bin", "map"):
                shutil.copy(paths[kind], cls.build_dir / f"kemove_snowfox_v1_5_{key}.{kind}")

    @classmethod
    def tearDownClass(cls):
        cls.work.cleanup()

    def test_cli_report_reconciles_both_fixture_targets(self):
        out_json = Path(self.work.name) / "report.json"
        stdout, stderr = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
            code = memory_report.main(["--build-dir", str(self.build_dir),
                                       "--json", str(out_json), "--top", "3"])
        self.assertEqual(code, 0, stderr.getvalue())
        report = json.loads(out_json.read_text())
        self.assertEqual(report["status"], "PASS")
        self.assertEqual(len(report["targets"]), 2)
        for target in report["targets"]:
            self.assertEqual(target["flash_attributed_bytes"],
                             target["facts"]["flash"]["used"])
            self.assertEqual(sum(row["bytes"] for row in target["ram_subsystems"]),
                             target["ram_sections"][".data"] +
                             target["ram_sections"][".bss"])
            self.assertIn("named_allocations", target)
        self.assertIn("Static estimates are not measured", stdout.getvalue())

    def test_cli_reports_missing_artifacts(self):
        with tempfile.TemporaryDirectory() as empty:
            out_json = Path(empty) / "fail.json"
            stderr = io.StringIO()
            with contextlib.redirect_stdout(io.StringIO()), \
                    contextlib.redirect_stderr(stderr):
                code = memory_report.main(["--build-dir", empty,
                                           "--json", str(out_json)])
            self.assertEqual(code, 1)
            report = json.loads(out_json.read_text())
            self.assertEqual(report["status"], "FAIL")
            self.assertTrue(report["failures"])


if __name__ == "__main__":
    unittest.main()

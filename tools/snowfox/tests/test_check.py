# SPDX-License-Identifier: GPL-2.0-or-later
"""Fixture tests for tools/snowfox/check.py.

Covers the budget boundary, one byte over, missing symbol and wrong-image
cases with synthetic images built by the discovered Arm toolchain, plus the
pure budget arithmetic. No device, flashing or EEPROM access is involved.

Run from the repository root:
    python3 -m unittest discover -s tools/snowfox/tests -v
"""

import copy
import json
from pathlib import Path
import shutil
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import check  # noqa: E402
import fixtures  # noqa: E402


def artifact_record(paths):
    record = {}
    for kind in ("elf", "bin", "map"):
        path = Path(paths[kind])
        record[kind] = {"path": str(path), "bytes": path.stat().st_size,
                        "sha256": check.sha256(path)}
    return record


def synthetic_facts(flash_used, ram_free, flash_region=57344, ram_region=7648):
    return {"flash": {"used": flash_used, "region_bytes": flash_region},
            "ram": {"free": ram_free, "region_bytes": ram_region},
            "ld_regions": {"flash0": {"origin": 0x2000, "bytes": flash_region},
                           "ram0": {"origin": 0x10000200, "bytes": ram_region}},
            "bin_sha256": "0" * 64}


class BudgetArithmeticTests(unittest.TestCase):
    """Boundary and one-byte-over gating without any toolchain."""

    @classmethod
    def setUpClass(cls):
        cls.root = check.repo_root()
        cls.budget = check.load_budget(cls.root)
        cls.via = cls.budget["targets"]["kemove/snowfox/v1_5:via"]
        cls.flash = cls.via["flash_baseline"]
        cls.free = cls.via["ram_free_baseline"]

    def test_ram_at_baseline_passes(self):
        failures, _ = check.evaluate(synthetic_facts(self.flash, self.free), self.via)
        self.assertEqual(failures, [])

    def test_ram_one_byte_below_baseline_fails(self):
        failures, _ = check.evaluate(synthetic_facts(self.flash, self.free - 1), self.via)
        self.assertEqual([f["code"] for f in failures], ["ram-below-baseline"])

    def test_ram_overflow_fails(self):
        failures, _ = check.evaluate(synthetic_facts(self.flash, -1), self.via)
        self.assertEqual([f["code"] for f in failures], ["ram-overflow"])

    def test_flash_at_limit_passes_with_growth_flag(self):
        failures, flags = check.evaluate(synthetic_facts(57344, self.free), self.via)
        self.assertEqual(failures, [])
        self.assertIn("flash-growth", [f["code"] for f in flags])

    def test_flash_one_byte_over_limit_fails(self):
        failures, _ = check.evaluate(synthetic_facts(57345, self.free), self.via)
        self.assertIn("flash-overflow", [f["code"] for f in failures])

    def test_region_mismatch_fails(self):
        facts = synthetic_facts(self.flash, self.free, flash_region=65536)
        failures, _ = check.evaluate(facts, self.via)
        self.assertIn("flash-region-mismatch", [f["code"] for f in failures])

    def test_evaluate_does_not_mutate_budget(self):
        entry = copy.deepcopy(self.via)
        check.evaluate(synthetic_facts(60000, 0), entry)
        self.assertEqual(entry, self.via)

    def test_budget_file_is_never_written_by_check(self):
        path = self.root / "tools" / "snowfox" / "budget.json"
        before = path.read_bytes()
        check.evaluate(synthetic_facts(60000, -5), self.via)
        check.load_budget(self.root)
        self.assertEqual(path.read_bytes(), before)

    def test_load_budget_rejects_unknown_version(self):
        with tempfile.TemporaryDirectory() as work:
            fake_root = Path(work)
            (fake_root / "tools" / "snowfox").mkdir(parents=True)
            (fake_root / "tools" / "snowfox" / "budget.json").write_text(
                json.dumps({"version": 99, "targets": {}}))
            with self.assertRaises(check.CheckError):
                check.load_budget(fake_root)

    def test_unapplied_dependency_patch_fails(self):
        states = {"a.patch": "applied", "b.patch": "not-applied",
                  "c.patch": "missing-patch-file"}
        failures = check.patch_failures(states)
        self.assertEqual([f["code"] for f in failures], ["dependency-patch"] * 2)
        self.assertIn("b.patch", failures[0]["message"])
        self.assertIn("c.patch", failures[1]["message"])
        self.assertEqual(check.patch_failures({"a.patch": "applied"}), [])

    def test_native_test_discovery_includes_warning_test(self):
        names = [p.name for p in check.discover_native_tests(self.root)]
        self.assertIn("test_battery_warning.c", names)

    def test_native_test_discovery_includes_warning_integration(self):
        names = [p.name for p in check.discover_native_tests(self.root)]
        self.assertIn("test_battery_warning_integration.c", names)

    def test_native_test_discovery_includes_handoff_replay(self):
        names = [p.name for p in check.discover_native_tests(self.root)]
        self.assertIn("test_handoff_replay.c", names)

    def test_support_dir_added_after_board_includes(self):
        toolchain = {"cc": "cc"}
        tests = self.root / "tools" / "snowfox"
        unit = tests / "test_battery_warning.c"
        integration = tests / "test_battery_warning_integration.c"
        cmd_unit = check.native_compile_command(self.root, toolchain, unit, Path("out"))
        cmd_int = check.native_compile_command(self.root, toolchain, integration,
                                               Path("out"))
        self.assertNotIn(f"-I{tests / 'test_battery_warning.d'}", cmd_unit)
        support = f"-I{tests / 'test_battery_warning_integration.d'}"
        self.assertIn(support, cmd_int)
        # Real board and repository headers must be searched before the fakes.
        self.assertLess(cmd_int.index(f"-I{self.root / check.BOARD_DIR}"),
                        cmd_int.index(support))
        self.assertLess(cmd_int.index(f"-I{self.root}"), cmd_int.index(support))
        handoff = tests / "test_handoff_replay.c"
        cmd_handoff = check.native_compile_command(self.root, toolchain, handoff,
                                                   Path("out"))
        handoff_support = f"-I{tests / 'test_handoff_replay.d'}"
        self.assertIn(handoff_support, cmd_handoff)
        self.assertLess(cmd_handoff.index(f"-I{self.root / check.BOARD_DIR}"),
                        cmd_handoff.index(handoff_support))
        self.assertLess(cmd_handoff.index(f"-I{self.root}"),
                        cmd_handoff.index(handoff_support))


class NativeTestRunTests(unittest.TestCase):
    """Compile and run the discovered native tests with the host compiler."""

    def test_warning_tests_compile_and_pass(self):
        root = check.repo_root()
        cc = shutil.which("cc")
        if cc is None:
            raise unittest.SkipTest("host C compiler 'cc' not found")
        with tempfile.TemporaryDirectory(prefix="snowfox-native-") as work:
            results = check.run_native_tests(root, {"cc": cc}, work)
        by_name = {entry["name"]: entry for entry in results}
        # Guard against the empty-discovery PASS noted in the Phase 01 review.
        for required in ("test_battery_warning", "test_battery_warning_integration",
                         "test_handoff_replay"):
            self.assertIn(required, by_name)
            self.assertTrue(by_name[required]["compiled"], by_name[required]["output"])
            self.assertTrue(by_name[required]["passed"], by_name[required]["output"])


class FixtureImageTests(unittest.TestCase):
    """End-to-end image checks on synthetic boundary fixtures."""

    @classmethod
    def setUpClass(cls):
        cls.root = check.repo_root()
        try:
            cls.toolchain = check.discover_toolchain(cls.root)
        except check.CheckError as error:
            raise unittest.SkipTest(str(error))
        cls.budget = check.load_budget(cls.root)
        cls.via_entry = cls.budget["targets"]["kemove/snowfox/v1_5:via"]
        cls.default_entry = cls.budget["targets"]["kemove/snowfox/v1_5:default"]
        cls.free = cls.via_entry["ram_free_baseline"]
        cls.default_free = cls.default_entry["ram_free_baseline"]
        cls.work = tempfile.TemporaryDirectory(prefix="snowfox-fixtures-")
        work = Path(cls.work.name)
        cls.via_ok = fixtures.build_fixture(work, cls.toolchain, via=True, ram_free=cls.free)
        cls.default_ok = fixtures.build_fixture(work, cls.toolchain, via=False,
                                                ram_free=cls.default_free)
        cls.ram_under = fixtures.build_fixture(work, cls.toolchain, via=True,
                                               ram_free=cls.free - 1)
        cls.flash_exact = fixtures.build_fixture(work, cls.toolchain, via=True,
                                                 ram_free=cls.free, flash_bytes=57344)
        cls.flash_over = fixtures.build_fixture(work, cls.toolchain, via=True,
                                                ram_free=cls.free, flash_bytes=57345,
                                                flash_region=65536)
        cls.no_free_symbol = fixtures.build_fixture(work, cls.toolchain, via=True,
                                                    omit=("__ram0_free__",))
        cls.no_systick_size = fixtures.build_fixture(work, cls.toolchain, via=True,
                                                     omit=("SysTick_Handler",))
        cls.gapped = fixtures.build_fixture(work, cls.toolchain, via=True,
                                            ram_free=cls.free, bss_gap=4)

    @classmethod
    def tearDownClass(cls):
        cls.work.cleanup()

    def image_check(self, paths, via):
        return check.image_check(self.toolchain, self.root, paths["elf"],
                                 paths["bin"], via)

    def analyze(self, paths):
        return check.analyze_image(self.toolchain, self.root,
                                   artifact_record(paths), ldscript=paths["ld"])

    def test_valid_via_fixture_passes(self):
        result = self.image_check(self.via_ok, via=True)
        self.assertTrue(result["passed"], result["output"])
        facts = self.analyze(self.via_ok)
        self.assertEqual(facts["ram"]["free"], self.free)
        self.assertEqual(facts["ram"]["data"], fixtures.DATA_BYTES)
        failures, _ = check.evaluate(facts, self.via_entry)
        self.assertEqual(failures, [])

    def test_valid_default_fixture_passes(self):
        result = self.image_check(self.default_ok, via=False)
        self.assertTrue(result["passed"], result["output"])
        facts = self.analyze(self.default_ok)
        self.assertEqual(facts["ram"]["free"], self.default_free)
        failures, _ = check.evaluate(facts, self.default_entry)
        self.assertEqual(failures, [])

    def test_ram_boundary_exact_passes_gate(self):
        facts = self.analyze(self.via_ok)
        self.assertEqual(facts["ram"]["free"], self.via_entry["ram_free_baseline"])
        failures, _ = check.evaluate(facts, self.via_entry)
        self.assertEqual(failures, [])

    def test_ram_one_byte_under_fails_gate(self):
        result = self.image_check(self.ram_under, via=True)
        self.assertTrue(result["passed"], result["output"])  # image itself is valid
        facts = self.analyze(self.ram_under)
        self.assertEqual(facts["ram"]["free"], self.free - 1)
        failures, _ = check.evaluate(facts, self.via_entry)
        self.assertEqual([f["code"] for f in failures], ["ram-below-baseline"])

    def test_flash_boundary_exact_passes(self):
        result = self.image_check(self.flash_exact, via=True)
        self.assertTrue(result["passed"], result["output"])
        facts = self.analyze(self.flash_exact)
        self.assertEqual(facts["flash"]["used"], 57344)
        self.assertEqual(facts["flash"]["free"], 0)
        failures, flags = check.evaluate(facts, self.via_entry)
        self.assertEqual(failures, [])
        self.assertIn("flash-growth", [f["code"] for f in flags])

    def test_flash_one_byte_over_fails(self):
        result = self.image_check(self.flash_over, via=True)
        self.assertFalse(result["passed"])
        facts = self.analyze(self.flash_over)
        self.assertEqual(facts["flash"]["used"], 57345)
        failures, _ = check.evaluate(facts, self.via_entry)
        self.assertIn("flash-overflow", [f["code"] for f in failures])

    def test_missing_ram_free_symbol_is_missing_evidence(self):
        with self.assertRaises(check.CheckError) as caught:
            self.analyze(self.no_free_symbol)
        self.assertEqual(caught.exception.category, "missing-evidence")
        self.assertIn("__ram0_free__", str(caught.exception))
        result = self.image_check(self.no_free_symbol, via=True)
        self.assertFalse(result["passed"])

    def test_missing_systick_size_is_invalid_image(self):
        result = self.image_check(self.no_systick_size, via=True)
        self.assertFalse(result["passed"])
        self.assertIn("SysTick", result["output"])

    def test_wrong_bin_for_elf_is_invalid_image(self):
        with tempfile.TemporaryDirectory() as work:
            wrong = Path(work) / "wrong.bin"
            data = bytearray(self.via_ok["bin"].read_bytes())
            data[len(data) // 2] ^= 0xFF
            wrong.write_bytes(data)
            paths = {**self.via_ok, "bin": wrong}
            result = self.image_check(paths, via=True)
            self.assertFalse(result["passed"])
            self.assertIn("does not match the ELF", result["output"])

    def test_default_image_rejected_as_via(self):
        result = self.image_check(self.default_ok, via=True)
        self.assertFalse(result["passed"])

    def test_via_image_rejected_as_default(self):
        result = self.image_check(self.via_ok, via=False)
        self.assertFalse(result["passed"])

    def test_alignment_gap_is_counted(self):
        facts = self.analyze(self.gapped)
        gaps = facts["ram"]["alignment_gaps"]
        self.assertEqual(sum(g["bytes"] for g in gaps), 4)
        self.assertEqual(facts["ram"]["free"], self.free - 4)
        ledger = (sum(s["bytes"] for s in facts["ram"]["segments"])
                  + sum(g["bytes"] for g in gaps) + facts["ram"]["free"])
        self.assertEqual(ledger, facts["ram"]["region_bytes"])

    def test_initialized_data_counted_in_flash(self):
        facts = self.analyze(self.via_ok)
        self.assertEqual(facts["flash"]["data_lma"], fixtures.DATA_BYTES)
        self.assertEqual(facts["flash"]["initialized_data"], fixtures.DATA_BYTES)
        self.assertEqual(facts["ram"]["data"], fixtures.DATA_BYTES)


if __name__ == "__main__":
    unittest.main()

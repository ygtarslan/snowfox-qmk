# SPDX-License-Identifier: GPL-2.0-or-later
"""Offline tests for tools/snowfox/idle_power.py (roadmap Phase 12).

All captures are synthetic labelled fixtures or generated test data; none is
a physical measurement. Run from the repository root with:

    python3 -B -m unittest discover -s tools/snowfox/tests -p 'test_idle_power.py' -v
"""

import json
import math
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TOOL_DIR = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(TOOL_DIR))
import idle_power as ip  # noqa: E402

TOOL = TOOL_DIR / "idle_power.py"
FIXTURES = Path(__file__).resolve().parent / "idle_power_fixtures"
SHA = "539556186ff37b0ab79a96540b2d094efd800af4f66b0bb4dc575249fc63bbfc"

_window_counter = 0


def capture_text(samples=None, *, include_header=True, **overrides):
    """Build one synthetic capture from metadata overrides and sample rows."""
    global _window_counter
    _window_counter += 1
    meta = {
        "format": ip.FORMAT,
        "window_id": f"window-{_window_counter}",
        "scenario": "connected_idle_after_timeout",
        "repeat": 1,
        "target": "via",
        "firmware_version": "0.9.8",
        "firmware_revision": "09f1bf8b",
        "firmware_sha256": SHA,
        "host_state": "synthetic macOS awake Bluetooth connected idle",
        "connection": "bluetooth",
        "power_source": "battery_only",
        "measurement_point": "battery_series",
        "instrument": "synthetic inline meter",
        "resolution_value": "0.1",
        "resolution_unit": "mA",
        "nominal_interval_s": "1",
        "max_gap_s": "5",
        "stabilization_s": "0",
        "window_s": "5",
        "battery_condition": "synthetic fixture, battery only, gauge 8 bars",
    }
    for key, value in overrides.items():
        if value is None:
            meta.pop(key, None)
        else:
            meta[key] = value
    lines = []
    for key, value in meta.items():
        lines.append(f"# {key}: {value}")
    if include_header:
        lines.append("t_s,current,unit")
    if samples is None:
        samples = [(t, 10.0, "mA") for t in range(0, 6)]
    for row in samples:
        if isinstance(row, str):
            lines.append(row)
        else:
            t, current, unit = row
            lines.append(f"{t},{current},{unit}")
    return "\n".join(lines) + "\n"


def analyze(*args, **kwargs):
    return ip.parse_capture(capture_text(*args, **kwargs), "test")


def codes(result):
    return result["findings"].codes()


def scenario_windows(scenario, count=3, *, start_value=10.0, step=1.0, **overrides):
    captures = []
    for repeat in range(1, count + 1):
        text = capture_text(
            [(t, start_value + step * (repeat - 1), "mA") for t in range(0, 6)],
            window_id=f"{scenario}-r{repeat}",
            scenario=scenario,
            repeat=repeat,
            **overrides)
        captures.append((f"{scenario}-r{repeat}.csv", text))
    return captures


class TemplateAndProtocolTests(unittest.TestCase):
    def test_template_contains_every_required_metadata_key_and_header(self):
        text = ip.template_text()
        for key in ip.REQUIRED_META:
            self.assertIn(f"# {key}:", text)
        self.assertIn("t_s,current,unit", text)
        self.assertIn(ip.FORMAT, text)
        for line in text.splitlines():
            if line.startswith("#") and ":" in line:
                key = line[1:].split(":", 1)[0].strip().lower()
                self.assertIn(key, ip.ALL_META, line)

    def test_protocol_lists_scenarios_and_evidence_rules(self):
        text = ip.protocol_text()
        for scenario in ip.SCENARIOS:
            self.assertIn(scenario, text)
        self.assertIn("battery_series", text)
        self.assertIn("usb_input", text)
        self.assertIn("charging", text)
        self.assertIn("ADC", text)
        self.assertIn("unknown", text)

    def test_cli_template_and_protocol(self):
        for command in ("template", "protocol"):
            with self.subTest(command=command):
                proc = subprocess.run(
                    [sys.executable, "-B", str(TOOL), command],
                    capture_output=True, text=True, check=False)
                self.assertEqual(proc.returncode, 0, proc.stderr)
                self.assertTrue(proc.stdout.strip())


class StatsTests(unittest.TestCase):
    def test_valid_constant_window(self):
        result = analyze(
            [(t, 12.0, "mA") for t in range(0, 71)],
            stabilization_s="10", window_s="60", max_gap_s="5")
        self.assertEqual(result["claim_status"], "valid")
        self.assertEqual(codes(result), set())
        stats = result["stats"]
        self.assertEqual(stats["samples_in_window"], 61)
        self.assertEqual(stats["stabilization_discarded_rows"], 10)
        self.assertEqual(stats["stabilization_discarded_usable"], 10)
        self.assertEqual(stats["after_window_rows"], 0)
        self.assertAlmostEqual(stats["mean_mA"], 12.0)
        self.assertAlmostEqual(stats["min_mA"], 12.0)
        self.assertAlmostEqual(stats["peak_mA"], 12.0)
        self.assertAlmostEqual(stats["covered_s"], 60.0)
        self.assertAlmostEqual(stats["integrated_mAh"], 60.0 * 12.0 / 3600.0)
        self.assertAlmostEqual(stats["coverage_fraction"], 1.0)
        self.assertTrue(stats["window_complete"])
        self.assertEqual(stats["gap_count"], 0)
        self.assertEqual(stats["irregular_interval_count"], 0)

    def test_unit_conversion_includes_micro_aliases(self):
        samples = [
            (0, "0.012", "A"),
            (1, "12000", "uA"),
            (2, "12000", "µA"),
            (3, "12000", "μA"),
            (4, "12.0", "mA"),
        ]
        result = analyze(samples, resolution_value="1", resolution_unit="uA",
                         stabilization_s="0", window_s="4", nominal_interval_s="1")
        self.assertEqual(result["claim_status"], "valid")
        self.assertAlmostEqual(result["derived"]["resolution_mA"], 0.001)
        self.assertAlmostEqual(result["stats"]["mean_mA"], 12.0)
        self.assertAlmostEqual(result["stats"]["integrated_mAh"], 4 * 12.0 / 3600.0)

    def test_irregular_intervals_use_time_weighted_trapezoid(self):
        samples = [(0, 10, "mA"), (1, 20, "mA"), (3, 10, "mA"), (7, 20, "mA")]
        result = analyze(samples, stabilization_s="0", window_s="7",
                         nominal_interval_s="1", max_gap_s="5")
        stats = result["stats"]
        self.assertEqual(result["claim_status"], "valid")
        self.assertAlmostEqual(stats["covered_s"], 7.0)
        self.assertAlmostEqual(stats["integrated_mA_s"], 105.0)
        self.assertAlmostEqual(stats["mean_mA"], 15.0)
        self.assertAlmostEqual(stats["integrated_mAh"], 105.0 / 3600.0)
        self.assertEqual(stats["interval_count"], 3)
        self.assertEqual(stats["median_interval_s"], 2.0)
        self.assertEqual(stats["max_interval_s"], 4.0)
        self.assertIn("irregular-cadence", codes(result))
        self.assertEqual(stats["irregular_interval_count"], 2)
        self.assertFalse(result["findings"].has_warnings())

    def test_gap_is_excluded_from_integration_and_flagged(self):
        samples = [(0, 10, "mA"), (1, 10, "mA"), (10, 20, "mA"), (11, 20, "mA")]
        result = analyze(samples, stabilization_s="0", window_s="11",
                         nominal_interval_s="1", max_gap_s="3")
        stats = result["stats"]
        self.assertEqual(result["claim_status"], "partial")
        self.assertIn("gap", codes(result))
        self.assertEqual(stats["gap_count"], 1)
        self.assertAlmostEqual(stats["gap_s"], 9.0)
        self.assertAlmostEqual(stats["covered_s"], 2.0)
        self.assertAlmostEqual(stats["integrated_mA_s"], 30.0)
        self.assertAlmostEqual(stats["mean_mA"], 15.0)
        self.assertAlmostEqual(stats["integrated_mAh"], 30.0 / 3600.0)
        self.assertAlmostEqual(stats["uncovered_s"], 9.0)
        self.assertAlmostEqual(stats["coverage_fraction"], 2.0 / 11.0)

    def test_equal_timestamps_contribute_zero_duration(self):
        samples = [(0, 10, "mA"), (0, 20, "mA"), (1, 20, "mA")]
        result = analyze(samples, stabilization_s="0", window_s="1",
                         nominal_interval_s="1", max_gap_s="2")
        stats = result["stats"]
        self.assertEqual(result["claim_status"], "valid")
        self.assertAlmostEqual(stats["covered_s"], 1.0)
        self.assertAlmostEqual(stats["integrated_mA_s"], 20.0)
        self.assertAlmostEqual(stats["peak_mA"], 20.0)
        self.assertAlmostEqual(stats["min_mA"], 10.0)
        self.assertEqual(stats["gap_count"], 0)

    def test_stabilization_and_window_bounds_trim_samples(self):
        result = analyze(
            [(t, 10, "mA") for t in range(0, 21)],
            stabilization_s="5", window_s="10", nominal_interval_s="1")
        stats = result["stats"]
        self.assertEqual(result["claim_status"], "valid")
        self.assertEqual(stats["stabilization_discarded_rows"], 5)
        self.assertEqual(stats["after_window_rows"], 5)
        self.assertEqual(stats["samples_in_window"], 11)
        self.assertAlmostEqual(stats["first_sample_s"], 5.0)
        self.assertAlmostEqual(stats["last_sample_s"], 15.0)
        self.assertAlmostEqual(stats["covered_s"], 10.0)
        self.assertTrue(stats["window_complete"])

    def test_incomplete_window_is_partial(self):
        result = analyze([(t, 10, "mA") for t in range(0, 11)],
                         stabilization_s="0", window_s="20", nominal_interval_s="1")
        self.assertEqual(result["claim_status"], "partial")
        self.assertIn("window-incomplete", codes(result))
        self.assertFalse(result["stats"]["window_complete"])

    def test_missing_units_exclude_row_without_assuming_value(self):
        samples = [(t, 10, "mA") for t in range(0, 6)]
        samples[2] = (2, 99, "")
        samples[3] = (3, 99, "unknown")
        result = analyze(samples, stabilization_s="0", window_s="5",
                         nominal_interval_s="1", max_gap_s="5")
        self.assertEqual(result["claim_status"], "partial")
        self.assertIn("missing-unit", codes(result))
        self.assertEqual(result["rows"]["usable"], 4)
        stats = result["stats"]
        self.assertAlmostEqual(stats["peak_mA"], 10.0)
        self.assertAlmostEqual(stats["mean_mA"], 10.0)
        self.assertAlmostEqual(stats["covered_s"], 5.0)

    def test_all_missing_units_are_unknown(self):
        result = analyze([(t, 10, "") for t in range(0, 6)],
                         stabilization_s="0", window_s="5")
        self.assertEqual(result["claim_status"], "unknown")
        self.assertIn("missing-unit", codes(result))
        self.assertIn("no-usable-samples", codes(result))
        self.assertIsNone(result["stats"]["mean_mA"])

    def test_invalid_unit_dimension_is_error(self):
        samples = [(t, 10, "mA") for t in range(0, 6)]
        samples[2] = (2, 3.7, "V")
        result = analyze(samples, stabilization_s="0", window_s="5")
        self.assertEqual(result["claim_status"], "unknown")
        self.assertIn("invalid-unit", codes(result))

    def test_missing_or_invalid_current_and_malformed_rows(self):
        samples = [
            (0, 10, "mA"),
            (1, "", "mA"),
            "2,abc,mA",
            "3,10,mA,extra",
            (4, 10, "mA"),
        ]
        result = analyze(samples, stabilization_s="0", window_s="4")
        self.assertEqual(result["claim_status"], "unknown")
        self.assertTrue({"missing-current", "invalid-current", "malformed-row"} <= codes(result))
        self.assertFalse(result["chronology_ok"])

    def test_timestamp_errors_block_chronology_and_stats(self):
        cases = {
            "missing": [(0, 10, "mA"), ("", 10, "mA"), (2, 10, "mA")],
            "invalid": [(0, 10, "mA"), ("abc", 10, "mA"), (2, 10, "mA")],
            "nan": [(0, 10, "mA"), ("nan", 10, "mA"), (2, 10, "mA")],
            "inf": [(0, 10, "mA"), ("inf", 10, "mA"), (2, 10, "mA")],
            "negative": [(0, 10, "mA"), (-1, 10, "mA"), (2, 10, "mA")],
            "unordered": [(0, 10, "mA"), (2, 10, "mA"), (1, 10, "mA")],
        }
        expected = {
            "missing": "missing-timestamp",
            "invalid": "invalid-timestamp",
            "nan": "invalid-timestamp",
            "inf": "invalid-timestamp",
            "negative": "invalid-timestamp",
            "unordered": "unordered-timestamp",
        }
        for name, samples in cases.items():
            with self.subTest(name=name):
                result = analyze(samples, stabilization_s="0", window_s="2")
                self.assertEqual(result["claim_status"], "unknown")
                self.assertIn(expected[name], codes(result))
                self.assertFalse(result["chronology_ok"])
                self.assertIsNone(result["stats"])

    def test_empty_capture_and_bad_header(self):
        result = ip.parse_capture(capture_text([], include_header=True), "empty")
        self.assertEqual(result["claim_status"], "unknown")
        self.assertIn("empty-capture", codes(result))
        text = capture_text([(0, 10, "mA")], include_header=False)
        result = ip.parse_capture(text, "header")
        self.assertEqual(result["claim_status"], "unknown")
        self.assertIn("invalid-header", codes(result))
        bad = capture_text([(0, 10, "mA")]).replace("t_s,current,unit", "time,value,unit")
        result = ip.parse_capture(bad, "bad-header")
        self.assertIn("invalid-header", codes(result))

    def test_single_window_sample_is_unknown(self):
        result = analyze([(0, 10, "mA")], stabilization_s="0", window_s="5")
        self.assertEqual(result["claim_status"], "unknown")
        self.assertIn("insufficient-samples", codes(result))
        self.assertIsNone(result["stats"]["mean_mA"])


class MetadataTests(unittest.TestCase):
    def test_missing_firmware_hash_and_malformed_hash(self):
        result = analyze(firmware_sha256=None)
        self.assertEqual(result["claim_status"], "unknown")
        self.assertIn("missing-metadata", codes(result))
        result = analyze(firmware_sha256="abc123")
        self.assertEqual(result["claim_status"], "unknown")
        self.assertIn("invalid-firmware-hash", codes(result))

    def test_invalid_resolution_and_numeric_fields(self):
        cases = [
            {"resolution_value": "0"},
            {"resolution_value": "-1"},
            {"resolution_value": "abc"},
            {"resolution_unit": "V"},
            {"nominal_interval_s": "0"},
            {"max_gap_s": "-2"},
            {"window_s": "0"},
            {"stabilization_s": "-1"},
            {"repeat": "0"},
            {"repeat": "1.5"},
        ]
        for overrides in cases:
            with self.subTest(overrides=overrides):
                result = analyze(**overrides)
                self.assertEqual(result["claim_status"], "unknown")
                self.assertTrue({"invalid-metadata", "invalid-resolution", "invalid-repeat"} & codes(result))

    def test_wake_latency_validation_and_optional_absence(self):
        result = analyze(wake_latency_s="0.42")
        self.assertAlmostEqual(result["stats"]["wake_latency_s"], 0.42)
        result = analyze(wake_latency_s="unknown")
        self.assertIsNone(result["stats"]["wake_latency_s"])
        for bad in ("-1", "nan", "abc"):
            with self.subTest(bad=bad):
                result = analyze(wake_latency_s=bad)
                self.assertEqual(result["claim_status"], "unknown")
                self.assertIn("invalid-wake-latency", codes(result))

    def test_unknown_duplicate_malformed_metadata_and_bad_values(self):
        result = analyze(extra_field="1")
        self.assertIn("unknown-metadata", codes(result))
        text = capture_text().replace("# repeat: 1\n", "# repeat: 1\n# repeat: 2\n")
        result = ip.parse_capture(text, "dup")
        self.assertIn("duplicate-metadata", codes(result))
        text = "# notes: ok\n# : broken key\n" + capture_text()
        result = ip.parse_capture(text, "malformed")
        self.assertIn("malformed-metadata", codes(result))
        for overrides in (
            {"format": "wrong"},
            {"scenario": "toaster"},
            {"connection": "magic"},
            {"power_source": "mains"},
            {"measurement_point": "finger"},
            {"target": "other"},
        ):
            with self.subTest(overrides=overrides):
                result = analyze(**overrides)
                self.assertEqual(result["claim_status"], "unknown")
                self.assertTrue({"invalid-format", "invalid-scenario", "invalid-metadata"} & codes(result))


class DomainTests(unittest.TestCase):
    def test_battery_side_bluetooth_battery_only_is_valid(self):
        result = analyze()
        self.assertEqual(result["claim_status"], "valid")
        self.assertTrue(result["domain_ok"])

    def test_usb_input_is_rejected_even_with_current_units(self):
        result = analyze(measurement_point="usb_input", power_source="battery_only")
        self.assertEqual(result["claim_status"], "unknown")
        self.assertFalse(result["domain_ok"])
        self.assertIn("usb-input-includes-charging", codes(result))
        self.assertIsNotNone(result["stats"]["mean_mA"])

    def test_usb_attached_battery_side_includes_charging(self):
        result = analyze(power_source="usb_attached")
        self.assertEqual(result["claim_status"], "unknown")
        self.assertIn("power-source-not-battery-only", codes(result))
        self.assertIn("charging-included", codes(result))

    def test_adc_and_voltage_measurements_cannot_establish_current(self):
        for point in ("adc_counts", "vbus_voltage"):
            with self.subTest(point=point):
                result = analyze(measurement_point=point)
                self.assertEqual(result["claim_status"], "unknown")
                self.assertIn("voltage-not-current", codes(result))
        result = analyze([(t, 600, "counts") for t in range(0, 6)],
                         measurement_point="adc_counts")
        self.assertIn("invalid-unit", codes(result))
        self.assertIn("no-usable-samples", codes(result))

    def test_non_bluetooth_connection_cannot_support_wireless_claim(self):
        for connection in ("usb", "none", "unknown"):
            with self.subTest(connection=connection):
                result = analyze(connection=connection)
                self.assertEqual(result["claim_status"], "unknown")
                self.assertFalse(result["domain_ok"])
                self.assertTrue({"not-bluetooth-connection", "missing-metadata"} & codes(result))

    def test_unknown_power_source_is_unknown(self):
        result = analyze(power_source="unknown")
        self.assertEqual(result["claim_status"], "unknown")
        self.assertFalse(result["domain_ok"])
        self.assertIn("missing-metadata", codes(result))


class SummaryTests(unittest.TestCase):
    def test_three_fixture_repeats_are_matched_and_aggregated(self):
        paths = [str(FIXTURES / f"connected_idle_after_timeout_r{i}.csv") for i in (1, 2, 3)]
        captures, errors = ip.load_captures(paths)
        self.assertEqual(errors, [])
        summary = ip.summarize_captures(captures)
        self.assertEqual(summary["wireless_draw"], "measured")
        entry = summary["scenarios"]["connected_idle_after_timeout"]
        self.assertEqual(entry["status"], "matched")
        self.assertEqual(entry["draw"], "measured")
        self.assertEqual(entry["repeats"], 3)
        self.assertAlmostEqual(entry["mean_mA"], 12.0)
        self.assertAlmostEqual(entry["min_mean_mA"], 11.8)
        self.assertAlmostEqual(entry["max_mean_mA"], 12.2)
        self.assertAlmostEqual(entry["peak_mA"], 12.2)
        self.assertAlmostEqual(entry["integrated_mAh"], 0.2)
        self.assertEqual(entry["wake_latency"]["n"], 3)
        self.assertAlmostEqual(entry["wake_latency"]["median"], 0.42)
        for scenario in ip.SCENARIOS:
            if scenario != "connected_idle_after_timeout":
                self.assertEqual(summary["scenarios"][scenario]["status"], "no-data")
                self.assertEqual(summary["scenarios"][scenario]["draw"], "unknown")
        serialized = ip.serialize_summary(summary)
        json.dumps(serialized, allow_nan=False)

    def test_fewer_than_min_repeats_is_unknown_with_provisional_values(self):
        captures, _ = ip.load_captures([str(FIXTURES / "connected_idle_after_timeout_r1.csv")])
        summary = ip.summarize_captures(captures)
        entry = summary["scenarios"]["connected_idle_after_timeout"]
        self.assertEqual(entry["status"], "insufficient-repeats")
        self.assertEqual(entry["draw"], "unknown")
        self.assertEqual(entry["available_repeats"], 1)
        self.assertAlmostEqual(entry["provisional_mean_mA"], 11.8)
        self.assertEqual(summary["wireless_draw"], "unknown")
        summary_one = ip.summarize_captures(captures, min_repeats=1)
        self.assertEqual(summary_one["scenarios"]["connected_idle_after_timeout"]["status"], "matched")
        self.assertEqual(summary_one["wireless_draw"], "measured")

    def test_unmatched_conditions_do_not_form_a_claim(self):
        captures = [
            ("a.csv", capture_text(scenario="rgb_manually_off", repeat=1,
                                   battery_condition="condition A")),
            ("b.csv", capture_text(scenario="rgb_manually_off", repeat=2,
                                   battery_condition="condition B")),
        ]
        summary = ip.summarize_captures(captures, min_repeats=1)
        entry = summary["scenarios"]["rgb_manually_off"]
        self.assertEqual(entry["status"], "unmatched-windows")
        self.assertEqual(entry["draw"], "unknown")
        self.assertEqual(len(entry["buckets"]), 2)
        self.assertEqual(summary["wireless_draw"], "unknown")

    def test_duplicate_window_id_and_repeat_are_errors(self):
        first = capture_text(scenario="active_typing", repeat=1, window_id="same-id")
        second = capture_text(scenario="active_typing", repeat=2, window_id="same-id")
        summary = ip.summarize_captures([("a.csv", first), ("b.csv", second)], min_repeats=1)
        second_result = summary["captures"][1]
        self.assertIn("duplicate-window-id", codes(second_result))
        self.assertEqual(second_result["claim_status"], "unknown")
        self.assertEqual(summary["scenarios"]["active_typing"]["status"], "unknown")

        captures = [
            ("a.csv", capture_text(scenario="host_sleep", repeat=1, window_id="a")),
            ("b.csv", capture_text(scenario="host_sleep", repeat=1, window_id="b")),
            ("c.csv", capture_text(scenario="host_sleep", repeat=2, window_id="c")),
        ]
        summary = ip.summarize_captures(captures, min_repeats=1)
        self.assertIn("duplicate-repeat", codes(summary["captures"][1]))
        self.assertEqual(summary["scenarios"]["host_sleep"]["status"], "unknown")

    def test_partial_bucket_reports_partial_and_unknown_bucket_unknown(self):
        captures = scenario_windows("disconnected_searching", count=3, step=0.0)
        missing_rows = [(t, 10, "mA") for t in range(0, 6)]
        missing_rows[2] = (2, 10, "")
        mixed = list(captures[:2]) + [(
            "missing-unit.csv",
            capture_text(
                missing_rows,
                scenario="disconnected_searching", repeat=3, window_id="ds-r3")),
        ]
        summary = ip.summarize_captures(mixed, min_repeats=3)
        self.assertEqual(summary["scenarios"]["disconnected_searching"]["status"], "partial")
        self.assertEqual(summary["wireless_draw"], "partial")
        self.assertAlmostEqual(summary["scenarios"]["disconnected_searching"]["mean_mA"], 10.0)

        broken_rows = [(t, 10, "mA") for t in range(0, 6)]
        broken_rows[2] = ("", 10, "mA")
        broken = list(captures[:2]) + [(
            "bad.csv",
            capture_text(
                broken_rows,
                scenario="disconnected_searching", repeat=3, window_id="ds-bad"))]
        summary = ip.summarize_captures(broken, min_repeats=3)
        self.assertEqual(summary["scenarios"]["disconnected_searching"]["status"], "unknown")
        self.assertEqual(summary["wireless_draw"], "unknown")

    def test_missing_wake_latency_is_reported_as_none(self):
        captures = scenario_windows("reconnect", count=3)
        summary = ip.summarize_captures(captures)
        entry = summary["scenarios"]["reconnect"]
        self.assertEqual(entry["status"], "matched")
        self.assertIsNone(entry["wake_latency"])
        self.assertIsNone(entry["windows"][0]["wake_latency_s"])

    def test_comparison_requires_matching_conditions(self):
        baseline = scenario_windows(
            "connected_idle_before_timeout", count=3, start_value=20.0, step=0.0,
            host_state="same host state", battery_condition="same battery")
        after = scenario_windows(
            "connected_idle_after_timeout", count=3, start_value=12.0, step=0.0,
            host_state="same host state", battery_condition="same battery")
        summary = ip.summarize_captures(baseline + after)
        comparison = [c for c in summary["comparisons"]
                      if c["scenario"] == "connected_idle_after_timeout"][0]
        self.assertTrue(comparison["matched"])
        self.assertAlmostEqual(comparison["delta_mean_mA"], -8.0)
        self.assertAlmostEqual(comparison["delta_integrated_mAh"], -8.0 * 5.0 / 3600.0)

        after_diff = scenario_windows(
            "connected_idle_after_timeout", count=3, start_value=12.0, step=0.0,
            host_state="same host state", battery_condition="different battery")
        summary = ip.summarize_captures(baseline + after_diff)
        comparison = [c for c in summary["comparisons"]
                      if c["scenario"] == "connected_idle_after_timeout"][0]
        self.assertFalse(comparison["matched"])
        self.assertIn("battery_condition", comparison["reason"])

    def test_empty_summary_reports_unknown_for_every_scenario(self):
        summary = ip.summarize_captures([])
        self.assertEqual(summary["wireless_draw"], "unknown")
        for scenario in ip.SCENARIOS:
            self.assertEqual(summary["scenarios"][scenario]["status"], "no-data")
            self.assertEqual(summary["scenarios"][scenario]["draw"], "unknown")


class CliTests(unittest.TestCase):
    def run_cli(self, *args):
        return subprocess.run(
            [sys.executable, "-B", str(TOOL), *args],
            capture_output=True, text=True, check=False)

    def test_summarize_fixtures_text_and_json(self):
        paths = [str(FIXTURES / f"connected_idle_after_timeout_r{i}.csv") for i in (1, 2, 3)]
        with tempfile.TemporaryDirectory() as temp:
            out = Path(temp) / "summary.json"
            proc = self.run_cli("summarize", "--json", str(out), *paths)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertIn("wireless draw: measured", proc.stdout)
            self.assertIn("connected_idle_after_timeout", proc.stdout)
            data = json.loads(out.read_text(encoding="utf-8"))
            self.assertEqual(data["format"], ip.SUMMARY_FORMAT)
            self.assertEqual(data["wireless_draw"], "measured")
            self.assertEqual(len(data["captures"]), 3)
            self.assertEqual(data["scenarios"]["connected_idle_after_timeout"]["status"], "matched")

    def test_summarize_usb_input_rejected_and_exit_nonzero(self):
        proc = self.run_cli("summarize", "--min-repeats", "1",
                            str(FIXTURES / "usb_input_rejected.csv"))
        self.assertEqual(proc.returncode, 1)
        self.assertIn("wireless draw: unknown", proc.stdout)
        self.assertIn("usb-input-includes-charging", proc.stdout)

    def test_summarize_missing_unit_partial_is_not_an_error(self):
        proc = self.run_cli("summarize", "--min-repeats", "1",
                            str(FIXTURES / "missing_units.csv"))
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("partial", proc.stdout)

    def test_json_stdout_and_missing_file(self):
        proc = self.run_cli("summarize", "--json", "-", "--min-repeats", "1",
                            str(FIXTURES / "connected_idle_after_timeout_r1.csv"))
        self.assertEqual(proc.returncode, 0, proc.stderr)
        data = json.loads(proc.stdout)
        self.assertEqual(data["wireless_draw"], "measured")
        for capture in data["captures"]:
            self.assertIsInstance(capture["findings"], list)

        proc = self.run_cli("summarize", "--json", "-", "/nonexistent/capture.csv")
        self.assertEqual(proc.returncode, 1)
        data = json.loads(proc.stdout)
        self.assertEqual(data["wireless_draw"], "unknown")
        self.assertEqual(len(data["file_errors"]), 1)

    def test_invalid_min_repeats_is_rejected(self):
        proc = self.run_cli("summarize", "--min-repeats", "0", str(FIXTURES / "missing_units.csv"))
        self.assertNotEqual(proc.returncode, 0)


if __name__ == "__main__":
    unittest.main()

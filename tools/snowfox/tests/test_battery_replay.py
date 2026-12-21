# SPDX-License-Identifier: GPL-2.0-or-later
"""Offline tests for tools/snowfox/battery_replay.py (roadmap Phase 04).

All captures here are labelled synthetic CSV/sidecar fixtures unless a test
explicitly names a repository source constant. Representative replay vectors
are also checked against the compiled production battery.c and
battery_warning.h through tests/battery_replay_reference.c.

Run from the repository root:
    python3 -m unittest discover -s tools/snowfox/tests -v
"""

import csv
import io
import json
import os
from pathlib import Path
import re
import shutil
import statistics
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import battery_replay as br  # noqa: E402

REPO_ROOT = Path(__file__).resolve().parents[3]
SCRIPT = Path(__file__).resolve().parents[1] / "battery_replay.py"
REFERENCE_C = Path(__file__).resolve().parent / "battery_replay_reference.c"
BATTERY_C = REPO_ROOT / "keyboards/kemove/snowfox/v1_5/battery.c"
SUPPORT_INCLUDE = REPO_ROOT / "tools/snowfox/test_battery_warning_integration.d"


def sidecar_text(**overrides):
    data = {
        "session_id": "synthetic-session",
        "connection": "unplugged",
        "brightness": 0,
        "effect": "off",
        "load": 0,
        "elapsed_time_seconds": 0,
    }
    data.update(overrides)
    return json.dumps(data)


def write_csv(header, rows):
    out = io.StringIO()
    writer = csv.writer(out, lineterminator="\n")
    writer.writerow(header)
    writer.writerows(rows)
    return out.getvalue()


def unplugged_csv(rows, pio=None):
    header = list(br.UNPLUGGED_HEADER) + (["pio0_17"] if pio is not None else [])
    out_rows = []
    for row in rows:
        values = list(row)
        if pio is not None:
            values.append(pio)
        out_rows.append(values)
    return write_csv(header, out_rows)


def wired_csv(rows):
    return write_csv(br.WIRED_HEADER, rows)


def accepted_rows(values, start=7, step=5, brightness=0):
    rows = []
    for index, value in enumerate(values):
        elapsed = start + step * index
        if isinstance(value, tuple):
            average, minimum, maximum = value
        else:
            average = minimum = maximum = value
        rows.append([elapsed, average, minimum, maximum, 8, brightness])
    return rows


def analyze_rows(rows, *, wired=False, sidecar_kwargs=None):
    last = float(rows[-1][0])
    kwargs = {
        "elapsed_time_seconds": last,
        "sample_interval_seconds": 5,
    }
    if wired:
        kwargs.update(connection="plugged", brightness=0, effect="solid", load=0)
    if sidecar_kwargs:
        kwargs.update(sidecar_kwargs)
    text = wired_csv(rows) if wired else unplugged_csv(rows)
    return br.analyze_capture(text, sidecar_text(**kwargs))


class SidecarAndTemplateTests(unittest.TestCase):
    def test_template_is_valid_sidecar(self):
        template = br.template_sidecar_text()
        parsed = br.parse_sidecar(template)
        for key in br.REQUIRED_SIDECAR_KEYS:
            self.assertIn(key, parsed)
        self.assertIn("sample_interval_seconds", parsed)

    def test_sidecar_requires_all_six_fields(self):
        data = json.loads(sidecar_text())
        for key in sorted(br.REQUIRED_SIDECAR_KEYS):
            broken = dict(data)
            del broken[key]
            with self.subTest(missing=key):
                with self.assertRaises(br.CaptureError) as caught:
                    br.parse_sidecar(json.dumps(broken))
                self.assertIn(key, str(caught.exception))

    def test_sidecar_rejects_bad_types_and_unknown_fields(self):
        cases = [
            {"connection": "usb"},
            {"brightness": 256},
            {"brightness": -1},
            {"brightness": True},
            {"effect": ""},
            {"load": -1},
            {"load": 1.5},
            {"session_id": ""},
            {"elapsed_time_seconds": -1},
            {"elapsed_time_seconds": float("nan")},
            {"sample_interval_seconds": 0},
            {"charge_during_arming_seconds": -2},
            {"segments": [{"from_elapsed_seconds": 5}]},
            {"segments": [{"from_elapsed_seconds": 5, "load": 1}, {"from_elapsed_seconds": 5, "load": 2}]},
            {"segments": [{"from_elapsed_seconds": 5, "load": 1, "extra": 2}]},
            {"extra_field": 1},
        ]
        for override in cases:
            with self.subTest(override=override):
                with self.assertRaises(br.CaptureError):
                    br.parse_sidecar(sidecar_text(**override))

    def test_sidecar_elapsed_must_cover_last_row(self):
        rows = accepted_rows([600, 600, 600])
        with self.assertRaises(br.CaptureError) as caught:
            analyze_rows(rows, sidecar_kwargs={"elapsed_time_seconds": 10})
        self.assertIn("earlier than the last sample", str(caught.exception))


class ValidationTests(unittest.TestCase):
    def test_rejects_unknown_header(self):
        with self.assertRaises(br.CaptureError) as caught:
            br.analyze_capture("sample,raw\n1,550\n", sidecar_text(elapsed_time_seconds=1))
        self.assertIn("header", str(caught.exception))

    def test_rejects_empty_capture_and_header_only(self):
        for text in ("", "   \n", ",".join(br.UNPLUGGED_HEADER) + "\n"):
            with self.subTest(text=text):
                with self.assertRaises(br.CaptureError):
                    br.analyze_capture(text, sidecar_text())

    def test_rejects_incomplete_and_malformed_rows_explicitly(self):
        header = ",".join(br.UNPLUGGED_HEADER)
        good = "7,550,550,550,8,0"
        bad_rows = {
            "few columns": "12,550,550",
            "extra columns": "12,550,550,550,8,0,99",
            "blank row": "",
            "bad conversions": "12,550,550,550,9,0",
            "negative conversions": "12,550,550,550,-1,0",
            "failed with numbers": "12,550,550,550,0,0",
            "partial blank max": "12,550,550,,8,0",
            "inconsistent range": "12,550,560,550,8,0",
            "bad brightness": "12,550,550,550,8,256",
            "nonmonotonic time": "5,550,550,550,8,0",
            "nan time": "nan,550,550,550,8,0",
            "infinite time": "inf,550,550,550,8,0",
        }
        for name, row in bad_rows.items():
            text = f"{header}\n{good}\n{row}\n" if name != "nonmonotonic time" else f"{header}\n{good}\n{row}\n"
            with self.subTest(name=name):
                with self.assertRaises(br.CaptureError) as caught:
                    br.analyze_capture(text, sidecar_text(elapsed_time_seconds=20))
                self.assertTrue(caught.exception.errors, name)

    def test_rejects_failed_sample_with_zero_instead_of_blank(self):
        header = ",".join(br.UNPLUGGED_HEADER)
        with self.assertRaises(br.CaptureError) as caught:
            br.analyze_capture(
                f"{header}\n7,0,0,0,0,0\n",
                sidecar_text(elapsed_time_seconds=7, sample_interval_seconds=5),
            )
        self.assertIn("conversions=0", str(caught.exception))
        self.assertIn("valid zero", str(caught.exception))

    def test_rejects_brightness_or_connection_conflict(self):
        rows = accepted_rows([600, 600, 600], brightness=0)
        with self.assertRaises(br.CaptureError) as caught:
            analyze_rows(rows, sidecar_kwargs={"brightness": 255})
        self.assertIn("disagrees with sidecar brightness", str(caught.exception))
        with self.assertRaises(br.CaptureError) as caught:
            analyze_rows(rows, sidecar_kwargs={"connection": "plugged"})
        self.assertIn("connection mismatch", str(caught.exception))

    def test_wired_log_validates_vbus_and_connection(self):
        rows = [[0.0, 600, 600, 600, 8, 1, 0, 10, 20]]
        report = analyze_rows(rows, wired=True)
        self.assertEqual(report["connection"], "plugged")
        self.assertEqual(report["format"], "wired-log")
        with self.assertRaises(br.CaptureError) as caught:
            analyze_rows(rows, wired=True, sidecar_kwargs={"connection": "unplugged"})
        self.assertIn("connection mismatch", str(caught.exception))
        bad = [[0.0, 600, 600, 600, 8, 0, 0, 10, 20]]
        with self.assertRaises(br.CaptureError) as caught:
            analyze_rows(bad, wired=True)
        self.assertIn("vbus=0 conflicts", str(caught.exception))

    def test_bad_pio_column_is_rejected(self):
        header = ",".join(br.UNPLUGGED_HEADER_V2)
        with self.assertRaises(br.CaptureError):
            br.analyze_capture(
                f"{header}\n7,550,550,550,8,0,2\n",
                sidecar_text(elapsed_time_seconds=7, sample_interval_seconds=5),
            )


class ReplayMetricTests(unittest.TestCase):
    def test_failed_adc_and_valid_zero_are_separate(self):
        rows = [
            [7, 600, 600, 600, 8, 0],
            [12, "", "", "", 0, 0],
            [17, 0, 0, 0, 8, 0],
            [22, 550, 549, 551, 7, 0],
            [27, 550, 550, 550, 8, 0],
        ]
        report = analyze_rows(rows)
        counts = report["counts"]
        self.assertEqual(counts["total"], 5)
        self.assertEqual(counts["failed_adc"], 1)
        self.assertEqual(counts["valid_zero"], 1)
        self.assertEqual(counts["partial"], 1)
        self.assertEqual(counts["accepted"], 2)
        self.assertEqual(counts["rejected"], 3)
        self.assertEqual(report["adc"]["raw"]["median"], 575.0)
        classes = [sample["classification"] for sample in report["samples"]]
        self.assertEqual(classes, ["accepted", "failed_adc", "valid_zero", "partial", "accepted"])
        self.assertEqual(report["samples"][1]["adc_average"], None)
        self.assertEqual(report["samples"][2]["adc_average"], 0)

    def test_stats_transitions_and_time_in_low_bands(self):
        # 9 accepted batches -> 3 estimates at 17 s, 32 s, 47 s.
        values = [558, 560, 555, 551, 552, 553, 556, 559, 557]
        report = analyze_rows(accepted_rows(values))
        stats = report["adc"]["raw"]
        self.assertEqual(stats["count"], 9)
        self.assertEqual(stats["median"], float(statistics.median(values)))
        self.assertEqual(stats["min"], 551)
        self.assertEqual(stats["max"], 560)
        self.assertEqual(stats["range"], 9)
        self.assertEqual(report["adc"]["corrected"]["median"], stats["median"])
        estimates = report["estimates"]
        self.assertEqual([estimate["median_adc"] for estimate in estimates], [558, 552, 557])
        self.assertEqual([estimate["bars"] for estimate in estimates], [2, 1, 2])
        self.assertEqual([change["from_bars"] for change in report["replay"]["transitions"]], [2, 1])
        self.assertEqual([change["to_bars"] for change in report["replay"]["transitions"]], [1, 2])
        self.assertEqual(report["replay"]["oscillation_count"], 1)
        # Estimate intervals 17->32 and 32->47 attributed to 2 bars then 1 bar.
        self.assertEqual(report["replay"]["low_band_time_seconds"]["1"], 15.0)
        self.assertEqual(report["replay"]["low_band_time_seconds"]["2"], 15.0)
        self.assertEqual(report["replay"]["low_band_time_seconds"]["total"], 30.0)

    def test_warning_latency_requires_two_low_estimates(self):
        # Three estimates: 2 bars, 2 bars, 1 bar.
        values = [560, 561, 560, 558, 559, 558, 550, 551, 550]
        report = analyze_rows(accepted_rows(values), sidecar_kwargs={"elapsed_time_seconds": 47})
        warning = report["warning"]
        self.assertTrue(warning["qualified"])
        self.assertEqual(warning["first_low_sample_seconds"], 7.0)
        self.assertEqual(warning["first_low_estimate_seconds"], 17.0)
        self.assertEqual(warning["qualification_seconds"], 32.0)
        self.assertEqual(warning["latency_seconds"], 25.0)
        self.assertEqual(warning["qualification_after_first_low_estimate_seconds"], 15.0)
        self.assertEqual(warning["first_one_bar_estimate_seconds"], 47.0)
        self.assertFalse(report["calibration"]["lowest_band_calibrated"])
        self.assertFalse(report["calibration"]["threshold_change_recommended"])

    def test_non_low_estimate_resets_warning_qualification(self):
        # Low, high, low: never two consecutive low estimates.
        values = [554, 554, 554, 600, 600, 600, 554, 554, 554]
        report = analyze_rows(accepted_rows(values))
        # Hysteresis keeps the drop from 6 bars at 2 bars for raw 554 (+3 -> 557).
        self.assertEqual([estimate["bars"] for estimate in report["estimates"]], [1, 6, 2])
        self.assertEqual([estimate["warning_low_samples"] for estimate in report["estimates"]], [1, 0, 1])
        self.assertFalse(report["warning"]["qualified"])
        self.assertIsNone(report["warning"]["latency_seconds"])

    def test_unknown_after_six_bad_batches_resets_qualification_and_hysteresis(self):
        rows = [
            [7, 554, 554, 554, 8, 0],
            [12, 554, 554, 554, 8, 0],
            [17, 554, 554, 554, 8, 0],  # estimate 1 bar low_samples 1
            [22, "", "", "", 0, 0],
            [27, "", "", "", 0, 0],
            [32, "", "", "", 0, 0],
            [37, "", "", "", 0, 0],
            [42, "", "", "", 0, 0],
            [47, "", "", "", 0, 0],     # unknown -> hidden
            [52, 554, 554, 554, 8, 0],
            [57, 554, 554, 554, 8, 0],
            [62, 554, 554, 554, 8, 0],  # estimate 1 bar low_samples 1 again
        ]
        report = analyze_rows(rows)
        self.assertEqual([estimate["bars"] for estimate in report["estimates"]], [1, 0, 1])
        self.assertTrue(report["estimates"][1]["unknown"])
        self.assertEqual([estimate["warning_low_samples"] for estimate in report["estimates"]], [1, 0, 1])
        self.assertFalse(report["warning"]["qualified"])

    def test_sag_and_rebound_are_compensated_across_load_change(self):
        # Raw 575 with RGB off; full-load raw 555 + 20 correction = 575; rebound
        # back to 575 with RGB off. All three estimates stay at 4 bars.
        rows = accepted_rows([575, 575, 575, 555, 555, 555, 575, 575, 575], brightness=255)
        segments = [{"from_elapsed_seconds": 22, "load": br.BATTERY_RGB_REFERENCE_LOAD, "brightness": 255},
                    {"from_elapsed_seconds": 37, "load": 0, "brightness": 0}]
        # First three rows were actually captured at brightness 0; rewrite header rows.
        for index in range(3):
            rows[index][5] = 0
        for index in range(3, 6):
            rows[index][1] = rows[index][2] = rows[index][3] = 555
        for index in range(6, 9):
            rows[index][1] = rows[index][2] = rows[index][3] = 575
            rows[index][5] = 0
        report = analyze_rows(rows, sidecar_kwargs={
            "load": 0, "brightness": 0, "effect": "solid", "segments": segments,
        })
        self.assertEqual([estimate["median_adc"] for estimate in report["estimates"]], [575, 575, 575])
        self.assertEqual([estimate["bars"] for estimate in report["estimates"]], [4, 4, 4])
        self.assertEqual(report["replay"]["transitions"], [])
        self.assertEqual(report["replay"]["oscillations_across_load_changes"], 0)
        self.assertEqual(report["replay"]["low_band_switches_across_load_changes"], 0)
        self.assertEqual(report["adc"]["raw"]["min"], 555)
        self.assertEqual(report["adc"]["corrected"]["min"], 575)
        # Correction per row: 0, +20, 0.
        corrections = [sample["correction"] for sample in report["samples"]]
        self.assertEqual(corrections, [0, 0, 0, 20, 20, 20, 0, 0, 0])

    def test_noise_spread_and_hysteresis(self):
        # Noise around the 4/3 boundary: 575 (4 bars), then 572 stays 4 due to
        # 3-count hysteresis, then 570 drops to 3.
        values = [575, 575, 575, 572, 573, 571, 570, 570, 570]
        report = analyze_rows(accepted_rows(values))
        self.assertGreater(report["adc"]["raw"]["mad"], 0)
        self.assertEqual([estimate["bars"] for estimate in report["estimates"]], [4, 4, 3])
        self.assertEqual(len(report["replay"]["transitions"]), 1)
        self.assertEqual(report["replay"]["transitions"][0]["direction"], "down")

    def test_missing_samples_are_a_barrier_not_bridged(self):
        # Three low rows (estimate 1 bar, low_samples 1), then one row is
        # missing (17 -> 27), then three more low rows. Without the barrier
        # this would qualify; with the barrier qualification resets.
        rows = [
            [7, 554, 554, 554, 8, 0],
            [12, 554, 554, 554, 8, 0],
            [17, 554, 554, 554, 8, 0],
            [27, 554, 554, 554, 8, 0],
            [32, 554, 554, 554, 8, 0],
            [37, 554, 554, 554, 8, 0],
        ]
        report = analyze_rows(rows)
        gap = report["elapsed"]["missing_gaps"][0]
        self.assertEqual(gap["from_elapsed_seconds"], 17.0)
        self.assertEqual(gap["to_elapsed_seconds"], 27.0)
        self.assertEqual(gap["missing_samples_estimate"], 1)
        self.assertEqual(report["elapsed"]["missing_samples_estimate"], 1)
        self.assertTrue(report["samples"][3]["gap_before"])
        self.assertEqual(len(report["replay"]["barriers"]), 1)
        self.assertEqual([estimate["bars"] for estimate in report["estimates"]], [1, 1])
        self.assertEqual([estimate["warning_low_samples"] for estimate in report["estimates"]], [1, 1])
        self.assertFalse(report["warning"]["qualified"])
        # No band time attributed across the barrier.
        self.assertEqual(report["replay"]["low_band_time_seconds"]["1"], 0.0)
        self.assertEqual(report["replay"]["unattributed_gap_seconds"], 20.0)

    def test_unrecorded_tail_reports_lost_session_time(self):
        rows = accepted_rows([600, 600, 600])
        report = analyze_rows(rows, sidecar_kwargs={"elapsed_time_seconds": 600})
        self.assertEqual(report["elapsed"]["unrecorded_tail_seconds"], 583.0)
        self.assertTrue(any("power failure" in warning for warning in report["warnings"]))

    def test_arming_charge_and_cadence_warnings(self):
        rows = accepted_rows([600, 600, 600], start=7, step=5)
        report = analyze_rows(rows, sidecar_kwargs={"charge_during_arming_seconds": 45})
        self.assertTrue(any("arming" in warning for warning in report["warnings"]))
        self.assertEqual(report["elapsed"]["cadence_seconds"], 5.0)
        self.assertEqual(report["elapsed"]["cadence_source"], "sidecar")

    def test_oscillation_across_load_change_is_counted(self):
        # Uncompensated sag crosses from 3 bars to 2 bars at the load change,
        # then rebounds to 3 bars when the load is removed.
        rows = accepted_rows([566, 566, 566, 561, 561, 561, 566, 566, 566], brightness=255)
        for index in range(3):
            rows[index][5] = 0
        for index in range(6, 9):
            rows[index][5] = 0
        # Use load=0 in segments around samples so corrected equals raw: this
        # models an uncompensated/under-compensated load boundary to test the
        # oscillation metric itself.
        segments = [
            {"from_elapsed_seconds": 22, "load": 0, "brightness": 255},
            {"from_elapsed_seconds": 37, "load": 0, "brightness": 0},
        ]
        report = analyze_rows(rows, sidecar_kwargs={
            "load": 0, "brightness": 0, "effect": "solid", "segments": segments,
        })
        self.assertEqual([estimate["bars"] for estimate in report["estimates"]], [3, 2, 3])
        self.assertEqual(report["replay"]["oscillation_count"], 1)
        self.assertEqual(report["replay"]["low_band_crossing_count"], 2)
        self.assertEqual(report["replay"]["oscillations_across_load_changes"], 2)
        self.assertEqual(report["replay"]["low_band_switches_across_load_changes"], 2)

    def test_plugged_and_unplugged_use_separate_scales_and_warning(self):
        unplugged_rows = accepted_rows([600, 600, 600], brightness=0)
        unplugged = analyze_rows(unplugged_rows)
        self.assertEqual([estimate["bars"] for estimate in unplugged["estimates"]], [6])
        wired_rows = [[7.0, 600, 600, 600, 8, 1, 0, 2, 20],
                      [8.0, 600, 600, 600, 8, 1, 0, 2, 20],
                      [9.0, 600, 600, 600, 8, 1, 0, 2, 20]]
        plugged = analyze_rows(wired_rows, wired=True,
                               sidecar_kwargs={"session_id": "synthetic-plugged"})
        # Wired floor 578 / top 649 maps 600 to 3 bars, not the unplugged 6.
        self.assertEqual([estimate["bars"] for estimate in plugged["estimates"]], [3])
        self.assertFalse(plugged["warning"]["applicable"])
        self.assertFalse(plugged["warning"]["qualified"])
        self.assertNotEqual(unplugged["sidecar"]["session_id"], plugged["sidecar"]["session_id"])

    def test_reconnect_runs_stay_separate_and_plugged_low_filter(self):
        wired_rows = [
            [0.0, 200, 200, 200, 8, 1, 0, 1, 20],
            [1.0, 200, 200, 200, 8, 1, 0, 1, 20],
            [2.0, 200, 200, 200, 8, 1, 0, 1, 20],
            [3.0, 600, 600, 600, 8, 1, 0, 3, 20],
            [4.0, 600, 600, 600, 8, 1, 0, 3, 20],
            [5.0, 600, 600, 600, 8, 1, 0, 3, 20],
        ]
        report = analyze_rows(wired_rows, wired=True, sidecar_kwargs={"sample_interval_seconds": 1})
        self.assertEqual(report["counts"]["wired_low"], 3)
        self.assertEqual([estimate["bars"] for estimate in report["estimates"]], [3])
        self.assertEqual(report["samples"][0]["classification"], "wired_low")

    def test_reconnect_capture_with_trailing_power_loss_tail(self):
        # The unplugged capture ends on a low-band estimate; a separate plugged
        # session is not merged. A tail beyond the last row is explicit.
        rows = accepted_rows([554, 554, 554, 554, 554, 554])
        report = analyze_rows(rows, sidecar_kwargs={
            "session_id": "unplugged-before-reconnect",
            "elapsed_time_seconds": 60,
        })
        self.assertEqual(report["sidecar"]["session_id"], "unplugged-before-reconnect")
        self.assertTrue(report["warning"]["qualified"])
        self.assertEqual(report["elapsed"]["unrecorded_tail_seconds"], 28.0)


class CliTests(unittest.TestCase):
    def test_cli_analyze_success_and_strict_json(self):
        rows = accepted_rows([554, 554, 554, 554, 554, 554])
        with tempfile.TemporaryDirectory() as tmp:
            capture = Path(tmp) / "capture.csv"
            sidecar = Path(tmp) / "capture.json"
            report_path = Path(tmp) / "report.json"
            capture.write_text(unplugged_csv(rows))
            sidecar.write_text(sidecar_text(
                elapsed_time_seconds=47, sample_interval_seconds=5,
                charge_during_arming_seconds=20,
            ))
            result = subprocess.run(
                [sys.executable, str(SCRIPT), "analyze", str(capture), "--sidecar", str(sidecar), "--json", str(report_path)],
                cwd=REPO_ROOT, capture_output=True, text=True, check=False,
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("warning: qualified", result.stdout)
            self.assertIn("Lowest one-bar band remains uncalibrated", result.stdout)
            report = json.loads(report_path.read_text())
            json.dumps(report, allow_nan=False)
            self.assertEqual(report["counts"]["accepted"], 6)

    def test_cli_rejects_malformed_capture_without_traceback(self):
        with tempfile.TemporaryDirectory() as tmp:
            capture = Path(tmp) / "capture.csv"
            sidecar = Path(tmp) / "capture.json"
            capture.write_text(",".join(br.UNPLUGGED_HEADER) + "\n7,550,550,550,8,0\n12,550\n")
            sidecar.write_text(sidecar_text(elapsed_time_seconds=20, sample_interval_seconds=5))
            result = subprocess.run(
                [sys.executable, str(SCRIPT), "analyze", str(capture), "--sidecar", str(sidecar)],
                cwd=REPO_ROOT, capture_output=True, text=True, check=False,
            )
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("REJECTED:", result.stderr)
            self.assertIn("row 3", result.stderr)
            self.assertNotIn("Traceback", result.stderr)

    def test_cli_template(self):
        result = subprocess.run(
            [sys.executable, str(SCRIPT), "--template"],
            cwd=REPO_ROOT, capture_output=True, text=True, check=False,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("session_id", result.stdout)
        json.loads(result.stdout)


class ProductionCCrossCheckTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cc = os.environ.get("CC") or shutil.which("cc")
        if not cc:
            raise AssertionError("host C compiler (cc) is required for the production-C cross-check")
        cls.tempdir = tempfile.TemporaryDirectory()
        cls.binary = Path(cls.tempdir.name) / "battery_replay_reference"
        command = [
            cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
            "-I", str(REPO_ROOT / "keyboards/kemove/snowfox/v1_5"),
            "-I", str(REPO_ROOT),
            "-I", str(SUPPORT_INCLUDE),
            str(REFERENCE_C), "-o", str(cls.binary),
        ]
        compiled = subprocess.run(command, cwd=REPO_ROOT, capture_output=True, text=True, check=False)
        if compiled.returncode != 0:
            raise AssertionError(f"reference compile failed:\n{compiled.stdout}\n{compiled.stderr}")

    @classmethod
    def tearDownClass(cls):
        cls.tempdir.cleanup()

    def run_reference(self, args, text):
        result = subprocess.run(
            [str(self.binary), *args], input=text, capture_output=True, text=True, check=False,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        return [line for line in result.stdout.splitlines() if line]

    def test_segment_mapping_matches_production_c_exhaustively(self):
        lines = []
        expected = []
        for wired in (0, 1):
            for raw in range(1024):
                lines.append(f"seg {raw} {wired}")
                expected.append(br.battery_segments(raw, wired != 0))
        actual = [int(value) for value in self.run_reference(["functions"], "\n".join(lines) + "\n")]
        self.assertEqual(actual, expected)

    def test_hysteresis_and_sag_match_production_c(self):
        raw_values = sorted({0, 1, 2, 3, 1022, 1023}
                            | {value + delta for value in (546, 556, 565, 574, 578, 586, 600, 637, 649)
                               for delta in (-4, -3, -2, -1, 0, 1, 2, 3, 4)})
        lines = []
        expected = []
        for wired in (0, 1):
            for raw in raw_values:
                if not 0 <= raw <= 1023:
                    continue
                for previous in range(0, 11):
                    lines.append(f"hyst {raw} {wired} {previous}")
                    expected.append(br.battery_level_with_hysteresis(raw, wired != 0, previous))
        for load in (0, 1, 2, 363895, 363896, 382090, 382091, 727790, 727791, 727792, 1000000, 4294967295):
            lines.append(f"sag {load}")
            expected.append(br.sag_correction(load))
        actual = [int(value) for value in self.run_reference(["functions"], "\n".join(lines) + "\n")]
        self.assertEqual(actual, expected)

    def capture_for_task_vector(self, vectors, wired=False):
        times = [7 + 5 * index for index in range(len(vectors))]
        rows = []
        for elapsed, (load, kind, raw) in zip(times, vectors):
            if wired:
                def row(avg, minimum, maximum, conversions):
                    return [float(elapsed), avg, minimum, maximum, conversions, 1, 0, 0, 20]
            else:
                def row(avg, minimum, maximum, conversions):
                    return [elapsed, avg, minimum, maximum, conversions, 0]
            if kind == "fail":
                rows.append(row("", "", "", 0))
            elif kind == "partial":
                rows.append(row(raw, raw, raw, 7))
            elif kind == "zero":
                rows.append(row(0, 0, 0, 8))
            elif kind == "full":
                rows.append(row(1023, 1023, 1023, 8))
            else:
                rows.append(row(raw, raw, raw, 8))
        base_load = vectors[0][0]
        segments = []
        previous_load = base_load
        for elapsed, (load, _kind, _raw) in zip(times, vectors):
            if load != previous_load:
                segments.append({"from_elapsed_seconds": elapsed, "load": load})
                previous_load = load
        kwargs = {
            "session_id": "c-vector",
            "connection": "plugged" if wired else "unplugged",
            "brightness": 0,
            "effect": "solid",
            "load": base_load,
            "elapsed_time_seconds": times[-1],
            "sample_interval_seconds": 5,
        }
        if segments:
            kwargs["segments"] = segments
        text = wired_csv(rows) if wired else unplugged_csv(rows)
        return br.analyze_capture(text, sidecar_text(**kwargs))

    def task_reference(self, wired, vectors, initial_load=0):
        lines = []
        for load, kind, raw in vectors:
            if kind in ("ok", "partial"):
                lines.append(f"{load} {kind} {raw}")
            else:
                lines.append(f"{load} {kind}")
        output = self.run_reference(["task", "1" if wired else "0", str(initial_load)], "\n".join(lines) + "\n")
        estimates = []
        for line in output:
            fields = line.split()
            self.assertEqual(fields[0], "estimate")
            estimates.append({
                "time_ms": int(fields[1]),
                "bars": int(fields[2]),
                "warning_low_samples": int(fields[3]),
            })
        return estimates

    def assert_matches_task(self, vectors, wired=False):
        reference = self.task_reference(wired, vectors)
        report = self.capture_for_task_vector(vectors, wired=wired)
        python_estimates = report["estimates"]
        self.assertEqual(len(python_estimates), len(reference))
        self.assertEqual([estimate["bars"] for estimate in python_estimates],
                         [estimate["bars"] for estimate in reference])
        self.assertEqual([(estimate["warning_low_samples"] or 0) for estimate in python_estimates],
                         [estimate["warning_low_samples"] for estimate in reference])
        return report, reference

    def test_warning_qualification_reset_and_escalation_match_production_task(self):
        vectors = (
            [(0, "ok", 550)] * 3  # 1 bar, low_samples 1
            + [(0, "ok", 551)] * 3  # 1 bar, low_samples 2
            + [(0, "ok", 600)] * 3  # 6 bars resets
            + [(0, "ok", 560)] * 3  # 2 bars low_samples 1
            + [(0, "ok", 556)] * 3  # 2 bars low_samples 2
        )
        report, reference = self.assert_matches_task(vectors)
        self.assertEqual([estimate["bars"] for estimate in report["estimates"]], [1, 1, 6, 2, 2])
        self.assertEqual([entry["warning_low_samples"] for entry in reference], [1, 2, 0, 1, 2])
        self.assertTrue(report["warning"]["qualified"])

    def test_sag_load_change_vector_matches_production_task(self):
        vectors = (
            [(0, "ok", 575)] * 3
            + [(br.BATTERY_RGB_REFERENCE_LOAD, "ok", 555)] * 3
            + [(0, "ok", 575)] * 3
        )
        report, reference = self.assert_matches_task(vectors)
        self.assertEqual([estimate["bars"] for estimate in report["estimates"]], [4, 4, 4])
        self.assertEqual([entry["warning_low_samples"] for entry in reference], [0, 0, 0])
        self.assertEqual(report["replay"]["oscillations_across_load_changes"], 0)

    def test_hysteresis_vector_matches_production_task(self):
        vectors = (
            [(0, "ok", 575)] * 3
            + [(0, "ok", 572)] * 3
            + [(0, "ok", 570)] * 3
        )
        report, _reference = self.assert_matches_task(vectors)
        self.assertEqual([estimate["bars"] for estimate in report["estimates"]], [4, 4, 3])

    def test_invalid_zero_partial_full_and_unknown_match_production_task(self):
        vectors = (
            [(0, "zero", 0), (0, "full", 0), (0, "partial", 550),
             (0, "fail", 0), (0, "ok", 554), (0, "ok", 554)]  # 6 attempts -> unknown
            + [(0, "ok", 554)] * 3  # fresh group -> 1 bar low_samples 1
            + [(0, "fail", 0)] * 6  # unknown resets
            + [(0, "ok", 600)] * 3  # 6 bars
        )
        report, reference = self.assert_matches_task(vectors)
        self.assertEqual([estimate["bars"] for estimate in report["estimates"]], [0, 1, 0, 6])
        self.assertEqual([entry["warning_low_samples"] for entry in reference], [0, 1, 0, 0])
        self.assertEqual(report["counts"]["valid_zero"], 1)
        self.assertEqual(report["counts"]["full_scale"], 1)
        self.assertEqual(report["counts"]["partial"], 1)
        self.assertEqual(report["counts"]["failed_adc"], 7)

    def test_wired_vector_and_frame_bounds_match_production_task(self):
        # Wired low rejection (<273), then valid batches at 600 -> 3 wired bars.
        vectors = (
            [(0, "ok", 200)] * 6  # all rejected -> unknown
            + [(0, "ok", 600)] * 3
        )
        report, reference = self.assert_matches_task(vectors, wired=True)
        self.assertEqual([estimate["bars"] for estimate in report["estimates"]], [0, 3])
        self.assertEqual([entry["warning_low_samples"] for entry in reference], [0, 0])
        self.assertFalse(report["warning"]["applicable"])

    def test_production_constants_do_not_drift(self):
        source = BATTERY_C.read_text()
        expected = {
            "BATTERY_SAMPLES": br.BATTERY_SAMPLES,
            "BATTERY_RAW_EMPTY": br.BATTERY_RAW_EMPTY,
            "BATTERY_RAW_FULL": br.BATTERY_RAW_FULL,
            "BATTERY_USB_SCALE_FLOOR": br.BATTERY_USB_SCALE_FLOOR,
            "BATTERY_USB_RAW_TOP": br.BATTERY_USB_RAW_TOP,
            "BATTERY_LEVEL_HYSTERESIS": br.BATTERY_LEVEL_HYSTERESIS,
            "BATTERY_RGB_REFERENCE_DROP": br.BATTERY_RGB_REFERENCE_DROP,
        }
        for name, value in expected.items():
            match = re.search(rf"\b{name}\s*=\s*(\d+)", source)
            self.assertIsNotNone(match, name)
            self.assertEqual(int(match.group(1)), value, name)
        match = re.search(r"BATTERY_RGB_REFERENCE_LOAD\s*=\s*([0-9u\s*()+]+),", source)
        self.assertIsNotNone(match)
        expression = match.group(1).replace("u", "").strip()
        self.assertEqual(eval(expression, {"__builtins__": {}}, {}), br.BATTERY_RGB_REFERENCE_LOAD)


if __name__ == "__main__":
    unittest.main()

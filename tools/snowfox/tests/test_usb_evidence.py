# SPDX-License-Identifier: GPL-2.0-or-later
"""Fixture tests for tools/snowfox/usb_evidence.py (roadmap Phase 03).

Labelled synthetic captures stand in for the ten physical setups: unplugged,
charger, power bank, data-blocked cable, slow enumeration, active host,
sleeping host, resume, hub and rapid unplug/replug. They exercise what the
traced firmware fields can distinguish, indistinguishable histories,
contradictory samples, timeouts/aliasing and missing fields. Nothing here
touches a device; the fixtures are synthetic and labelled as such.

Run from the repository root:
    python3 -m unittest discover -s tools/snowfox/tests -v
"""

from pathlib import Path
import csv
import io
import json
import math
import re
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import usb_evidence as ue  # noqa: E402

SCRIPT = Path(__file__).resolve().parents[1] / "usb_evidence.py"
REPO_ROOT = Path(__file__).resolve().parents[3]


def row(t, vbus=0, state="stopped", traffic=0, rwu="?", sof="?", pio="?"):
    return {"elapsed_ms": str(t), "vbus": str(vbus), "usb_state": state,
            "host_traffic": str(traffic), "remote_wakeup": str(rwu),
            "sof_frame": str(sof), "pio0_17": str(pio)}


def capture(rows, known=None, event=None):
    """Build capture CSV text; signal columns default to unknown."""
    out = io.StringIO()
    writer = csv.writer(out, lineterminator="\n")
    writer.writerow(ue.COLUMNS)
    for index, values in enumerate(rows, start=1):
        filled = {name: "" for name in ue.COLUMNS}
        filled.update({name: "?" for name in
                       ("vbus", "usb_state", "host_traffic", "remote_wakeup",
                        "sof_frame", "pio0_17", "bt_connected")})
        filled["sample"] = str(index)
        if known is not None:
            filled["known_setup"] = known
        if event is not None:
            filled["event"] = event
        filled.update(values)
        writer.writerow([filled[name] for name in ue.COLUMNS])
    return out.getvalue()


def kinds(report):
    return {finding["kind"] for finding in report["findings"]}


def labels(report):
    return [sample["label"] for sample in report["samples"]]


def power_rows(count=3, start=0, step=500, **overrides):
    return [row(start + i * step, vbus=1, state="ready", traffic=0, **overrides)
            for i in range(count)]


def active_rows(count=3, start=0, step=100, sof_base=1000, **overrides):
    return [row(start + i * step, vbus=1, state="active", traffic=1, rwu=1,
                sof=sof_base + i, **overrides) for i in range(count)]


def sig(t, vbus, usb_state, host_traffic, remote_wakeup="?", sof="?", pio="?"):
    """Consistent raw-signal row builder for connection/timing regressions."""
    return {"elapsed_ms": str(t), "vbus": str(vbus), "usb_state": usb_state,
            "host_traffic": str(host_traffic), "remote_wakeup": str(remote_wakeup),
            "sof_frame": str(sof), "pio0_17": str(pio)}


def power_only(t, state="ready"):
    return sig(t, 1, state, 0)


def data_active(t):
    return sig(t, 1, "active", 1, remote_wakeup=1)


def data_suspended(t):
    return sig(t, 1, "suspended", 0, remote_wakeup=1)


def unpowered(t):
    return sig(t, 0, "stopped", 0)


def obs(t, vbus, usb_state, traffic, known="", event=""):
    """Raw-signal row with per-row owner columns (Phase 03.2 regressions)."""
    values = sig(t, vbus, usb_state, traffic)
    values["known_setup"] = known
    values["event"] = event
    return values


def active_quiet(t):
    return sig(t, 1, "active", 0)


def findings_of(report, kind):
    return [finding for finding in report["findings"] if finding["kind"] == kind]


def assert_finite(testcase, value, path="report"):
    if isinstance(value, float):
        testcase.assertTrue(math.isfinite(value),
                            f"non-finite number at {path}: {value!r}")
    elif isinstance(value, dict):
        for key, item in value.items():
            assert_finite(testcase, item, f"{path}.{key}")
    elif isinstance(value, (list, tuple)):
        for index, item in enumerate(value):
            assert_finite(testcase, item, f"{path}[{index}]")


class TemplateTests(unittest.TestCase):
    def test_template_covers_the_ten_scenarios(self):
        text = ue.template_text()
        rows = ue.parse_rows(text)
        self.assertEqual(len(rows), 10)
        setups = [(r["known_setup"], r["event"]) for r in rows]
        for setup in ("unplugged", "charger", "power-bank", "data-blocked-cable",
                      "slow-enumeration", "host-active", "host-sleeping", "hub"):
            self.assertIn(setup, [known for known, _ in setups])
        self.assertIn("plug", [event for _, event in setups])
        self.assertIn("sleep", [event for _, event in setups])
        self.assertIn("wake", [event for _, event in setups])
        self.assertIn("replug", [event for _, event in setups])

    def test_unfilled_template_parses_and_fails_for_missing_evidence(self):
        report = ue.check_capture(ue.template_text())
        self.assertEqual(report["verdict"], "FAIL")  # blocking: missing timestamps
        self.assertIn("missing-fields", kinds(report))
        self.assertIn("missing-timestamp", kinds(report))
        self.assertNotIn("parse-error", kinds(report))
        self.assertTrue(all(label == ue.INSUFFICIENT for label in labels(report)))

    def test_template_advice_names_the_missing_v098_fields(self):
        report = ue.check_capture(ue.template_text())
        advice = next(f["advice"] for f in report["findings"]
                      if f["kind"] == "missing-fields")
        self.assertIn("265ef347", advice)
        self.assertIn("08 00 33", advice)
        self.assertIn("system_profiler", advice)


class ScenarioTests(unittest.TestCase):
    def test_unplugged(self):
        report = ue.check_capture(capture([row(0), row(500)], known="unplugged"))
        self.assertEqual(report["verdict"], "PASS")
        self.assertEqual(labels(report), [ue.UNPOWERED, ue.UNPOWERED])
        self.assertIn("agreement", kinds(report))

    def test_charger_power_only(self):
        report = ue.check_capture(capture(power_rows(), known="charger"))
        self.assertEqual(report["verdict"], "PASS")
        self.assertEqual(set(labels(report)), {ue.POWER_ONLY})
        self.assertIn("agreement", kinds(report))

    def test_slow_enumeration_history(self):
        rows = power_rows(count=4, step=500) + active_rows(start=2000)
        report = ue.check_capture(capture(rows, known="slow-enumeration"))
        self.assertEqual(report["verdict"], "PASS")
        found = [f for f in report["findings"] if f["kind"] == "slow-enumeration"]
        self.assertEqual(len(found), 1)
        self.assertIn("2000 ms", found[0]["detail"])

    def test_fast_enumeration_is_not_flagged_slow(self):
        rows = power_rows(count=2, step=100) + active_rows(start=300)
        report = ue.check_capture(capture(rows))
        self.assertIn("enumeration", kinds(report))
        self.assertNotIn("slow-enumeration", kinds(report))

    def test_sleeping_host_and_resume_history(self):
        rows = (active_rows(count=3, start=0) +
                [row(1000, vbus=1, state="active", traffic=1, rwu=1, sof=2000)] +
                [row(t, vbus=1, state="suspended", traffic=0, rwu=1) for t in (2000, 3000)] +
                active_rows(start=4000))
        report = ue.check_capture(capture(rows))
        found = kinds(report)
        self.assertIn("sleep-transition", found)
        self.assertIn("resume", found)
        self.assertEqual(report["verdict"], "PASS")

    def test_resume_transition_sample_is_a_note_not_a_contradiction(self):
        rows = [row(0, vbus=1, state="suspended", traffic=1)]
        report = ue.check_capture(capture(rows))
        self.assertEqual(labels(report), [ue.RESUME_TRANSITION])
        self.assertIn("sample-note", kinds(report))
        self.assertNotIn("contradiction", kinds(report))
        self.assertEqual(report["verdict"], "PASS")

    def test_rapid_replug_history(self):
        rows = (active_rows(count=1, start=0) +
                [row(100), row(900)] +
                active_rows(count=1, start=1200) +
                [row(1300), row(2100)] +
                active_rows(count=1, start=2400))
        report = ue.check_capture(capture(rows))
        found = [f for f in report["findings"] if f["kind"] == "rapid-replug"]
        self.assertEqual(len(found), 1)
        self.assertIn("stuck-high VBUS hides unplugs", found[0]["detail"])

    def test_stuck_high_vbus_against_known_unplugged(self):
        # The historical fault: owner asserts the cable is out, VBUS reads 1.
        rows = power_rows(count=2, step=1000)
        report = ue.check_capture(capture(rows, known="unplugged"))
        self.assertIn("vbus-stuck-high", kinds(report))
        self.assertEqual(report["verdict"], "PASS")  # valid evidence, not a broken capture
        found = [f for f in report["findings"] if f["kind"] == "vbus-stuck-high"]
        self.assertTrue(all(f["sample"] for f in found))

    def test_hub_matches_active_host(self):
        report = ue.check_capture(capture(active_rows(), known="hub"))
        self.assertEqual(set(labels(report)), {ue.DATA_ACTIVE})
        self.assertIn("agreement", kinds(report))
        self.assertEqual(report["verdict"], "PASS")


class IndistinguishabilityTests(unittest.TestCase):
    def test_power_sources_are_indistinguishable_from_fields(self):
        fields = power_rows(count=4, step=250)
        reports = {}
        for setup in ("charger", "power-bank", "data-blocked-cable"):
            reports[setup] = ue.check_capture(capture(fields, known=setup))
            self.assertEqual(set(labels(reports[setup])), {ue.POWER_ONLY})
            self.assertIn("agreement", kinds(reports[setup]))
        # With the owner column removed the three captures are byte-identical
        # and the inference must not pick a winner.
        anonymous = ue.check_capture(capture(fields))
        self.assertEqual(labels(anonymous), [ue.POWER_ONLY] * 4)
        self.assertNotIn("agreement", kinds(anonymous))
        self.assertNotIn("mismatch", kinds(anonymous))
        power_only = ue.COMPATIBLE_SETUPS[ue.POWER_ONLY]
        self.assertTrue({"charger", "power-bank", "data-blocked-cable"} <= power_only)

    def test_hub_and_direct_host_are_indistinguishable_from_fields(self):
        fields = active_rows(count=4)
        for setup in ("host-active", "hub"):
            report = ue.check_capture(capture(fields, known=setup))
            self.assertEqual(set(labels(report)), {ue.DATA_ACTIVE})
        anonymous = ue.check_capture(capture(fields))
        self.assertEqual(set(labels(anonymous)), {ue.DATA_ACTIVE})
        self.assertTrue({"host-active", "hub", "slow-enumeration"} <=
                        ue.COMPATIBLE_SETUPS[ue.DATA_ACTIVE])

    def test_missing_data_session_never_proves_charging(self):
        report = ue.check_capture(capture(power_rows()))
        text = " ".join(f"{f.get('kind', '')} {f.get('detail', '')}"
                        for f in report["findings"])
        self.assertNotIn("charging", text.lower())
        joined = " ".join(report["distinguishability"]
                          ["indistinguishable_from_firmware_fields"])
        self.assertIn("NEVER proves charging", joined)
        self.assertNotIn("charging", report["inference_counts"])

    def test_pio0_17_never_changes_the_inference(self):
        low = ue.check_capture(capture(power_rows(count=3, pio=0)))
        high = ue.check_capture(capture(power_rows(count=3, pio=1)))
        self.assertEqual(labels(low), labels(high))
        self.assertEqual([f["kind"] for f in low["findings"]],
                         [f["kind"] for f in high["findings"]])


class ContradictionTests(unittest.TestCase):
    def test_vbus_low_with_active_session(self):
        rows = [row(0, vbus=0, state="active", traffic=1, rwu=1)]
        report = ue.check_capture(capture(rows, known="host-active"))
        self.assertEqual(labels(report), [ue.CONTRADICTORY])
        self.assertIn("contradiction", kinds(report))
        self.assertEqual(report["verdict"], "FAIL")

    def test_traffic_without_power(self):
        rows = [row(0, vbus=0, state="stopped", traffic=1)]
        report = ue.check_capture(capture(rows))
        self.assertEqual(labels(report), [ue.CONTRADICTORY])
        self.assertEqual(report["verdict"], "FAIL")

    def test_known_setup_conflicting_with_live_data(self):
        rows = active_rows(count=2)
        report = ue.check_capture(capture(rows, known="data-blocked-cable"))
        self.assertIn("mismatch", kinds(report))
        self.assertEqual(report["verdict"], "FAIL")

    def test_invalid_values_are_reported_per_sample(self):
        rows = [row(0, vbus=2), row(500, state="bogus")]
        report = ue.check_capture(capture(rows))
        invalid = [f for f in report["findings"] if f["kind"] == "invalid-value"]
        self.assertEqual(len(invalid), 2)
        self.assertEqual(report["verdict"], "FAIL")

    def test_invalid_event_and_known_setup(self):
        rows = [dict(row(0), event="explode", known_setup="toaster")]
        report = ue.check_capture(capture(rows))
        self.assertIn("invalid-event", kinds(report))
        self.assertIn("invalid-known-setup", kinds(report))
        self.assertEqual(report["verdict"], "FAIL")

    def test_missing_columns_are_a_parse_error(self):
        text = "sample,elapsed_ms,vbus\n1,0,1\n"
        report = ue.check_capture(text)
        self.assertIn("parse-error", kinds(report))
        self.assertEqual(report["verdict"], "FAIL")


class TimeoutTests(unittest.TestCase):
    def test_active_without_sof_past_the_traffic_timeout(self):
        # Dense 10 ms sampling supports continuous coverage for the 500 ms run.
        rows = [row(t, vbus=1, state="active", traffic=0, rwu=1)
                for t in range(0, 1001, 10)]
        report = ue.check_capture(capture(rows))
        self.assertEqual(set(labels(report)), {ue.DATA_ACTIVE_QUIET})
        self.assertIn("active-without-sof", kinds(report))
        self.assertEqual(report["verdict"], "FAIL")

    def test_brief_active_quiet_inside_the_timeout_is_only_a_note(self):
        rows = [row(0, vbus=1, state="active", traffic=1, rwu=1),
                row(20, vbus=1, state="active", traffic=0, rwu=1),
                row(40, vbus=1, state="active", traffic=1, rwu=1)]
        report = ue.check_capture(capture(rows))
        self.assertIn("sample-note", kinds(report))
        self.assertNotIn("active-without-sof", kinds(report))
        self.assertEqual(report["verdict"], "PASS")

    def test_coarse_sampling_flags_aliasing(self):
        rows = [row(0, vbus=1, state="active", traffic=1, sof=100),
                row(5000, vbus=1, state="active", traffic=1, sof=5100)]
        report = ue.check_capture(capture(rows))
        aliasing = [f for f in report["findings"] if f["kind"] == "aliasing"]
        self.assertEqual(len(aliasing), 1)
        self.assertIn("5000", aliasing[0]["detail"])
        self.assertEqual(report["verdict"], "PASS")

    def test_missing_timestamps_block_history_analysis(self):
        rows = [dict(row(0), elapsed_ms=""), dict(row(0), elapsed_ms="")]
        report = ue.check_capture(capture(rows))
        self.assertIn("missing-timestamp", kinds(report))
        self.assertEqual(report["verdict"], "FAIL")

    def test_enumeration_transient_sof_before_configuration(self):
        rows = [row(0, vbus=1, state="ready", traffic=1, sof=7)]
        report = ue.check_capture(capture(rows, known="slow-enumeration"))
        self.assertEqual(labels(report), [ue.ENUM_TRANSIENT])
        self.assertIn("agreement", kinds(report))
        self.assertEqual(report["verdict"], "PASS")


class MissingFieldTests(unittest.TestCase):
    def test_unknown_signals_stay_insufficient_and_never_guess(self):
        rows = [dict(row(0), vbus="?", usb_state="?", host_traffic="?"),
                dict(row(1000), vbus="?", usb_state="?", host_traffic="?")]
        report = ue.check_capture(capture(rows, known="charger"))
        self.assertEqual(set(labels(report)), {ue.INSUFFICIENT})
        self.assertIn("missing-fields", kinds(report))
        # No agreement/mismatch is claimed while fields are unknown.
        self.assertNotIn("agreement", kinds(report))
        self.assertNotIn("mismatch", kinds(report))

    def test_partial_fields_are_still_insufficient(self):
        rows = [dict(row(0), usb_state="?", host_traffic="?")]  # vbus=0 only
        report = ue.check_capture(capture(rows))
        self.assertEqual(labels(report), [ue.INSUFFICIENT])
        gaps = report["missing_fields"]
        self.assertEqual(gaps, {"usb_state": 1, "host_traffic": 1})


class DistinguishabilityTests(unittest.TestCase):
    def test_report_lists_freshness_and_limits(self):
        report = ue.distinguishability()
        self.assertEqual(report["freshness"]["vbus"],
                         "instantaneous register read; can be stale-high in hardware")
        self.assertIn("latched", report["freshness"]["usb_state"])
        self.assertIn("16", report["freshness"]["host_traffic"])
        self.assertTrue(any("charger vs power bank" in item for item in
                            report["indistinguishable_from_firmware_fields"]))
        self.assertTrue(any("direct host vs hub" in item for item in
                            report["indistinguishable_from_firmware_fields"]))

    def test_render_includes_verdict_and_classes(self):
        report = ue.check_capture(capture(power_rows(), known="charger"))
        text = ue.render(report)
        self.assertIn("verdict: PASS", text)
        self.assertIn("power-only", text)
        self.assertIn("can distinguish", text)
        self.assertIn("cannot", text)


class ValidationBeforeInferenceTests(unittest.TestCase):
    def test_invalid_known_setup_with_unknown_signals_and_zero_elapsed(self):
        report = ue.check_capture(capture([{"elapsed_ms": "0"}], known="toaster"))
        self.assertEqual(report["verdict"], "FAIL")
        found = findings_of(report, "invalid-known-setup")
        self.assertEqual(len(found), 1)
        self.assertEqual(found[0]["sample"], "1")
        self.assertEqual(report["samples"][0]["known_setup"], "toaster")
        self.assertEqual(report["samples"][0]["label"], ue.INSUFFICIENT)

    def test_charger_with_no_usable_observations_is_explicit_non_pass(self):
        report = ue.check_capture(capture([{"elapsed_ms": "0"}], known="charger"))
        self.assertEqual(report["verdict"], "FAIL")
        self.assertIn("no-usable-observations", report["blocking_kinds"])
        self.assertEqual(report["usable_observations"], 0)
        self.assertEqual(report["samples"][0]["label"], ue.INSUFFICIENT)
        self.assertNotIn("agreement", kinds(report))
        self.assertNotIn("mismatch", kinds(report))
        text = " ".join(finding["detail"].lower()
                        for finding in report["findings"])
        self.assertNotIn("charging", text)

    def test_mixed_quality_capture_keeps_partial_observation_and_grades_per_row(self):
        partial = {"elapsed_ms": "100", "vbus": "1", "usb_state": "?",
                   "host_traffic": "?", "setup_note": "partial row"}
        rows = [sig(0, 1, "ready", 0), partial, sig(200, 1, "ready", 0)]
        report = ue.check_capture(capture(rows, known="charger"))
        self.assertEqual(labels(report),
                         [ue.POWER_ONLY, ue.INSUFFICIENT, ue.POWER_ONLY])
        self.assertEqual(report["usable_observations"], 2)
        self.assertEqual(report["missing_fields"],
                         {"usb_state": 1, "host_traffic": 1})
        self.assertIn("missing-fields", kinds(report))
        self.assertEqual(report["verdict"], "PASS")
        partial_sample = report["samples"][1]
        self.assertEqual(partial_sample["vbus"], 1)
        self.assertIsNone(partial_sample["usb_state"])
        self.assertIsNone(partial_sample["host_traffic"])
        self.assertEqual(partial_sample["setup_note"], "partial row")
        self.assertIn("agreement", kinds(report))

    def test_malformed_value_preserves_other_parsed_fields(self):
        values = sig(0, 1, "bogus", 1, remote_wakeup=0, sof=12, pio=1)
        report = ue.check_capture(capture([values]))
        self.assertEqual(report["verdict"], "FAIL")
        invalid = findings_of(report, "invalid-value")
        self.assertEqual([finding["field"] for finding in invalid], ["usb_state"])
        sample = report["samples"][0]
        self.assertEqual(sample["vbus"], 1)
        self.assertEqual(sample["host_traffic"], 1)
        self.assertEqual(sample["remote_wakeup"], 0)
        self.assertEqual(sample["sof_frame"], 12)
        self.assertEqual(sample["pio0_17"], 1)
        self.assertIsNone(sample["usb_state"])
        self.assertEqual(sample["label"], ue.INSUFFICIENT)
        self.assertNotIn("vbus", report["missing_fields"])
        self.assertNotIn("host_traffic", report["missing_fields"])
        self.assertNotIn("usb_state", report["missing_fields"])
        self.assertEqual([error["field"] for error in sample["errors"]],
                         ["usb_state"])

    def test_unknown_tokens_are_not_malformed(self):
        values = sig(0, "?", "?", "?")
        values.update({"remote_wakeup": "unknown", "sof_frame": "n/a",
                       "pio0_17": "?"})
        report = ue.check_capture(capture([values], known="charger"))
        self.assertNotIn("invalid-value", kinds(report))
        sample = report["samples"][0]
        for key in ("vbus", "usb_state", "host_traffic", "remote_wakeup",
                    "sof_frame", "pio0_17"):
            self.assertIsNone(sample[key])
        self.assertEqual(report["missing_fields"],
                         {"vbus": 1, "usb_state": 1, "host_traffic": 1})

    def test_binary_fields_reject_malformed_values(self):
        cases = [
            ("vbus", "2", ue.INSUFFICIENT),
            ("host_traffic", "abc", ue.INSUFFICIENT),
            ("remote_wakeup", "2", ue.DATA_ACTIVE),
            ("bt_connected", "yes", ue.DATA_ACTIVE),
            ("pio0_17", "-1", ue.DATA_ACTIVE),
        ]
        for field, bad, expected_label in cases:
            with self.subTest(field=field, value=bad):
                values = sig(0, 1, "active", 1)
                values["bt_connected"] = "0"
                values[field] = bad
                report = ue.check_capture(capture([values]))
                self.assertEqual(report["verdict"], "FAIL")
                invalid = findings_of(report, "invalid-value")
                self.assertEqual([finding["field"] for finding in invalid], [field])
                self.assertEqual(report["samples"][0]["label"], expected_label)
        for bad in ("abc", "-3"):
            with self.subTest(field="sof_frame", value=bad):
                values = sig(0, 1, "active", 1)
                values["sof_frame"] = bad
                report = ue.check_capture(capture([values]))
                self.assertEqual(report["verdict"], "FAIL")
                self.assertEqual([finding["field"]
                                  for finding in findings_of(report, "invalid-value")],
                                 ["sof_frame"])
                self.assertEqual(report["samples"][0]["label"], ue.DATA_ACTIVE)


class TimestampValidationTests(unittest.TestCase):
    def test_missing_timestamp_is_per_sample_and_blocks_history(self):
        rows = [sig(0, 1, "ready", 0),
                dict(sig(100, 1, "active", 1), elapsed_ms="?")]
        report = ue.check_capture(capture(rows))
        self.assertEqual(report["verdict"], "FAIL")
        missing = findings_of(report, "missing-timestamp")
        self.assertEqual([finding["sample"] for finding in missing], ["2"])
        self.assertIsNone(report["samples"][1]["elapsed_ms"])
        self.assertNotIn("enumeration", kinds(report))
        self.assertFalse(findings_of(report, "slow-enumeration"))

    def test_missing_invalid_and_nonfinite_timestamps_return_structured_errors(self):
        for raw in ("", "?", "abc", "NaN", "nan", "inf", "Infinity",
                    "-inf", "-1", "1e999"):
            with self.subTest(raw=raw):
                values = sig(0, 1, "ready", 0)
                values["elapsed_ms"] = raw
                report = ue.check_capture(capture([values]))
                self.assertEqual(report["verdict"], "FAIL")
                self.assertIsNone(report["samples"][0]["elapsed_ms"])
                if raw in ("", "?"):
                    self.assertIn("missing-timestamp", kinds(report))
                    self.assertNotIn("invalid-timestamp", kinds(report))
                else:
                    self.assertIn("invalid-timestamp", kinds(report))
                    self.assertNotIn("missing-timestamp", kinds(report))
                forbidden = {"enumeration", "slow-enumeration", "resume",
                             "sleep-transition", "rapid-replug"}
                self.assertFalse(kinds(report) & forbidden)
                assert_finite(self, report)
                json.dumps(report, allow_nan=False)

    def test_unordered_timestamps_0_1000_500_do_not_invent_transitions(self):
        rows = [sig(0, 1, "ready", 0), sig(1000, 1, "active", 1),
                sig(500, 0, "stopped", 0)]
        report = ue.check_capture(capture(rows))
        self.assertEqual(report["verdict"], "FAIL")
        unordered = findings_of(report, "unordered-timestamp")
        self.assertEqual(len(unordered), 1)
        self.assertEqual(unordered[0]["sample"], "3")
        forbidden = {"enumeration", "slow-enumeration", "resume",
                     "sleep-transition", "rapid-replug", "uncertain-interval"}
        self.assertFalse(kinds(report) & forbidden)
        self.assertEqual(report["max_gap_ms"], 0.0)
        assert_finite(self, report)
        json.dumps(report, allow_nan=False)

    def test_equal_timestamps_are_accepted_in_csv_order_with_zero_duration(self):
        rows = [sig(100, 1, "ready", 0), sig(100, 1, "active", 1)]
        report = ue.check_capture(capture(rows))
        self.assertEqual(report["verdict"], "PASS")
        self.assertEqual(labels(report), [ue.POWER_ONLY, ue.DATA_ACTIVE])
        self.assertNotIn("invalid-timestamp", kinds(report))
        self.assertNotIn("unordered-timestamp", kinds(report))
        enums = findings_of(report, "enumeration")
        self.assertEqual(len(enums), 1)
        self.assertEqual(enums[0]["delay_ms"], 0.0)
        self.assertEqual(report["max_gap_ms"], 0.0)


class UsbStateTests(unittest.TestCase):
    def test_usbstate_enum_matches_chibios_header_and_transitions(self):
        header = (REPO_ROOT / "lib/chibios/os/hal/include/hal_usb.h").read_text(
            encoding="utf-8")
        enum_names = {
            "uninitialized": "USB_UNINIT", "stopped": "USB_STOP",
            "ready": "USB_READY", "selected": "USB_SELECTED",
            "active": "USB_ACTIVE", "suspended": "USB_SUSPENDED",
        }
        for state, value in ue.USB_STATE_ENUM_VALUES.items():
            enum_name = enum_names[state]
            self.assertRegex(header, rf"\b{enum_name}\s*=\s*{value}\b")
        self.assertEqual(set(ue.USB_STATES), set(ue.USB_STATE_ENUM_VALUES))
        self.assertEqual(set(ue.USB_STATE_ENUM_VALUES.values()), set(range(6)))
        source = (REPO_ROOT / "lib/chibios/os/hal/src/hal_usb.c").read_text(
            encoding="utf-8")
        for pattern in (
            r"usbp->state\s*=\s*USB_STOP;",
            r"usbp->state\s*=\s*USB_READY;",
            r"usbp->state\s*=\s*USB_SELECTED;",
            r"usbp->state\s*=\s*USB_ACTIVE;",
            r"usbp->state\s*=\s*USB_SUSPENDED;",
            r"usbp->state\s*=\s*usbp->saved_state;",
        ):
            self.assertRegex(source, pattern)

    def test_uninitialized_and_selected_states_are_supported(self):
        for state in ue.USB_STATES:
            with self.subTest(state=state):
                report = ue.check_capture(capture([sig(0, 1, state, 0)]))
                self.assertEqual(report["samples"][0]["usb_state"], state)
                self.assertNotIn("invalid-value", kinds(report))
        for raw, canonical in (("uninit", "uninitialized"),
                               ("address-selected", "selected"),
                               ("USB_ACTIVE", "active")):
            with self.subTest(state=raw):
                report = ue.check_capture(capture([sig(0, 1, raw, 1)]))
                self.assertEqual(report["samples"][0]["usb_state"], canonical)
        report = ue.check_capture(capture([sig(0, 1, "bogus", 0)]))
        self.assertIn("invalid-value", kinds(report))

    def test_ready_selected_active_sequence_measures_20ms_and_selected_is_not_data(self):
        rows = [sig(0, 1, "ready", 0), sig(10, 1, "selected", 0),
                sig(20, 1, "active", 1)]
        report = ue.check_capture(capture(rows))
        self.assertEqual(labels(report),
                         [ue.POWER_ONLY, ue.POWER_ONLY, ue.DATA_ACTIVE])
        selected = report["samples"][1]
        self.assertEqual(selected["label"], ue.POWER_ONLY)
        self.assertIn("not configuration selected", " ".join(selected["notes"]))
        enums = [finding for finding in report["findings"]
                 if finding["kind"] in ("enumeration", "slow-enumeration")]
        self.assertEqual(len(enums), 1)
        self.assertEqual(enums[0]["kind"], "enumeration")
        self.assertEqual(enums[0]["delay_ms"], 20.0)
        self.assertIn("20 ms", enums[0]["detail"])
        self.assertEqual(report["verdict"], "PASS")

    def test_selected_with_sof_is_transient_not_configured_data(self):
        report = ue.check_capture(capture([sig(0, 1, "selected", 1)],
                                           known="slow-enumeration"))
        self.assertEqual(labels(report), [ue.ENUM_TRANSIENT])
        self.assertIn("address-selected",
                      " ".join(report["samples"][0]["notes"]).lower())
        self.assertNotIn(ue.DATA_ACTIVE, labels(report))
        self.assertIn("agreement", kinds(report))


class ConnectionTrackingTests(unittest.TestCase):
    def test_enumeration_after_unplug_uses_new_attempt_not_first_active(self):
        rows = [data_active(0), unpowered(10), power_only(20), data_active(40)]
        report = ue.check_capture(capture(rows))
        self.assertEqual(report["verdict"], "PASS")
        enums = findings_of(report, "enumeration")
        self.assertEqual(len(enums), 1)
        self.assertEqual(enums[0]["delay_ms"], 20.0)
        self.assertEqual(enums[0]["detail"], "power-only -> data-active after 20 ms")
        self.assertFalse(findings_of(report, "slow-enumeration"))
        self.assertTrue(all(finding.get("delay_ms") is None or
                            finding["delay_ms"] >= 0 for finding in enums))

    def test_unplug_resets_pending_so_long_gap_is_not_slow(self):
        rows = [power_only(0), unpowered(500), power_only(5000),
                data_active(5200)]
        report = ue.check_capture(capture(rows))
        self.assertEqual(report["verdict"], "PASS")
        enums = findings_of(report, "enumeration")
        self.assertEqual(len(enums), 1)
        self.assertEqual(enums[0]["delay_ms"], 200.0)
        self.assertIn("200 ms", enums[0]["detail"])
        self.assertNotIn("5200", enums[0]["detail"])
        self.assertFalse(findings_of(report, "slow-enumeration"))

    def test_slow_enumeration_threshold_999_1000_1001(self):
        for elapsed, expected_kind in ((999, "enumeration"),
                                       (1000, "slow-enumeration"),
                                       (1001, "slow-enumeration")):
            with self.subTest(elapsed=elapsed):
                report = ue.check_capture(
                    capture([power_only(0), data_active(elapsed)]))
                enum_findings = [finding for finding in report["findings"]
                                 if finding["kind"] in
                                 ("enumeration", "slow-enumeration")]
                self.assertEqual(len(enum_findings), 1)
                self.assertEqual(enum_findings[0]["kind"], expected_kind)
                self.assertEqual(enum_findings[0]["delay_ms"], float(elapsed))
                self.assertIn(f"after {elapsed} ms",
                              enum_findings[0]["detail"])
                self.assertEqual(report["verdict"], "PASS")

    def test_sleep_resume_does_not_create_power_on_enumeration(self):
        rows = [data_active(0), data_suspended(1000), data_active(2000)]
        report = ue.check_capture(capture(rows))
        self.assertEqual(report["verdict"], "PASS")
        self.assertEqual(labels(report),
                         [ue.DATA_ACTIVE, ue.DATA_SUSPENDED, ue.DATA_ACTIVE])
        self.assertIn("sleep-transition", kinds(report))
        self.assertIn("resume", kinds(report))
        self.assertFalse(findings_of(report, "enumeration"))
        self.assertFalse(findings_of(report, "slow-enumeration"))
        resume = findings_of(report, "resume")[0]
        self.assertIn("2000 ms", resume["detail"])
        self.assertFalse(resume["new_power_on_enumeration"])

    def test_multiple_cycles_tracked_separately(self):
        rows = [power_only(0), data_active(20), unpowered(30),
                power_only(40), data_active(60), unpowered(70),
                power_only(80), data_active(1180)]
        report = ue.check_capture(capture(rows))
        self.assertEqual(report["verdict"], "PASS")
        enums = findings_of(report, "enumeration")
        slow = findings_of(report, "slow-enumeration")
        self.assertEqual([finding["delay_ms"] for finding in enums], [20.0, 20.0])
        self.assertEqual([finding["delay_ms"] for finding in slow], [1100.0])
        attempts = {finding["attempt"] for finding in enums + slow}
        self.assertEqual(len(attempts), 3)

    def test_barrier_missing_contradictory_evidence_breaks_timing(self):
        missing_row = sig(500, "?", "?", "?")
        report = ue.check_capture(
            capture([power_only(0), missing_row, data_active(1000)]))
        self.assertEqual(labels(report),
                         [ue.POWER_ONLY, ue.INSUFFICIENT, ue.DATA_ACTIVE])
        self.assertEqual(report["usable_observations"], 2)
        self.assertEqual(report["verdict"], "PASS")
        self.assertFalse(findings_of(report, "enumeration"))
        self.assertFalse(findings_of(report, "slow-enumeration"))
        self.assertIn("uncertain-interval", kinds(report))

        contradiction = sig(500, 0, "active", 1)
        report = ue.check_capture(
            capture([power_only(0), contradiction, data_active(1000)]))
        self.assertEqual(report["verdict"], "FAIL")
        self.assertIn("contradiction", kinds(report))
        self.assertFalse(findings_of(report, "enumeration"))
        self.assertFalse(findings_of(report, "slow-enumeration"))
        self.assertIn("uncertain-interval", kinds(report))

    def test_quiet_timeout_not_bridged_across_missing_or_contradictory_evidence(self):
        quiet = lambda t: sig(t, 1, "active", 0)  # noqa: E731
        first_run = [quiet(t) for t in range(0, 241, 10)]
        second_run = [quiet(t) for t in range(260, 501, 10)]
        missing_row = sig(250, "?", "?", "?")
        report = ue.check_capture(capture(
            first_run + [missing_row] + second_run))
        self.assertEqual(labels(report)[len(first_run)], ue.INSUFFICIENT)
        self.assertEqual(labels(report).count(ue.INSUFFICIENT), 1)
        self.assertEqual(set(labels(report)),
                         {ue.DATA_ACTIVE_QUIET, ue.INSUFFICIENT})
        self.assertEqual(report["verdict"], "PASS")
        self.assertFalse(findings_of(report, "active-without-sof"))
        self.assertIn("uncertain-interval", kinds(report))

        contradiction = sig(250, 0, "active", 1)
        report = ue.check_capture(capture(
            first_run + [contradiction] + second_run))
        self.assertEqual(report["verdict"], "FAIL")
        self.assertIn("contradiction", kinds(report))
        self.assertFalse(findings_of(report, "active-without-sof"))
        self.assertIn("uncertain-interval", kinds(report))

    def test_genuine_timeout_before_barrier_is_retained(self):
        quiet = lambda t: sig(t, 1, "active", 0)  # noqa: E731
        report = ue.check_capture(capture(
            [quiet(t) for t in range(0, 601, 10)] + [sig(700, "?", "?", "?")]))
        self.assertIn("active-without-sof", kinds(report))
        self.assertEqual(report["verdict"], "FAIL")

    def test_enumeration_finding_exposes_sampling_bounds_and_aliasing(self):
        report = ue.check_capture(capture([power_only(0), data_active(2000)]))
        slow = findings_of(report, "slow-enumeration")
        self.assertEqual(len(slow), 1)
        self.assertEqual(slow[0]["delay_ms"], 2000.0)
        self.assertEqual(slow[0]["lower_bound_ms"], 0.0)
        self.assertEqual(slow[0]["upper_bound_ms"], 2000.0)
        self.assertEqual(slow[0]["sampling_gap_ms"], 2000.0)
        aliasing = findings_of(report, "aliasing")
        self.assertEqual(len(aliasing), 1)
        self.assertIn("2000", aliasing[0]["detail"])


class UnpluggedObservationTests(unittest.TestCase):
    def test_owner_unplugged_vbus_high_ready_is_possible_stuck_high(self):
        # Dense 5 ms samples cover the interval for persistent evidence; the
        # sparse negative control lives in StuckHighContinuityRegressionTests.
        rows = [sig(0, 1, "ready", 0), sig(5, 1, "ready", 0)]
        report = ue.check_capture(capture(rows, known="unplugged"))
        self.assertEqual(report["verdict"], "PASS")
        self.assertEqual(set(labels(report)), {ue.POWER_ONLY})
        found = findings_of(report, "vbus-stuck-high")
        self.assertEqual(len(found), 2)
        self.assertTrue(all(finding["persistence"] == "persistent-evidence"
                            for finding in found))
        self.assertIn("possible stuck-high VBUS", found[0]["detail"])
        self.assertIn("persistent evidence", found[0]["detail"])
        self.assertIn("not proof of a physical fault", found[0]["detail"])
        sample = report["samples"][0]
        self.assertEqual(sample["known_setup"], "unplugged")
        self.assertEqual(sample["label"], ue.POWER_ONLY)
        self.assertEqual(sample["cross_check"]["kind"], "vbus-stuck-high")
        self.assertEqual(sample["cross_check"]["owner_observation"], "unplugged")
        self.assertEqual(sample["cross_check"]["firmware_observation"], ue.POWER_ONLY)
        self.assertNotIn("mismatch", kinds(report))

    def test_owner_unplugged_vbus_high_stale_active_keeps_timeout_evidence(self):
        # Dense 10 ms samples establish continuous quiet coverage.
        rows = [sig(t, 1, "active", 0) for t in range(0, 601, 10)]
        report = ue.check_capture(capture(rows, known="unplugged"))
        self.assertEqual(set(labels(report)), {ue.DATA_ACTIVE_QUIET})
        self.assertEqual(report["verdict"], "FAIL")
        self.assertIn("vbus-stuck-high", kinds(report))
        self.assertIn("active-without-sof", kinds(report))
        self.assertNotIn("mismatch", kinds(report))
        sample = report["samples"][0]
        self.assertEqual(sample["known_setup"], "unplugged")
        self.assertEqual(sample["label"], ue.DATA_ACTIVE_QUIET)
        self.assertEqual(sample["cross_check"]["kind"], "vbus-stuck-high")
        self.assertEqual(findings_of(report, "vbus-stuck-high")[0]
                         ["persistence"], "persistent-evidence")

    def test_owner_unplugged_vbus_high_suspended_is_possible_stuck_high(self):
        rows = [sig(0, 1, "suspended", 0), sig(1000, 1, "suspended", 0)]
        report = ue.check_capture(capture(rows, known="unplugged"))
        self.assertEqual(report["verdict"], "PASS")
        self.assertEqual(set(labels(report)), {ue.DATA_SUSPENDED})
        found = findings_of(report, "vbus-stuck-high")
        self.assertEqual(len(found), 2)
        self.assertNotIn("active-without-sof", kinds(report))
        self.assertNotIn("mismatch", kinds(report))
        self.assertEqual(report["samples"][0]["known_setup"], "unplugged")
        self.assertEqual(report["samples"][0]["label"], ue.DATA_SUSPENDED)

    def test_transient_vs_persistent_stuck_high_and_no_fault_attribution(self):
        single = ue.check_capture(
            capture([sig(0, 1, "ready", 0)], known="unplugged"))
        single_found = findings_of(single, "vbus-stuck-high")
        self.assertEqual(len(single_found), 1)
        self.assertEqual(single_found[0]["persistence"], "single-observation")
        detail = single_found[0]["detail"]
        self.assertIn("possible stuck-high VBUS", detail)
        self.assertIn("single observation/transient inconsistency", detail)
        self.assertIn("cannot prove a physical fault from one trace", detail)
        self.assertEqual(single["verdict"], "PASS")
        self.assertEqual(single["samples"][0]["cross_check"]["persistence"],
                         "single-observation")

        persistent = ue.check_capture(
            capture([sig(0, 1, "ready", 0), sig(5, 1, "ready", 0)],
                    known="unplugged"))
        persistent_found = findings_of(persistent, "vbus-stuck-high")
        self.assertTrue(all(finding["persistence"] == "persistent-evidence"
                            for finding in persistent_found))
        self.assertIn("still not proof", persistent_found[0]["detail"])
        self.assertNotIn("positive evidence",
                         persistent_found[0]["detail"].lower())

    def test_genuine_contradiction_and_live_traffic_conflict_are_retained(self):
        report = ue.check_capture(
            capture([sig(0, 0, "active", 0)], known="unplugged"))
        self.assertEqual(labels(report), [ue.CONTRADICTORY])
        self.assertIn("contradiction", kinds(report))
        self.assertEqual(report["verdict"], "FAIL")

        report = ue.check_capture(
            capture([data_active(0)], known="unplugged"))
        self.assertEqual(labels(report), [ue.DATA_ACTIVE])
        self.assertIn("mismatch", kinds(report))
        self.assertNotIn("vbus-stuck-high", kinds(report))
        self.assertEqual(report["verdict"], "FAIL")


class AdviceAndReportTests(unittest.TestCase):
    def test_advice_corrects_four_field_getter_and_names_host_traffic(self):
        report = ue.check_capture(ue.template_text())
        advice = next(finding["advice"] for finding in report["findings"]
                      if finding["kind"] == "missing-fields")
        self.assertIn("host_traffic", advice)
        self.assertIn("16 ms", advice)
        self.assertIn("firmware-evaluated", advice)
        self.assertIn("frame counter alone is insufficient", advice)
        self.assertIn("08 00 33", advice)
        self.assertIn("omitted host_traffic", advice)
        self.assertIn("Live USB VIA queries", advice)
        self.assertIn("cannot capture an unplugged interval", advice)
        self.assertIn("offline capture", advice)
        self.assertIn("export them over VIA", advice)
        self.assertIn("paper-only", advice)
        self.assertIn("no firmware getter or telemetry is implemented", advice)
        self.assertIn("265ef347", advice)
        self.assertIn("system_profiler", advice)

    def test_class_list_includes_states_limitations_and_paper_option(self):
        classes = ue.distinguishability()
        distinguishable = " ".join(classes["distinguishable"])
        indistinguishable = " ".join(classes["indistinguishable_from_firmware_fields"])
        self.assertIn("uninitialized", distinguishable)
        self.assertIn("selected", distinguishable)
        self.assertIn("address assignment alone does not establish configured data",
                      distinguishable)
        self.assertIn("possible stuck-high VBUS", distinguishable)
        self.assertIn("live usb via queries", indistinguishable.lower())
        self.assertIn("cannot capture an unplugged interval", indistinguishable)
        self.assertIn("sparse frame counter alone", indistinguishable)
        self.assertIn("NEVER proves charging", indistinguishable)
        self.assertIn("host_traffic", classes["proposed_getter_fields"])
        self.assertIn("16 ms", classes["proposed_getter_fields"]["host_traffic"])
        self.assertIn("not a sparse frame counter",
                      classes["proposed_getter_fields"]["host_traffic"])
        self.assertIn("bounded RAM ring buffer",
                      classes["offline_capture_paper_only"])
        self.assertIn("exported over VIA",
                      classes["offline_capture_paper_only"])
        self.assertIn("Not implemented", classes["offline_capture_paper_only"])

    def test_proposed_fields_suffice_on_synthetic_data(self):
        cases = [
            ("unplugged", [sig(0, 0, "stopped", 0)], ue.UNPOWERED),
            ("charger", [sig(0, 1, "ready", 0), sig(100, 1, "selected", 0)],
             ue.POWER_ONLY),
            ("host-active", [sig(0, 1, "active", 1, remote_wakeup=1)],
             ue.DATA_ACTIVE),
            ("host-sleeping", [sig(0, 1, "suspended", 0, remote_wakeup=1)],
             ue.DATA_SUSPENDED),
        ]
        for known, rows, expected_label in cases:
            with self.subTest(known=known):
                report = ue.check_capture(capture(rows, known=known))
                self.assertEqual(report["missing_fields"], {})
                self.assertEqual(set(labels(report)), {expected_label})
                self.assertIn("agreement", kinds(report))
                self.assertEqual(report["verdict"], "PASS")

        enum_report = ue.check_capture(capture(
            [sig(0, 1, "ready", 0), sig(10, 1, "selected", 0),
             sig(20, 1, "active", 1, remote_wakeup=1)]))
        self.assertEqual(enum_report["missing_fields"], {})
        self.assertEqual(findings_of(enum_report, "enumeration")[0]["delay_ms"],
                         20.0)

        resume_report = ue.check_capture(capture(
            [sig(0, 1, "active", 1), sig(1000, 1, "suspended", 0),
             sig(2000, 1, "active", 1)]))
        self.assertEqual(resume_report["missing_fields"], {})
        self.assertIn("resume", kinds(resume_report))
        self.assertFalse(findings_of(resume_report, "enumeration"))

        stuck = ue.check_capture(capture(
            [sig(0, 1, "ready", 0)], known="unplugged"))
        self.assertEqual(stuck["missing_fields"], {})
        self.assertIn("vbus-stuck-high", kinds(stuck))

    def test_sparse_frame_counter_alone_is_insufficient(self):
        rows = [
            dict(sig(0, 1, "active", 1), host_traffic="?", sof_frame="100"),
            dict(sig(5000, 1, "active", 1), host_traffic="?", sof_frame="5100"),
        ]
        report = ue.check_capture(capture(rows))
        self.assertEqual(set(labels(report)), {ue.INSUFFICIENT})
        self.assertEqual(report["missing_fields"].get("host_traffic"), 2)
        self.assertEqual(report["verdict"], "FAIL")
        self.assertIn("aliasing", kinds(report))
        self.assertIn("no-usable-observations", report["blocking_kinds"])
        self.assertNotIn(ue.DATA_ACTIVE, labels(report))

    def test_notes_and_per_sample_inference_are_preserved_and_inspectable(self):
        values = sig(0, 1, "ready", 0)
        values.update({
            "setup_note": "wall charger, known charge-only",
            "visible_cue": "plug sweep after 200 ms",
            "cue_note": "sweep observed",
            "selected_route": "USB",
            "radio_status": "Connected; USB priority",
            "bt_connected": "0",
        })
        report = ue.check_capture(capture([values], known="charger"))
        sample = report["samples"][0]
        self.assertEqual(sample["setup_note"], "wall charger, known charge-only")
        self.assertEqual(sample["cue_note"], "sweep observed")
        self.assertEqual(sample["visible_cue"], "plug sweep after 200 ms")
        self.assertEqual(sample["selected_route"], "USB")
        self.assertEqual(sample["radio_status"], "Connected; USB priority")
        self.assertEqual(sample["bt_connected"], 0)
        self.assertEqual(sample["known_setup"], "charger")
        self.assertEqual(sample["label"], ue.POWER_ONLY)
        self.assertEqual(sample["cross_check"]["kind"], "agreement")
        rendered = ue.render(report)
        self.assertIn("per-sample inference vs known setup", rendered)
        self.assertIn("known_setup=charger", rendered)
        self.assertIn("firmware_inference=power-only", rendered)
        self.assertIn("setup_note=wall charger, known charge-only", rendered)
        self.assertIn("cue_note=sweep observed", rendered)
        self.assertIn("visible_cue=plug sweep after 200 ms", rendered)
        self.assertIn("route=USB", rendered)
        self.assertIn("radio_status=Connected; USB priority", rendered)
        assert_finite(self, report)
        roundtrip = json.loads(json.dumps(report, allow_nan=False))
        self.assertEqual(roundtrip["samples"][0]["known_setup"], "charger")
        self.assertEqual(roundtrip["samples"][0]["label"], ue.POWER_ONLY)
        self.assertEqual(roundtrip["samples"][0]["setup_note"],
                         "wall charger, known charge-only")


class CliTests(unittest.TestCase):
    def _run(self, csv_text, *extra_args):
        with tempfile.TemporaryDirectory() as tmp:
            csv_path = Path(tmp) / "capture.csv"
            json_path = Path(tmp) / "report.json"
            csv_path.write_text(csv_text, encoding="utf-8")
            proc = subprocess.run(
                [sys.executable, str(SCRIPT), "check", str(csv_path),
                 "--json", str(json_path), *extra_args],
                capture_output=True, text=True, cwd=str(REPO_ROOT))
            raw = json_path.read_text(encoding="utf-8") if json_path.exists() else None
            payload = None
            if raw is not None:
                def reject_constant(token):
                    raise AssertionError(f"non-finite JSON token {token!r}")
                payload = json.loads(raw, parse_constant=reject_constant)
            return proc, payload

    def test_cli_pass_verdict_json_notes_and_exit_zero(self):
        values = sig(0, 1, "ready", 0)
        values.update({"setup_note": "cli charger note", "cue_note": "cli cue",
                       "visible_cue": "sweep", "selected_route": "USB",
                       "radio_status": "Connected", "bt_connected": "0"})
        proc, payload = self._run(capture([values], known="charger"))
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("verdict: PASS", proc.stdout)
        self.assertIn("known_setup=charger", proc.stdout)
        self.assertIn("firmware_inference=power-only", proc.stdout)
        self.assertEqual(payload["verdict"], "PASS")
        self.assertEqual(payload["usable_observations"], 1)
        self.assertEqual(payload["samples"][0]["setup_note"], "cli charger note")
        self.assertEqual(payload["samples"][0]["cue_note"], "cli cue")
        self.assertEqual(payload["samples"][0]["known_setup"], "charger")
        self.assertEqual(payload["samples"][0]["label"], ue.POWER_ONLY)
        assert_finite(self, payload)

    def test_cli_fail_unusable_data_and_invalid_known_setup_nonzero_exit(self):
        for known, expected_kind in (("charger", "no-usable-observations"),
                                     ("toaster", "invalid-known-setup")):
            with self.subTest(known=known):
                proc, payload = self._run(
                    capture([{"elapsed_ms": "0"}], known=known))
                self.assertEqual(proc.returncode, 1)
                self.assertIn("verdict: FAIL", proc.stdout)
                self.assertNotIn("Traceback", proc.stderr)
                self.assertEqual(payload["verdict"], "FAIL")
                self.assertIn(expected_kind,
                              {finding["kind"]
                               for finding in payload["findings"]})
                self.assertEqual(payload["usable_observations"], 0)
                assert_finite(self, payload)

    def test_cli_invalid_and_unordered_timestamps_structured_nonzero_exit(self):
        cases = [
            (capture([dict(sig(0, 1, "ready", 0), elapsed_ms="abc")]),
             "invalid-timestamp"),
            (capture([dict(sig(0, 1, "ready", 0), elapsed_ms="NaN")]),
             "invalid-timestamp"),
            (capture([dict(sig(0, 1, "ready", 0), elapsed_ms="-5")]),
             "invalid-timestamp"),
            (capture([sig(0, 1, "ready", 0), sig(1000, 1, "active", 1),
                      sig(500, 0, "stopped", 0)]), "unordered-timestamp"),
        ]
        for csv_text, expected_kind in cases:
            with self.subTest(kind=expected_kind):
                proc, payload = self._run(csv_text)
                self.assertEqual(proc.returncode, 1)
                self.assertNotIn("Traceback", proc.stderr)
                self.assertEqual(payload["verdict"], "FAIL")
                self.assertIn(expected_kind,
                              {finding["kind"]
                               for finding in payload["findings"]})
                self.assertNotIn("enumeration",
                                 {finding["kind"]
                                  for finding in payload["findings"]})
                assert_finite(self, payload)

    def test_cli_template_and_classes_commands_still_work(self):
        template = subprocess.run(
            [sys.executable, str(SCRIPT), "--template"],
            capture_output=True, text=True, cwd=str(REPO_ROOT))
        self.assertEqual(template.returncode, 0)
        self.assertEqual(len(ue.parse_rows(template.stdout)), 10)
        classes = subprocess.run(
            [sys.executable, str(SCRIPT), "--classes"],
            capture_output=True, text=True, cwd=str(REPO_ROOT))
        self.assertEqual(classes.returncode, 0)
        payload = json.loads(classes.stdout)
        self.assertIn("proposed_getter_fields", payload)
        self.assertIn("offline_capture_paper_only", payload)
        assert_finite(self, payload)


class HighVbusAttemptSplitRegressionTests(unittest.TestCase):
    def test_owner_unplug_and_replug_with_vbus_high_measures_from_replug(self):
        rows = [
            obs(0, 1, "ready", 0, "charger", ""),
            obs(500, 1, "ready", 0, "unplugged", "unplug"),
            obs(5000, 1, "ready", 0, "slow-enumeration", "replug"),
            obs(5200, 1, "active", 1, "host-active", ""),
        ]
        report = ue.check_capture(capture(rows))
        self.assertEqual(report["verdict"], "PASS")
        self.assertEqual(labels(report),
                         [ue.POWER_ONLY, ue.POWER_ONLY, ue.POWER_ONLY,
                          ue.DATA_ACTIVE])
        untouched = report["samples"][1]
        self.assertEqual(untouched["label"], ue.POWER_ONLY)
        self.assertEqual(untouched["known_setup"], "unplugged")
        self.assertEqual(untouched["cross_check"]["kind"], "vbus-stuck-high")
        self.assertEqual(untouched["cross_check"]["firmware_observation"],
                         ue.POWER_ONLY)
        enums = findings_of(report, "enumeration")
        self.assertEqual(len(enums), 1)
        self.assertEqual(enums[0]["delay_ms"], 200.0)
        self.assertEqual(enums[0]["attempt"], 2)
        self.assertEqual(enums[0]["detail"],
                         "power-only -> data-active after 200 ms")
        self.assertEqual(enums[0]["sampling_gap_ms"], 200.0)
        self.assertEqual(enums[0]["lower_bound_ms"], 0.0)
        self.assertEqual(enums[0]["upper_bound_ms"], 200.0)
        self.assertFalse(findings_of(report, "slow-enumeration"))
        self.assertNotIn("5200", enums[0]["detail"])
        self.assertIn("uncertain-interval", kinds(report))
        aliasing = findings_of(report, "aliasing")
        self.assertEqual(len(aliasing), 1)
        self.assertIn("4500", aliasing[0]["detail"])

    def test_stale_active_at_owner_unplug_is_preserved_for_new_attempt(self):
        rows = [
            obs(0, 1, "active", 1, "host-active", ""),
            obs(10, 1, "active", 0, "unplugged", "unplug"),
            obs(20, 1, "ready", 0, "slow-enumeration", "replug"),
            obs(40, 1, "active", 1, "host-active", ""),
        ]
        report = ue.check_capture(capture(rows))
        self.assertEqual(report["verdict"], "PASS")
        stale = report["samples"][1]
        self.assertEqual(stale["label"], ue.DATA_ACTIVE_QUIET)
        self.assertEqual(stale["known_setup"], "unplugged")
        self.assertEqual(stale["cross_check"]["kind"], "vbus-stuck-high")
        self.assertEqual(stale["cross_check"]["firmware_observation"],
                         ue.DATA_ACTIVE_QUIET)
        enums = findings_of(report, "enumeration")
        self.assertEqual(len(enums), 1)
        self.assertEqual(enums[0]["delay_ms"], 20.0)
        self.assertEqual(enums[0]["attempt"], 2)
        self.assertEqual(enums[0]["detail"],
                         "power-only -> data-active after 20 ms")
        self.assertFalse(findings_of(report, "slow-enumeration"))
        self.assertNotIn("active-without-sof", kinds(report))
        self.assertNotIn("sleep-transition", kinds(report))
        self.assertNotIn("resume", kinds(report))

    def test_event_only_and_known_setup_only_boundaries_split_attempts(self):
        event_only = [
            obs(0, 1, "ready", 0, "charger", ""),
            obs(500, 1, "ready", 0, "", "unplug"),
            obs(5000, 1, "ready", 0, "", "replug"),
            obs(5200, 1, "active", 1, "host-active", ""),
        ]
        report = ue.check_capture(capture(event_only))
        enums = findings_of(report, "enumeration")
        self.assertEqual(len(enums), 1)
        self.assertEqual(enums[0]["delay_ms"], 200.0)
        self.assertEqual(enums[0]["attempt"], 2)
        self.assertFalse(findings_of(report, "slow-enumeration"))
        self.assertEqual(report["verdict"], "PASS")

        known_only = [
            obs(0, 1, "ready", 0, "charger", ""),
            obs(500, 1, "ready", 0, "unplugged", ""),
            obs(1000, 1, "ready", 0, "unplugged", ""),
            obs(5000, 1, "ready", 0, "slow-enumeration", ""),
            obs(5200, 1, "active", 1, "host-active", ""),
        ]
        report = ue.check_capture(capture(known_only))
        enums = findings_of(report, "enumeration")
        self.assertEqual(len(enums), 1)
        self.assertEqual(enums[0]["delay_ms"], 200.0)
        self.assertEqual(enums[0]["attempt"], 2)
        self.assertFalse(findings_of(report, "slow-enumeration"))
        self.assertEqual(report["verdict"], "PASS")
        stuck = findings_of(report, "vbus-stuck-high")
        self.assertEqual(len(stuck), 2)
        self.assertTrue(all(f["persistence"] == "single-observation"
                            for f in stuck))

    def test_repeated_unplugged_rows_and_multiple_attempts_count_edges_once(self):
        rows = [
            obs(0, 1, "ready", 0, "charger", ""),
            obs(500, 1, "ready", 0, "unplugged", "unplug"),
            obs(900, 1, "ready", 0, "unplugged", "unplug"),
            obs(1000, 1, "ready", 0, "unplugged", ""),
            obs(2000, 1, "ready", 0, "slow-enumeration", "replug"),
            obs(2020, 1, "active", 1, "host-active", ""),
            obs(2100, 1, "active", 0, "unplugged", "unplug"),
            obs(2200, 1, "ready", 0, "", "replug"),
            obs(2240, 1, "active", 1, "", ""),
        ]
        report = ue.check_capture(capture(rows))
        self.assertEqual(report["verdict"], "PASS")
        enums = findings_of(report, "enumeration")
        self.assertEqual([f["delay_ms"] for f in enums], [20.0, 40.0])
        self.assertEqual([f["attempt"] for f in enums], [2, 3])
        self.assertFalse(findings_of(report, "slow-enumeration"))
        rapid = findings_of(report, "rapid-replug")
        self.assertEqual(len(rapid), 1)
        self.assertIn("4 plug edges", rapid[0]["detail"])
        stale = report["samples"][6]
        self.assertEqual(stale["label"], ue.DATA_ACTIVE_QUIET)
        self.assertEqual(stale["cross_check"]["kind"], "vbus-stuck-high")

    def test_missing_evidence_at_boundary_withholds_or_reanchors_duration(self):
        no_start = [
            obs(0, 1, "ready", 0, "charger", ""),
            obs(500, 1, "ready", 0, "unplugged", "unplug"),
            obs(5000, 1, "active", 1, "host-active", "replug"),
        ]
        report = ue.check_capture(capture(no_start))
        self.assertFalse(findings_of(report, "enumeration"))
        self.assertFalse(findings_of(report, "slow-enumeration"))
        self.assertEqual(report["verdict"], "PASS")

        barrier_at_boundary = [
            obs(0, 1, "ready", 0, "charger", ""),
            obs(500, "?", "?", "?", "unplugged", "unplug"),
            obs(5000, 1, "active", 1, "host-active", "replug"),
        ]
        report = ue.check_capture(capture(barrier_at_boundary))
        self.assertFalse(findings_of(report, "enumeration"))
        self.assertFalse(findings_of(report, "slow-enumeration"))
        self.assertEqual(report["verdict"], "PASS")

        reanchored = [
            obs(0, 1, "ready", 0, "charger", ""),
            obs(500, 1, "ready", 0, "unplugged", "unplug"),
            obs(1000, "?", "?", "?", "", "replug"),
            obs(5100, 1, "ready", 0, "slow-enumeration", ""),
            obs(5200, 1, "active", 1, "host-active", ""),
        ]
        report = ue.check_capture(capture(reanchored))
        enums = findings_of(report, "enumeration")
        self.assertEqual(len(enums), 1)
        self.assertEqual(enums[0]["delay_ms"], 100.0)
        self.assertEqual(enums[0]["attempt"], 2)
        self.assertFalse(findings_of(report, "slow-enumeration"))

    def test_unplugged_observations_never_start_a_power_only_timer(self):
        rows = [
            obs(0, 1, "ready", 0, "unplugged", ""),
            obs(1000, 1, "ready", 0, "unplugged", ""),
            obs(5000, 1, "ready", 0, "slow-enumeration", "replug"),
            obs(5200, 1, "active", 1, "host-active", ""),
        ]
        report = ue.check_capture(capture(rows))
        enums = findings_of(report, "enumeration")
        self.assertEqual(len(enums), 1)
        self.assertEqual(enums[0]["delay_ms"], 200.0)
        self.assertEqual(enums[0]["first_power_only_ms"], 5000.0)
        self.assertFalse(findings_of(report, "slow-enumeration"))
        self.assertEqual(report["verdict"], "PASS")


class SuspendedAttemptRegressionTests(unittest.TestCase):
    def test_selected_then_suspended_marks_configuration_uncertain(self):
        rows = [
            obs(0, 1, "ready", 0, "", ""),
            obs(5, 1, "selected", 1, "", ""),
            obs(10, 1, "suspended", 0, "", ""),
            obs(5200, 1, "active", 1, "", ""),
        ]
        report = ue.check_capture(capture(rows))
        self.assertEqual(report["verdict"], "PASS")
        self.assertEqual(labels(report),
                         [ue.POWER_ONLY, ue.ENUM_TRANSIENT,
                          ue.DATA_SUSPENDED, ue.DATA_ACTIVE])
        for forbidden in ("sleep-transition", "resume", "enumeration",
                          "slow-enumeration", "active-without-sof"):
            self.assertFalse(findings_of(report, forbidden),
                             f"unexpected {forbidden}")
        uncertain = findings_of(report, "uncertain-interval")
        self.assertTrue(uncertain)
        self.assertIn("configuration timing uncertain",
                      " ".join(f["detail"] for f in uncertain).lower())
        self.assertIn("suspend", " ".join(f["detail"] for f in uncertain).lower())
        self.assertEqual(report["samples"][2]["label"], ue.DATA_SUSPENDED)
        self.assertIn("aliasing", kinds(report))

    def test_suspension_before_selection_and_capture_starting_suspended(self):
        before_selection = [
            obs(0, 1, "ready", 0, "", ""),
            obs(5, 1, "suspended", 0, "", ""),
            obs(10, 1, "selected", 0, "", ""),
            obs(20, 1, "active", 1, "", ""),
        ]
        report = ue.check_capture(capture(before_selection))
        self.assertEqual(labels(report),
                         [ue.POWER_ONLY, ue.DATA_SUSPENDED, ue.POWER_ONLY,
                          ue.DATA_ACTIVE])
        for forbidden in ("sleep-transition", "resume", "enumeration",
                          "slow-enumeration"):
            self.assertFalse(findings_of(report, forbidden),
                             f"unexpected {forbidden}")
        self.assertIn("uncertain-interval", kinds(report))
        self.assertEqual(report["verdict"], "PASS")

        starting_suspended = [
            obs(0, 1, "suspended", 0, "", ""),
            obs(5200, 1, "active", 1, "", ""),
        ]
        report = ue.check_capture(capture(starting_suspended))
        self.assertEqual(labels(report), [ue.DATA_SUSPENDED, ue.DATA_ACTIVE])
        for forbidden in ("sleep-transition", "resume", "enumeration",
                          "slow-enumeration"):
            self.assertFalse(findings_of(report, forbidden),
                             f"unexpected {forbidden}")
        self.assertIn("uncertain-interval", kinds(report))
        self.assertEqual(report["verdict"], "PASS")

        starting_resume_transition = [
            obs(0, 1, "suspended", 1, "", ""),
            obs(10, 1, "active", 1, "", ""),
        ]
        report = ue.check_capture(capture(starting_resume_transition))
        self.assertEqual(labels(report),
                         [ue.RESUME_TRANSITION, ue.DATA_ACTIVE])
        self.assertFalse(findings_of(report, "resume"))
        self.assertFalse(findings_of(report, "enumeration"))
        self.assertIn("uncertain-interval", kinds(report))
        self.assertEqual(report["verdict"], "PASS")

    def test_configured_sleep_resume_with_resume_transition_has_no_enumeration(self):
        rows = [
            data_active(0),
            data_suspended(100),
            sig(200, 1, "suspended", 1, remote_wakeup=1),
            data_active(300),
        ]
        report = ue.check_capture(capture(rows))
        self.assertEqual(report["verdict"], "PASS")
        self.assertEqual(labels(report),
                         [ue.DATA_ACTIVE, ue.DATA_SUSPENDED,
                          ue.RESUME_TRANSITION, ue.DATA_ACTIVE])
        sleep = findings_of(report, "sleep-transition")
        self.assertEqual(len(sleep), 1)
        self.assertEqual(sleep[0]["at_ms"], 100.0)
        resume = findings_of(report, "resume")
        self.assertEqual(len(resume), 1)
        self.assertEqual(resume[0]["at_ms"], 300.0)
        self.assertFalse(resume[0]["new_power_on_enumeration"])
        self.assertFalse(findings_of(report, "enumeration"))
        self.assertFalse(findings_of(report, "slow-enumeration"))

    def test_unplug_during_suspend_prevents_stale_resume(self):
        low = [
            data_active(0), data_suspended(100), unpowered(200),
            power_only(300), data_active(400),
        ]
        report = ue.check_capture(capture(low))
        self.assertEqual(report["verdict"], "PASS")
        self.assertEqual(len(findings_of(report, "sleep-transition")), 1)
        self.assertFalse(findings_of(report, "resume"))
        enums = findings_of(report, "enumeration")
        self.assertEqual(len(enums), 1)
        self.assertEqual(enums[0]["delay_ms"], 100.0)
        self.assertEqual(enums[0]["attempt"], 2)

        stuck = [
            data_active(0),
            data_suspended(100),
            obs(200, 1, "suspended", 0, "unplugged", "unplug"),
            obs(300, 1, "ready", 0, "slow-enumeration", "replug"),
            data_active(400),
        ]
        report = ue.check_capture(capture(stuck))
        self.assertEqual(report["verdict"], "PASS")
        stale = report["samples"][2]
        self.assertEqual(stale["label"], ue.DATA_SUSPENDED)
        self.assertEqual(stale["cross_check"]["kind"], "vbus-stuck-high")
        self.assertFalse(findings_of(report, "resume"))
        self.assertEqual(len(findings_of(report, "sleep-transition")), 1)
        enums = findings_of(report, "enumeration")
        self.assertEqual(len(enums), 1)
        self.assertEqual(enums[0]["delay_ms"], 100.0)
        self.assertEqual(enums[0]["attempt"], 2)
        self.assertFalse(findings_of(report, "slow-enumeration"))


class StuckHighContinuityRegressionTests(unittest.TestCase):
    def test_recovery_splits_stuck_high_into_two_separate_anomalies(self):
        rows = [
            obs(0, 1, "ready", 0, "unplugged", ""),
            obs(5, 0, "stopped", 0, "unplugged", ""),
            obs(10, 1, "ready", 0, "unplugged", ""),
        ]
        report = ue.check_capture(capture(rows))
        self.assertEqual(report["verdict"], "PASS")
        self.assertEqual(labels(report),
                         [ue.POWER_ONLY, ue.UNPOWERED, ue.POWER_ONLY])
        stuck = findings_of(report, "vbus-stuck-high")
        self.assertEqual(len(stuck), 2)
        self.assertEqual([f["sample"] for f in stuck], ["1", "3"])
        self.assertTrue(all(f["persistence"] == "single-observation"
                            for f in stuck))
        self.assertEqual([f["occurrence"] for f in stuck], [1, 2])
        self.assertTrue(all(f["occurrences"] == 2 for f in stuck))
        for sample in (report["samples"][0], report["samples"][2]):
            self.assertEqual(sample["cross_check"]["occurrence_observations"], 1)
            self.assertEqual(sample["cross_check"]["persistence"],
                             "single-observation")

    def test_duplicate_timestamp_suspended_high_is_not_persistent(self):
        rows = [
            obs(100, 1, "suspended", 0, "unplugged", ""),
            obs(100, 1, "suspended", 0, "unplugged", ""),
        ]
        report = ue.check_capture(capture(rows))
        self.assertEqual(report["verdict"], "PASS")
        stuck = findings_of(report, "vbus-stuck-high")
        self.assertEqual(len(stuck), 2)
        for finding in stuck:
            self.assertEqual(finding["persistence"], "single-observation")
            self.assertEqual(finding["occurrence_observations"], 2)
            self.assertEqual(finding["occurrence_span_ms"], 0.0)
            self.assertFalse(finding["time_advanced"])
            self.assertNotIn("persistent evidence", finding["detail"])
        for sample in report["samples"]:
            self.assertEqual(sample["cross_check"]["persistence"],
                             "single-observation")
            self.assertEqual(sample["cross_check"]["occurrence"], 1)

    def test_consecutive_high_vbus_observations_show_sustained_evidence(self):
        rows = [
            obs(0, 1, "ready", 0, "unplugged", ""),
            obs(5, 1, "ready", 0, "unplugged", ""),
            obs(10, 1, "ready", 0, "unplugged", ""),
        ]
        report = ue.check_capture(capture(rows))
        self.assertEqual(report["verdict"], "PASS")
        stuck = findings_of(report, "vbus-stuck-high")
        self.assertEqual(len(stuck), 3)
        for finding in stuck:
            self.assertEqual(finding["persistence"], "persistent-evidence")
            self.assertEqual(finding["occurrence"], 1)
            self.assertEqual(finding["occurrences"], 1)
            self.assertEqual(finding["occurrence_observations"], 3)
            self.assertEqual(finding["occurrence_start_ms"], 0.0)
            self.assertEqual(finding["occurrence_end_ms"], 10.0)
            self.assertEqual(finding["occurrence_span_ms"], 10.0)
            self.assertEqual(finding["occurrence_max_gap_ms"], 5.0)
            self.assertTrue(finding["time_advanced"])
            self.assertIn("across 3 samples over 10 ms", finding["detail"])
            self.assertIn("persistent evidence", finding["detail"])
            self.assertIn("still not proof", finding["detail"])
            self.assertIn("not proof of a physical fault", finding["detail"])
        for sample in report["samples"]:
            self.assertEqual(sample["cross_check"]["persistence"],
                             "persistent-evidence")

    def test_continuity_splits_on_gap_reattachment_unknown_and_contradiction(self):
        def stuck_rows(times):
            return [obs(t, 1, "ready", 0, "unplugged", "") for t in times]

        dense16 = ue.check_capture(capture(stuck_rows((0, 16))))
        findings = findings_of(dense16, "vbus-stuck-high")
        self.assertEqual(len(findings), 2)
        self.assertTrue(all(f["persistence"] == "persistent-evidence"
                            for f in findings))
        self.assertTrue(all(f["occurrences"] == 1 for f in findings))

        gap17 = ue.check_capture(capture(stuck_rows((0, 17))))
        findings = findings_of(gap17, "vbus-stuck-high")
        self.assertEqual([f["persistence"] for f in findings],
                         ["single-observation", "single-observation"])
        self.assertEqual([f["occurrence"] for f in findings], [1, 2])
        self.assertTrue(all(f["occurrences"] == 2 for f in findings))

        reattached = ue.check_capture(capture([
            obs(0, 1, "ready", 0, "unplugged", ""),
            obs(5, 1, "active", 1, "host-active", ""),
            obs(10, 1, "ready", 0, "unplugged", ""),
        ]))
        findings = findings_of(reattached, "vbus-stuck-high")
        self.assertEqual(len(findings), 2)
        self.assertTrue(all(f["persistence"] == "single-observation"
                            for f in findings))
        self.assertTrue(all(f["occurrences"] == 2 for f in findings))

        unknown = ue.check_capture(capture([
            obs(0, 1, "ready", 0, "unplugged", ""),
            obs(5, "?", "?", "?", "unplugged", ""),
            obs(10, 1, "ready", 0, "unplugged", ""),
        ]))
        findings = findings_of(unknown, "vbus-stuck-high")
        self.assertEqual(len(findings), 2)
        self.assertTrue(all(f["persistence"] == "single-observation"
                            for f in findings))
        self.assertTrue(all(f["occurrences"] == 2 for f in findings))

        contradiction = ue.check_capture(capture([
            obs(0, 1, "ready", 0, "unplugged", ""),
            obs(5, 0, "active", 0, "unplugged", ""),
            obs(10, 1, "ready", 0, "unplugged", ""),
        ]))
        self.assertEqual(contradiction["verdict"], "FAIL")
        self.assertIn("contradiction", kinds(contradiction))
        findings = findings_of(contradiction, "vbus-stuck-high")
        self.assertEqual(len(findings), 2)
        self.assertTrue(all(f["persistence"] == "single-observation"
                            for f in findings))
        self.assertTrue(all(f["occurrences"] == 2 for f in findings))

    def test_invalid_chronology_never_produces_persistence(self):
        unordered = ue.check_capture(capture([
            obs(0, 1, "ready", 0, "unplugged", ""),
            obs(10, 1, "ready", 0, "unplugged", ""),
            obs(5, 1, "ready", 0, "unplugged", ""),
        ]))
        self.assertEqual(unordered["verdict"], "FAIL")
        self.assertIn("unordered-timestamp", kinds(unordered))
        stuck = findings_of(unordered, "vbus-stuck-high")
        self.assertEqual(len(stuck), 3)
        self.assertTrue(all(f["persistence"] == "single-observation"
                            for f in stuck))
        self.assertTrue(all(not f["time_advanced"] for f in stuck))
        self.assertTrue(all(sample["cross_check"]["persistence"]
                            == "single-observation"
                            for sample in unordered["samples"]))

        missing = ue.check_capture(capture([
            obs(0, 1, "ready", 0, "unplugged", ""),
            dict(obs(10, 1, "ready", 0, "unplugged", ""), elapsed_ms=""),
        ]))
        self.assertEqual(missing["verdict"], "FAIL")
        stuck = findings_of(missing, "vbus-stuck-high")
        self.assertEqual(len(stuck), 2)
        self.assertTrue(all(f["persistence"] == "single-observation"
                            for f in stuck))

    def test_sparse_stuck_high_is_a_negative_control_for_persistence(self):
        rows = [obs(t, 1, "ready", 0, "unplugged", "") for t in (0, 1000)]
        report = ue.check_capture(capture(rows))
        stuck = findings_of(report, "vbus-stuck-high")
        self.assertEqual(len(stuck), 2)
        self.assertTrue(all(f["persistence"] == "single-observation"
                            for f in stuck))
        self.assertEqual([f["occurrence"] for f in stuck], [1, 2])
        self.assertTrue(all(f["occurrences"] == 2 for f in stuck))


class QuietContinuityRegressionTests(unittest.TestCase):
    def test_sparse_quiet_gap_reports_uncertainty_not_blocking_timeout(self):
        rows = [active_quiet(0), active_quiet(60000)]
        report = ue.check_capture(capture(rows))
        self.assertEqual(report["verdict"], "PASS")
        self.assertEqual(report["blocking_kinds"], [])
        self.assertEqual(set(labels(report)), {ue.DATA_ACTIVE_QUIET})
        self.assertFalse(findings_of(report, "active-without-sof"))
        self.assertEqual(report["max_gap_ms"], 60000.0)
        aliasing = findings_of(report, "aliasing")
        self.assertEqual(len(aliasing), 1)
        self.assertIn("60000", aliasing[0]["detail"])
        uncertain = findings_of(report, "uncertain-interval")
        self.assertTrue(uncertain)
        text = " ".join(f["detail"] for f in uncertain).lower()
        self.assertIn("coverage gap", text)
        self.assertIn("timeout not measured", text)
        assert_finite(self, report)
        json.dumps(report, allow_nan=False)

    def test_continuity_gap_boundaries_15_16_17_ms(self):
        for gap, expect_timeout in ((15, True), (16, True), (17, False)):
            with self.subTest(gap=gap):
                times = list(range(0, 241, 10))
                next_time = 240 + gap
                times += [next_time + 10 * index for index in range(26)]
                rows = [active_quiet(t) for t in times]
                report = ue.check_capture(capture(rows))
                timeouts = findings_of(report, "active-without-sof")
                if expect_timeout:
                    self.assertEqual(len(timeouts), 1)
                    self.assertEqual(report["verdict"], "FAIL")
                    self.assertIn("active-without-sof",
                                  report["blocking_kinds"])
                    self.assertNotIn("aliasing", kinds(report))
                else:
                    self.assertFalse(timeouts)
                    self.assertEqual(report["verdict"], "PASS")
                    self.assertIn("uncertain-interval", kinds(report))
                    self.assertIn("aliasing", kinds(report))
                    self.assertEqual(report["max_gap_ms"], 17.0)

    def test_sparse_stale_active_unplugged_does_not_establish_timeout(self):
        rows = [obs(t, 1, "active", 0, "unplugged", "")
                for t in range(0, 601, 100)]
        report = ue.check_capture(capture(rows))
        self.assertFalse(findings_of(report, "active-without-sof"))
        self.assertEqual(report["verdict"], "PASS")
        self.assertIn("aliasing", kinds(report))
        self.assertIn("uncertain-interval", kinds(report))
        stuck = findings_of(report, "vbus-stuck-high")
        self.assertTrue(stuck)
        self.assertTrue(all(f["persistence"] == "single-observation"
                            for f in stuck))

    def test_equal_timestamps_do_not_make_or_break_quiet_timeout(self):
        duplicates = ue.check_capture(
            capture([active_quiet(0), active_quiet(0)]))
        self.assertFalse(findings_of(duplicates, "active-without-sof"))
        self.assertEqual(duplicates["verdict"], "PASS")

        dense_with_duplicate = [active_quiet(t) for t in range(0, 501, 10)]
        dense_with_duplicate.insert(25, active_quiet(250))
        report = ue.check_capture(capture(dense_with_duplicate))
        self.assertEqual(len(findings_of(report, "active-without-sof")), 1)
        self.assertEqual(report["verdict"], "FAIL")

        no_advance = [active_quiet(t) for t in range(0, 491, 10)]
        no_advance.append(active_quiet(490))
        report = ue.check_capture(capture(no_advance))
        self.assertFalse(findings_of(report, "active-without-sof"))
        self.assertEqual(report["verdict"], "PASS")

    def test_dense_500ms_quiet_run_and_499_500_501_boundaries(self):
        run_500 = [active_quiet(t) for t in range(0, 501, 10)]
        report = ue.check_capture(capture(run_500))
        self.assertEqual(len(findings_of(report, "active-without-sof")), 1)
        self.assertIn("active-without-sof", report["blocking_kinds"])
        self.assertEqual(report["verdict"], "FAIL")
        self.assertIn("500", findings_of(report, "active-without-sof")[0]["detail"])

        run_499 = [active_quiet(t) for t in range(0, 491, 10)]
        run_499.append(active_quiet(499))
        report = ue.check_capture(capture(run_499))
        self.assertFalse(findings_of(report, "active-without-sof"))
        self.assertEqual(report["verdict"], "PASS")

        run_501 = [active_quiet(t) for t in range(0, 501, 10)]
        run_501.append(active_quiet(501))
        report = ue.check_capture(capture(run_501))
        timeouts = findings_of(report, "active-without-sof")
        self.assertEqual(len(timeouts), 1)
        self.assertIn("501", timeouts[0]["detail"])
        self.assertEqual(report["verdict"], "FAIL")

    def test_shorter_runs_not_combined_across_gaps_barriers_unplug_or_suspend(self):
        dense_first = [active_quiet(t) for t in range(0, 241, 10)]

        gap_rows = dense_first + [
            active_quiet(257 + 10 * index) for index in range(27)]
        report = ue.check_capture(capture(gap_rows))
        self.assertFalse(findings_of(report, "active-without-sof"))
        self.assertIn("uncertain-interval", kinds(report))
        self.assertEqual(report["verdict"], "PASS")

        missing_rows = (dense_first + [sig(250, "?", "?", "?")] +
                        [active_quiet(t) for t in range(260, 501, 10)])
        report = ue.check_capture(capture(missing_rows))
        self.assertFalse(findings_of(report, "active-without-sof"))
        self.assertIn("uncertain-interval", kinds(report))
        self.assertEqual(report["verdict"], "PASS")

        contradiction_rows = (dense_first +
                              [sig(250, 0, "active", 1)] +
                              [active_quiet(t) for t in range(260, 501, 10)])
        report = ue.check_capture(capture(contradiction_rows))
        self.assertFalse(findings_of(report, "active-without-sof"))
        self.assertIn("uncertain-interval", kinds(report))
        self.assertIn("contradiction", kinds(report))
        self.assertEqual(report["verdict"], "FAIL")

        unplug_rows = (
            [obs(t, 1, "active", 0, "host-active", "") for t in range(0, 241, 10)] +
            [obs(250, 1, "ready", 0, "unplugged", "unplug")] +
            [obs(t, 1, "active", 0, "host-active", "replug" if t == 260 else "")
             for t in range(260, 501, 10)])
        report = ue.check_capture(capture(unplug_rows))
        self.assertFalse(findings_of(report, "active-without-sof"))
        self.assertEqual(report["verdict"], "PASS")

        replug_rows = (
            [obs(t, 1, "active", 0, "host-active", "") for t in range(0, 241, 10)] +
            [obs(250, 1, "active", 0, "host-active", "replug")] +
            [obs(t, 1, "active", 0, "host-active", "")
             for t in range(260, 501, 10)])
        report = ue.check_capture(capture(replug_rows))
        self.assertFalse(findings_of(report, "active-without-sof"))
        self.assertEqual(report["verdict"], "PASS")

        suspend_rows = (
            [active_quiet(t) for t in range(0, 301, 10)] +
            [data_suspended(310)] +
            [active_quiet(t) for t in range(320, 521, 10)])
        report = ue.check_capture(capture(suspend_rows))
        self.assertFalse(findings_of(report, "active-without-sof"))
        self.assertIn("sleep-transition", kinds(report))
        self.assertIn("resume", kinds(report))
        self.assertEqual(report["verdict"], "PASS")

    def test_genuine_timeout_before_break_is_preserved(self):
        dense_timeout = [active_quiet(t) for t in range(0, 501, 10)]

        barrier = ue.check_capture(capture(
            dense_timeout + [sig(510, "?", "?", "?")]))
        self.assertEqual(len(findings_of(barrier, "active-without-sof")), 1)
        self.assertEqual(barrier["verdict"], "FAIL")

        gap = ue.check_capture(capture(dense_timeout + [active_quiet(700)]))
        self.assertEqual(len(findings_of(gap, "active-without-sof")), 1)
        self.assertIn("uncertain-interval", kinds(gap))
        self.assertEqual(gap["verdict"], "FAIL")

        unplug = ue.check_capture(capture(
            dense_timeout + [obs(510, 1, "ready", 0, "unplugged", "unplug")]))
        self.assertEqual(len(findings_of(unplug, "active-without-sof")), 1)
        self.assertEqual(unplug["verdict"], "FAIL")

        suspend = ue.check_capture(capture(
            dense_timeout + [data_suspended(510)]))
        self.assertEqual(len(findings_of(suspend, "active-without-sof")), 1)
        self.assertEqual(suspend["verdict"], "FAIL")

    def test_enumeration_sampling_bounds_stay_independent_of_quiet_rule(self):
        report = ue.check_capture(
            capture([power_only(0), data_active(60000)]))
        slow = findings_of(report, "slow-enumeration")
        self.assertEqual(len(slow), 1)
        self.assertEqual(slow[0]["delay_ms"], 60000.0)
        self.assertEqual(slow[0]["lower_bound_ms"], 0.0)
        self.assertEqual(slow[0]["upper_bound_ms"], 60000.0)
        self.assertEqual(slow[0]["sampling_gap_ms"], 60000.0)
        self.assertFalse(findings_of(report, "active-without-sof"))
        self.assertIn("aliasing", kinds(report))
        self.assertEqual(report["verdict"], "PASS")


class CombinedPhase032RegressionTests(unittest.TestCase):
    def test_combined_unplug_stuck_high_and_unconfirmed_suspension(self):
        rows = [
            data_active(0),
            obs(10, 1, "active", 0, "unplugged", "unplug"),
            obs(20, 1, "ready", 0, "slow-enumeration", "replug"),
            obs(25, 1, "selected", 1, "slow-enumeration", ""),
            obs(30, 1, "suspended", 0, "", ""),
            obs(40, 1, "active", 1, "host-active", ""),
            obs(50, 1, "suspended", 0, "host-sleeping", ""),
            obs(60, 1, "active", 1, "host-active", ""),
        ]
        report = ue.check_capture(capture(rows))
        self.assertEqual(report["verdict"], "PASS")
        self.assertEqual(labels(report), [
            ue.DATA_ACTIVE, ue.DATA_ACTIVE_QUIET, ue.POWER_ONLY,
            ue.ENUM_TRANSIENT, ue.DATA_SUSPENDED, ue.DATA_ACTIVE,
            ue.DATA_SUSPENDED, ue.DATA_ACTIVE,
        ])
        stale = report["samples"][1]
        self.assertEqual(stale["cross_check"]["kind"], "vbus-stuck-high")
        self.assertFalse(findings_of(report, "enumeration"))
        self.assertFalse(findings_of(report, "slow-enumeration"))
        self.assertTrue(findings_of(report, "uncertain-interval"))
        sleep = findings_of(report, "sleep-transition")
        self.assertEqual([f["at_ms"] for f in sleep], [50.0])
        resume = findings_of(report, "resume")
        self.assertEqual([f["at_ms"] for f in resume], [60.0])
        self.assertEqual(len(resume), 1)

    def test_combined_stuck_high_occurrences_and_sparse_quiet_gap(self):
        rows = [
            obs(0, 1, "active", 0, "unplugged", ""),
            obs(100, 1, "active", 0, "unplugged", ""),
        ]
        report = ue.check_capture(capture(rows))
        self.assertEqual(report["verdict"], "PASS")
        self.assertFalse(findings_of(report, "active-without-sof"))
        self.assertIn("uncertain-interval", kinds(report))
        self.assertIn("aliasing", kinds(report))
        stuck = findings_of(report, "vbus-stuck-high")
        self.assertEqual(len(stuck), 2)
        self.assertEqual([f["persistence"] for f in stuck],
                         ["single-observation", "single-observation"])
        self.assertEqual([f["occurrence"] for f in stuck], [1, 2])
        self.assertTrue(all(f["occurrences"] == 2 for f in stuck))


class Phase032CliTests(unittest.TestCase):
    def _run(self, csv_text):
        with tempfile.TemporaryDirectory() as tmp:
            csv_path = Path(tmp) / "capture.csv"
            json_path = Path(tmp) / "report.json"
            csv_path.write_text(csv_text, encoding="utf-8")
            proc = subprocess.run(
                [sys.executable, str(SCRIPT), "check", str(csv_path),
                 "--json", str(json_path)],
                capture_output=True, text=True, cwd=str(REPO_ROOT))
            raw = json_path.read_text(encoding="utf-8")
            payload = json.loads(
                raw,
                parse_constant=lambda token: (_ for _ in ()).throw(
                    AssertionError(f"non-finite JSON token {token!r}")))
            return proc, payload

    def test_cli_history_suspension_and_stuck_high_reports(self):
        trace1 = capture([
            obs(0, 1, "ready", 0, "charger", ""),
            obs(500, 1, "ready", 0, "unplugged", "unplug"),
            obs(5000, 1, "ready", 0, "slow-enumeration", "replug"),
            obs(5200, 1, "active", 1, "host-active", ""),
        ])
        proc, payload = self._run(trace1)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("verdict: PASS", proc.stdout)
        self.assertIn("power-only -> data-active after 200 ms", proc.stdout)
        self.assertIn("event=unplug", proc.stdout)
        self.assertNotIn("\n  slow-enumeration:", proc.stdout)
        self.assertEqual(payload["verdict"], "PASS")
        self.assertNotIn("slow-enumeration",
                         {f["kind"] for f in payload["findings"]})
        enums = [f for f in payload["findings"]
                 if f["kind"] == "enumeration"]
        self.assertEqual(len(enums), 1)
        self.assertEqual(enums[0]["delay_ms"], 200.0)
        self.assertEqual(payload["samples"][1]["known_setup"], "unplugged")
        self.assertEqual(payload["samples"][1]["label"], ue.POWER_ONLY)
        self.assertEqual(payload["samples"][1]["cross_check"]["kind"],
                         "vbus-stuck-high")
        assert_finite(self, payload)

        suspension = capture([
            obs(0, 1, "ready", 0, "", ""),
            obs(5, 1, "selected", 1, "", ""),
            obs(10, 1, "suspended", 0, "", ""),
            obs(5200, 1, "active", 1, "", ""),
        ])
        proc, payload = self._run(suspension)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("verdict: PASS", proc.stdout)
        self.assertIn("data-suspended", proc.stdout)
        self.assertIn("configuration timing uncertain", proc.stdout)
        self.assertEqual(payload["verdict"], "PASS")
        found_kinds = {f["kind"] for f in payload["findings"]}
        self.assertFalse(found_kinds & {"sleep-transition", "resume",
                                        "enumeration", "slow-enumeration"})
        self.assertIn("uncertain-interval", found_kinds)
        self.assertEqual(payload["samples"][2]["label"], ue.DATA_SUSPENDED)
        assert_finite(self, payload)

        recovery = capture([
            obs(0, 1, "ready", 0, "unplugged", ""),
            obs(5, 0, "stopped", 0, "unplugged", ""),
            obs(10, 1, "ready", 0, "unplugged", ""),
        ])
        proc, payload = self._run(recovery)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("occurrence 1 of 2", proc.stdout)
        self.assertIn("occurrence 2 of 2", proc.stdout)
        self.assertIn("raw: vbus=1", proc.stdout)
        stuck = [f for f in payload["findings"]
                 if f["kind"] == "vbus-stuck-high"]
        self.assertEqual(len(stuck), 2)
        self.assertTrue(all(f["persistence"] == "single-observation"
                            for f in stuck))
        self.assertEqual([f["occurrence"] for f in stuck], [1, 2])
        assert_finite(self, payload)

    def test_cli_quiet_coverage_pass_sparse_and_fail_dense(self):
        sparse = capture([active_quiet(0), active_quiet(60000)])
        proc, payload = self._run(sparse)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("verdict: PASS", proc.stdout)
        self.assertIn("aliasing", proc.stdout)
        self.assertIn("uncertain-interval", proc.stdout)
        self.assertNotIn("active-without-sof:", proc.stdout)
        self.assertEqual(payload["verdict"], "PASS")
        self.assertNotIn("active-without-sof",
                         {f["kind"] for f in payload["findings"]})
        assert_finite(self, payload)

        dense = capture([active_quiet(t) for t in range(0, 501, 10)])
        proc, payload = self._run(dense)
        self.assertEqual(proc.returncode, 1)
        self.assertIn("verdict: FAIL", proc.stdout)
        self.assertIn("active-without-sof", proc.stdout)
        self.assertEqual(payload["verdict"], "FAIL")
        self.assertIn("active-without-sof", payload["blocking_kinds"])
        assert_finite(self, payload)


if __name__ == "__main__":
    unittest.main()

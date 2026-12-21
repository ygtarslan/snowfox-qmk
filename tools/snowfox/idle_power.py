#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Offline idle-power worksheet checker for the Snowfox 61M v1.5 (Phase 12).

Reads owner-recorded or synthetic current-sample captures (CSV with a small
metadata header), validates the measurement protocol, computes matched-window
statistics, and reports what can and cannot be claimed. It never talks to the
keyboard, a meter, the bootloader, EEPROM or the radio.

Wireless draw claims require a battery-side series current measurement
(`measurement_point: battery_series`) on battery-only power (`power_source:
battery_only`) over a Bluetooth connection (`connection: bluetooth`). USB input
current includes charging and is rejected for wireless claims. ADC counts and
voltages cannot establish current and are rejected. When the required evidence
is absent every scenario reports `draw: unknown`; the tool never fills gaps with
invented numbers or savings.

Capture format (all lines beginning with '#' are metadata `key: value`):

    # format: snowfox-idle-power-v1
    # window_id: unique-name
    # scenario: connected_idle_after_timeout
    # repeat: 1
    # target: via
    # firmware_version: 0.9.8
    # firmware_revision: 09f1bf8b
    # firmware_sha256: <64 hex chars of the flashed application image>
    # host_state: macOS awake, Bluetooth connected, no keys pressed
    # connection: bluetooth
    # power_source: battery_only
    # measurement_point: battery_series
    # instrument: inline current meter model / probe setup
    # resolution_value: 0.01
    # resolution_unit: mA
    # nominal_interval_s: 1
    # max_gap_s: 5
    # stabilization_s: 30
    # window_s: 300
    # battery_condition: switch on; gauge 8 bars; ADC 612; resting 30 min
    # wake_latency_s: 0.42            (optional; seconds from key press to host input)
    # notes: human context; never put private keys or backups here
    t_s,current,unit

Every data row has `t_s`, `current` and `unit`. `t_s` is seconds from the start
of the capture, finite, non-negative and non-decreasing. Units are mA, A, uA
(or µA/μA); blank/unknown units are excluded and flagged, never assumed. The
analysis window is [first_t + stabilization_s, first_t + stabilization_s +
window_s]. Intervals longer than max_gap_s are gaps: excluded from integration
and reported. Irregular intervals up to max_gap_s use time-weighted trapezoidal
integration. Matching repeats share firmware, measurement point, power policy,
instrument, resolution, cadence, stabilization, window length, host state and
battery condition. Three matched valid repeats are required by default.

Usage from the repository root:
    python3 tools/snowfox/idle_power.py template > capture.csv
    python3 tools/snowfox/idle_power.py protocol
    python3 tools/snowfox/idle_power.py summarize capture1.csv capture2.csv
    python3 tools/snowfox/idle_power.py summarize --json out.json files...
"""

import argparse
import json
import math
import os
import re
import statistics
import sys
from pathlib import Path

FORMAT = "snowfox-idle-power-v1"
SUMMARY_FORMAT = "snowfox-idle-power-summary-v1"
CSV_HEADER = ["t_s", "current", "unit"]
EPS = 1e-9
CADENCE_TOLERANCE = 0.25
DEFAULT_MIN_REPEATS = 3

SCENARIOS = [
    "active_typing",
    "connected_idle_before_timeout",
    "connected_idle_after_timeout",
    "rgb_manually_off",
    "disconnected_searching",
    "reconnect",
    "host_sleep",
    "overnight_idle",
]

CONNECTIONS = ["bluetooth", "usb", "none", "unknown"]
POWER_SOURCES = ["battery_only", "usb_attached", "unknown"]
MEASUREMENT_POINTS = ["battery_series", "usb_input", "vbus_voltage", "adc_counts", "unknown"]
TARGETS = ["default", "via", "unknown"]

REQUIRED_META = [
    "format",
    "window_id",
    "scenario",
    "repeat",
    "target",
    "firmware_version",
    "firmware_revision",
    "firmware_sha256",
    "host_state",
    "connection",
    "power_source",
    "measurement_point",
    "instrument",
    "resolution_value",
    "resolution_unit",
    "nominal_interval_s",
    "max_gap_s",
    "stabilization_s",
    "window_s",
    "battery_condition",
]
OPTIONAL_META = ["wake_latency_s", "notes"]
ALL_META = set(REQUIRED_META + OPTIONAL_META)

UNKNOWN_TOKENS = {"", "?", "unknown", "n/a", "na", "none"}
SHA256_RE = re.compile(r"^[0-9a-fA-F]{64}$")
CURRENT_UNITS = {
    "ma": 1.0,
    "a": 1000.0,
    "ua": 0.001,
    "µa": 0.001,
    "μa": 0.001,
}

# Fields that must match for repeated windows to be considered matched.
MATCH_FIELDS = (
    "target",
    "firmware_version",
    "firmware_revision",
    "firmware_sha256",
    "measurement_point",
    "power_source",
    "connection",
    "instrument",
    "resolution_mA",
    "nominal_interval_s",
    "max_gap_s",
    "stabilization_s",
    "window_s",
    "host_state",
    "battery_condition",
)


class Findings:
    """Aggregate repeated row findings while keeping severity and first line."""

    def __init__(self):
        self.items = []
        self._index = {}

    def add(self, code, severity, message, line=None):
        key = (code, severity)
        if key in self._index:
            item = self._index[key]
            item["count"] += 1
            if line is not None and item["line"] is None:
                item["line"] = line
            return
        item = {
            "code": code,
            "severity": severity,
            "message": message,
            "line": line,
            "count": 1,
        }
        self._index[key] = item
        self.items.append(item)

    def has_errors(self):
        return any(item["severity"] == "error" for item in self.items)

    def has_warnings(self):
        return any(item["severity"] == "warning" for item in self.items)

    def codes(self):
        return {item["code"] for item in self.items}

    def count(self, severity):
        total = 0
        for item in self.items:
            if item["severity"] == severity:
                total += item["count"]
        return total


def convert_to_mA(value, unit):
    """Convert a current or resolution value to mA; None when not a current unit."""
    factor = CURRENT_UNITS.get((unit or "").strip().lower())
    if factor is None:
        return None
    return value * factor


def is_unknown_token(text):
    return (text or "").strip().lower() in UNKNOWN_TOKENS


def parse_finite(text):
    try:
        value = float(text)
    except (TypeError, ValueError):
        return None
    if not math.isfinite(value):
        return None
    return value


def parse_capture(text, source="<memory>"):
    """Parse and analyze one capture. Returns a JSON-safe result dictionary."""
    findings = Findings()
    metadata = {}
    raw_lines = text.replace("\ufeff", "").splitlines()
    header_seen = False
    rows = []
    line_no = 0

    for raw in raw_lines:
        line_no += 1
        if not raw.strip():
            continue
        stripped = raw.strip()
        if stripped.startswith("#"):
            body = stripped[1:].strip()
            if not body:
                continue
            if ":" not in body:
                # Free-form comment line; not protocol metadata.
                continue
            key, value = body.split(":", 1)
            key = key.strip().lower()
            value = value.strip()
            if not key:
                findings.add("malformed-metadata", "error",
                             "metadata comment must be 'key: value'", line_no)
                continue
            if key not in ALL_META:
                findings.add("unknown-metadata", "error",
                             f"unknown metadata key {key!r}", line_no)
                continue
            if key in metadata:
                findings.add("duplicate-metadata", "error",
                             f"duplicate metadata key {key!r}", line_no)
                continue
            metadata[key] = value
            continue

        if not header_seen:
            header_seen = True
            header = [column.strip().lower() for column in stripped.split(",")]
            if header != CSV_HEADER:
                findings.add("invalid-header", "error",
                             f"expected header {','.join(CSV_HEADER)!r}", line_no)
                header_seen = False
                # A malformed header makes every later line unusable as samples.
                break
            continue

        rows.append((line_no, raw))

    if not header_seen and "invalid-header" not in findings.codes():
        findings.add("missing-header", "error", "capture has no sample header")

    # Validate metadata independently of sample parsing.
    for key in REQUIRED_META:
        if key not in metadata or is_unknown_token(metadata.get(key, "")):
            if key == "notes":
                continue
            findings.add("missing-metadata", "error", f"missing required metadata {key!r}")

    if metadata.get("format") not in (None, FORMAT):
        findings.add("invalid-format", "error",
                     f"format must be {FORMAT!r}")

    scenario = metadata.get("scenario")
    if scenario is not None and not is_unknown_token(scenario) and scenario not in SCENARIOS:
        findings.add("invalid-scenario", "error",
                     f"scenario {scenario!r} is not one of {', '.join(SCENARIOS)}")

    for key, choices in (
        ("connection", CONNECTIONS),
        ("power_source", POWER_SOURCES),
        ("measurement_point", MEASUREMENT_POINTS),
        ("target", TARGETS),
    ):
        value = metadata.get(key)
        if value is not None and not is_unknown_token(value) and value not in choices:
            findings.add("invalid-metadata", "error",
                         f"{key} {value!r} is not one of {', '.join(choices)}")

    derived = {
        "repeat": None,
        "firmware_sha256": None,
        "resolution_mA": None,
        "nominal_interval_s": None,
        "max_gap_s": None,
        "stabilization_s": None,
        "window_s": None,
        "wake_latency_s": None,
    }

    repeat_text = metadata.get("repeat")
    if repeat_text is not None and not is_unknown_token(repeat_text):
        try:
            repeat = int(repeat_text)
            if repeat < 1 or str(repeat) != repeat_text.strip():
                raise ValueError
            derived["repeat"] = repeat
        except ValueError:
            findings.add("invalid-repeat", "error", "repeat must be a positive integer")

    sha = metadata.get("firmware_sha256")
    if sha is not None and not is_unknown_token(sha):
        if not SHA256_RE.match(sha):
            findings.add("invalid-firmware-hash", "error",
                         "firmware_sha256 must be 64 hexadecimal characters")
        else:
            derived["firmware_sha256"] = sha.lower()

    def positive_float(key):
        raw = metadata.get(key)
        if raw is None or is_unknown_token(raw):
            return None
        value = parse_finite(raw)
        if value is None or value <= 0:
            findings.add("invalid-metadata", "error",
                         f"{key} must be a finite number greater than zero")
            return None
        return value

    derived["nominal_interval_s"] = positive_float("nominal_interval_s")
    derived["max_gap_s"] = positive_float("max_gap_s")
    derived["window_s"] = positive_float("window_s")

    stabilization_raw = metadata.get("stabilization_s")
    if stabilization_raw is not None and not is_unknown_token(stabilization_raw):
        value = parse_finite(stabilization_raw)
        if value is None or value < 0:
            findings.add("invalid-metadata", "error",
                         "stabilization_s must be a finite non-negative number")
        else:
            derived["stabilization_s"] = value

    resolution_value = positive_float("resolution_value")
    resolution_unit = metadata.get("resolution_unit")
    if resolution_value is not None and resolution_unit is not None and not is_unknown_token(resolution_unit):
        resolution_mA = convert_to_mA(resolution_value, resolution_unit)
        if resolution_mA is None:
            findings.add("invalid-resolution", "error",
                         f"resolution_unit {resolution_unit!r} is not a current unit")
        else:
            derived["resolution_mA"] = resolution_mA

    wake_raw = metadata.get("wake_latency_s")
    if wake_raw is not None and not is_unknown_token(wake_raw):
        wake = parse_finite(wake_raw)
        if wake is None or wake < 0:
            findings.add("invalid-wake-latency", "error",
                         "wake_latency_s must be a finite non-negative number")
        else:
            derived["wake_latency_s"] = wake

    # Parse data rows. Chronology is strict; any timestamp/structure error makes
    # time statistics unusable instead of guessing an ordering.
    chronology_ok = True
    prev_t = None
    usable = []
    parsed_rows = []
    total_rows = 0
    for line_no, raw in rows:
        total_rows += 1
        columns = [column.strip() for column in raw.split(",")]
        if len(columns) < 2 or len(columns) > 3:
            findings.add("malformed-row", "error",
                         "sample row must have 2 or 3 columns: t_s,current,unit",
                         line_no)
            chronology_ok = False
            continue
        t_raw = columns[0]
        current_raw = columns[1]
        unit_raw = columns[2] if len(columns) == 3 else ""

        row = {"line": line_no, "t_s": None, "current_mA": None, "usable": False}
        t_value = None
        if is_unknown_token(t_raw):
            findings.add("missing-timestamp", "error", "sample timestamp is missing", line_no)
            chronology_ok = False
        else:
            parsed_t = parse_finite(t_raw)
            if parsed_t is None or parsed_t < 0:
                findings.add("invalid-timestamp", "error",
                             "sample timestamp must be finite and non-negative",
                             line_no)
                chronology_ok = False
            else:
                t_value = parsed_t
                row["t_s"] = t_value
                if prev_t is not None and t_value < prev_t:
                    findings.add("unordered-timestamp", "error",
                                 "sample timestamps must be non-decreasing", line_no)
                    chronology_ok = False
                prev_t = t_value

        current_value = None
        if is_unknown_token(current_raw):
            findings.add("missing-current", "error", "sample current is missing", line_no)
        else:
            current_value = parse_finite(current_raw)
            if current_value is None:
                findings.add("invalid-current", "error",
                             "sample current must be a finite number", line_no)

        unit_value = None
        if is_unknown_token(unit_raw):
            findings.add("missing-unit", "warning",
                         "sample unit is missing or unknown; row excluded", line_no)
        else:
            normalized_unit = unit_raw.lower()
            if normalized_unit not in CURRENT_UNITS:
                findings.add("invalid-unit", "error",
                             f"sample unit {unit_raw!r} is not a current unit", line_no)
            else:
                unit_value = normalized_unit

        if t_value is not None and current_value is not None and unit_value is not None:
            row["current_mA"] = convert_to_mA(current_value, unit_value)
            row["usable"] = True
            usable.append(row)
        parsed_rows.append(row)

    if total_rows == 0:
        findings.add("empty-capture", "error", "capture has no sample rows")

    # Enforce the battery-side wireless measurement domain for claims.
    connection = metadata.get("connection")
    power_source = metadata.get("power_source")
    point = metadata.get("measurement_point")
    domain_ok = True
    if connection is not None and not is_unknown_token(connection):
        if connection != "bluetooth":
            findings.add("not-bluetooth-connection", "error",
                         "wireless draw claims require connection: bluetooth")
            domain_ok = False
    else:
        domain_ok = False

    if power_source is not None and not is_unknown_token(power_source):
        if power_source != "battery_only":
            findings.add("power-source-not-battery-only", "error",
                         "wireless draw claims require unplugged battery_only power")
            if power_source == "usb_attached":
                findings.add("charging-included", "error",
                             "USB-attached current includes charger input")
            domain_ok = False
    else:
        domain_ok = False

    if point is not None and not is_unknown_token(point):
        if point == "battery_series":
            pass
        elif point == "usb_input":
            findings.add("usb-input-includes-charging", "error",
                         "USB input current includes charging and cannot establish wireless draw")
            domain_ok = False
        elif point in ("vbus_voltage", "adc_counts"):
            findings.add("voltage-not-current", "error",
                         "voltage or ADC counts cannot establish current draw")
            domain_ok = False
        else:
            findings.add("measurement-point-not-battery-series", "error",
                         "wireless draw claims require measurement_point: battery_series")
            domain_ok = False
    else:
        domain_ok = False

    if point == "battery_series" and power_source == "usb_attached":
        findings.add("charging-included", "error",
                     "battery-side current with USB attached includes charger input")
        domain_ok = False

    stats = None
    if chronology_ok and total_rows and parsed_rows and derived["nominal_interval_s"] is not None \
            and derived["max_gap_s"] is not None and derived["stabilization_s"] is not None \
            and derived["window_s"] is not None:
        t_start = parsed_rows[0]["t_s"]
        if t_start is None:
            chronology_ok = False
        else:
            cutoff = t_start + derived["stabilization_s"]
            end = cutoff + derived["window_s"]
            loop_rows = [row for row in parsed_rows if row["t_s"] is not None]
            before_rows = [row for row in loop_rows if row["t_s"] < cutoff - EPS]
            after_rows = [row for row in loop_rows if row["t_s"] > end + EPS]
            in_window = [row for row in usable if cutoff - EPS <= row["t_s"] <= end + EPS]
            in_window.sort(key=lambda row: row["t_s"])
            stats = {
                "rows_total": total_rows,
                "usable_rows": len(usable),
                "stabilization_discarded_rows": len(before_rows),
                "stabilization_discarded_usable": sum(1 for row in usable if row["t_s"] < cutoff - EPS),
                "after_window_rows": len(after_rows),
                "samples_in_window": len(in_window),
                "t_start_s": t_start,
                "stabilization_end_s": cutoff,
                "window_end_s": end,
                "first_sample_s": None,
                "last_sample_s": None,
                "window_complete": False,
                "covered_s": 0.0,
                "uncovered_s": derived["window_s"],
                "coverage_fraction": 0.0,
                "gap_count": 0,
                "gap_s": 0.0,
                "interval_count": 0,
                "median_interval_s": None,
                "min_interval_s": None,
                "max_interval_s": None,
                "irregular_interval_count": 0,
                "mean_mA": None,
                "min_mA": None,
                "peak_mA": None,
                "integrated_mA_s": None,
                "integrated_mAh": None,
                "wake_latency_s": derived["wake_latency_s"],
            }
            if len(in_window) == 0:
                findings.add("no-window-samples", "error",
                             "no usable samples fall inside the stabilized analysis window")
            else:
                first_t = in_window[0]["t_s"]
                last_t = in_window[-1]["t_s"]
                stats["first_sample_s"] = first_t
                stats["last_sample_s"] = last_t
                nominal = derived["nominal_interval_s"]
                max_gap = derived["max_gap_s"]
                stats["min_mA"] = min(row["current_mA"] for row in in_window)
                stats["peak_mA"] = max(row["current_mA"] for row in in_window)
                stats["window_complete"] = (
                    first_t <= cutoff + nominal + EPS and
                    last_t >= end - nominal - EPS
                )
                if not stats["window_complete"]:
                    findings.add("window-incomplete", "warning",
                                 "samples do not cover the full stabilized window within one nominal interval")
                area = 0.0
                covered = 0.0
                gaps = 0
                gap_s = 0.0
                intervals = []
                irregular = 0
                for previous, current in zip(in_window, in_window[1:]):
                    dt = current["t_s"] - previous["t_s"]
                    if dt <= EPS:
                        continue
                    if dt > max_gap + EPS:
                        gaps += 1
                        gap_s += dt
                        continue
                    area += (previous["current_mA"] + current["current_mA"]) * 0.5 * dt
                    covered += dt
                    intervals.append(dt)
                    if abs(dt - nominal) > CADENCE_TOLERANCE * nominal + EPS:
                        irregular += 1
                stats["gap_count"] = gaps
                stats["gap_s"] = gap_s
                if gaps:
                    findings.add("gap", "warning",
                                 f"{gaps} interval(s) exceeded max_gap_s; excluded from integration")
                stats["covered_s"] = covered
                stats["uncovered_s"] = max(0.0, derived["window_s"] - covered)
                stats["coverage_fraction"] = covered / derived["window_s"]
                stats["interval_count"] = len(intervals)
                if intervals:
                    stats["median_interval_s"] = statistics.median(intervals)
                    stats["min_interval_s"] = min(intervals)
                    stats["max_interval_s"] = max(intervals)
                    stats["irregular_interval_count"] = irregular
                    if irregular:
                        findings.add("irregular-cadence", "info",
                                     f"{irregular} interval(s) differ from nominal cadence by more than 25%")
                if covered > EPS and len(in_window) >= 2:
                    stats["integrated_mA_s"] = area
                    stats["integrated_mAh"] = area / 3600.0
                    stats["mean_mA"] = area / covered
                else:
                    findings.add("insufficient-samples", "error",
                                 "fewer than two usable samples with a covered interval in the window")

    if total_rows and len(usable) == 0:
        findings.add("no-usable-samples", "error", "no sample has a valid numeric current and current unit")

    result = {
        "source": source,
        "metadata": metadata,
        "derived": derived,
        "rows": {
            "total": total_rows,
            "usable": len(usable),
        },
        "stats": stats,
        "domain_ok": domain_ok,
        "chronology_ok": chronology_ok,
        "findings": findings,
        "claim_status": "unknown",
        "claim_reasons": [],
    }
    finalize_claim(result)
    return result


def finalize_claim(result):
    findings = result["findings"]
    reasons = []
    if not result["domain_ok"]:
        reasons.append("measurement-domain")
    if not result["chronology_ok"]:
        reasons.append("chronology-invalid")
    if findings.has_errors():
        reasons.append("findings-error")
    stats = result["stats"]
    if stats is None or stats.get("mean_mA") is None:
        reasons.append("no-current-summary")
    if reasons:
        status = "unknown"
    elif findings.has_warnings():
        status = "partial"
        reasons.append("findings-warning")
    else:
        status = "valid"
    result["claim_status"] = status
    result["claim_reasons"] = reasons


def finding_codes(result):
    return sorted(result["findings"].codes())


def serialize_capture(result):
    data = dict(result)
    data["findings"] = [dict(item) for item in result["findings"].items]
    return data


def capture_match_key(result):
    metadata = result["metadata"]
    derived = result["derived"]
    values = []
    for field in MATCH_FIELDS:
        if field in derived:
            values.append(derived[field])
        elif field in metadata:
            values.append(metadata[field])
        else:
            values.append(None)
    return tuple(values)


def match_description(result):
    metadata = result["metadata"]
    derived = result["derived"]
    return {
        "target": metadata.get("target"),
        "firmware_version": metadata.get("firmware_version"),
        "firmware_revision": metadata.get("firmware_revision"),
        "firmware_sha256": derived.get("firmware_sha256"),
        "host_state": metadata.get("host_state"),
        "connection": metadata.get("connection"),
        "power_source": metadata.get("power_source"),
        "measurement_point": metadata.get("measurement_point"),
        "instrument": metadata.get("instrument"),
        "resolution_mA": derived.get("resolution_mA"),
        "nominal_interval_s": derived.get("nominal_interval_s"),
        "max_gap_s": derived.get("max_gap_s"),
        "stabilization_s": derived.get("stabilization_s"),
        "window_s": derived.get("window_s"),
        "battery_condition": metadata.get("battery_condition"),
    }


def window_summary(result):
    stats = result["stats"] or {}
    derived = result["derived"]
    return {
        "source": result["source"],
        "window_id": result["metadata"].get("window_id"),
        "repeat": derived.get("repeat"),
        "claim_status": result["claim_status"],
        "claim_reasons": list(result["claim_reasons"]),
        "findings": [dict(item) for item in result["findings"].items],
        "mean_mA": stats.get("mean_mA"),
        "peak_mA": stats.get("peak_mA"),
        "min_mA": stats.get("min_mA"),
        "integrated_mAh": stats.get("integrated_mAh"),
        "covered_s": stats.get("covered_s"),
        "window_s": derived.get("window_s"),
        "gap_count": stats.get("gap_count"),
        "gap_s": stats.get("gap_s"),
        "coverage_fraction": stats.get("coverage_fraction"),
        "window_complete": stats.get("window_complete"),
        "wake_latency_s": stats.get("wake_latency_s", derived.get("wake_latency_s")),
    }


def aggregate_bucket(bucket, min_repeats):
    windows = [window_summary(result) for result in bucket]
    measured = [w for w in windows if w["mean_mA"] is not None]
    statuses = [w["claim_status"] for w in windows]
    base = {
        "match": match_description(bucket[0]),
        "required_repeats": min_repeats,
        "available_repeats": len(bucket),
        "windows": windows,
    }
    if len(bucket) < min_repeats:
        base.update({
            "status": "insufficient-repeats",
            "draw": "unknown",
            "reason": f"{len(bucket)} matched window(s); {min_repeats} required",
        })
        if measured:
            base.update({
                "provisional_mean_mA": statistics.fmean(w["mean_mA"] for w in measured),
                "provisional_peak_mA": max(w["peak_mA"] for w in measured),
                "provisional_integrated_mAh": statistics.fmean(w["integrated_mAh"] for w in measured),
            })
        return base

    if any(status == "unknown" for status in statuses):
        base.update({
            "status": "unknown",
            "draw": "unknown",
            "reason": "one or more matched windows has invalid or unknown data",
        })
        if measured:
            base.update({
                "provisional_mean_mA": statistics.fmean(w["mean_mA"] for w in measured),
                "provisional_peak_mA": max(w["peak_mA"] for w in measured),
                "provisional_integrated_mAh": statistics.fmean(w["integrated_mAh"] for w in measured),
            })
        return base

    means = [w["mean_mA"] for w in measured]
    peaks = [w["peak_mA"] for w in measured]
    integrated = [w["integrated_mAh"] for w in measured]
    wake_values = [w["wake_latency_s"] for w in windows if w["wake_latency_s"] is not None]
    wake = None
    if wake_values:
        wake = {
            "n": len(wake_values),
            "min": min(wake_values),
            "median": statistics.median(wake_values),
            "max": max(wake_values),
        }
    partial = any(status == "partial" for status in statuses)
    base.update({
        "status": "partial" if partial else "matched",
        "draw": "partial" if partial else "measured",
        "reason": "matched windows contain warnings" if partial else None,
        "repeats": len(bucket),
        "mean_mA": statistics.fmean(means),
        "min_mean_mA": min(means),
        "max_mean_mA": max(means),
        "peak_mA": max(peaks),
        "integrated_mAh": statistics.fmean(integrated),
        "mean_integrated_mAh": statistics.fmean(integrated),
        "min_integrated_mAh": min(integrated),
        "max_integrated_mAh": max(integrated),
        "wake_latency": wake,
    })
    return base


def summarize_captures(captures, min_repeats=DEFAULT_MIN_REPEATS):
    """Summarize (source, text) captures. Duplicate IDs and repeats are errors."""
    results = []
    seen_window_ids = {}
    for source, text in captures:
        result = parse_capture(text, source)
        window_id = result["metadata"].get("window_id")
        if window_id is not None and not is_unknown_token(window_id):
            if window_id in seen_window_ids:
                result["findings"].add(
                    "duplicate-window-id", "error",
                    f"window_id {window_id!r} already used by {seen_window_ids[window_id]!r}")
                finalize_claim(result)
            else:
                seen_window_ids[window_id] = source
        results.append(result)

    by_scenario = {scenario: [] for scenario in SCENARIOS}
    for result in results:
        if result["metadata"].get("scenario") in by_scenario:
            by_scenario[result["metadata"]["scenario"]].append(result)

    scenarios = {}
    for scenario in SCENARIOS:
        captures_here = by_scenario[scenario]
        if not captures_here:
            scenarios[scenario] = {
                "status": "no-data",
                "draw": "unknown",
                "reason": "no captures supplied",
                "required_repeats": min_repeats,
                "available_repeats": 0,
                "windows": [],
            }
            continue

        buckets = {}
        order = []
        for result in captures_here:
            key = capture_match_key(result)
            if key not in buckets:
                buckets[key] = []
                order.append(key)
            buckets[key].append(result)

        # Duplicate repeat indices inside one matched bucket invalidate it.
        bucket_results = []
        for key in order:
            bucket = buckets[key]
            seen_repeats = {}
            for result in bucket:
                repeat = result["derived"].get("repeat")
                if repeat is None:
                    continue
                if repeat in seen_repeats:
                    result["findings"].add(
                        "duplicate-repeat", "error",
                        f"repeat {repeat} duplicated within matched window set")
                    finalize_claim(result)
                else:
                    seen_repeats[repeat] = result["source"]
            bucket_results.append(aggregate_bucket(bucket, min_repeats))

        if len(bucket_results) == 1:
            entry = bucket_results[0]
            entry["matched_windows"] = True
            scenarios[scenario] = entry
        else:
            scenarios[scenario] = {
                "status": "unmatched-windows",
                "draw": "unknown",
                "reason": "capture conditions differ; repeated windows are not matched",
                "required_repeats": min_repeats,
                "available_repeats": len(captures_here),
                "buckets": bucket_results,
                "windows": [window_summary(r) for r in captures_here],
            }

    draws = [entry.get("draw") for entry in scenarios.values()]
    if "measured" in draws:
        wireless_draw = "measured"
    elif "partial" in draws:
        wireless_draw = "partial"
    else:
        wireless_draw = "unknown"

    comparisons = []
    baseline_name = "connected_idle_before_timeout"
    baseline = scenarios.get(baseline_name, {})
    compare_fields = (
        "target",
        "firmware_version",
        "firmware_revision",
        "firmware_sha256",
        "measurement_point",
        "power_source",
        "connection",
        "resolution_mA",
        "battery_condition",
    )
    for scenario in SCENARIOS:
        if scenario == baseline_name:
            continue
        other = scenarios[scenario]
        entry = {"baseline": baseline_name, "scenario": scenario, "matched": False}
        if baseline.get("status") != "matched" or other.get("status") != "matched":
            entry["reason"] = "baseline or scenario has no matched measured windows"
            comparisons.append(entry)
            continue
        differences = [
            field for field in compare_fields
            if baseline["match"].get(field) != other["match"].get(field)
        ]
        if differences:
            entry["reason"] = "conditions differ: " + ", ".join(differences)
        else:
            entry.update({
                "matched": True,
                "reason": None,
                "delta_mean_mA": other["mean_mA"] - baseline["mean_mA"],
                "delta_integrated_mAh": other["integrated_mAh"] - baseline["integrated_mAh"],
            })
        comparisons.append(entry)

    return {
        "format": SUMMARY_FORMAT,
        "min_repeats": min_repeats,
        "wireless_draw": wireless_draw,
        "captures": results,
        "scenarios": scenarios,
        "comparisons": comparisons,
    }


def serialize_summary(summary):
    data = dict(summary)
    data["captures"] = [serialize_capture(result) for result in summary["captures"]]
    return data


def template_text():
    lines = [
        "# Snowfox idle power capture worksheet / template (snowfox-idle-power-v1)",
        "# One file is one measured window. Replace every placeholder; three matched",
        "# repeats per scenario are required by default. Positive current = drawn from battery.",
        "# Wireless claims require battery-side series current with USB unplugged.",
        f"# format: {FORMAT}",
        "# window_id: replace-with-unique-window-id",
        f"# scenario: {SCENARIOS[0]}",
        "# repeat: 1",
        "# target: via",
        "# firmware_version: 0.9.8",
        "# firmware_revision: 09f1bf8b",
        "# firmware_sha256: 0000000000000000000000000000000000000000000000000000000000000000",
        "# host_state: describe host awake/asleep, Bluetooth state and pairing; no private data",
        "# connection: bluetooth",
        "# power_source: battery_only",
        "# measurement_point: battery_series",
        "# instrument: describe meter/probe and existing setup (no board modifications)",
        "# resolution_value: 0.01",
        "# resolution_unit: mA",
        "# nominal_interval_s: 1",
        "# max_gap_s: 5",
        "# stabilization_s: 30",
        "# window_s: 300",
        "# battery_condition: switch on; gauge bars; ADC counts; resting/charge notes",
        "# wake_latency_s: 0.000",
        "# notes: optional context; never include keys, backups or private settings",
        "# Example sample row (replace with numeric rows) 0.000,12.345,mA",
        "t_s,current,unit",
    ]
    return "\n".join(lines) + "\n"


def protocol_text():
    lines = [
        "Snowfox idle power protocol (Phase 12, offline)",
        "",
        "Required evidence for a wireless draw claim:",
        "  measurement_point: battery_series  (meter in series with the battery)",
        "  power_source: battery_only        (USB cable unplugged; no charging current)",
        "  connection: bluetooth             (wireless route; not USB data)",
        "  current units mA/A/uA for every numeric sample",
        "  firmware_version, firmware_revision and 64-hex firmware_sha256 of the flashed image",
        "  instrument, resolution_value + resolution_unit, nominal_interval_s, max_gap_s",
        "  stabilization_s, window_s, host_state, battery_condition",
        "",
        "Rejected for wireless draw claims:",
        "  measurement_point usb_input -> includes charging",
        "  measurement_point vbus_voltage / adc_counts -> not a current measurement",
        "  power_source usb_attached -> charger current is included",
        "  connection usb / none / unknown",
        "",
        "Analysis:",
        "  samples before first_t + stabilization_s are discarded; the analysis window is",
        "  [first_t + stabilization_s, first_t + stabilization_s + window_s].",
        "  Mean current and integrated mAh use time-weighted trapezoidal integration over",
        "  covered intervals only. Intervals longer than max_gap_s are gaps: excluded and",
        "  flagged. Irregular intervals <= max_gap_s are integrated by their actual dt.",
        "  Missing/unknown units exclude that row and mark the window partial; no unit is",
        "  inherited or guessed. Missing/invalid timestamps make chronology unusable.",
        "  Peaks are the maximum sample current in the window. Wake latency is measured",
        "  separately (key press to observed host input) and recorded as wake_latency_s.",
        "",
        "Scenarios (three matched repeats each by default):",
    ]
    descriptions = {
        "active_typing": "matched typing stimulus; document key cadence and any host logging",
        "connected_idle_before_timeout": "Bluetooth connected idle, RGB timeout not yet elapsed",
        "connected_idle_after_timeout": "same session after the configured RGB timeout",
        "rgb_manually_off": "main RGB disabled through VIA/settings; indicators may still appear",
        "disconnected_searching": "selected host unreachable/paused; radio retry attempts active",
        "reconnect": "slot reselect or link restore; record trigger and wake latency separately",
        "host_sleep": "document OS sleep state and whether host sleep was wired USB or Bluetooth",
        "overnight_idle": "long unattended idle; document duration, gaps and recovery",
    }
    for scenario in SCENARIOS:
        lines.append(f"  {scenario}: {descriptions[scenario]}")
    lines += [
        "",
        "If suitable battery-side data is unavailable, leave it unmeasured: the summary",
        "tool reports draw unknown. USB input current and ADC voltage never establish draw.",
    ]
    return "\n".join(lines) + "\n"


def _fmt(value, digits=3):
    if value is None:
        return "-"
    if isinstance(value, float):
        return f"{value:.{digits}f}"
    return str(value)


def render_text(summary):
    lines = [
        "Snowfox idle power summary (offline; no device access)",
        f"format: {summary['format']}   minimum matched repeats: {summary['min_repeats']}",
        f"wireless draw: {summary['wireless_draw']}",
        "",
        f"{'scenario':<32} {'status':<20} {'reps':>4} {'mean_mA':>10} {'peak_mA':>10} {'mAh':>10} {'wake_med_s':>10}",
    ]
    for scenario in SCENARIOS:
        entry = summary["scenarios"][scenario]
        wake = entry.get("wake_latency") or {}
        lines.append(
            f"{scenario:<32} {entry['status']:<20} {str(entry.get('repeats', entry.get('available_repeats', 0))):>4} "
            f"{_fmt(entry.get('mean_mA')):>10} {_fmt(entry.get('peak_mA')):>10} "
            f"{_fmt(entry.get('integrated_mAh')):>10} {_fmt(wake.get('median')):>10}"
        )
    lines.append("")
    if summary["captures"]:
        lines.append("captures:")
        for result in summary["captures"]:
            codes = ",".join(finding_codes(result)) or "none"
            lines.append(
                f"  {result['source']}: scenario={result['metadata'].get('scenario', '?')} "
                f"window={result['metadata'].get('window_id', '?')} "
                f"repeat={result['derived'].get('repeat')} claim={result['claim_status']} "
                f"findings={codes}"
            )
    else:
        lines.append("captures: none supplied")
    comparisons = [c for c in summary.get("comparisons", []) if c.get("scenario") == "connected_idle_after_timeout"]
    if comparisons:
        c = comparisons[0]
        if c.get("matched"):
            lines.append(
                f"connected_idle_after_timeout vs before_timeout: "
                f"delta_mean={_fmt(c['delta_mean_mA'])} mA, delta_mAh={_fmt(c['delta_integrated_mAh'])}")
        else:
            lines.append(f"connected_idle_after_timeout comparison: {c.get('reason')}")
    return "\n".join(lines) + "\n"


def load_captures(paths):
    captures = []
    file_errors = []
    for path in paths:
        try:
            text = Path(path).read_text(encoding="utf-8-sig")
        except OSError as exc:
            file_errors.append(f"{path}: {exc}")
            continue
        captures.append((str(path), text))
    return captures, file_errors


def main(argv=None):
    parser = argparse.ArgumentParser(
        description="Offline Snowfox idle-power capture validator and summary tool")
    sub = parser.add_subparsers(dest="command", required=True)
    sub.add_parser("template", help="print a fillable capture CSV template")
    sub.add_parser("protocol", help="print measurement protocol and scenario worksheet notes")
    summarize_parser = sub.add_parser("summarize", help="validate and summarize capture CSV files")
    summarize_parser.add_argument("files", nargs="+", help="capture CSV files")
    summarize_parser.add_argument("--json", dest="json_path", default=None,
                                  help="write JSON summary to this path or '-' for stdout")
    summarize_parser.add_argument("--min-repeats", type=int, default=DEFAULT_MIN_REPEATS,
                                  help="matched repeats required per scenario (default 3)")
    args = parser.parse_args(argv)

    if args.command == "template":
        sys.stdout.write(template_text())
        return 0
    if args.command == "protocol":
        sys.stdout.write(protocol_text())
        return 0

    if args.min_repeats < 1:
        parser.error("--min-repeats must be at least 1")
    captures, file_errors = load_captures(args.files)
    summary = summarize_captures(captures, min_repeats=args.min_repeats)
    summary["file_errors"] = file_errors
    serialized = serialize_summary(summary)

    if args.json_path == "-":
        sys.stdout.write(json.dumps(serialized, indent=2, sort_keys=True, allow_nan=False) + "\n")
    else:
        sys.stdout.write(render_text(summary))
        if file_errors:
            sys.stdout.write("file errors:\n" + "\n".join(f"  {e}" for e in file_errors) + "\n")
        if args.json_path:
            Path(args.json_path).write_text(
                json.dumps(serialized, indent=2, sort_keys=True, allow_nan=False) + "\n",
                encoding="utf-8")

    errors = bool(file_errors) or any(result["findings"].has_errors() for result in summary["captures"])
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())

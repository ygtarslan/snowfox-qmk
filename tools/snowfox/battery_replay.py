#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Offline battery-capture analyzer and gauge replay for Snowfox 61M v1.5.

This tool reads an existing `read_battery.py` export (the unplugged capture CSV
or the wired --csv log) plus a JSON sidecar describing the lighting load,
brightness, effect, connection, elapsed time and session ID. It never touches
the keyboard, EEPROM, charger or radio.

The replay mirrors production battery.c at v0.9.8 (09f1bf8b):
  * ADC batch acceptance: 8 conversions, minimum > 0, maximum < 1023, and on
    wired power minimum >= BATTERY_RAW_EMPTY / 2 (273).
  * Unplugged RGB sag correction, capped at the measured reference load.
  * Median of three accepted batches, then bar mapping with the 3-count drop
    hysteresis (wired and unplugged scales kept separate).
  * Six attempts without three accepted batches become an unknown estimate
    (hidden bars, warning qualification cleared).
  * The low-battery warning observes only unplugged estimates: two consecutive
    valid estimates at 1 or 2 bars arm it; unknown or >2 resets qualification.
  * The wired full-charge 57-sample plateau animation is out of scope for the
    low-end replay and is not modelled.

Capture rows replace the gauge's sampling batches after the capture logger's
own 6 s settle and 1 s warm-up discard. Missing rows (a cadence gap) are a
barrier: the current three-batch group, hysteresis baseline and warning
qualification are not bridged across missing data. Actual firmware activity
gating and warning pulse rendering are not replayed here.

The lowest one-bar band is not calibrated by this tool. Historical 546..558
counts under full RGB at two bars and 591 counts just after reconnect are
context only, never a one-bar reference. Threshold changes require repeat
sessions and a held-out run.

Usage (from the repository root):
    python3 tools/snowfox/battery_replay.py analyze capture.csv --sidecar meta.json
    python3 tools/snowfox/battery_replay.py analyze capture.csv --sidecar meta.json --json report.json
    python3 tools/snowfox/battery_replay.py --template
"""

import argparse
import csv
import io
import json
import math
import statistics
import sys

# Mirror of keyboards/kemove/snowfox/v1_5/battery.c at v0.9.8.
BATTERY_SAMPLES = 8
BATTERY_RAW_EMPTY = 546
BATTERY_RAW_FULL = 637
BATTERY_USB_SCALE_FLOOR = 578
BATTERY_USB_RAW_TOP = 649
BATTERY_LEVEL_HYSTERESIS = 3
BATTERY_RGB_REFERENCE_DROP = 20
BATTERY_RGB_REFERENCE_LOAD = 61 * (255 + 36) * 41  # 727,791
SNOWFOX_BATTERY_SEGMENTS = 10
SNOWFOX_BATTERY_HIDDEN = 0
BATTERY_WIRED_MINIMUM = BATTERY_RAW_EMPTY // 2  # 273

UNPLUGGED_HEADER = (
    "elapsed_seconds", "adc_average", "adc_minimum", "adc_maximum",
    "conversions", "rgb_brightness",
)
UNPLUGGED_HEADER_V2 = UNPLUGGED_HEADER + ("pio0_17",)
WIRED_HEADER = (
    "elapsed_seconds", "adc_average", "adc_minimum", "adc_maximum",
    "conversions", "vbus", "pio0_17", "cached_bars", "rgb_sag_estimate",
)

REQUIRED_SIDECAR_KEYS = {
    "session_id", "connection", "brightness", "effect", "load",
    "elapsed_time_seconds",
}
OPTIONAL_SIDECAR_KEYS = {
    "segments", "sample_interval_seconds", "charge_during_arming_seconds",
    "notes", "firmware",
}
SEGMENT_KEYS = {"from_elapsed_seconds", "load", "brightness", "effect"}
CONNECTIONS = ("unplugged", "plugged")


class CaptureError(ValueError):
    """Raised when a capture or sidecar is malformed, incomplete or inconsistent."""

    def __init__(self, errors):
        if isinstance(errors, str):
            errors = [errors]
        self.errors = list(errors)
        super().__init__("; ".join(self.errors))


def _is_number(value):
    return isinstance(value, (int, float)) and not isinstance(value, bool) and math.isfinite(value)


def _is_int(value):
    return isinstance(value, int) and not isinstance(value, bool)


def sag_correction(load):
    """Production rgb_sag_correction() for a non-negative lighting load."""
    clamped = min(max(int(load), 0), BATTERY_RGB_REFERENCE_LOAD)
    return (clamped * BATTERY_RGB_REFERENCE_DROP + BATTERY_RGB_REFERENCE_LOAD // 2) // BATTERY_RGB_REFERENCE_LOAD


def battery_segments(raw, wired):
    """Production battery_segments(raw, wired)."""
    floor = BATTERY_USB_SCALE_FLOOR if wired else BATTERY_RAW_EMPTY
    ceiling = BATTERY_USB_RAW_TOP if wired else BATTERY_RAW_FULL
    if raw <= floor:
        return 1
    if raw >= ceiling:
        return SNOWFOX_BATTERY_SEGMENTS
    span = ceiling - floor
    steps = SNOWFOX_BATTERY_SEGMENTS - 1 if wired else SNOWFOX_BATTERY_SEGMENTS
    return ((raw - floor) * steps + span - 1) // span


def battery_level_with_hysteresis(raw, wired, previous_level):
    """Production battery_level_with_hysteresis(raw, wired, previous)."""
    level = battery_segments(raw, wired)
    if level < previous_level:
        return min(previous_level, battery_segments(raw + BATTERY_LEVEL_HYSTERESIS, wired))
    return level


def template_sidecar_text():
    """A valid-shape starting sidecar; replace the placeholder session and values."""
    return json.dumps({
        "session_id": "replace-with-unique-session-id",
        "connection": "unplugged",
        "brightness": 0,
        "effect": "off",
        "load": 0,
        "elapsed_time_seconds": 0,
        "sample_interval_seconds": 60,
        "charge_during_arming_seconds": 0,
        "notes": "Fill brightness, effect, load, elapsed time and arming charge from the capture session.",
    }, indent=2) + "\n"


def parse_sidecar(text):
    try:
        data = json.loads(text)
    except (json.JSONDecodeError, TypeError) as error:
        raise CaptureError(f"sidecar is not valid JSON: {error}") from None
    errors = []
    if not isinstance(data, dict):
        raise CaptureError("sidecar must be a JSON object")
    keys = set(data)
    missing = sorted(REQUIRED_SIDECAR_KEYS - keys)
    if missing:
        errors.append("sidecar missing required field(s): " + ", ".join(missing))
    unknown = sorted(keys - REQUIRED_SIDECAR_KEYS - OPTIONAL_SIDECAR_KEYS)
    if unknown:
        errors.append("sidecar has unknown field(s): " + ", ".join(unknown))

    session_id = data.get("session_id")
    if not isinstance(session_id, str) or not session_id.strip():
        errors.append("sidecar session_id must be a non-empty string")
    connection = data.get("connection")
    if connection not in CONNECTIONS:
        errors.append("sidecar connection must be 'plugged' or 'unplugged'")
    brightness = data.get("brightness")
    if not _is_int(brightness) or not 0 <= brightness <= 255:
        errors.append("sidecar brightness must be an integer 0..255")
    effect = data.get("effect")
    if not isinstance(effect, str) or not effect.strip():
        errors.append("sidecar effect must be a non-empty string")
    load = data.get("load")
    if not _is_int(load) or load < 0:
        errors.append("sidecar load must be a non-negative integer (lighting load units)")
    elapsed = data.get("elapsed_time_seconds")
    if not _is_number(elapsed) or elapsed < 0:
        errors.append("sidecar elapsed_time_seconds must be a finite non-negative number")

    interval = data.get("sample_interval_seconds")
    if interval is not None and (not _is_number(interval) or interval <= 0):
        errors.append("sidecar sample_interval_seconds must be a finite positive number")
    arming = data.get("charge_during_arming_seconds")
    if arming is not None and (not _is_number(arming) or arming < 0):
        errors.append("sidecar charge_during_arming_seconds must be a finite non-negative number")
    notes = data.get("notes")
    if notes is not None and not isinstance(notes, str):
        errors.append("sidecar notes must be a string")
    firmware = data.get("firmware")
    if firmware is not None and not isinstance(firmware, str):
        errors.append("sidecar firmware must be a string")

    segments = data.get("segments", [])
    if not isinstance(segments, list):
        errors.append("sidecar segments must be a list")
        segments = []
    previous_start = None
    for index, segment in enumerate(segments):
        label = f"sidecar segments[{index}]"
        if not isinstance(segment, dict):
            errors.append(f"{label} must be an object")
            continue
        seg_unknown = sorted(set(segment) - SEGMENT_KEYS)
        if seg_unknown:
            errors.append(f"{label} has unknown field(s): " + ", ".join(seg_unknown))
        start = segment.get("from_elapsed_seconds")
        if not _is_number(start) or start < 0:
            errors.append(f"{label} from_elapsed_seconds must be a finite non-negative number")
        else:
            if previous_start is not None and start <= previous_start:
                errors.append(f"{label} from_elapsed_seconds must be strictly increasing")
            previous_start = start
        if not ({"load", "brightness", "effect"} & set(segment)):
            errors.append(f"{label} must override load, brightness or effect")
        if "load" in segment:
            seg_load = segment["load"]
            if not _is_int(seg_load) or seg_load < 0:
                errors.append(f"{label} load must be a non-negative integer")
        if "brightness" in segment:
            seg_brightness = segment["brightness"]
            if not _is_int(seg_brightness) or not 0 <= seg_brightness <= 255:
                errors.append(f"{label} brightness must be an integer 0..255")
        if "effect" in segment:
            seg_effect = segment["effect"]
            if not isinstance(seg_effect, str) or not seg_effect.strip():
                errors.append(f"{label} effect must be a non-empty string")
    if errors:
        raise CaptureError(errors)
    return {
        "session_id": session_id,
        "connection": connection,
        "brightness": brightness,
        "effect": effect,
        "load": load,
        "elapsed_time_seconds": float(elapsed),
        "sample_interval_seconds": None if interval is None else float(interval),
        "charge_during_arming_seconds": None if arming is None else float(arming),
        "notes": notes,
        "firmware": firmware,
        "segments": segments,
    }


def _effective_metadata(sidecar, elapsed):
    load = sidecar["load"]
    brightness = sidecar["brightness"]
    effect = sidecar["effect"]
    segment_index = -1
    for index, segment in enumerate(sidecar["segments"]):
        if segment["from_elapsed_seconds"] <= elapsed:
            if "load" in segment:
                load = segment["load"]
            if "brightness" in segment:
                brightness = segment["brightness"]
            if "effect" in segment:
                effect = segment["effect"]
            segment_index = index
        else:
            break
    return load, brightness, effect, segment_index


def _parse_unsigned_int(cell, label, maximum=None):
    if not isinstance(cell, str):
        raise ValueError(f"{label} must be an integer")
    token = cell.strip()
    if not token or not token.isascii() or not token.isdigit():
        raise ValueError(f"{label} must be a non-negative integer")
    value = int(token, 10)
    if maximum is not None and value > maximum:
        raise ValueError(f"{label} must be 0..{maximum}")
    return value


def _parse_elapsed(cell, label):
    if not isinstance(cell, str) or not cell.strip():
        raise ValueError(f"{label} is empty")
    try:
        value = float(cell.strip())
    except ValueError:
        raise ValueError(f"{label} must be a finite number") from None
    if not math.isfinite(value) or value < 0:
        raise ValueError(f"{label} must be a finite non-negative number")
    return value


def parse_capture_csv(text, sidecar):
    if not isinstance(text, str) or not text.strip():
        raise CaptureError("capture is empty")
    try:
        rows = list(csv.reader(io.StringIO(text)))
    except csv.Error as error:
        raise CaptureError(f"capture CSV is malformed: {error}") from None
    if not rows:
        raise CaptureError("capture is empty")
    header = tuple(cell.strip() for cell in rows[0])
    if header == UNPLUGGED_HEADER:
        capture_format = "unplugged-capture"
        optional_pio = False
    elif header == UNPLUGGED_HEADER_V2:
        capture_format = "unplugged-capture-v2"
        optional_pio = True
    elif header == WIRED_HEADER:
        capture_format = "wired-log"
        optional_pio = True
    else:
        raise CaptureError(
            "capture header is not a read_battery.py export; expected one of: "
            + ", ".join([",".join(UNPLUGGED_HEADER), ",".join(UNPLUGGED_HEADER_V2), ",".join(WIRED_HEADER)])
        )

    expected_connection = "unplugged" if capture_format.startswith("unplugged") else "plugged"
    if sidecar["connection"] != expected_connection:
        raise CaptureError(
            f"connection mismatch: {capture_format} CSV is for {expected_connection} runs "
            f"but sidecar connection is {sidecar['connection']}"
        )

    parsed = []
    errors = []
    previous_elapsed = None
    for line_number, cells in enumerate(rows[1:], start=2):
        if not cells:
            errors.append(f"row {line_number}: blank row (incomplete sample)")
            continue
        if len(cells) != len(header):
            errors.append(
                f"row {line_number}: incomplete or malformed row, expected {len(header)} columns, got {len(cells)}"
            )
            continue
        values = {name: cells[index].strip() for index, name in enumerate(header)}
        row_errors = []
        try:
            elapsed = _parse_elapsed(values["elapsed_seconds"], "elapsed_seconds")
        except ValueError as error:
            row_errors.append(f"row {line_number}: {error}")
            elapsed = None
        if elapsed is not None and previous_elapsed is not None and elapsed <= previous_elapsed:
            row_errors.append(
                f"row {line_number}: elapsed_seconds {elapsed:g} must be strictly greater than previous {previous_elapsed:g}"
            )
        if elapsed is not None and not row_errors:
            previous_elapsed = elapsed

        try:
            conversions = _parse_unsigned_int(values["conversions"], "conversions", BATTERY_SAMPLES)
        except ValueError as error:
            row_errors.append(f"row {line_number}: {error}")
            conversions = None

        average = minimum = maximum = None
        if conversions is not None:
            adc_cells = [values["adc_average"], values["adc_minimum"], values["adc_maximum"]]
            if conversions == 0:
                if any(cell != "" for cell in adc_cells):
                    row_errors.append(
                        f"row {line_number}: failed ADC sample (conversions=0) must have blank average/minimum/maximum; "
                        "use conversions=8 with 0,0,0 for a valid zero"
                    )
            else:
                try:
                    average = _parse_unsigned_int(values["adc_average"], "adc_average", 1023)
                    minimum = _parse_unsigned_int(values["adc_minimum"], "adc_minimum", 1023)
                    maximum = _parse_unsigned_int(values["adc_maximum"], "adc_maximum", 1023)
                except ValueError as error:
                    row_errors.append(f"row {line_number}: incomplete or malformed ADC row: {error}")
                else:
                    if not minimum <= average <= maximum:
                        row_errors.append(
                            f"row {line_number}: inconsistent ADC counts (need min {minimum} <= avg {average} <= max {maximum})"
                        )

        load = brightness = effect = segment_index = None
        if elapsed is not None:
            load, brightness, effect, segment_index = _effective_metadata(sidecar, elapsed)

        if capture_format.startswith("unplugged"):
            try:
                row_brightness = _parse_unsigned_int(values["rgb_brightness"], "rgb_brightness", 255)
            except ValueError as error:
                row_errors.append(f"row {line_number}: {error}")
            else:
                if elapsed is not None and row_brightness != brightness:
                    row_errors.append(
                        f"row {line_number}: rgb_brightness {row_brightness} disagrees with sidecar brightness "
                        f"{brightness} at elapsed {elapsed:g} s (use segments for brightness changes)"
                    )
            pio = None
            if optional_pio:
                try:
                    pio = _parse_unsigned_int(values["pio0_17"], "pio0_17", 1)
                except ValueError as error:
                    row_errors.append(f"row {line_number}: {error}")
            vbus = cached_bars = sag_estimate = None
        else:
            try:
                vbus = _parse_unsigned_int(values["vbus"], "vbus", 1)
            except ValueError as error:
                row_errors.append(f"row {line_number}: {error}")
                vbus = None
            if vbus is not None and vbus != 1:
                row_errors.append(
                    f"row {line_number}: vbus={vbus} conflicts with sidecar connection=plugged"
                )
            try:
                pio = _parse_unsigned_int(values["pio0_17"], "pio0_17", 1)
            except ValueError as error:
                row_errors.append(f"row {line_number}: {error}")
                pio = None
            try:
                cached_bars = _parse_unsigned_int(values["cached_bars"], "cached_bars", SNOWFOX_BATTERY_SEGMENTS)
            except ValueError as error:
                row_errors.append(f"row {line_number}: {error}")
                cached_bars = None
            try:
                sag_estimate = _parse_unsigned_int(values["rgb_sag_estimate"], "rgb_sag_estimate", 255)
            except ValueError as error:
                row_errors.append(f"row {line_number}: {error}")
                sag_estimate = None
            row_brightness = None

        if row_errors:
            errors.extend(row_errors)
            continue

        if conversions == 0:
            classification = "failed_adc"
        elif conversions != BATTERY_SAMPLES:
            classification = "partial"
        elif average == 0 and minimum == 0 and maximum == 0:
            classification = "valid_zero"
        elif minimum == 0:
            classification = "min_zero"
        elif maximum == 1023:
            classification = "full_scale"
        elif expected_connection == "plugged" and minimum < BATTERY_WIRED_MINIMUM:
            classification = "wired_low"
        else:
            classification = "accepted"
        parsed.append({
            "line": line_number,
            "elapsed_seconds": elapsed,
            "adc_average": average,
            "adc_minimum": minimum,
            "adc_maximum": maximum,
            "conversions": conversions,
            "classification": classification,
            "gauge_accepted": classification == "accepted",
            "load": load,
            "brightness": brightness,
            "effect": effect,
            "load_segment_index": segment_index,
            "rgb_brightness": row_brightness,
            "pio0_17": pio,
            "vbus": vbus,
            "cached_bars": cached_bars,
            "rgb_sag_estimate": sag_estimate,
        })

    if errors:
        raise CaptureError(errors[:200] + ([f"... {len(errors) - 200} more error(s)"] if len(errors) > 200 else []))
    if not parsed:
        raise CaptureError("capture has no sample rows")

    sidecar_elapsed = sidecar["elapsed_time_seconds"]
    last_elapsed = parsed[-1]["elapsed_seconds"]
    if sidecar_elapsed + 1e-9 < last_elapsed:
        raise CaptureError(
            f"sidecar elapsed_time_seconds {sidecar_elapsed:g} is earlier than the last sample {last_elapsed:g} s"
        )
    return capture_format, parsed


def _cadence_and_gaps(rows, sidecar):
    deltas = []
    for previous, current in zip(rows, rows[1:]):
        deltas.append(current["elapsed_seconds"] - previous["elapsed_seconds"])
    gaps = []
    cadence_source = "none"
    cadence = sidecar.get("sample_interval_seconds")
    if cadence is not None:
        cadence_source = "sidecar"
    elif deltas:
        cadence = float(min(deltas))
        cadence_source = "inferred-min"
        if cadence <= 0:
            cadence = None
            cadence_source = "none"
    warnings = []
    if cadence is not None:
        for index, delta in enumerate(deltas, start=1):
            if delta > 1.5 * cadence:
                missing = max(1, int(round(delta / cadence)) - 1)
                gaps.append({
                    "after_row": rows[index - 1]["line"],
                    "before_row": rows[index]["line"],
                    "from_elapsed_seconds": rows[index - 1]["elapsed_seconds"],
                    "to_elapsed_seconds": rows[index]["elapsed_seconds"],
                    "gap_seconds": round(delta, 3),
                    "expected_cadence_seconds": round(float(cadence), 3),
                    "missing_samples_estimate": missing,
                })
            elif delta < 0.5 * cadence:
                warnings.append(
                    f"cadence below expected between rows {rows[index - 1]['line']} and {rows[index]['line']} "
                    f"({delta:g} s < 0.5 x {cadence:g} s)"
                )
    if len(rows) == 1:
        warnings.append("single-row capture: cadence and missing samples cannot be checked")
    return cadence, cadence_source, gaps, warnings


def _median(values):
    return float(statistics.median(values))


def _quartiles(values):
    ordered = sorted(values)
    count = len(ordered)
    if count == 1:
        return float(ordered[0]), float(ordered[0])
    mid = count // 2
    if count % 2:
        lower = ordered[:mid]
        upper = ordered[mid + 1:]
    else:
        lower = ordered[:mid]
        upper = ordered[mid:]
    return float(statistics.median(lower)), float(statistics.median(upper))


def _adc_stats(values):
    if not values:
        return None
    ordered = sorted(values)
    median = _median(ordered)
    q1, q3 = _quartiles(ordered)
    deviations = [abs(value - median) for value in ordered]
    return {
        "count": len(ordered),
        "median": round(median, 3),
        "min": int(ordered[0]),
        "max": int(ordered[-1]),
        "range": int(ordered[-1] - ordered[0]),
        "q1": round(q1, 3),
        "q3": round(q3, 3),
        "iqr": round(q3 - q1, 3),
        "mad": round(float(statistics.median(deviations)), 3),
    }


def _observe_warning(warning, bars):
    """Mirror snowfox_battery_warning_observe() qualification fields."""
    if bars == 0 or bars > 2:
        warning["level"] = 0
        warning["low_samples"] = 0
        warning["active"] = False
        return
    warning["level"] = bars
    if warning["low_samples"] < 2:
        warning["low_samples"] += 1


def _load_change_events(sidecar, first_elapsed, elapsed_time):
    base = {
        "load": sidecar["load"],
        "brightness": sidecar["brightness"],
        "effect": sidecar["effect"],
    }
    current = dict(base)
    events = []
    for index, segment in enumerate(sidecar["segments"]):
        start = float(segment["from_elapsed_seconds"])
        before = dict(current)
        for key in ("load", "brightness", "effect"):
            if key in segment:
                current[key] = segment[key]
        after = dict(current)
        if start > first_elapsed and start <= elapsed_time and after != before:
            events.append({
                "elapsed_seconds": round(start, 3),
                "segment_index": index,
                "before": before,
                "after": after,
            })
    return events


def analyze_capture(csv_text, sidecar_text, source="<capture>", sidecar_source="<sidecar>"):
    sidecar = parse_sidecar(sidecar_text)
    capture_format, rows = parse_capture_csv(csv_text, sidecar)
    wired = sidecar["connection"] == "plugged"
    cadence, cadence_source, gaps, warnings = _cadence_and_gaps(rows, sidecar)

    gap_before_row = {gap["before_row"] for gap in gaps}
    for row in rows:
        row["gap_before"] = row["line"] in gap_before_row

    counts = {
        "total": len(rows),
        "failed_adc": 0,
        "partial": 0,
        "valid_zero": 0,
        "min_zero": 0,
        "full_scale": 0,
        "wired_low": 0,
        "accepted": 0,
    }
    for row in rows:
        classification = row["classification"]
        counts[classification] += 1
    counts["valid_full"] = (
        counts["valid_zero"] + counts["min_zero"] + counts["full_scale"] + counts["wired_low"] + counts["accepted"]
    )
    counts["rejected"] = counts["total"] - counts["accepted"]

    # Replay production acceptance, three-batch median, hysteresis and warning.
    replay_barriers = []
    estimates = []
    partial = []
    attempts = 0
    previous_level = SNOWFOX_BATTERY_HIDDEN
    warning = {"level": 0, "low_samples": 0, "active": False}
    warning_qualified_seconds = None
    warning_qualification_count = 0
    first_low_sample_seconds = None
    first_low_estimate_seconds = None
    first_one_bar_estimate_seconds = None
    barrier_since_estimate = False

    def record_estimate(elapsed, bars, median_adc, unknown):
        nonlocal warning_qualified_seconds, warning_qualification_count
        nonlocal first_low_estimate_seconds, first_one_bar_estimate_seconds
        nonlocal barrier_since_estimate
        if not wired:
            before = warning["low_samples"]
            _observe_warning(warning, bars)
            if before < 2 <= warning["low_samples"]:
                warning_qualification_count += 1
                if warning_qualified_seconds is None:
                    warning_qualified_seconds = elapsed
            if bars in (1, 2) and first_low_estimate_seconds is None:
                first_low_estimate_seconds = elapsed
            if bars == 1 and first_one_bar_estimate_seconds is None:
                first_one_bar_estimate_seconds = elapsed
        estimates.append({
            "elapsed_seconds": round(elapsed, 3),
            "median_adc": median_adc,
            "bars": bars,
            "warning_low_samples": warning["low_samples"] if not wired else None,
            "unknown": unknown,
            "barrier_before": barrier_since_estimate,
        })
        barrier_since_estimate = False

    for row in rows:
        if row["gap_before"]:
            replay_barriers.append({
                "elapsed_seconds": round(row["elapsed_seconds"], 3),
                "row_line": row["line"],
                "detail": "missing rows: partial batch group, hysteresis baseline and warning qualification reset",
            })
            partial.clear()
            attempts = 0
            previous_level = SNOWFOX_BATTERY_HIDDEN
            if not wired:
                _observe_warning(warning, SNOWFOX_BATTERY_HIDDEN)
            barrier_since_estimate = True

        if row["gauge_accepted"]:
            correction = 0 if wired else sag_correction(row["load"])
            corrected = min(1023, row["adc_average"] + correction)
            row["correction"] = correction
            row["corrected_adc"] = corrected
            if not wired:
                raw_segment = battery_segments(corrected, wired)
                if raw_segment <= 2 and first_low_sample_seconds is None:
                    first_low_sample_seconds = row["elapsed_seconds"]
            partial.append((row["elapsed_seconds"], corrected))
            if len(partial) == 3:
                values = [entry[1] for entry in partial]
                median_adc = int(values[0] + values[1] + values[2] - min(values) - max(values))
                bars = battery_level_with_hysteresis(median_adc, wired, previous_level)
                previous_level = bars
                record_estimate(partial[-1][0], bars, median_adc, False)
                partial.clear()
                attempts = 0
            else:
                attempts += 1
                if attempts == 6:
                    previous_level = SNOWFOX_BATTERY_HIDDEN
                    record_estimate(partial[-1][0], SNOWFOX_BATTERY_HIDDEN, None, True)
                    partial.clear()
                    attempts = 0
        else:
            row["correction"] = 0 if wired else sag_correction(row["load"])
            row["corrected_adc"] = None
            attempts += 1
            if attempts == 6:
                previous_level = SNOWFOX_BATTERY_HIDDEN
                record_estimate(row["elapsed_seconds"], SNOWFOX_BATTERY_HIDDEN, None, True)
                partial.clear()
                attempts = 0

    # Mark unprocessed trailing partial groups as unattributed; do not invent unknown.
    if partial:
        warnings.append(
            f"{len(partial)} accepted batch(es) after the last estimate are incomplete and were not replayed as an estimate"
        )

    accepted_rows = [row for row in rows if row["gauge_accepted"]]
    raw_stats = _adc_stats([row["adc_average"] for row in accepted_rows])
    corrected_stats = _adc_stats([row["corrected_adc"] for row in accepted_rows])

    # Transitions, oscillation and time in each band from estimates.
    transitions = []
    oscillation_count = 0
    low_band_crossings = 0
    last_direction = None
    for previous, current in zip(estimates, estimates[1:]):
        if previous["bars"] == current["bars"]:
            continue
        entry = {
            "from_elapsed_seconds": previous["elapsed_seconds"],
            "to_elapsed_seconds": current["elapsed_seconds"],
            "from_bars": previous["bars"],
            "to_bars": current["bars"],
        }
        if previous["bars"] == 0 or current["bars"] == 0:
            entry["direction"] = "unknown"
            last_direction = None
        else:
            direction = "up" if current["bars"] > previous["bars"] else "down"
            entry["direction"] = direction
            if last_direction is not None and direction != last_direction:
                oscillation_count += 1
            last_direction = direction
            if (previous["bars"] <= 2) != (current["bars"] <= 2):
                low_band_crossings += 1
        transitions.append(entry)

    time_by_band = {str(level): 0.0 for level in range(0, SNOWFOX_BATTERY_SEGMENTS + 1)}
    unattributed_gap_seconds = 0.0
    for previous, current in zip(estimates, estimates[1:]):
        delta = current["elapsed_seconds"] - previous["elapsed_seconds"]
        if current["barrier_before"]:
            unattributed_gap_seconds += delta
        else:
            time_by_band[str(previous["bars"])] += delta
    time_by_band = {key: round(value, 3) for key, value in time_by_band.items()}
    low_band_time = {
        "1": time_by_band["1"],
        "2": time_by_band["2"],
        "total": round(time_by_band["1"] + time_by_band["2"], 3),
    }

    first_row_elapsed = rows[0]["elapsed_seconds"]
    last_row_elapsed = rows[-1]["elapsed_seconds"]
    sidecar_elapsed = sidecar["elapsed_time_seconds"]
    unrecorded_tail = max(0.0, sidecar_elapsed - last_row_elapsed)
    if estimates:
        startup_unattributed = max(0.0, estimates[0]["elapsed_seconds"] - first_row_elapsed)
        trailing_unattributed = max(0.0, last_row_elapsed - estimates[-1]["elapsed_seconds"])
    else:
        startup_unattributed = round(last_row_elapsed - first_row_elapsed, 3)
        trailing_unattributed = 0.0
    if gaps:
        warnings.append(f"{len(gaps)} missing-sample gap(s) detected; replay does not bridge them")
    if unrecorded_tail > 1e-9:
        warnings.append(
            f"sidecar elapsed_time_seconds exceeds the last captured sample by {unrecorded_tail:g} s; "
            "capture data after the last row was not recorded (RAM capture is lost on power failure)"
        )
    if counts["failed_adc"]:
        warnings.append(f"{counts['failed_adc']} failed ADC sample(s) (0/8 conversions) kept separate from valid zero")
    if counts["valid_zero"]:
        warnings.append(f"{counts['valid_zero']} valid zero sample(s) (8/8 conversions, 0 counts) kept separate from failed ADC")
    if not wired:
        arming = sidecar["charge_during_arming_seconds"]
        if arming is not None and arming > 0:
            warnings.append(
                f"charge during arming recorded as {arming:g} s; surface voltage may be elevated after USB arming"
            )
        elif arming is None:
            warnings.append("charge during arming was not recorded in the sidecar")

    load_change_events = _load_change_events(sidecar, first_row_elapsed, sidecar_elapsed)
    oscillations_at_load_changes = 0
    low_band_switches_at_load_changes = 0
    for event in load_change_events:
        when = event["elapsed_seconds"]
        before = None
        after = None
        for estimate in estimates:
            if estimate["elapsed_seconds"] <= when:
                before = estimate
            if estimate["elapsed_seconds"] >= when and after is None:
                after = estimate
        event["last_estimate_before"] = None if before is None else {
            "elapsed_seconds": before["elapsed_seconds"], "bars": before["bars"]
        }
        event["first_estimate_after"] = None if after is None else {
            "elapsed_seconds": after["elapsed_seconds"], "bars": after["bars"]
        }
        bars_changed = (before is not None and after is not None and before["bars"] != after["bars"])
        low_band_changed = (
            before is not None and after is not None
            and 1 <= before["bars"] <= SNOWFOX_BATTERY_SEGMENTS
            and 1 <= after["bars"] <= SNOWFOX_BATTERY_SEGMENTS
            and ((before["bars"] <= 2) != (after["bars"] <= 2))
        )
        event["bars_changed"] = bars_changed
        event["low_band_changed"] = low_band_changed
        oscillations_at_load_changes += int(bars_changed)
        low_band_switches_at_load_changes += int(low_band_changed)

    warning_latency = None
    estimate_interval = None
    if warning_qualified_seconds is not None and first_low_sample_seconds is not None:
        warning_latency = warning_qualified_seconds - first_low_sample_seconds
    if warning_qualified_seconds is not None and first_low_estimate_seconds is not None:
        estimate_interval = warning_qualified_seconds - first_low_estimate_seconds

    sidecar_report = {
        "session_id": sidecar["session_id"],
        "connection": sidecar["connection"],
        "brightness": sidecar["brightness"],
        "effect": sidecar["effect"],
        "load": sidecar["load"],
        "elapsed_time_seconds": sidecar["elapsed_time_seconds"],
        "sample_interval_seconds": sidecar["sample_interval_seconds"],
        "charge_during_arming_seconds": sidecar["charge_during_arming_seconds"],
        "notes": sidecar["notes"],
        "firmware": sidecar["firmware"],
        "segments": sidecar["segments"],
    }

    report = {
        "tool": "battery_replay",
        "version": 1,
        "source": source,
        "sidecar_source": sidecar_source,
        "format": capture_format,
        "connection": sidecar["connection"],
        "sidecar": sidecar_report,
        "counts": counts,
        "elapsed": {
            "first_row_seconds": round(first_row_elapsed, 3),
            "last_row_seconds": round(last_row_elapsed, 3),
            "captured_span_seconds": round(last_row_elapsed - first_row_elapsed, 3),
            "sidecar_elapsed_time_seconds": round(sidecar_elapsed, 3),
            "unrecorded_tail_seconds": round(unrecorded_tail, 3),
            "cadence_seconds": None if cadence is None else round(float(cadence), 3),
            "cadence_source": cadence_source,
            "missing_gaps": gaps,
            "missing_samples_estimate": sum(gap["missing_samples_estimate"] for gap in gaps),
        },
        "adc": {
            "raw": raw_stats,
            "corrected": corrected_stats,
        },
        "replay": {
            "estimate_count": len(estimates),
            "barriers": replay_barriers,
            "transitions": transitions,
            "oscillation_count": oscillation_count,
            "low_band_crossing_count": low_band_crossings,
            "time_by_band_seconds": time_by_band,
            "low_band_time_seconds": low_band_time,
            "unattributed_gap_seconds": round(unattributed_gap_seconds, 3),
            "startup_unattributed_seconds": round(startup_unattributed, 3),
            "trailing_unattributed_seconds": round(trailing_unattributed, 3),
            "load_changes": load_change_events,
            "oscillations_across_load_changes": oscillations_at_load_changes,
            "low_band_switches_across_load_changes": low_band_switches_at_load_changes,
        },
        "warning": {
            "applicable": not wired,
            "first_low_sample_seconds": None if first_low_sample_seconds is None else round(first_low_sample_seconds, 3),
            "first_low_estimate_seconds": None if first_low_estimate_seconds is None else round(first_low_estimate_seconds, 3),
            "first_one_bar_estimate_seconds": None if first_one_bar_estimate_seconds is None else round(first_one_bar_estimate_seconds, 3),
            "qualified": warning_qualified_seconds is not None,
            "qualification_seconds": None if warning_qualified_seconds is None else round(warning_qualified_seconds, 3),
            "qualification_count": warning_qualification_count,
            "latency_seconds": None if warning_latency is None else round(warning_latency, 3),
            "qualification_after_first_low_estimate_seconds": None if estimate_interval is None else round(estimate_interval, 3),
            "note": (
                "Qualification is replayed from estimates only; firmware Fn/profile/activity gating and pulse rendering are not simulated."
                if not wired else
                "Plugged/wired runs never feed the low-battery warning observation; unplugged captures are analyzed separately."
            ),
        },
        "calibration": {
            "lowest_band_calibrated": False,
            "threshold_change_recommended": False,
            "requires": ["repeat observations across sessions", "held-out run"],
            "note": (
                "Lowest one-bar band remains uncalibrated. Historical 546-558 under full RGB at two bars and "
                "591 just after reconnect are context only, never a one-bar reference."
            ),
        },
        "warnings": warnings,
        "samples": rows,
        "estimates": estimates,
    }
    return report


def render_text(report):
    sidecar = report["sidecar"]
    lines = [
        f"Snowfox battery replay - session {sidecar['session_id']} ({report['connection']}, {report['format']})",
        f"source: {report['source']}  sidecar: {report['sidecar_source']}",
        f"sidecar: brightness={sidecar['brightness']} effect={sidecar['effect']} load={sidecar['load']} "
        f"elapsed_time={sidecar['elapsed_time_seconds']:g} s",
    ]
    counts = report["counts"]
    elapsed = report["elapsed"]
    cadence = elapsed["cadence_seconds"]
    lines.append(
        f"samples: total={counts['total']} accepted={counts['accepted']} rejected={counts['rejected']} "
        f"failed_adc={counts['failed_adc']} partial={counts['partial']} valid_zero={counts['valid_zero']} "
        f"min_zero={counts['min_zero']} full_scale={counts['full_scale']} wired_low={counts['wired_low']}"
    )
    lines.append(
        f"timing: first={elapsed['first_row_seconds']:g} s last={elapsed['last_row_seconds']:g} s "
        f"span={elapsed['captured_span_seconds']:g} s cadence={cadence if cadence is not None else 'n/a'} "
        f"({elapsed['cadence_source']}) missing_samples={elapsed['missing_samples_estimate']} "
        f"unrecorded_tail={elapsed['unrecorded_tail_seconds']:g} s"
    )
    for name in ("raw", "corrected"):
        stats = report["adc"][name]
        if stats is None:
            lines.append(f"{name} ADC: no accepted samples")
        else:
            lines.append(
                f"{name} ADC: n={stats['count']} median={stats['median']:g} range={stats['min']}..{stats['max']} "
                f"spread={stats['range']} IQR={stats['iqr']:g} MAD={stats['mad']:g}"
            )
    replay = report["replay"]
    lines.append(f"replay: estimates={replay['estimate_count']} transitions={len(replay['transitions'])} "
                 f"oscillations={replay['oscillation_count']} low_band_crossings={replay['low_band_crossing_count']}")
    if replay["transitions"]:
        for change in replay["transitions"]:
            lines.append(
                f"  {change['from_elapsed_seconds']:g}->{change['to_elapsed_seconds']:g} s: "
                f"{change['from_bars']} -> {change['to_bars']} bars ({change['direction']})"
            )
    low_time = replay["low_band_time_seconds"]
    lines.append(
        f"low-band time: 1 bar={low_time['1']:g} s; 2 bars={low_time['2']:g} s; total={low_time['total']:g} s; "
        f"unattributed gaps={replay['unattributed_gap_seconds']:g} s"
    )
    lines.append(
        f"load changes: events={len(replay['load_changes'])} oscillations_across_load_changes="
        f"{replay['oscillations_across_load_changes']} low_band_switches="
        f"{replay['low_band_switches_across_load_changes']}"
    )
    warning = report["warning"]
    if not warning["applicable"]:
        lines.append("warning: not applicable to plugged/wired runs")
    elif warning["qualified"]:
        lines.append(
            f"warning: qualified at {warning['qualification_seconds']:g} s; "
            f"latency from first low sample={warning['latency_seconds']:g} s "
            f"(from first low estimate={warning['qualification_after_first_low_estimate_seconds']:g} s)"
        )
    else:
        lines.append(
            f"warning: not qualified (first low sample={warning['first_low_sample_seconds']}, "
            f"first low estimate={warning['first_low_estimate_seconds']})"
        )
    if report["replay"]["barriers"]:
        lines.append(f"replay barriers: {len(report['replay']['barriers'])} missing-data reset(s)")
    for warning_text in report["warnings"]:
        lines.append(f"warning: {warning_text}")
    lines.append("calibration: " + report["calibration"]["note"])
    return "\n".join(lines)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--template", action="store_true", help="print a sidecar JSON template and exit")
    parser.add_argument("command", nargs="?", choices=["analyze"], help="analyze a capture CSV with a sidecar")
    parser.add_argument("capture", nargs="?", help="capture CSV path")
    parser.add_argument("--sidecar", help="sidecar JSON path")
    parser.add_argument("--json", help="write the machine-readable report here")
    args = parser.parse_args(argv)
    if args.template:
        sys.stdout.write(template_sidecar_text())
        return 0
    if args.command != "analyze" or not args.capture or not args.sidecar:
        parser.error("choose --template, or analyze CAPTURE.csv --sidecar SIDECAR.json")
    try:
        with open(args.capture, newline="", encoding="utf-8") as handle:
            csv_text = handle.read()
        with open(args.sidecar, newline="", encoding="utf-8") as handle:
            sidecar_text = handle.read()
        report = analyze_capture(csv_text, sidecar_text, source=args.capture, sidecar_source=args.sidecar)
    except OSError as error:
        sys.stderr.write(f"cannot read input: {error}\n")
        return 1
    except CaptureError as error:
        for message in error.errors:
            sys.stderr.write(f"REJECTED: {message}\n")
        return 1
    print(render_text(report))
    if args.json:
        try:
            with open(args.json, "w", encoding="utf-8") as handle:
                json.dump(report, handle, indent=2, allow_nan=False)
                handle.write("\n")
        except OSError as error:
            sys.stderr.write(f"cannot write report: {error}\n")
            return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())

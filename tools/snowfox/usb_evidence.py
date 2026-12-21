#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Offline USB evidence checker for the Snowfox 61M v1.5 (roadmap Phase 03.2).

Classifies timestamped captures of the firmware's USB signals into what the
board can actually know, and keeps that strictly separate from the operator's
known physical setup. Offline only: no device access, no telemetry or routing
changes. This tool never runs on the keyboard; it interprets CSV captures the
owner records (or synthetic fixtures used by tests).

Phase 03.2 corrections:

  * Connection attempts split on an explicit unplug event, an owner-confirmed
    unplugged interval and the next plug/replug even when VBUS stays high.
    Firmware classification is never rewritten; unplugged observations never
    start a power-only timer.
  * Suspension before confirmed configuration clears pending enumeration timing
    and reports configuration timing uncertainty instead of claiming sleep,
    resume or a slow enumeration across sleep.
  * Possible stuck-high VBUS is grouped into occurrences only across compatible
    observations with advancing time and continuous sampling; recovery,
    reattachment, unknown/contradictory rows, unsupported gaps and invalid
    chronology are not treated as persistence.
  * A blocking active-without-SOF timeout requires continuous coverage. With
    the firmware's 16 ms host_traffic observation window, consecutive samples
    no more than 16 ms apart (or equal timestamps) cover the interval; a gap
    above 16 ms is reported as uncertain instead of manufacturing a timeout.
    Enumeration sampling bounds remain independent of this quiet-time rule.

Signal provenance at v0.9.8 (09f1bf8b), board keyboards/kemove/snowfox/v1_5:

    vbus           snowfox_usb_power_present() reads DEVCMDSTAT bit 28
                   (v1_5.c). INSTANTANEOUS register read, but the hardware
                   can stay asserted after unplugging (indicators.c:194:
                   "VBUS can stay asserted after unplugging"). A stuck-high
                   reading is therefore STALE, not false firmware logic.
    usb_state      USB_DRIVER.state via usb_connected_state()
                   (tmk_core/protocol/chibios/usb_util.c: == USB_ACTIVE).
                   LATCHED driver state: set when the host configures the
                   device, held across SOF silence, moved to SUSPENDED by
                   the suspend interrupt. STALE during slow enumeration
                   (cable in, host not finished) and until the suspend IRQ.
                   Valid usbstate_t values verified against
                   lib/chibios/os/hal/include/hal_usb.h:
                       USB_UNINIT    = 0  -> uninitialized
                       USB_STOP      = 1  -> stopped
                       USB_READY     = 2  -> ready     (after bus reset)
                       USB_SELECTED  = 3  -> selected  (address assigned)
                       USB_ACTIVE    = 4  -> active    (configuration selected)
                       USB_SUSPENDED = 5  -> suspended (low power mode)
                   Transitions traced in lib/chibios/os/hal/src/hal_usb.c:
                   usbObjectInit() -> USB_STOP; usbStart()/ _usb_reset() ->
                   USB_READY; set_address()/ SET_CONFIGURATION(0) ->
                   USB_SELECTED; SET_CONFIGURATION(n) -> USB_ACTIVE;
                   _usb_suspend() -> USB_SUSPENDED (saving prior state);
                   _usb_wakeup() -> saved_state; usbStop() -> USB_STOP.
                   Address assignment (selected) alone is NOT configured data
                   and says nothing about charging.
    host_traffic   snowfox_usb_host_traffic() (indicators.c:374): SOF frame
                   number changed within the last 16 ms. DEBOUNCED
                   INSTANTANEOUS. Its internal saw_traffic flag latches once
                   per boot but the returned value does not stick. This is
                   the field the per-sample classifier requires; a sparse
                   frame counter alone cannot substitute for it.
    remote_wakeup  USB_DRIVER.status & 2 (radio.c:740): the host's
                   SET_FEATURE remote-wakeup bit, LATCHED in hal_usb.c since
                   enumeration until cleared or re-enumeration. Host policy,
                   not a power state.
    sof_frame      LPC_USB->INFO FRAME_NR. Instantaneous counter; useless at
                   sample gaps above 16 ms unless firmware computed
                   host_traffic at task rate.
    pio0_17        Historical diagnostic input, role UNPROVEN (low across
                   1,999 charging samples in v0.6.5, high in six
                   post-reboot samples). Removed from production builds in
                   265ef347. Recorded for completeness; NEVER used by this
                   checker's inference.

Consumers traced: battery.c:72 (warning suppression uses the DATA state, not
power), battery.c:196 (wired gauge), indicators.c:52 (RGB idle),
indicators.c:397 (plug sweep needs traffic && connected && !sleeping for
200 ms), profiles.c:31,141, radio.c:91 (wireless_allowed under AUTO follows
usb_connected_state), radio.c:740,753 (suspend wake path).

Validation and grading rules (Phase 03.1):

  * known_setup is validated independently of signal completeness and of
    timestamps, so a typo such as "toaster" is reported as
    invalid-known-setup even when every raw signal and readout is unknown.
  * elapsed_ms must be a finite, non-negative, non-decreasing number. Missing
    values, abc/NaN/infinity/negatives and the sequence 0, 1000, 500 produce
    structured findings instead of tracebacks or invented transitions.
    Equal timestamps are accepted (non-decreasing); rows keep CSV order and
    are not reordered, so an equal-time pair is a zero-duration interval.
    History analysis is skipped when timestamps are missing, invalid or
    unordered.
  * binary columns (vbus, host_traffic, remote_wakeup, bt_connected,
    pio0_17) accept 0/1 or unknown (blank, ?, unknown, n/a). Unknown stays
    None; malformed values such as 2 or abc are invalid-value findings. A
    row with one malformed field still preserves its other parsed fields.
  * Per-sample firmware inference is kept separate from owner knowledge in
    every sample and in the rendered report; setup_note, cue_note, visible
    cue, route, radio status and bt_connected are preserved.
  * Mixed-quality captures are graded per sample: complete rows are
    classified and cross-checked; partial/unknown rows stay
    insufficient-fields and act as barriers to history/timing inference so an
    uncertain interval cannot manufacture a timeout or precise duration.
    Malformed values and invalid known setups block PASS. Missing fields are
    warnings while at least one complete observation exists, but a capture
    with zero usable observations FAILs explicitly (nonzero CLI exit) -
    missing data alone never proves charging or any physical setup.

Usage (from the repository root):
    python3 tools/snowfox/usb_evidence.py --template > capture.csv
    python3 tools/snowfox/usb_evidence.py check capture.csv [--json out.json]
    python3 tools/snowfox/usb_evidence.py --classes
"""

import argparse
import csv
import io
import json
import math
import sys

# Firmware constants mirrored from the traced sources.
SOF_WINDOW_MS = 16          # indicators.c snowfox_usb_host_traffic()
PLUG_SWEEP_SETTLE_MS = 200  # indicators.c update_usb_plug_sweep()

# Checker thresholds (analysis choices, documented in the report).
SLOW_ENUM_MS = 1000         # power-only -> data-active delay worth flagging
ACTIVE_QUIET_LIMIT_MS = 500  # active without SOF longer than this is a defect candidate
REPLUG_WINDOW_MS = 3000     # two or more plug edges inside this window
# The firmware evaluates host_traffic with a 16 ms SOF frame-change window
# (timer_elapsed32(last_activity) < 16). A host_traffic=0 observation therefore
# reflects the preceding window; consecutive observations at most 16 ms apart
# (including equal timestamps, which add no elapsed time) support continuous
# coverage for quiet-time and stuck-high grouping. Any larger gap leaves an
# unsampled interval and is never bridged.
CONTINUITY_LIMIT_MS = SOF_WINDOW_MS

COLUMNS = [
    "sample", "elapsed_ms",
    # Operator knowledge (ground truth, never derived from firmware):
    "known_setup", "event", "setup_note",
    # Raw firmware signals:
    "vbus", "usb_state", "host_traffic", "remote_wakeup", "sof_frame", "pio0_17",
    # Host route:
    "selected_route", "radio_status", "bt_connected",
    # Visible cues:
    "visible_cue", "cue_note",
]

KNOWN_SETUPS = [
    "unplugged", "charger", "power-bank", "data-blocked-cable",
    "slow-enumeration", "host-active", "host-sleeping", "hub", "unknown",
]
EVENTS = ["", "plug", "unplug", "sleep", "wake", "replug"]
# Canonical CSV labels for every usbstate_t member in hal_usb.h. The values
# are verified against the header in tests/test_usb_evidence.py.
USB_STATES = ["uninitialized", "stopped", "ready", "selected", "active", "suspended"]
USB_STATE_ENUM_VALUES = {
    "uninitialized": 0,  # USB_UNINIT
    "stopped": 1,        # USB_STOP
    "ready": 2,          # USB_READY
    "selected": 3,       # USB_SELECTED (address assigned, not configured)
    "active": 4,         # USB_ACTIVE (configuration selected)
    "suspended": 5,      # USB_SUSPENDED
}
USB_STATE_ALIASES = {
    "uninit": "uninitialized",
    "uninitialised": "uninitialized",
    "address-selected": "selected",
    "address_selected": "selected",
    "addressed": "selected",
    "usb_uninit": "uninitialized",
    "usb_stop": "stopped",
    "usb_ready": "ready",
    "usb_selected": "selected",
    "usb_active": "active",
    "usb_suspended": "suspended",
}
REQUIRED_FIELDS = ("vbus", "usb_state", "host_traffic")
BINARY_FIELDS = ("vbus", "host_traffic", "remote_wakeup", "bt_connected", "pio0_17")
UNKNOWN_TOKENS = ("", "?", "unknown", "n/a")

# Firmware inference labels (what the signals can support, nothing more).
UNPOWERED = "unpowered"
POWER_ONLY = "power-only"
DATA_ACTIVE = "data-active"
DATA_ACTIVE_QUIET = "data-active-quiet"
RESUME_TRANSITION = "resume-transition"
ENUM_TRANSIENT = "enumeration-transient"
DATA_SUSPENDED = "data-suspended"
CONTRADICTORY = "contradictory"
INSUFFICIENT = "insufficient-fields"

# Physical setups compatible with each inference label. Any setup not listed
# here for the observed label is a mismatch. "unplugged" is compatible with
# vbus=1 only through the possible stuck-high VBUS cross-check, which reports
# that combination explicitly instead of guessing a physical cause.
COMPATIBLE_SETUPS = {
    UNPOWERED: {"unplugged"},
    POWER_ONLY: {"charger", "power-bank", "data-blocked-cable", "slow-enumeration"},
    ENUM_TRANSIENT: {"slow-enumeration", "host-active", "hub"},
    DATA_ACTIVE: {"slow-enumeration", "host-active", "hub"},
    DATA_ACTIVE_QUIET: {"host-active", "hub", "host-sleeping"},
    RESUME_TRANSITION: {"host-active", "hub"},
    DATA_SUSPENDED: {"host-sleeping", "hub"},
    CONTRADICTORY: set(),
    INSUFFICIENT: set(KNOWN_SETUPS),
}

BLOCKING_KINDS = {
    "parse-error", "invalid-value", "invalid-event", "invalid-known-setup",
    "contradiction", "mismatch", "empty-capture", "missing-timestamp",
    "invalid-timestamp", "unordered-timestamp", "active-without-sof",
    "no-usable-observations",
}

MISSING_FIELD_ADVICE = (
    "v0.9.8 exposes none of vbus/usb_state/host_traffic/remote_wakeup/pio0_17 "
    "through VIA (diagnostics removed in 265ef347). Live USB VIA queries only "
    "answer while the keyboard is USB-enumerated, so they cannot capture an "
    "unplugged interval (or a power-only interval before enumeration). "
    "Smallest owner-run capture available now: (1) timestamped VIA radio status "
    "string per row ('Connected; USB priority' implies usb_connected_state() "
    "== true under AUTO), (2) host OS enumeration list (macOS: system_profiler "
    "SPUSBDataType; Windows: devmgmt/registry), (3) timestamped visible cues "
    "(the plug sweep needs host traffic plus 200 ms settle), (4) known setup, "
    "cable and source identity, and setup/cue notes per row. That separates "
    "data-active from {power-only, unpowered} but cannot separate power-only "
    "from a stuck-high VBUS after unplugging. Smallest future read-only getter "
    "(not implemented here, no telemetry added): vbus (DEVCMDSTAT bit 28), "
    "usb_state (USB_DRIVER.state, all six usbstate_t values), host_traffic as "
    "a firmware-evaluated boolean matching the 16 ms SOF frame-change logic in "
    "snowfox_usb_host_traffic() (or an equivalent timestamped observation "
    "consistent with that logic), and remote_wakeup (USB_DRIVER.status & 2). "
    "This corrects the earlier four-field proposal that mirrored the removed "
    "08 00 33 diagnostic (vbus, driver state, INFO frame number, status&2) and "
    "omitted host_traffic, which the per-sample classifier requires. A sparse "
    "frame counter alone is insufficient: frame samples more than 16 ms apart "
    "alias SOF activity. Because live VIA cannot cover unplugged intervals, an "
    "offline capture with later export is the paper-only design option: "
    "firmware would record timestamped tuples of the proposed fields in a "
    "bounded RAM ring buffer at task rate while offline and export them over "
    "VIA after reconnecting. That is described on paper only; no firmware "
    "getter or telemetry is implemented in this phase."
)


def distinguishability():
    """Static report of what the traced firmware fields can and cannot prove."""
    return {
        "distinguishable": [
            f"{UNPOWERED}: vbus=0 with an honest VBUS line (unplugged or a dead source)",
            f"{POWER_ONLY}: VBUS present, no configured data session "
            "(driver uninitialized/stopped/ready/selected without "
            "configuration selected; address assignment alone does not "
            "establish configured data or charging)",
            f"{DATA_ACTIVE}: configured host (USB_ACTIVE) with firmware-evaluated "
            f"SOF traffic inside {SOF_WINDOW_MS} ms",
            f"{DATA_ACTIVE_QUIET}: configured host (USB_ACTIVE) without SOF inside "
            f"{SOF_WINDOW_MS} ms (timeout after {ACTIVE_QUIET_LIMIT_MS} ms)",
            f"{DATA_SUSPENDED}: configured driver suspended (sleeping host or hub)",
            "driver states usbstate_t: uninitialized/stopped/ready/selected/"
            "active/suspended; ready -> selected -> active progression; "
            "selected (address assigned) is not configured data",
            "histories: enumeration per connection attempt (power-only -> "
            "data-active, split on explicit unplug, owner-confirmed unplugged "
            "interval or next plug/replug even while VBUS stays high, reset on "
            "barriers, not bridged across missing, contradictory or unordered "
            "evidence), sleep (data-active -> data-suspended), resume "
            "(suspended -> active/traffic without a new power-on enumeration "
            "only after a confirmed configured session), replug bursts (edges "
            f"within {REPLUG_WINDOW_MS} ms)",
            "suspension before configuration is confirmed clears pending "
            "enumeration timing and reports configuration timing uncertain; it "
            "is not a sleep transition, confirmed resume or enumeration duration",
            "possible stuck-high VBUS ONLY against owner-asserted "
            "known_setup=unplugged with vbus=1 (including ready, stale active "
            "and suspended states without traffic); observations form an "
            f"occurrence only while compatible and at most {CONTINUITY_LIMIT_MS} "
            "ms apart with advancing time; recovery, reattachment, unknown or "
            "contradictory rows, unsupported gaps and invalid chronology split "
            "occurrences; a single instant is a transient inconsistency, "
            "sustained observations over a covered interval are persistent "
            "evidence, and neither is a confirmed physical fault from one trace",
            "active-without-sof blocking timeout ONLY with continuous coverage "
            f"at <= {CONTINUITY_LIMIT_MS} ms sample gaps; sparse or gapped "
            "observations report aliasing and uncertain-interval instead, while "
            "enumeration sampling bounds remain independent",
        ],
        "indistinguishable_from_firmware_fields": [
            "charger vs power bank vs data-blocked cable vs a host that never "
            "enumerates vs unplugged-with-stuck-high-VBUS: all present identical "
            "steady power-only fields",
            "direct host vs hub: both present data-active; hub identity is invisible",
            "sleeping host vs hub-side or selective suspend: all present data-suspended",
            "charging as such: no data session and no battery-current measurement "
            "can prove current flows; a missing data session NEVER proves charging",
            "pio0_17: role unproven; historical readings are inconclusive and are "
            "recorded without influencing any inference",
            "live USB VIA queries: VIA only answers over an enumerated USB data "
            "connection, so live VIA queries cannot capture an unplugged interval",
            "sparse frame counter alone: INFO frame number sampled more than "
            f"{SOF_WINDOW_MS} ms apart aliases SOF activity; a firmware-evaluated "
            "traffic bit or equivalent timestamped observation is required",
        ],
        "freshness": {
            "vbus": "instantaneous register read; can be stale-high in hardware",
            "usb_state": "latched ChibiOS USB_DRIVER.state (USB_UNINIT..USB_SUSPENDED); "
                         "stale during slow enumeration and until suspend IRQ/usbStop",
            "host_traffic": f"debounced instantaneous ({SOF_WINDOW_MS} ms SOF window "
                            "evaluated by firmware); not latched",
            "remote_wakeup": "host policy latch since enumeration; not a power state",
            "sof_frame": "instantaneous counter; aliasing above 16 ms sample gaps; "
                         "sparse frame counter alone insufficient for traffic",
            "pio0_17": "removed diagnostic, unproven, record-only",
        },
        "proposed_getter_fields": {
            "vbus": "DEVCMDSTAT VBUS bit (instantaneous; may stay stale-high)",
            "usb_state": "USB_DRIVER.state (all six usbstate_t values)",
            "host_traffic": f"firmware-evaluated boolean using the {SOF_WINDOW_MS} ms "
                            "SOF frame-change logic (required by the classifier; "
                            "not a sparse frame counter)",
            "remote_wakeup": "USB_DRIVER.status & 2 (host policy, optional)",
            "synthetic_validation": "tests/test_usb_evidence.py shows these fields "
                                    "suffice on labelled synthetic captures",
        },
        "offline_capture_paper_only": (
            "Live VIA cannot capture unplugged intervals. Paper-only option for a "
            "future firmware phase: timestamped snapshots of the proposed fields "
            "recorded at task rate into a bounded RAM ring buffer while offline, "
            "exported over VIA after reconnecting. Not implemented; no telemetry "
            "or firmware getter added here."
        ),
    }


def _unknown(text):
    return text is None or text.strip().lower() in UNKNOWN_TOKENS


def _tri(value):
    """Parse a 0/1/? tri-state column. Returns 0, 1 or None (unknown)."""
    text = (value or "").strip().lower()
    if text in UNKNOWN_TOKENS:
        return None
    if text in ("0", "1"):
        return int(text)
    raise ValueError(f"expected 0, 1 or ?, got {value!r}")


def _int_or_none(value):
    text = (value or "").strip().lower()
    if text in UNKNOWN_TOKENS:
        return None
    try:
        number = int(text, 10)
    except ValueError:
        number = int(text, 0)
    if number < 0:
        raise ValueError(f"expected a non-negative integer, got {value!r}")
    return number


def _state_or_none(value):
    text = (value or "").strip().lower()
    if text in UNKNOWN_TOKENS:
        return None
    text = USB_STATE_ALIASES.get(text, text)
    if text not in USB_STATES:
        raise ValueError(f"usb_state must be one of {USB_STATES}, got {value!r}")
    return text


def parse_rows(text):
    """Parse capture CSV text into row dicts. Raises ValueError on bad headers."""
    reader = csv.DictReader(io.StringIO(text))
    if reader.fieldnames is None:
        raise ValueError("capture is empty")
    missing = [name for name in COLUMNS if name not in reader.fieldnames]
    if missing:
        raise ValueError(f"capture is missing columns: {', '.join(missing)} "
                         "(regenerate with --template)")
    return [dict(row) for row in reader]


def classify_signals(vbus, usb_state, host_traffic):
    """Classify one sample from raw signals alone (tri-state inputs)."""
    if vbus is None or usb_state is None or host_traffic is None:
        return INSUFFICIENT, []
    notes = []
    if vbus == 0 and (usb_state in ("active", "suspended") or host_traffic == 1):
        return CONTRADICTORY, ["vbus=0 while the data session or SOF traffic is live"]
    if vbus == 0:
        return UNPOWERED, []
    if usb_state == "active" and host_traffic == 1:
        return DATA_ACTIVE, []
    if usb_state == "active" and host_traffic == 0:
        return DATA_ACTIVE_QUIET, ["configured host without SOF inside the "
                                   f"{SOF_WINDOW_MS} ms traffic window"]
    if usb_state == "suspended":
        if host_traffic == 1:
            return RESUME_TRANSITION, ["SOF resumed before the driver left SUSPENDED"]
        return DATA_SUSPENDED, []
    if host_traffic == 1:
        if usb_state == "selected":
            return ENUM_TRANSIENT, ["SOF arrived while address-selected "
                                    "(USB_SELECTED); configuration not selected"]
        return ENUM_TRANSIENT, ["SOF arrived before configuration completed"]
    if usb_state == "selected":
        return POWER_ONLY, ["address assigned (USB_SELECTED) is not configuration "
                            "selected; no configured data session yet"]
    return POWER_ONLY, []


def cross_check(known_setup, label, vbus):
    """Compare the owner's known setup with the firmware inference."""
    if known_setup in ("", None, "unknown"):
        return None
    if known_setup not in KNOWN_SETUPS:
        return {"kind": "invalid-known-setup", "detail": str(known_setup)}
    if label == INSUFFICIENT:
        return None
    if label == CONTRADICTORY:
        return {"kind": "contradiction", "detail": known_setup}
    if known_setup == "unplugged" and vbus == 1:
        if label in (POWER_ONLY, DATA_ACTIVE_QUIET, DATA_SUSPENDED):
            return {
                "kind": "vbus-stuck-high",
                "owner_observation": known_setup,
                "firmware_observation": label,
                "detail": (
                    f"possible stuck-high VBUS: owner-confirmed unplugged with "
                    f"vbus=1 and firmware inference {label} (stale or idle state "
                    "does not prove a physical fault from one trace)"
                ),
            }
        return {
            "kind": "mismatch",
            "detail": (
                f"known {known_setup} contradicts firmware inference {label} "
                "with live SOF traffic; owner and firmware observations conflict"
            ),
        }
    if known_setup in COMPATIBLE_SETUPS.get(label, set()):
        return {"kind": "agreement", "detail": f"{known_setup} is compatible with {label}"}
    if known_setup == "unplugged" and label == UNPOWERED:
        return {"kind": "agreement", "detail": f"{known_setup} matches {label} "
                                              "(assuming an honest VBUS line)"}
    return {"kind": "mismatch",
            "detail": f"known {known_setup} is not compatible with inference {label}"}


def _parse_sample(index, row, findings):
    """Parse and classify one CSV row, collecting structured field errors."""
    sample = (row.get("sample") or "").strip() or str(index)
    entry = {
        "sample": sample,
        "elapsed_ms": None,
        "known_setup": (row.get("known_setup") or "").strip().lower() or None,
        "event": None,
        "setup_note": (row.get("setup_note") or "").strip() or None,
        "visible_cue": (row.get("visible_cue") or "").strip() or None,
        "cue_note": (row.get("cue_note") or "").strip() or None,
        "selected_route": (row.get("selected_route") or "").strip() or None,
        "radio_status": (row.get("radio_status") or "").strip() or None,
        "errors": [],
    }

    event_raw = (row.get("event") or "").strip().lower()
    if event_raw in UNKNOWN_TOKENS:
        entry["event"] = None
    elif event_raw in EVENTS:
        entry["event"] = event_raw
    else:
        entry["event"] = event_raw
        findings.append({"kind": "invalid-event", "sample": sample,
                         "detail": event_raw})

    # Timestamp: missing vs malformed are separate structured findings.
    raw_time = (row.get("elapsed_ms") or "").strip()
    if raw_time.lower() in UNKNOWN_TOKENS:
        findings.append({
            "kind": "missing-timestamp", "sample": sample,
            "detail": "missing elapsed_ms; row cannot be ordered for history analysis",
        })
    else:
        try:
            value = float(raw_time)
            if not math.isfinite(value):
                raise ValueError(f"non-finite timestamp {raw_time!r}")
            if value < 0:
                raise ValueError(f"negative timestamp {raw_time!r}")
        except ValueError as error:
            detail = str(error)
            if "timestamp" not in detail:
                detail = f"invalid timestamp {raw_time!r}: {detail}"
            findings.append({"kind": "invalid-timestamp", "sample": sample,
                             "detail": detail, "value": raw_time})
        else:
            entry["elapsed_ms"] = value

    def record_field_error(field, detail):
        entry[field] = None
        entry["errors"].append({"field": field, "detail": detail})
        findings.append({"kind": "invalid-value", "sample": sample,
                         "field": field, "detail": f"{field}: {detail}"})

    for field in BINARY_FIELDS:
        try:
            entry[field] = _tri(row.get(field))
        except ValueError as error:
            record_field_error(field, str(error))

    try:
        entry["usb_state"] = _state_or_none(row.get("usb_state"))
    except ValueError as error:
        record_field_error("usb_state", str(error))

    try:
        entry["sof_frame"] = _int_or_none(row.get("sof_frame"))
    except ValueError as error:
        record_field_error("sof_frame", str(error))

    label, notes = classify_signals(entry.get("vbus"), entry.get("usb_state"),
                                    entry.get("host_traffic"))
    entry["label"] = label
    entry["notes"] = notes
    for note in notes:
        findings.append({"kind": "sample-note", "sample": sample,
                         "label": label, "detail": note})
    if label == CONTRADICTORY:
        findings.append({"kind": "contradiction", "sample": sample,
                         "detail": "; ".join(notes) or "signals contradict"})

    verdict = cross_check(entry["known_setup"], label, entry.get("vbus"))
    entry["cross_check"] = verdict
    if verdict:
        finding = {"kind": verdict["kind"], "sample": sample,
                   "detail": verdict["detail"]}
        for key, value in verdict.items():
            if key not in ("kind", "detail"):
                finding[key] = value
        findings.append(finding)
    return entry


def _is_stuck_high_sample(sample):
    return (isinstance(sample.get("cross_check"), dict)
            and sample["cross_check"].get("kind") == "vbus-stuck-high")


def _annotate_stuck_high(samples, findings, chronology_ok=True):
    """Group possible stuck-high VBUS evidence into continuous occurrences.

    Evidence is grouped only across compatible (stuck-high) samples that are
    adjacent in the capture, have no malformed fields, advance in valid
    chronology and stay within CONTINUITY_LIMIT_MS. Recovery, reattachment,
    unknown/contradictory rows and unsupported gaps close an occurrence.
    Persistence additionally requires time to advance (at least two distinct
    timestamps); duplicate timestamps are a single instantaneous observation.
    """
    stuck = [s for s in samples if _is_stuck_high_sample(s)]
    if not stuck:
        return

    occurrences = []
    if not chronology_ok:
        occurrences = [[sample] for sample in stuck]
    else:
        current = []
        last_time = None
        for sample in samples:
            if not _is_stuck_high_sample(sample):
                if current:
                    occurrences.append(current)
                    current = []
                last_time = None
                continue
            timestamp = sample.get("elapsed_ms")
            timestamp_ok = (isinstance(timestamp, (int, float))
                            and math.isfinite(timestamp))
            if not timestamp_ok or sample.get("errors"):
                if current:
                    occurrences.append(current)
                    current = []
                occurrences.append([sample])
                last_time = None
                continue
            if current:
                gap = timestamp - last_time
                if gap < 0 or gap > CONTINUITY_LIMIT_MS:
                    occurrences.append(current)
                    current = [sample]
                else:
                    current.append(sample)
            else:
                current = [sample]
            last_time = timestamp
        if current:
            occurrences.append(current)

    total_occurrences = len(occurrences)
    annotations = {}
    for occurrence_index, group in enumerate(occurrences, start=1):
        timestamps = [sample.get("elapsed_ms") for sample in group]
        times_valid = (chronology_ok and all(
            isinstance(value, (int, float)) and math.isfinite(value)
            for value in timestamps))
        labels = ", ".join(sorted({sample["label"] for sample in group}))
        observations = len(group)
        if times_valid and timestamps:
            start = timestamps[0]
            end = timestamps[-1]
            span = end - start
            gaps = [b - a for a, b in zip(timestamps, timestamps[1:])]
            max_gap = max(gaps) if gaps else 0.0
            distinct_times = len(set(timestamps))
            persistent = (
                observations >= 2
                and span > 0
                and distinct_times >= 2
                and max_gap <= CONTINUITY_LIMIT_MS
            )
        else:
            start = end = span = max_gap = None
            persistent = False

        if persistent:
            persistence = "persistent-evidence"
            detail = (
                f"possible stuck-high VBUS across {observations} samples over "
                f"{span:g} ms ({start:g}-{end:g} ms, occurrence "
                f"{occurrence_index} of {total_occurrences}; owner-confirmed "
                f"unplugged, vbus=1, firmware inference(s) {labels}); repeated "
                f"evidence over a continuously sampled interval (max gap "
                f"{max_gap:g} ms <= {CONTINUITY_LIMIT_MS} ms); persistent "
                "evidence, still not proof of a physical fault without "
                "independent confirmation"
            )
        elif times_valid and observations >= 2 and span == 0:
            persistence = "single-observation"
            detail = (
                "possible stuck-high VBUS: owner-confirmed unplugged with "
                f"vbus=1 and firmware inference {labels} at {end:g} ms repeated "
                f"in {observations} samples without advancing time (occurrence "
                f"{occurrence_index} of {total_occurrences}); single "
                "observation/transient inconsistency; cannot prove a physical "
                "fault from one trace"
            )
        elif not times_valid:
            persistence = "single-observation"
            detail = (
                "possible stuck-high VBUS: owner-confirmed unplugged with "
                f"vbus=1 and firmware inference {labels} (occurrence "
                f"{occurrence_index} of {total_occurrences}); single "
                "observation/transient inconsistency; invalid chronology "
                "prevents persistence from being claimed; cannot prove a "
                "physical fault from one trace"
            )
        else:
            persistence = "single-observation"
            detail = (
                "possible stuck-high VBUS: owner-confirmed unplugged with "
                f"vbus=1 and firmware inference {labels} (occurrence "
                f"{occurrence_index} of {total_occurrences}; isolated by "
                "recovery, reattachment, barrier, gap or insufficient "
                "observations; no continuity established); single "
                "observation/transient inconsistency; cannot prove a physical "
                "fault from one trace"
            )

        annotation = {
            "persistence": persistence,
            "detail": detail,
            "occurrence": occurrence_index,
            "occurrences": total_occurrences,
            "occurrence_observations": observations,
            "occurrence_start_ms": start,
            "occurrence_end_ms": end,
            "occurrence_span_ms": span,
            "occurrence_max_gap_ms": max_gap,
            "time_advanced": bool(times_valid and span is not None and span > 0),
        }
        for sample in group:
            annotations[id(sample)] = annotation

    for sample in stuck:
        sample["cross_check"].update(annotations[id(sample)])
    stuck_findings = [finding for finding in findings
                      if finding.get("kind") == "vbus-stuck-high"]
    for sample, finding in zip(stuck, stuck_findings):
        finding.update(annotations[id(sample)])


def check_capture(text, source="<capture>"):
    """Run the full offline check over capture CSV text; return a report dict."""
    findings = []
    try:
        rows = parse_rows(text)
    except ValueError as error:
        detail = str(error)
        return {"source": source,
                "findings": [{"kind": "parse-error", "detail": detail}],
                "samples": [], "inference_counts": {}, "max_gap_ms": 0.0,
                "missing_fields": {}, "usable_observations": 0,
                "total_samples": 0, "verdict": "FAIL",
                "blocking_kinds": ["parse-error"],
                "distinguishability": distinguishability()}
    if not rows:
        findings.append({"kind": "empty-capture", "detail": "header only, no samples"})

    samples = []
    for index, row in enumerate(rows, start=1):
        samples.append(_parse_sample(index, row, findings))

    # Chronology validation: finite/non-negative per row, non-decreasing order.
    chronology_ok = True
    last_time = None
    for entry in samples:
        timestamp = entry["elapsed_ms"]
        if timestamp is None:
            chronology_ok = False
            continue
        if last_time is not None and timestamp < last_time:
            chronology_ok = False
            findings.append({
                "kind": "unordered-timestamp", "sample": entry["sample"],
                "detail": (
                    f"elapsed_ms {timestamp:g} is earlier than previous valid "
                    f"timestamp {last_time:g}; timestamps must be non-decreasing; "
                    "history analysis skipped"
                ),
            })
        else:
            last_time = timestamp

    if chronology_ok and samples:
        times = [s["elapsed_ms"] for s in samples]
        gaps = [b - a for a, b in zip(times, times[1:])]
        max_gap = float(max(gaps)) if gaps else 0.0
        if max_gap > SOF_WINDOW_MS:
            findings.append({"kind": "aliasing",
                             "detail": f"largest sample gap {max_gap:g} ms exceeds the "
                                       f"{SOF_WINDOW_MS} ms SOF window: host_traffic must "
                                       "come from the firmware evaluator, sof_frame alone "
                                       "cannot prove traffic, and suspend blips shorter "
                                       "than the gap are invisible"})
    else:
        max_gap = 0.0

    # Missing firmware fields on the current production build. Malformed
    # values are reported as invalid-value and are not conflated with unknowns.
    field_gaps = {}
    for name in REQUIRED_FIELDS:
        absent = 0
        for entry in samples:
            invalid = {error["field"] for error in entry.get("errors", [])}
            if entry.get(name) is None and name not in invalid:
                absent += 1
        if absent:
            field_gaps[name] = absent
    if field_gaps:
        findings.append({"kind": "missing-fields",
                         "detail": ", ".join(f"{name} unknown in {count} row(s)"
                                             for name, count in field_gaps.items()),
                         "advice": MISSING_FIELD_ADVICE})

    usable = sum(1 for entry in samples if entry["label"] != INSUFFICIENT)
    if usable == 0:
        findings.append({
            "kind": "no-usable-observations",
            "detail": (
                "no sample has complete vbus, usb_state and host_traffic; "
                "missing data alone cannot establish any setup or power-delivery claim"
            ),
        })

    # History and active-quiet timeout analysis. Any malformed sample is a
    # barrier (like missing/contradictory evidence) so intervals are not bridged.
    # Owner event/known_setup context travels with the firmware label so
    # histories can split on unplug/replug without rewriting the classification.
    if chronology_ok:
        sequence = []
        for entry in samples:
            event = entry.get("event")
            invalid_event = event is not None and event not in EVENTS
            verdict = entry.get("cross_check")
            invalid_setup = (isinstance(verdict, dict)
                             and verdict.get("kind") == "invalid-known-setup")
            barrier = (bool(entry.get("errors")) or invalid_event
                       or invalid_setup)
            history_label = (INSUFFICIENT if entry.get("errors")
                             else entry["label"])
            sequence.append({
                "elapsed_ms": entry["elapsed_ms"],
                "label": history_label,
                "event": event,
                "known_setup": entry.get("known_setup"),
                "barrier": barrier,
            })
        findings.extend(analyze_history(sequence))
        findings.extend(analyze_quiet_timeouts(sequence))

    _annotate_stuck_high(samples, findings, chronology_ok=chronology_ok)

    counts = {}
    for entry in samples:
        counts[entry["label"]] = counts.get(entry["label"], 0) + 1
    kinds = sorted({finding["kind"] for finding in findings})
    blocking = [kind for kind in kinds if kind in BLOCKING_KINDS]
    return {
        "source": source,
        "samples": samples,
        "inference_counts": counts,
        "max_gap_ms": max_gap,
        "missing_fields": field_gaps,
        "usable_observations": usable,
        "total_samples": len(samples),
        "findings": findings,
        "verdict": "FAIL" if blocking else "PASS",
        "blocking_kinds": blocking,
        "distinguishability": distinguishability(),
    }


def _history_context(item):
    """Normalize a history sequence item into time/label/owner context."""
    if isinstance(item, dict):
        time = item.get("elapsed_ms", item.get("time"))
        label = item.get("label")
        event = item.get("event")
        known_setup = item.get("known_setup")
        barrier = bool(item.get("barrier", False))
    else:
        time, label = item[0], item[1]
        event = None
        known_setup = None
        barrier = False
    if isinstance(event, str):
        event = event.strip().lower()
        if event in UNKNOWN_TOKENS:
            event = None
    if event is not None and event not in EVENTS:
        barrier = True
    if isinstance(known_setup, str):
        known_setup = known_setup.strip().lower()
        if known_setup in UNKNOWN_TOKENS or known_setup == "unknown":
            known_setup = None
    if known_setup is not None and known_setup not in KNOWN_SETUPS:
        barrier = True
    return time, label, event, known_setup, barrier


def _time_is_valid(value):
    return (isinstance(value, (int, float)) and not isinstance(value, bool)
            and math.isfinite(value))


def _history_barrier(time, label, barrier):
    return (barrier or not _time_is_valid(time)
            or not isinstance(label, str)
            or label in (INSUFFICIENT, CONTRADICTORY))


def _history_unplug_boundary(label, event, known_setup):
    return (label == UNPOWERED or event == "unplug"
            or known_setup == "unplugged")


def analyze_history(sequence):
    """Track each connection attempt in chronological history items.

    Firmware labels stay untouched; owner context (event/known_setup) only
    limits what histories can be inferred. Pending power-on timing starts at
    the first power-only sample of an attempt, resets on unpowered evidence and
    on explicit unplug / owner-confirmed unplugged observations (including
    when VBUS stays high), and is paired once with the first configured-active
    sample of that same attempt. Unplugged observations never start a
    power-only timer. Socket/replug boundaries and barriers also clear prior
    configuration and resume state so a later active sample cannot claim a
    stale resume or bridge an enumeration across the boundary.

    Suspension before configuration is confirmed clears pending enumeration
    timing and reports configuration timing uncertainty instead of emitting a
    sleep-transition, resume, or enumeration across sleep. Sleep/resume after a
    confirmed configured active sample never starts a new power-on enumeration.
    Rapid replug edges are not bridged across barriers.
    """
    findings = []
    attempt_id = 0
    attempt_active = False
    power_start = None
    last_power_only = None
    configured = False
    power_paired = False
    configuration_timing_uncertain = False
    last_label = None
    connection_state = None  # True attached, False unplugged, None unknown
    edge_segment = []
    edge_segments = []

    def close_edge_segment():
        nonlocal edge_segment
        if edge_segment:
            edge_segments.append(edge_segment)
            edge_segment = []

    def reset_attempt():
        nonlocal attempt_active, power_start, last_power_only
        nonlocal configured, power_paired, configuration_timing_uncertain
        attempt_active = False
        power_start = None
        last_power_only = None
        configured = False
        power_paired = False
        configuration_timing_uncertain = False

    for item in sequence:
        time, label, event, known_setup, item_barrier = _history_context(item)
        if _history_barrier(time, label, item_barrier):
            at = (f"{time:g} ms" if _time_is_valid(time)
                  else "an unorderable row")
            if attempt_active and power_start is not None and not power_paired:
                findings.append({
                    "kind": "uncertain-interval",
                    "detail": f"pending power-only timing reset at {at} by "
                              f"{label or 'invalid'} evidence; enumeration duration "
                              "not measured across missing/contradictory/invalid evidence",
                })
            close_edge_segment()
            reset_attempt()
            last_label = None
            connection_state = None
            continue

        if _history_unplug_boundary(label, event, known_setup):
            at = f"{time:g} ms"
            if connection_state is True:
                edge_segment.append(time)
            if attempt_active and power_start is not None and not power_paired:
                findings.append({
                    "kind": "uncertain-interval",
                    "detail": f"pending power-only timing reset at {at} by "
                              "owner-confirmed unplug/unpowered boundary; "
                              "enumeration duration not measured across the "
                              "unplug boundary",
                })
            reset_attempt()
            last_label = UNPOWERED
            connection_state = False
            continue

        # Usable attached observation. An explicit plug/replug event always
        # opens a new attempt; leaving an unplugged state does too.
        from_unplugged = connection_state is False
        explicit_plug = event in ("plug", "replug")
        if explicit_plug or not attempt_active:
            if attempt_active and explicit_plug:
                at = f"{time:g} ms"
                if power_start is not None and not power_paired:
                    findings.append({
                        "kind": "uncertain-interval",
                        "detail": f"pending power-only timing reset at {at} by "
                                  "replug boundary; enumeration duration not "
                                  "measured across the replug boundary",
                    })
                reset_attempt()
            attempt_id += 1
            reset_attempt()
            attempt_active = True
            if explicit_plug or from_unplugged:
                edge_segment.append(time)
        connection_state = True

        suspended_like = label in (DATA_SUSPENDED, RESUME_TRANSITION)
        previous_suspended_like = last_label in (DATA_SUSPENDED,
                                                 RESUME_TRANSITION)
        if suspended_like and not previous_suspended_like:
            if configured:
                if (label == DATA_SUSPENDED
                        and last_label in (DATA_ACTIVE, DATA_ACTIVE_QUIET)):
                    findings.append({
                        "kind": "sleep-transition",
                        "detail": f"data-active -> data-suspended at {time:g} ms",
                        "at_ms": time,
                        "attempt": attempt_id,
                    })
            else:
                had_pending = (power_start is not None and not power_paired)
                power_start = None
                last_power_only = None
                configuration_timing_uncertain = True
                if had_pending:
                    detail = (
                        f"driver suspended at {time:g} ms before configuration "
                        "was confirmed; pending power-only enumeration timing "
                        "discarded across suspend; configuration timing "
                        "uncertain, enumeration duration not measured across "
                        "suspend"
                    )
                else:
                    detail = (
                        f"driver suspended at {time:g} ms before configuration "
                        "was confirmed; configuration timing uncertain (no "
                        "confirmed configured session in this attempt; a return "
                        "to a previously configured session cannot be claimed)"
                    )
                findings.append({
                    "kind": "uncertain-interval",
                    "detail": detail,
                    "at_ms": time,
                    "attempt": attempt_id,
                })

        if (last_label in (DATA_SUSPENDED, RESUME_TRANSITION)
                and label in (DATA_ACTIVE, DATA_ACTIVE_QUIET)):
            if configured:
                findings.append({
                    "kind": "resume",
                    "detail": f"data-suspended -> data-active at {time:g} ms",
                    "at_ms": time,
                    "attempt": attempt_id,
                    "new_power_on_enumeration": False,
                })

        if label == POWER_ONLY:
            if (not configured and not power_paired
                    and not configuration_timing_uncertain):
                if power_start is None:
                    power_start = time
                last_power_only = time
        elif label in (DATA_ACTIVE, DATA_ACTIVE_QUIET):
            if not configured:
                if (power_start is not None and not power_paired
                        and not configuration_timing_uncertain):
                    delay = time - power_start
                    if not math.isfinite(delay) or delay < 0:
                        delay = 0.0
                    kind = ("slow-enumeration" if delay >= SLOW_ENUM_MS
                            else "enumeration")
                    finding = {
                        "kind": kind,
                        "detail": f"power-only -> data-active after {delay:g} ms",
                        "attempt": attempt_id,
                        "delay_ms": delay,
                        "first_power_only_ms": power_start,
                        "last_power_only_ms": last_power_only,
                        "upper_bound_ms": delay,
                        "lower_bound_ms": (
                            (last_power_only - power_start)
                            if last_power_only is not None else 0.0
                        ),
                        "sampling_gap_ms": (
                            (time - last_power_only)
                            if last_power_only is not None else None
                        ),
                    }
                    findings.append(finding)
                    power_paired = True
                configured = True
                configuration_timing_uncertain = False

        last_label = label

    close_edge_segment()

    emitted_rapid = False
    for edges in edge_segments:
        for index, first in enumerate(edges):
            window = [edge for edge in edges[index:]
                      if edge - first <= REPLUG_WINDOW_MS]
            if len(window) >= 2:
                findings.append({
                    "kind": "rapid-replug",
                    "detail": f"{len(window)} plug edges within "
                              f"{window[-1] - first:g} ms starting at {first:g} ms. "
                              "Absence of unpowered edges does not prove the "
                              "cable stayed in: a stuck-high VBUS hides unplugs",
                })
                emitted_rapid = True
                break
        if emitted_rapid:
            break
    return findings


def analyze_quiet_timeouts(sequence):
    """Detect blocking active-without-SOF runs only with continuous coverage.

    Consecutive DATA_ACTIVE_QUIET observations cover a run when their gaps are
    at most CONTINUITY_LIMIT_MS (equal timestamps are allowed but contribute no
    elapsed time). A larger gap closes the covered run, reports an
    uncertain-interval finding, and starts a new run at the later observation;
    it never bridges the unsampled interval. Barriers (missing/contradictory/
    invalid), suspend and unplug boundaries clear the run. A genuine timeout
    reached before a break is emitted before resetting.
    """
    findings = []
    run_start = None
    run_last = None
    run_count = 0
    run_max_gap = 0.0

    def start_run(time):
        nonlocal run_start, run_last, run_count, run_max_gap
        run_start = time
        run_last = time
        run_count = 1
        run_max_gap = 0.0

    def close_run(at_end=False):
        nonlocal run_start, run_last, run_count, run_max_gap
        if run_start is None:
            return
        duration = run_last - run_start
        if duration >= ACTIVE_QUIET_LIMIT_MS:
            if at_end:
                detail = (
                    f"data-active without SOF for at least {duration:g} ms at "
                    "end of capture (continuously sampled, max gap "
                    f"{run_max_gap:g} ms <= {CONTINUITY_LIMIT_MS} ms)"
                )
            else:
                detail = (
                    f"data-active without SOF for {duration:g} ms over "
                    f"{run_count} samples (continuously sampled, max gap "
                    f"{run_max_gap:g} ms <= {CONTINUITY_LIMIT_MS} ms)"
                )
            findings.append({
                "kind": "active-without-sof",
                "detail": detail,
                "start_ms": run_start,
                "end_ms": run_last,
                "duration_ms": duration,
                "observations": run_count,
                "max_gap_ms": run_max_gap,
            })
        run_start = None
        run_last = None
        run_count = 0
        run_max_gap = 0.0

    prev_unplugged = None
    for item in sequence:
        time, label, event, known_setup, item_barrier = _history_context(item)
        if _history_barrier(time, label, item_barrier):
            at = (f"{time:g} ms" if _time_is_valid(time)
                  else "an unorderable row")
            had_run = run_start is not None
            close_run(at_end=False)
            if had_run:
                findings.append({
                    "kind": "uncertain-interval",
                    "detail": f"active-without-SOF timing reset at {at} by "
                              f"{label or 'invalid'} evidence; timeout not measured "
                              "across missing/contradictory/invalid evidence",
                })
            prev_unplugged = None
            continue

        unplugged = _history_unplug_boundary(label, event, known_setup)
        if unplugged:
            if not prev_unplugged:
                # Entering an unplugged interval clears prior quiet state.
                close_run(at_end=False)
                prev_unplugged = True
            if label == DATA_ACTIVE_QUIET:
                # Stale active observations during owner-confirmed unplug are
                # still firmware evidence; after clearing at the boundary they
                # may start a fresh covered run within the unplugged interval.
                if run_start is None:
                    start_run(time)
                else:
                    gap = time - run_last
                    if gap > CONTINUITY_LIMIT_MS:
                        close_run(at_end=False)
                        findings.append({
                            "kind": "uncertain-interval",
                            "detail": (
                                f"active-without-SOF coverage gap of {gap:g} ms "
                                f"at {time:g} ms exceeds the "
                                f"{CONTINUITY_LIMIT_MS} ms continuity limit; "
                                "timeout not measured across unsampled interval"
                            ),
                        })
                        start_run(time)
                    else:
                        run_last = time
                        run_count += 1
                        run_max_gap = max(run_max_gap, gap)
            else:
                close_run(at_end=False)
            continue

        if prev_unplugged:
            # Leaving an unplugged interval is also a boundary; a timeout
            # already established before it is flushed, never bridged.
            close_run(at_end=False)
            prev_unplugged = False
        if event in ("plug", "replug"):
            # Explicit replug/plug clears quiet state even when VBUS stays high.
            close_run(at_end=False)

        if label == DATA_ACTIVE_QUIET:
            if run_start is None:
                start_run(time)
            else:
                gap = time - run_last
                if gap > CONTINUITY_LIMIT_MS:
                    previous_last = run_last
                    close_run(at_end=False)
                    findings.append({
                        "kind": "uncertain-interval",
                        "detail": (
                            f"active-without-SOF coverage gap of {gap:g} ms "
                            f"from {previous_last:g} to {time:g} ms exceeds the "
                            f"{CONTINUITY_LIMIT_MS} ms continuity limit; "
                            "timeout not measured across unsampled interval"
                        ),
                    })
                    start_run(time)
                else:
                    run_last = time
                    run_count += 1
                    run_max_gap = max(run_max_gap, gap)
        else:
            close_run(at_end=False)

    close_run(at_end=True)
    return findings


def template_text():
    """CSV template: header plus one seed row per scenario to copy and fill."""
    seeds = [
        ("unplugged", "", "on battery, nothing in the port"),
        ("charger", "", "wall charger, known charge-only"),
        ("power-bank", "", "power bank, known charge-only"),
        ("data-blocked-cable", "", "adapter or cable with data lines cut"),
        ("slow-enumeration", "plug", "row per second from plug until the host enumerates"),
        ("host-active", "", "enumerated, typing host; also record the plug sweep cue"),
        ("host-sleeping", "sleep", "after the host suspended the bus"),
        ("host-active", "wake", "resume: first rows after the host wakes"),
        ("hub", "", "behind a hub; hub model in setup_note"),
        ("unplugged", "replug", "rapid unplug/replug: one row per edge, note if VBUS reads 1 while unplugged"),
    ]
    out = io.StringIO()
    writer = csv.writer(out, lineterminator="\n")
    writer.writerow(COLUMNS)
    for index, (setup, event, note) in enumerate(seeds, start=1):
        row = {name: "?" for name in COLUMNS}
        row.update({"sample": str(index), "elapsed_ms": "", "known_setup": setup,
                    "event": event, "setup_note": note, "visible_cue": "",
                    "cue_note": "", "selected_route": "", "radio_status": "",
                    "bt_connected": "?"})
        writer.writerow([row[name] for name in COLUMNS])
    return out.getvalue()


def render(report):
    """Human-readable report text for the check command."""
    lines = [f"USB evidence check — {report['source']}",
             f"verdict: {report['verdict']}"]
    if "usable_observations" in report:
        lines.append(f"usable observations: {report['usable_observations']} / "
                     f"{report.get('total_samples', len(report.get('samples', [])))}")
    if report.get("inference_counts"):
        lines.append("inference counts: " + ", ".join(
            f"{label}={count}" for label, count in sorted(report["inference_counts"].items())))
    if report.get("max_gap_ms"):
        lines.append(f"largest sample gap: {report['max_gap_ms']:g} ms")
    seen = set()
    for finding in report["findings"]:
        key = (finding["kind"], finding.get("sample"), finding.get("detail"))
        if key in seen:
            continue
        seen.add(key)
        sample = f" [{finding['sample']}]" if finding.get("sample") else ""
        lines.append(f"  {finding['kind']}{sample}: {finding['detail']}")
        if finding.get("advice"):
            lines.append(f"    advice: {finding['advice']}")
    if report.get("samples"):
        lines.append("per-sample inference vs known setup:")
        for entry in report["samples"]:
            elapsed = entry.get("elapsed_ms")
            when = f"{elapsed:g} ms" if isinstance(elapsed, (int, float)) else "unknown-time"
            known = entry.get("known_setup") or "unknown"
            verdict = entry.get("cross_check")
            cross = (f"{verdict['kind']}: {verdict['detail']}"
                     if verdict else "not cross-checked")
            lines.append(f"  [{entry['sample']}] {when} known_setup={known} "
                         f"firmware_inference={entry.get('label')} cross_check={cross}")
            notes = []
            if entry.get("event"):
                notes.append(f"event={entry['event']}")
            if entry.get("setup_note"):
                notes.append(f"setup_note={entry['setup_note']}")
            if entry.get("cue_note"):
                notes.append(f"cue_note={entry['cue_note']}")
            if entry.get("visible_cue"):
                notes.append(f"visible_cue={entry['visible_cue']}")
            if entry.get("selected_route"):
                notes.append(f"route={entry['selected_route']}")
            if entry.get("radio_status"):
                notes.append(f"radio_status={entry['radio_status']}")
            if entry.get("errors"):
                notes.append("errors=" + "; ".join(e["detail"] for e in entry["errors"]))
            if notes:
                lines.append("    " + "; ".join(notes))
            raw_bits = []
            for field in ("vbus", "usb_state", "host_traffic",
                          "remote_wakeup", "sof_frame", "pio0_17"):
                value = entry.get(field)
                raw_bits.append(f"{field}={value if value is not None else '?'}")
            lines.append("    raw: " + " ".join(raw_bits))
    lines.append("what the firmware fields can distinguish:")
    for item in report["distinguishability"]["distinguishable"]:
        lines.append(f"  + {item}")
    lines.append("what they cannot (owner known_setup or external evidence required):")
    for item in report["distinguishability"]["indistinguishable_from_firmware_fields"]:
        lines.append(f"  - {item}")
    return "\n".join(lines)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--template", action="store_true",
                        help="print the capture CSV template and exit")
    parser.add_argument("--classes", action="store_true",
                        help="print the distinguishability report and exit")
    parser.add_argument("command", nargs="?", choices=["check"],
                        help="check a filled capture CSV")
    parser.add_argument("capture", nargs="?", help="capture CSV path")
    parser.add_argument("--json", help="write the machine-readable report here")
    args = parser.parse_args(argv)

    if args.template:
        sys.stdout.write(template_text())
        return 0
    if args.classes:
        print(json.dumps(distinguishability(), indent=2, allow_nan=False))
        return 0
    if args.command != "check" or not args.capture:
        parser.error("choose --template, --classes, or check CAPTURE.csv")
    try:
        with open(args.capture, newline="", encoding="utf-8") as handle:
            report = check_capture(handle.read(), source=args.capture)
    except OSError as error:
        sys.stderr.write(f"cannot read capture: {error}\n")
        return 1
    print(render(report))
    if args.json:
        with open(args.json, "w", encoding="utf-8") as handle:
            json.dump(report, handle, indent=2, allow_nan=False)
    return 0 if report["verdict"] == "PASS" else 1


if __name__ == "__main__":
    sys.exit(main())

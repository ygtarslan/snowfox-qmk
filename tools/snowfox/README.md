# Snowfox offline checks

One command rebuilds both firmware images, verifies them, runs the native host
tests and gates flash/RAM against the recorded budget. It never touches the
device, the EEPROM, the bootloader, the radio, or the normal `.build` outputs.

## Run

From the repository root (`independent-qmk`):

```sh
python3 tools/snowfox/check.py
```

The command discovers the workspace toolchain itself (`../.venv` for QMK
Python/CLI, `../.toolchains/xpack-arm-none-eabi-gcc-*` for Arm GCC, host `cc`
for native tests). It then, per target (`default`, and `via` with
`QMK_USERSPACE=via-userspace`):

1. Builds with the SNOWFOX.md “Build and verify” recipe — GNU Make,
   `SKIP_GIT=yes`, `-j4` — into the isolated `BUILD_DIR=.build/snowfox-check`.
   `COPY=true` neutralises the stock copy rules so nothing is written to the
   repository root or the userspace folder.
2. Proves the artifacts: `.elf`, `.bin`, `.hex`, `.map` paths, sizes, SHA-256
   and whether this run relinked them (make exit 0 guarantees they are current
   with the sources).
3. Runs `check_image.py` on the ELF/BIN pair, `--via` only for the VIA target.
4. Reads the board linker script, the map file and the ELF (`nm`, `readelf`)
   and prints revision, dependency patch state, compiler, hashes, flash
   used/free, `.data`, `.bss`, other allocations, alignment gaps, reserved
   stacks and remaining RAM. Initialized data is counted in RAM and in the
   flash image (`.data` LMA). The ledger must sum to the `ram0` region.
5. Compares against `budget.json` and writes machine-readable results to
   `.build/snowfox-check/results.json`.

Native tests: every `tools/snowfox/test_*.c` is compiled with
`cc -std=c11 -Wall -Wextra -Werror -Ikeyboards/kemove/snowfox/v1_5 -I.` and
executed. The documented low-battery warning test is included; drop another
`test_<name>.c` next to it to add a test — no registration needed. A test may
bring fake perimeter headers (for example a stub `quantum.h`) in a sibling
`test_<name>.d/` directory; it is appended as a third `-I` after the board and
repository includes, so real board headers always win.
`test_battery_warning_integration.c` uses this to compile the real
`battery.c`, `battery_warning.h` and `indicators.c` natively against a fake
clock, scripted ADC/USB registers and recording sinks; its `.d` directory is
support material, not a discovered test. `board_led_map.h` there is a checked
board-derived map for the real v0.9.8 8 x 9 matrix, 61 LEDs and 11 `NO_LED`
holes (corroborated by generated `info_config.h` and `default_keyboard.c`).
`tests/test_battery_warning_fixture.py` parses `keyboard.json` itself and fails
if the fixture map, matrix shape, fake `quantum.h` dimensions or named v0.9.8
destinations drift; it never needs a pre-existing `.build` directory. Both
`unittest` discovery and the native runner remain independently usable.

Useful flags: `--skip-build` (reuse artifacts), `--skip-native`,
`--build-dir DIR`, `--json PATH`. Exit status is 0 for PASS, 1 for FAIL.

## Sample result (2026-12-20, revision 09f1bf8b, v0.9.8 reference)

```text
Snowfox offline check — revision 09f1bf8ba6c4 (dirty)
compiler: arm-none-eabi-gcc (xPack GNU Arm Embedded GCC arm64) 13.3.1 20240614
qmk cli 1.2.0, Python 3.15.3
lib/chibios-contrib @ 5a9ad82b6ba4 (dirty) — lpc11uxx-usb.patch: applied, lpc11uxx-serial-notify.patch: applied

kemove/snowfox/v1_5:via
  built .build/snowfox-check/kemove_snowfox_v1_5_via.bin (52,200 B)
  sha256 bin 539556186ff37b0ab79a96540b2d094efd800af4f66b0bb4dc575249fc63bbfc
  image check: PASS
  flash: 52,200 / 57,344 B used, 5,144 B free (baseline 52,200, delta +0)
  ram:   stacks 1,024 (main) + 2,048 (process) = 3,072 B reserved
         .data 1,248 B, .bss 2,808 B, .ram0_init 0 B, .ram0_clear 0 B, .ram0_noinit 0 B
         alignment/other gaps 0 B; remaining RAM 520 / 7,648 B (baseline 520)
         initialized data stored in flash: 1,248 B (.data 1,248 + .ram0_init 0)

native test test_battery_warning: PASS
    Snowfox low-battery warning checks passed.
native test test_battery_warning_integration: PASS
    Snowfox battery warning integration checks passed.
native test test_handoff_replay: PASS
    PASS doc_v086_slot_handoff_timing
    ...
    PASS known_stale_slot_after_handoff
    handoff replay suite: PASS (38 scenarios)
result: PASS
```

The default target measures 44,372 / 57,344 B flash and 1,048 B remaining RAM
(844 B `.data`, 2,680 B `.bss`, 4 B alignment gap). Both images reproduce the
archived v0.9.8 hashes byte for byte.

## Budget policy

`budget.json` (version 1) holds the per-target flash limit, flash baseline,
RAM region, verified RAM-margin baseline and reference hash. The check:

- **fails** on missing evidence (toolchain, artifacts, symbols, sections),
  invalid images, flash/RAM overflow, linker regions that disagree with the
  budget, or a RAM margin below the verified baseline;
- **flags** flash growth or shrinkage with the byte delta, RAM-margin growth,
  and any image whose hash differs from the recorded reference.

The free-RAM margin is space outside static allocations and the reserved
stacks. It says nothing about peak stack usage.

Baselines are never regenerated automatically. To move a baseline after a
deliberate firmware change: explain the drift (what changed and why), verify
the new image on hardware per SNOWFOX.md “Hardware acceptance”, then edit
`budget.json` by hand and record the new reference revision and hash.

## Fixture tests

`tests/test_check.py` exercises the gate with synthetic Cortex-M0 images built
by the discovered Arm toolchain (never flashed): exact flash/RAM boundaries,
one byte over, missing `__ram0_free__` symbol, missing SysTick handler size,
a corrupted BIN, and VIA/default image swaps, plus alignment-gap and
initialized-data accounting. `tests/test_battery_warning_fixture.py` checks the
board LED fixture against `keyboard.json` and the integration test's
independent expected indices without `.build`.

```sh
python3 -m unittest discover -s tools/snowfox/tests -v
```

## Battery warning fixture coverage and limits

The native integration suite drives the real `battery.c`, `battery_warning.h`
and `indicators.c` in v1_5.c housekeeping order at 1 ms ticks. It covers
qualification and cadence, the 9,999/10,000 ms activity boundary, two-bar and
one-bar pulse patterns, immediate escalation, repeat intervals, timer rollover
in the unit suite, recovery, Caps/F-row/profile/radio destinations with
independent literal LED indices, manual gauge, USB sweep, suspend, RGB-off,
host switching, transient profile breath (expiry and interruption), marker
release fades, row 7 held across the RGB idle deadline and release, and ADC
acceptance/averaging: nonzero lighting load compensation (half/full/over-cap
and per-batch median), mixed batches with 1-7 valid conversions, overrun,
valid zero, full scale, changing readings, and six-batch total failure. The
recording sink validates slot and index before storage (`NO_LED` is the only
clear sentinel; 61 and 67 are rejected and never recorded), and clears are
asserted at the sink.

One synthetic isolation is documented in the test: a held Fn key also raises
the visible profile marker, so the separate `!layer_state_is(SNOWFOX_FN)`
warning term cannot be isolated in a physically reachable state. A clearly
labelled synthetic Fn-call script exercises that term; it is not a hardware
claim.

Outside this fixture: the final SPI pixel compositing in `sled1734x.c` (slot
writes are recorded in the sink), radio UART/audio and timing, EEPROM/VIA
paths (native build has no `VIA_ENABLE`), physical ADC electrical behavior,
RGB sag voltage measurement (load value is injected and compensation is real
code), and any physical light or typing observation. The row 7 held key is
simulated by the fake matrix row through `matrix_get_row`; the RGB idle timeout
itself and the real battery/indicator eligibility code are executed.

## USB evidence checker (Phase 03 / 03.1 / 03.2)

`usb_evidence.py` is an offline trace checker for USB power, data and unknown
states. It never touches the device and changes no firmware behavior, adds no
telemetry and implements no firmware getter. All checker evidence is
simulated/synthetic or owner-recorded CSV; the source-level references to
`indicators.c` and ChibiOS `hal_usb.c` are not compiled execution or hardware
observations.

```sh
python3 tools/snowfox/usb_evidence.py --template > capture.csv   # owner-fillable CSV
python3 tools/snowfox/usb_evidence.py check capture.csv          # classify + report
python3 tools/snowfox/usb_evidence.py --json out.json check capture.csv
python3 tools/snowfox/usb_evidence.py --classes                  # distinguishability only
```

The CSV format and command names are unchanged. The owner's known physical
setup (`known_setup`, `event`, `setup_note`) stays separate from raw firmware
signals (`vbus`, `usb_state`, `host_traffic`, `remote_wakeup`, `sof_frame`,
record-only `pio0_17`), host route, visible cues and their notes. Every sample
and the rendered report keep per-sample firmware inference separate from the
known setup, and `setup_note`, `cue_note`, `visible_cue`, route, radio status
and `bt_connected` are preserved in JSON and text output.

### Validation before inference

- `known_setup` is validated independently of signal completeness and
  timestamps: `toaster` with `elapsed_ms=0` and all raw inputs unknown produces
  `invalid-known-setup` and FAIL. A legitimate `charger` label with no usable
  observations produces `no-usable-observations` and FAIL (nonzero CLI exit).
- `elapsed_ms` must be finite, non-negative and non-decreasing. Missing
  values, `abc`, `NaN`, infinity, negatives, and sequences such as
  `0, 1000, 500` produce structured findings (`missing-timestamp`,
  `invalid-timestamp`, `unordered-timestamp`) without tracebacks, invented
  transitions or non-finite JSON numbers. Equal timestamps are accepted as
  non-decreasing: rows keep CSV order (never reordered), so an equal-time pair
  is a zero-duration interval. Duplicate timestamps never establish
  persistence or add elapsed quiet time, and invalid chronology never produces
  persistent evidence.
- `usb_state` mirrors all six `usbstate_t` values verified against
  `lib/chibios/os/hal/include/hal_usb.h`: `uninitialized` (0), `stopped` (1),
  `ready` (2), `selected` (3, address assigned), `active` (4, configuration
  selected) and `suspended` (5). Transitions follow `hal_usb.c`
  (`ready -> selected -> active`, suspend/wakeup restore, stop/uninit).
  Address assignment (`selected`) alone is not configured data and cannot
  establish charging; after `ready -> selected -> active` enumeration is
  measured from power-only onset to `active`.
- Binary fields (`vbus`, `host_traffic`, `remote_wakeup`, `bt_connected`,
  `pio0_17`) accept `0`/`1` or unknown (blank, `?`, `unknown`, `n/a`) and
  keep unknown as `None`; malformed values (`2`, `abc`, ...) and malformed
  `sof_frame`/`usb_state` are `invalid-value` findings. A row's other parsed
  fields survive a malformed field, so partial observations are preserved.
- Mixed-quality captures are graded per sample: complete rows are classified
  and cross-checked; missing/partial rows remain `insufficient-fields`, are
  warnings while at least one complete observation exists, and act as
  barriers to history/timing inference. Malformed values/invalid known setups
  block PASS. A capture with zero complete observations FAILs explicitly.
  Missing data alone never proves charging: `charger`, power bank,
  data-blocked cable and stuck-high VBUS after unplugging present identical
  power-only fields.

### Per-attempt timing and timeouts

History is tracked chronologically per connection attempt. Firmware
classification is never rewritten; owner context (`event` and `known_setup`)
only limits which histories can be inferred. Pending power-on timing starts at
the first power-only sample of an attempt, resets on `unpowered` (unplug),
explicit `unplug` events, owner-confirmed `unplugged` intervals and barrier
samples (insufficient, contradictory, invalid or unordered evidence), and
pairs once with the first configured `active`/`active-quiet` sample of that
same attempt:

- `active 0, unpowered 10, power-only 20, active 40` -> one 20 ms enumeration
  (not the old -20 ms global-first-event result).
- `power-only 0, unpowered 500, power-only 5000, active 5200` -> one 200 ms
  enumeration, no 5200 ms slow event.
- Uninterrupted power-only to active at 999/1000/1001 ms -> slow only at
  >= 1000 ms.
- VBUS stays high: `charge-ready 0 -> owner unplugged/unplug 500 ->
  slow-enumeration/replug 5000 -> active 5200` yields one observed 200 ms
  enumeration measured from the replug (with sampling bounds/aliasing
  caveats), and never a 5200 ms slow event. The unplug row keeps its firmware
  inference and possible stuck-high cross-check; clearing pending timing,
  prior configuration, resume and quiet state happens at the boundary. An
  owner-confirmed unplugged observation never starts a power-only timer.
- The stale-active case `active 0 -> owner unplugged/unplug stale quiet 10 ->
  ready/replug 20 -> active 40` yields one 20 ms enumeration for the new
  attempt and preserves the stale-active observation and its stuck-high
  cross-check.
- Event and `known_setup` boundaries are recognized separately; repeated
  unplugged rows do not create extra edges or timers, and a single physical
  edge is not double-counted. Replug/plug events open a new attempt even when
  VBUS stays high. Missing evidence at a boundary withholds a duration when no
  defensible post-boundary power-only start exists; a later observed
  power-only sample can re-anchor a new attempt.
- Repeated cycles are separate attempts. Barriers (for example missing rows)
  break pending enumeration and active-without-SOF timing so an uncertain
  interval cannot manufacture a timeout or precise duration; a genuine
  timeout observed before a barrier or other break is retained.
- Suspension before configuration is confirmed (including selected/transient
  rows, suspension before selection, or a capture starting suspended) clears
  pending enumeration timing and reports `uncertain-interval` with
  configuration timing uncertain. It does not emit `sleep-transition`,
  `resume` or an enumeration across sleep. A normal configured
  `active -> suspended -> active` sequence, including a `resume-transition`
  sample (`suspended` with traffic), still emits sleep/resume with no new
  enumeration. Unplug during suspend clears the prior configuration so a
  stale resume cannot be emitted.
- Enumeration findings include observed delay plus sampling bounds
  (`lower_bound_ms`, `upper_bound_ms`, `sampling_gap_ms`) so sparse-sampling
  caveats stay visible. Enumeration sampling bounds are independent of the
  quiet-time continuity rule below.

### Continuity policy (16 ms firmware observation window)

`host_traffic` is evaluated by firmware in `snowfox_usb_host_traffic()` with
`timer_elapsed32(last_activity) < 16` ms and a SOF frame-change check. A
`host_traffic=0` observation therefore reflects the preceding 16 ms window;
consecutive observations at most **16 ms** apart (including equal timestamps,
which add no elapsed time) support continuous coverage. A gap greater than
16 ms leaves an unsampled interval: it is never bridged, and the existing
`aliasing` warning (`max gap > 16 ms`) is preserved. This is a documented
analysis rule mirrored to the firmware; actual hardware task-rate timing
remains unverified by these synthetic tests.

- Blocking `active-without-sof` (>= 500 ms) requires continuous coverage.
  Dense 10 ms sampling over a 500 ms quiet run triggers FAIL; 499 ms does not,
  and 500/501 ms trigger at the threshold. Gaps of 15 and 16 ms remain
  continuous, while 17 ms breaks the run and reports uncertainty.
- Two active-quiet observations at 0 and 60000 ms report `aliasing` and
  `uncertain-interval`, and PASS: the gap does not manufacture a minute of
  silence or a blocking timeout. Equal timestamps neither break a dense run
  nor extend its duration.
- Shorter runs are not combined across gaps, missing/contradictory evidence,
  unplug or suspend. A genuine timeout established before a break is retained.
- Legacy sparse fixtures that assumed 0/1000 ms persisted or 0/60000 ms
  proved silence were updated to dense sampling for their positive cases;
  sparse negative controls assert the new behavior.

### Possible stuck-high VBUS occurrences

For owner-confirmed `unplugged` with `vbus=1`, `ready`, stale `active`
without traffic and `suspended` all report possible stuck-high VBUS instead
of a generic mismatch, while preserving both the owner observation and the
firmware inference. Evidence is grouped into occurrences only while samples
remain compatible stuck-high evidence, are adjacent, have valid chronology
and advancing time within the 16 ms continuity limit. Recovery (`vbus=0`),
reattachment, unknown or contradictory rows, malformed fields, unsupported
gaps and invalid chronology split occurrences. For example, `ready/high 0 ->
stopped/low 5 -> ready/high 10` reports two separate single-observation
anomalies; `ready/high 0, 5, 10` reports one occurrence over 10 ms as
persistent evidence; two suspended/high rows at the same timestamp are not
persistent; sparse 0/1000 high rows are two occurrences. Per-sample details
include occurrence index/count, observation count, start/end/span/max gap and
whether time advanced. Neither a single observation nor sustained evidence is
proof of a physical fault from one trace, and independent external
confirmation is still required. Genuine contradictions (for example `vbus=0`
with live session/traffic, or owner-unplugged with live SOF traffic) and
genuine timeout evidence remain blocking. Charging as such is never inferred.

### Remaining uncertainties

- All fixtures are simulated; no physical capture, device I/O, flashing,
  electrical measurement or hardware observation exists. Continuity between
  CSV samples is an assumption bounded by the documented 16 ms window, not a
  measurement of MCU task cadence or missed interrupts.
- Owner `event`/`known_setup` annotations can conflict with raw firmware
  observations or with each other; the checker preserves the conflict and
  uses valid owner evidence only to limit/infer histories, never to rewrite
  the per-sample firmware classification.
- Stuck-high VBUS, charging status, host vs hub and sleeping-host causes
  remain indistinguishable/inconclusive from these fields alone.

### Advice and limits

v0.9.8 exposes none of the raw signal fields through VIA (diagnostics removed
in `265ef347`). The earlier four-field proposal mirrored the removed `08 00 33`
diagnostic (VBUS, driver state, frame number, `status&2`) and omitted
`host_traffic`, which the per-sample classifier requires. The corrected
future read-only getter (not implemented here) needs: `vbus`, `usb_state`,
`host_traffic` as a firmware-evaluated boolean matching the actual 16 ms SOF
frame-change logic in `snowfox_usb_host_traffic()` (or an equivalent
timestamped observation consistent with that logic), and optional
`remote_wakeup`. A sparse frame counter alone is insufficient because samples
more than 16 ms apart alias SOF activity. Synthetic tests show these fields
suffice for the classified scenarios. Live USB VIA queries cannot capture an
unplugged interval (VIA only answers over an enumerated USB connection). The
paper-only option is an offline capture with later export: firmware would log
timestamped tuples of the proposed fields at task rate into a bounded RAM ring
buffer and export them over VIA after reconnecting; that is described only and
not implemented.

`tests/test_usb_evidence.py` covers all ten scenarios plus Phase 03.1 and
Phase 03.2 regressions (high-VBUS attempt splitting, suspicious suspension,
stuck-high occurrences, continuous quiet coverage, combined scenarios and
dense/sparse controls) through `check_capture` and the CLI (findings,
per-row evidence, human-readable output, strict JSON, verdict and exit
status). All fixtures are synthetic offline data, not hardware observations.


## Battery capture analyzer and replay (Phase 04)

`battery_replay.py` is an offline analyzer for the existing `read_battery.py`
exports: the unplugged `--capture` CSV (`elapsed_seconds, adc_average,
adc_minimum, adc_maximum, conversions, rgb_brightness` with optional
`pio0_17`) and the wired `--csv` log (`vbus`, `pio0_17`, `cached_bars`,
`rgb_sag_estimate`). It needs a JSON sidecar for the lighting load, brightness,
effect, physical connection, elapsed time and session ID:

```sh
python3 tools/snowfox/battery_replay.py --template > capture.json
python3 tools/snowfox/battery_replay.py analyze capture.csv --sidecar capture.json
python3 tools/snowfox/battery_replay.py analyze capture.csv --sidecar capture.json --json report.json
```

Required sidecar keys: `session_id`, `connection` (`unplugged` or `plugged`),
`brightness` (0..255), `effect`, `load` (non-negative lighting load units as
returned by `snowfox_lighting_load()`, capped internally at 727,791), and
`elapsed_time_seconds` (total session elapsed; must cover the last row).
Optional keys: `segments` (ordered `{from_elapsed_seconds, load?, brightness?,
effect?}` overrides for load or lighting changes), `sample_interval_seconds`,
`charge_during_arming_seconds`, `notes` and `firmware`. A wired log requires
`connection: plugged` and `vbus=1`; an unplugged capture requires
`connection: unplugged`; brightness in the capture CSV must agree with the
effective sidecar brightness. Plugged and unplugged runs are never combined.

Validation is strict: malformed headers, wrong column counts, blank rows,
non-increasing or non-finite timestamps, invalid conversion counts or ADC
ranges, unknown/missing sidecar keys and connection/brightness conflicts are
rejected with row-specific errors and a nonzero exit status. Failed ADC rows
(`conversions=0` with blank ADC fields) are counted separately from valid zero
(`conversions=8`, `0,0,0`); partial conversions, minimum zero, full-scale and
wired below-floor rows are also separate from accepted gauge batches.

Replay mirrors production `battery.c` at v0.9.8: batch acceptance, unplugged
sag correction, median of three, 3-count hysteresis, six-attempt unknown
handling, wired/unplugged scales and `battery_warning.h` qualification (two
consecutive low estimates at 1 or 2 bars; unknown or >2 resets). The wired
57-sample full-charge plateau animation is out of scope and not replayed.
Capture rows
stand in for gauge sampling batches after the capture logger's own warm-up;
missing rows (a cadence gap) are a barrier and are never bridged. Reports
include sample counts, raw/corrected median and spread, transitions, time in
each low band, warning qualification latency from the first low sample, and
oscillation/load-change metrics. Production-C cross-checks compile the real
`battery.c` and `battery_warning.h` through `tests/battery_replay_reference.c`.

### Normal-use capture plan (no forced depletion)

Capture support requires the archived diagnostic firmware (the v0.9.8
production build has no capture readback); no device work is part of Phase 04.

1. **RGB off**: arm `read_battery.py --arm --interval 60` (or 15 s for a
   tighter low-band window; the RAM capture holds 16 samples), unplug within
   two minutes, use normally, reconnect to export. Sidecar: brightness 0,
   effect `off`, load 0.
2. **Typical**: same procedure at the usual brightness/effect; record the
   exact brightness and effect and the matching lighting load (or label load
   as estimated/unknown in notes; do not mix effects).
3. **Bright**: solid effect at brightness 255 (reference load 727,791) for a
   repeatable full-load sag comparison; brightness changes within one session
   need `segments`.

Record unique `session_id`, connection, total `elapsed_time_seconds`,
arming/charging duration (`charge_during_arming_seconds`) and the actual sample
interval. The first unplugged samples follow charge during USB arming, so do
not treat them as rested voltage. The logger takes one batch per interval
(5-3600 s), while the gauge refreshes about every 15 s with three 250 ms
batches; warning latency resolution is therefore limited by capture cadence.
Capture data lives in RAM and is lost on power failure/reset before reconnect;
a sidecar elapsed time beyond the last row is reported as unrecorded tail.
Stop at the first critical (one-bar double-pulse) advisory and recharge. Do not
force depletion below it.

The lowest one-bar band remains uncalibrated. Historical 546-558 counts under
full RGB at two bars and 591 counts just after reconnect are context only,
never a one-bar reference. Repeat observations across sessions and a held-out
run are required before recommending any threshold change.

`tests/test_battery_replay.py` covers synthetic sag, rebound, noise, missing
samples, reconnect/connection separation, failed-versus-zero ADC rows,
malformed input rejection, load-change oscillation, CLI behavior and
representative production-C vectors.


## Bluetooth and USB handoff replay (Phase 06)

`tools/snowfox/test_handoff_replay.c` is a deterministic native harness added
to the same discovery as the warning tests, so `check.py` and
`tests/test_check.py` run it automatically (47 scenarios). It compiles the real board sources
`radio.c`, `profiles.c`, `matrix.c` and the real QMK
`tmk_core/protocol/report.c` (with `VIA_ENABLE`, `NKRO_ENABLE` and
`BLUETOOTH_ENABLE`, lighting excluded) against fake perimeter code in
`tools/snowfox/test_handoff_replay.d/`:

- `SD1` serial RX/TX queues (48-byte output queue, all-or-nothing `uart_send`,
  boot 9600 -> 115200 baud phase, 32-byte RX drain limit, fragments and
  overlong-line truncation);
- a 1 ms loop clock (`matrix_scan_kb`/`host_task`/`bluetooth_task` order) with
  writable 32-bit and 16-bit timer rollover positions;
- transport selection matching QMK Auto/USB/Bluetooth resolution, host driver
  switch ordering matching `host.c` (including
  `host_disconnect_active_driver_kb` and old-driver `clear_keyboard`), USB and
  scripted-radio report sinks with per-destination HID text reconstruction;
- `+LEDPAGE` host LED state, EEPROM backing words, GPIO matrix pins and a
  scripted radio module whose wire slot changes only when a scripted
  `+EVENT:0004`/`0008` line is delivered.

Every scenario is labelled `RECORDED` (replays the v0.8.6 +13/+36/37 ms slot
ack capture and the v0.8.3 reconnect retest, plus the v0.7.8/v0.7.9 report
buffer regression) or `SYNTHETIC` (invented deterministic stimulus). The former
Phase 06 `KNOWN FAILURE` (late stale `+KEYBOARD` after a handoff) is a passing
Phase 08 regression. Coverage includes all three slots, rapid Mac -> Windows -> Mac,
selected versus confirmed slot, fragments/delayed/duplicate/out-of-order/stale
acknowledgements, missing host backoff (3/6/12/24/48 s cap), connect/pairing
timeouts, pairing-hold 3000 ms boundary and no accidental `AT+DISCOVER`,
manual disconnect pause/restart/recovery, UART backpressure, 8-entry queue
saturation neutral-then-latest resync, keyboard/consumer/system frames and
24 ms release guards, reconnect state resends at 100/200/450 ms with held then
released modifier and failed-send retry, USB arrival/departure during switches,
per-host profiles and USB priority, BT 6KRO versus USB 6KRO/NKRO/boot protocol,
matrix GPIO scan/recovery timing and both timer rollovers.

Intentional drop windows observed: while `selected_link()` is false (slot
addressing/switch action, selected != confirmed slot, paused, failed handoff)
and while Auto has USB data active, `bluetooth_send_*` drops reports instead of
queueing them; they are never replayed. On a link transition, slot change,
USB handoff or manual disconnect, neutral keyboard/consumer/system resync
frames are emitted before `AT+DISCONN` where a link exists; a saturated queue
drops old intermediate reports and sends neutral followed by latest state for
each report kind. A tap during an unconfirmed transition is therefore distinct
from the first tap on a ready link.

Phase 08 regression (former known failure, now passing; run directly):

```sh
cc -std=c11 -Wall -Wextra -Werror -Ikeyboards/kemove/snowfox/v1_5 -I. \
   -Itools/snowfox/test_handoff_replay.d tools/snowfox/test_handoff_replay.c \
   -o /tmp/snowfox-handoff-test
/tmp/snowfox-handoff-test --run known_stale_slot_after_handoff
```

A late stale `+KEYBOARD:1` after slot 3 is confirmed sets `current_slot=1`
while `selected_slot=3` and keeps `LINK_CONNECTED`. Before Phase 08,
`service_link()` left `action=RADIO_NO_ACTION` and never disconnected, so input
was dropped until the user selected slot 3 again. Phase 08 adds one guarded
transition in `service_link()`: on a confirmed-slot mismatch with no pending
action, addressing, pause or failed handoff, it calls `reset_reports()` and arms
`action=RADIO_CONNECT`, then returns so the neutral release burst drains before
the existing `service_action()` disconnect-then-reselect path runs. The scenario
asserts the automatic single `AT+DISCONN` (preceded by the six-frame neutral
burst), reselect of slot 3, reconnect, safe drop of transition taps, no
`AT+DISCOVER` and no wrong-host text. Reverting the transition makes it fail.

Limits: this is offline simulation, not a physical/radio/on-air pass. The
radio module, UART timing/baud drain, debounce/keymap/VIA/lighting, USB
enumerator and host OS HID behavior are stubs or omitted; `host_task` mirrors
`host.c` ordering rather than compiling it, and the harness uses the 8-byte
keyboard report layout without `KEYBOARD_SHARED_EP`. `matrix.c` is exercised
with fake GPIO, not electrical timing. Known native build/test commands:

```sh
python3 tools/snowfox/check.py --build-dir ".build/snowfox-$(date +%s)"
python3 -m unittest discover -s tools/snowfox/tests -v
```

`tests/test_handoff_replay.py` guards fixture drift (matrix pins against
`keyboard.json`, UART capacity against `rules.mk`, radio timing constants,
report.c fix invariants, scenario labels/table, the Phase 08 stale-slot recovery
transition) and compiles/runs the harness including the stale-slot regression.

## Memory and stack report (Phase 09)

`tools/snowfox/memory_report.py` is a read-only map/ELF report for both
targets. It reads the isolated build from `check.py`, ranks RAM and flash by
symbol, subsystem, object and named allocation, checks the RAM ledger against
the linker script and the Phase 01 baselines in `budget.json`, and optionally
consumes `.su` files from a separate `-fstack-usage` diagnostic build. It never
builds, flashes, changes firmware or rewrites the budget.

```sh
python3 tools/snowfox/memory_report.py \
    --build-dir .build/snowfox-check \
    [--stack-dir .build/snowfox-stack] [--json report.json] [--top 25]
```

Create the separate diagnostic build only when needed (it does not touch
`.build/snowfox-check` or the repository-root/userspace copies):

```sh
export PATH="$PWD/../.venv/bin:$PWD/../.toolchains/xpack-arm-none-eabi-gcc-13.3.1-1.1/bin:$PATH"
B=".build/snowfox-stack-$(date +%s)"
make -j4 SKIP_GIT=yes BUILD_DIR="$B" COPY=true EXTRAFLAGS=-fstack-usage \
    kemove/snowfox/v1_5:default
QMK_USERSPACE=via-userspace make -j4 SKIP_GIT=yes BUILD_DIR="$B" COPY=true \
    EXTRAFLAGS=-fstack-usage kemove/snowfox/v1_5:via
```

Both diagnostic binaries must reproduce the production SHA-256 values; the
report records and compares them. On the Phase 09 run (v0.9.8 + Phase 08
radio.c, revision `09f1bf8b`):

- Both targets rebuild with the Phase 01 ledger unchanged except the Phase 08
  `+60 B` flash code change: default 44,432 B flash / 1,048 B RAM margin
  (`c1e1778a…`), VIA 52,260 B flash / 520 B RAM margin (`7c46f5d2…`). `.data`
  844/1,248 B, `.bss` 2,680/2,808 B, stacks 1,024 + 2,048 B; alignment gaps 4/0 B.
- Largest RAM symbols (VIA): `pixel` 288, `sent` 288, `usb_endpoints_in` 288,
  `g_led_config` 255, `ch_c0_idle_thread_wa` 192, `SD1` 180, `USBD1` 144,
  `usb_endpoints_out` 136, `ch0` 96, `indicator` 96; five 76-byte
  `usb_fs_report_t` storage entries, two 76-byte scratch reports and three
  72-byte endpoint buffers. Default lacks the RAW endpoint/report/buffer.
- RAM groups (VIA / default): USB endpoint queues + report storage 1,272 / 739 B
  (USB control/descriptor/host glue 189 / 185 B, ChibiOS USB driver 164 B);
  lighting driver state 725 B, indicator/profile state 104 / 103 B, QMK RGB
  matrix state 186 / 188 B; radio queue/latest/parser 128 B of 181 B total;
  ChibiOS RTOS core 304 B; UART 180 B, SPI 44 B; logging 5 B only
  (`NO_PRINT`/`NO_DEBUG`; printf/chprintf sections are garbage-collected);
  `g_led_config` 255 B; keyboard report de-duplication 95 B.
- Flash leaders (VIA): QMK core 10,543 B, QMK RGB/color 6,439 B, QMK USB/ChibiOS
  glue 5,114 B, board `radio.c` 5,023 B, ChibiOS USB 3,604 B, board
  `indicators.c` 3,213 B, `sled1734x.c` 2,375 B, `via_board.c` 2,203 B.
  Largest named symbols: `bluetooth_task` 2,096 B, `snowfox_lighting_task`
  1,844 B, `lighting_flush` 1,264 B, `process_action` 948 B,
  `snowfox_battery_task` 840 B, `via_init_kb` 760 B, `_usb_ep0setup` 704 B,
  `matrix_scan_custom` 654 B, `process_tapping` 600 B, `keymaps` 576 B.
  Generic map-input attribution de-duplicates linker-merged `.rodata` string
  sections; per-symbol totals omit anonymous literals and alignment fill.

### Stack reservations, nesting and diagnostic results

- Reserved stacks are 1,024 B main (MSP, exception handlers) and 2,048 B
  process (PSP, ChibiOS main thread). `crt0_v6m.S` initialises both; handlers
  run on MSP while the thread uses PSP. A Cortex-M0 exception frame is 32 B on
  the active stack; `PORT_INT_REQUIRED_STACK` is 64 B per ChibiOS thread.
- Priorities in `mcuconf.h`: USB `Vector98` = 3, SPI `Vector78` = 2, UART
  `Vector94` = 2. SPI/UART can preempt USB and share priority (no mutual
  nesting). `LPC_ST_IRQ_PRIORITY` defaults to 8 and is passed through the 2-bit
  priority mask in `st_lld_init`; the compiled SHPR write truncates it to 0
  (highest maskable), so SysTick can preempt all maskable handlers. PendSV is
  set to 0 by `port_init` but `CORTEX_ALTERNATE_SWITCH=FALSE` uses NMI (-2).
- `-fstack-usage` produced 771 static frames in 154 `.su` files (VIA) and 666
  in 145 files (default). `LTO` is disabled (`-flto` absent; `-Os`,
  `-fomit-frame-pointer`, `-ffunction-sections`, `-fdata-sections`, linker
  `--gc-sections` only). The report records 24 / 23 manual disassembly frames
  for libc/libgcc/assembly helpers (including `__port_switch` 36 B), 4 missing
  startup/vector frames, one dynamic frame (`eeprom_update_block` 24 B plus a
  VLA; linked callers pass at most 16 B), one bounded QMK oneshot recursion
  cycle (`process_action` ↔ `process_record` ↔ `process_record_handler`), and
  the `_unhandled_exception` self loop. It applies 38 / 30 source-inferred
  indirect edges (rgb driver, USB EP0/endpoint callbacks, report storage, host
  dispatch); all other indirect call sites remain unresolved.
- Static processing-stack chain sums (frame bytes, no measured high-water
  mark): VIA `main` 612 B (macro/send-string/USB report wait path), `keyboard_task`
  596 B, `housekeeping_task_kb` 564 B, `rgb_matrix_task` 492 B, `lighting_flush`
  452 B (264 B frame), `raw_hid_task` 356 B, `via_init_kb` 336 B,
  `bluetooth_task` 256 B, `eeprom_driver_erase` 192 B, `eeprom_write_block`
  136 B; default `main` 580 B via `housekeeping_task -> snowfox_lighting_task ->
  rgb_matrix_update_pwm_buffers -> lighting_flush`. All deepest paths end in
  `spiSend`/`obqWriteTimeout` thread sleep and `__port_switch`.
- Interrupt handler chains: `Vector98` 184 B (serial-descriptor/setup path),
  `Vector94` 56 B, `Vector78` 40 B, `SysTick_Handler` 40 B. Nested worst case
  (USB preempted by SPI/UART then SysTick) is about 344 B on MSP, leaving ample
  static margin in 1,024 B; this is a static estimate, not a measurement.
- Important limits: LTO is off, many indirect calls are unresolved, libc/libgcc
  frames are manual disassembly reads, `eeprom_transfer` calls ROM IAP
  `0x1FFF1FF1` through a function pointer with interrupts masked (ROM stack
  unknown), and no production instrumentation or physical high-water
  measurement exists. Physical stack behaviour remains unobserved.

### Ranked savings candidates (proposals only; no firmware change in Phase 09)

1. **Move `g_led_config` to read-only flash** — **255 B RAM** both targets
   (`.data` symbol; 259 B flash subsystem includes fill). High confidence, low
   behavioral risk: every linked reference is read-only. Generate/declare it
   `const` (QMK generator + `rgb_matrix.h`/`led_matrix.h`, or a board-local
   strong const definition with a keyboard.json drift test). Test: both target
   builds move the symbol to `.rodata` while RAM margin increases by 255 B; run
   `check.py`, native fixtures and indicator/RGB visual acceptance.
2. **Bound `usb_fs_report_t.data[64]` with a board-configurable 32-byte limit**
   — **224 B RAM VIA** (7 instances × 32 B: five report entries + two scratch
   reports), **192 B RAM default** (6 instances). High confidence, low risk:
   the largest reports here are NKRO 32 B and RAW 32 B (keyboard 9, system/
   consumer 3 each). Add compile-time assertions for every endpoint report
   size; verify both images, VIA raw HID, NKRO, GET/SET_REPORT and idle paths.
3. **Make read-only USB report metadata const** — **98 B RAM VIA** / **65 B
   default**: two `usb_report_storage_t` descriptors (56 B), shared/raw report
   pointer arrays (40 B) and `usb_endpoint_interface_lut` (2 B; default 65 B
   has one descriptor/array and 1-byte LUT). Report entries stay mutable. High
   confidence, low risk; test `.rodata` placement and VIA/raw-HID/report-idle
   behavior. Optional same sweep: `bt_driver` + `chibios_driver` tables add
   48 B VIA / 40 B default, but need a const `host_driver_t *` API.

Rejected duplication/rewrites: `report.1`/`report.2` (ISR GET_REPORT vs main
loop idle report lifetimes overlap), `last_hit_buffer`/`g_last_hit_tracker`
(double-buffer snapshot), `g_rgb_frame_buffer` vs hit buffers (different
effects), `caps`/`f_row` and profile marker state (independent), radio `queue`
vs `latest` (pending frames vs resync state; queue reduction out of scope),
`pixel` vs `sent` (desired frame vs transmitted diff baseline), `chibios_driver`
vs `bt_driver` (different transports), and legacy VIA migration tables (distinct
snapshots; sparse encoding yields only ~27 B). No stack shrinking, queue
reduction, production instrumentation or speculative rewrite is proposed.

## RGB layout in flash (Phase 10)

Phase 10 implements ranked candidate #1: the generated `g_led_config` RGB
layout moves from initialized RAM (`.data`) to read-only flash (`.rodata`)
on both targets. The opt-in is Snowfox-specific:

- `keyboards/kemove/snowfox/v1_5/config.h` defines
  `RGB_MATRIX_LED_CONFIG_CONST`.
- `lib/python/qmk/cli/generate/keyboard_c.py` reads that define from the
  board config.h tree and emits `__attribute__ ((weak)) const led_config_t
  g_led_config = {...}` for the rgb_matrix layout. The weak override and
  keyboard.json as the single layout source are retained; without the
  define the generated output is byte-identical to before (verified on
  `decent/numpad` and on a disposable Snowfox copy with the define removed).
- `quantum/rgb_matrix/rgb_matrix.h` declares `extern const led_config_t
  g_led_config;` under the same define and keeps the mutable extern
  otherwise. Keyboards that write the table (e.g. winry315, gk6 keymaps)
  do not define the macro and keep normal mutable semantics. `led_matrix`
  generation and declarations are untouched.

A board-local strong const definition alone is not possible: it would
conflict with the mutable extern (C conflicting type qualifiers), and
copying the layout into board C would duplicate keyboard.json. The shared
change is the smallest opt-in that keeps definition and declaration
consistent; it is separable for upstream submission (upstream master still
emits a mutable weak definition and mutable extern, checked 2026-12-20).

### Placement check

`tools/snowfox/led_config_check.py` reads the real ELF/BIN artifacts (the
native warning fixture uses a const fake and cannot prove production
placement). It derives the expected 255 bytes from keyboard.json (72 matrix
bytes including the 11 `NO_LED` holes, 122 coordinate bytes, 61 flag bytes)
and verifies per target: single weak OBJECT symbol of the expected size,
flash address inside flash0, containing section PROGBITS+ALLOC without
WRITE (ELF section flags are inspected directly; a weak object still shows
`V` in nm), PT_LOAD vaddr==paddr (no RAM relocation), byte-for-byte match
with keyboard.json and with the shipped BIN, no residual payload copy in
any writable allocated section, and byte-for-byte match with a reference
build when given.

```sh
python3 tools/snowfox/led_config_check.py \
    --build-dir .build/snowfox-10-post-1797806072 \
    --reference-build-dir .build/snowfox-10-pre-1797805808 \
    --json .build/snowfox-10-post-1797806072/led-config.json
```

`tests/test_led_config_check.py` (17 tests) exercises the check on synthetic
Arm-linked ELFs carrying the real payload: flash placement passes; a symbol
left in RAM, a changed matrix or coordinate byte, a writable section flag
patched into a disposable ELF copy, a residual RAM copy under another name,
and a missing symbol all fail; reference comparison reports 255 recovered
RAM bytes. Generation tests run the real QMK CLI with the option on
(Snowfox), off (decent/numpad) and toggled on a disposable board copy, and
guard the header/board opt-in text. Negative controls were also run on
disposable copies of the real post-change artifacts (one flipped matrix
byte fails with correct region attribution; pre-change copies fail the
placement checks).

### Phase 10 results (revision 09f1bf8b, offline)

Pre-change build `.build/snowfox-10-pre-1797805808` reproduces the reviewed
Phase 09 baseline byte for byte (default `c1e1778a…`, VIA `7c46f5d2…`).
Post-change build `.build/snowfox-10-post-1797806072`:

- default: flash 44,396 B (−36 vs pre), `.data` 588 B (−256), `.bss` 2,680 B
  unchanged, gap 4 B unchanged, RAM margin 1,304 B (+256); bin
  `75e5bddef1e6…`. `g_led_config` 0x10000e04 (`.data`, WA) → 0x0000c440
  (`.rodata`, A), 255 B identical, 1 B alignment fill follows.
- VIA: flash 52,224 B (−36 vs pre), `.data` 992 B (−256), `.bss` 2,808 B
  unchanged, gap 0 B unchanged, RAM margin 776 B (+256); bin
  `4313cc8fe73d…`. `g_led_config` 0x10000e04 → 0x0000df48, same checks pass.
- The Phase 09 objcopy experiment predicted unchanged image sizes because it
  renamed sections without recompiling. Recompiling with a const table lets
  GCC hoist flag loads across indirect calls in three RGB effect readers:
  `SOLID_COLOR` −4 B, `effect_runner_i` −16 B, `effect_runner_sin_cos_i`
  −16 B (both targets; disassembly confirms identical loop semantics).
  `.text` −36, `.rodata` +256, `.data` −256 → net flash −36 B per target.
- Budget flags vs the v0.9.8 baseline: flash-growth +24 B (Phase 08 +60 B
  minus this phase's −36 B), ram-margin-growth +256 B, reference-hash-differs
  on both targets (6 flags). No budget edit; baseline updates wait for
  hardware verification.
- Stack evidence: separate before/after `-fstack-usage` builds
  (`.build/snowfox-10-pre-stack-1797805858`,
  `.build/snowfox-10-post-stack-1797806321`); all four diagnostic binaries
  match their production SHA-256 (`diagnostic_bin_matches_production` true
  per target). All 1,075 default / 1,155 VIA `.su` entries have identical
  frame sizes; root-chain static sums are unchanged (main 580/612 B,
  keyboard_task 540/596 B, housekeeping_task_kb 564 B, rgb_matrix_task 492 B,
  lighting_flush 452 B); only function addresses shifted −36 B. Stack
  reservations stay 1,024 + 2,048 B. These are static estimates, not
  measured high-water marks.
- `check.py` PASS on both runs (4 pre / 6 post expected flags), both image
  checks and both LPC patch probes PASS, native `test_battery_warning`,
  `test_battery_warning_integration`, `test_handoff_replay` (38 scenarios)
  PASS; `python3 -m unittest discover -s tools/snowfox/tests` 203 tests OK
  (186 prior + 17 new); `git diff --check` clean.

Limits: no device I/O, flashing or physical light/typing observation; RGB
effect timing, indicator fades, USB sweep, Caps/F-row/profile markers and
VIA behavior are verified only by the existing offline suites and need the
owner hardware checklist in `../qwen-prompts/results/10-optimization.md`.
The shared generator/header opt-in is revisited at Phase 17.1 and before
upstream synchronization; remove it if upstream adopts an equivalent const
layout option.

## USB report metadata in flash (Phase 10.1)

Phase 10.1 implements the immutable-metadata part of ranked candidate #3:
the USB report storage descriptors, report pointer arrays and interface
lookup table move from writable RAM to read-only flash on both Snowfox
targets. The `usb_fs_report_t` report objects reached through them stay
writable in RAM, including payloads, lengths, idle rates and timestamps.
`usb_fs_report_t.data` remains 64 bytes; the two `usb_report_handling.c`
scratch reports, endpoint queues/buffers, host-driver tables and all
transport paths are untouched.

### Opt-in and type propagation

- `keyboards/kemove/snowfox/v1_5/config.h` defines
  `USB_REPORT_METADATA_CONST`. Keyboards without it keep the original
  mutable metadata path byte for byte.
- `tmk_core/protocol/chibios/usb_report_handling.h` conditionally defines
  `USB_REPORT_STORAGE_CONST`/`USB_REPORT_PTR_CONST` (`const` only under the
  opt-in) for the storage descriptors, the `(_Alignas(4) usb_fs_report_t
  *const[N])` pointer-array compound literals and the callback pointer
  parameters. The callback fields' ignored return qualifiers (`const void`
  etc.) were corrected to `void`/`uint8_t`/`bool` so declarations and
  definitions are strictly compatible without casts; this changes no code
  (the disabled build's objects are byte-identical to pre-change).
- `tmk_core/protocol/chibios/usb_driver.h` makes the endpoint's
  `report_storage` pointer point to `const usb_report_storage_t` under the
  opt-in; `usb_report_handling.c` propagates the same qualifier to its local
  descriptor pointer and removes the duplicate `usb_endpoint_interface_lut`
  extern (already declared by `usb_endpoints.h`). `usb_endpoints.h/.c`
  qualify `usb_endpoint_interface_lut` as `const` under the same opt-in.
- All callback functions accept `usb_fs_report_t *const *` (const pointer
  to pointer-array slots; the reports remain mutable); no casts or discarded
  qualifiers are used.

Why shared code at all (board hook insufficient): the descriptors and pointer
arrays are compound literals and the interface LUT is defined in shared
`tmk_core/protocol/chibios/`; a board-local copy would duplicate USB endpoint
wiring. The opt-in is the smallest conditional change and leaves other QMK
keyboards untouched. Upstream base: local v0.9.8 ChibiOS USB files; revisit
at Phase 17.1 and before upstream synchronization, removing the local guard if
upstream adopts const report metadata or equivalent type cleanups.

### Placement and semantic check

`tools/snowfox/usb_metadata_check.py` reads the real ELF/BIN artifacts for
both targets (pure Python ELF parsing, no device access). It identifies the
anonymous `__compound_literal.N` symbols by section, size and pointer-target
role rather than number, and verifies per target:

- `usb_endpoint_interface_lut` is allocated PROGBITS non-writable flash with
  no RAM relocation, maps interface 0 to the shared endpoint and (VIA)
  interface 1 to Raw HID, matches the BIN, and keeps its natural 1/2-byte
  alignment;
- `usb_endpoints_in` remains writable RAM at 144 B per endpoint (144 default
  / 288 VIA) and each endpoint's last word points to its descriptor;
- each 28-byte storage descriptor is read-only flash with the expected
  callback targets (shared or default handlers), a read-only 36-byte shared
  / 4-byte raw report pointer array, and matching BIN bytes;
- the pointer arrays map IDs 1/3/4/6 to Keyboard (9 B), System (3 B),
  Consumer (3 B), NKRO (32 B) and raw slot 0 to Raw HID (0/32 B); every
  report object is a distinct, 4-byte-aligned, writable 76-byte object in
  RAM with the exact expected 64-byte-data initial bytes;
- the two 76-byte scratch reports in `usb_report_handling.c` stay distinct
  and writable; no moved metadata bytes remain in any writable section;
- with `--reference-build-dir`, the interface mapping, callback names, report
  IDs/lengths/initial bytes, scratch count, endpoint sizes and USB descriptor
  blobs (`DeviceDescriptor`, `ConfigurationDescriptor`, `SharedReport`,
  `RawReport` strings) match the reference, and symbol/section deltas are
  reported.

```sh
python3 tools/snowfox/usb_metadata_check.py \
    --build-dir .build/snowfox-10-1-final-1797808258 \
    --reference-build-dir .build/snowfox-10-1-pre-1797807126 \
    --json .build/snowfox-10-1-final-1797808258/usb-metadata.json
```

`tests/test_usb_metadata_check.py` (14 tests) builds tiny Arm-linked ELF
fixtures in temporary directories (never flashed): good default/VIA
fixtures pass; opted-out mutable metadata, a report object accidentally in
flash, merged report pointers, a wrong raw callback, a swapped LUT, a missing
scratch report and changed USB descriptor bytes all fail; reference recovery
reports 65/98 symbol bytes; a production-header Arm compile probe checks
opt-in and disabled placement, sizes, alignment and writable report fields;
the native USB harness compiles and runs production sources. The fixtures use
unique temporary directories, never the fixed `keyboards/snowfox10ledcfgfixture`
path.

### Phase 10.1 results (revision 09f1bf8b, offline)

Pre-change `.build/snowfox-10-1-pre-1797807126` reproduces the Phase 10
baseline byte for byte (default `75e5bdde…`, VIA `4313cc8f…`). Post-change
`.build/snowfox-10-1-final-1797808258`:

| Quantity | default pre → post | VIA pre → post |
|---|---|---|
| bin SHA-256 | `75e5bdde…` → `53cc5443d45a5c86f23b9038c7fb404cbf11aa78dba953feabcd2a64f0a15bb3` | `4313cc8f…` → `7fbfeea8262e20356205b2208b31e099b5a97093694a60e04083c85aeb54327b` |
| flash image | 44,396 → 44,400 B (+4) | 52,224 → 52,220 B (−4) |
| `.text` / `.rodata` | 41,506 / 2,100 → 41,506 / 2,168 | 47,762 / 3,268 → 47,762 / 3,364 |
| `.data` / `.bss` | 588 / 2,680 → 524 / 2,680 | 992 / 2,808 → 892 / 2,808 |
| alignment gap (RAM) | 4 → 4 B | 0 → 4 B |
| RAM margin | 1,304 → 1,368 B (+64) | 776 → 872 B (+96) |
| LUT placement | 0x100016ae `.bss` 1 B → 0x0000ca34 `.rodata` 1 B | 0x10000ee0 `.data` 2 B → 0x0000e62e `.rodata` 2 B |
| shared descriptor | 0x10000edc `.data` 28 B → 0x0000ca38 `.rodata` 28 B | 0x10001070 `.data` 28 B → 0x0000e650 `.rodata` 28 B |
| raw descriptor | — | 0x10001004 `.data` 28 B → 0x0000e630 `.rodata` 28 B |
| shared pointer array | 0x10000ef8 `.data` 36 B → 0x0000ca54 `.rodata` 36 B | 0x1000108c `.data` 36 B → 0x0000e66c `.rodata` 36 B |
| raw pointer array | — | 0x10001020 `.data` 4 B → 0x0000e64c `.rodata` 4 B |

The Phase 09 candidate symbol total was 65 B default / 98 B VIA; the actual
RAM margins recover 64 B / 96 B because of alignment. Default: moving the
1-byte LUT out of `.bss` leaves the 2-byte padding hole before
`__compound_literal.6` occupied by fill (`.bss` unchanged at 2,680 B); the
64 B descriptors/array leave `.data`. In `.rodata`, the 1-byte LUT before the
4-byte-aligned descriptor adds a 3-byte fill, so `.rodata` grows by 68 B and
flash grows 4 B. VIA: the 98 B metadata moves into a 2-byte pre-existing
`.rodata` fill slot (`.rodata` grows 96 B), `.data` loses the 98 B plus a
2-byte alignment fill after the old LUT (`.data` −100 B), and the now-unfilled
`.data` end adds a 4-byte gap before 8-byte-aligned `.bss`, so RAM margin
recovers 96 B and flash shrinks 4 B. Report objects stay writable `.data`
(4 default / 5 VIA, 76 B each); the two scratch reports stay writable `.bss`
(76 B each). Linked `.text` size is unchanged and instruction bytes are
identical; only address literal pools for shifted RAM/data addresses differ.

`check.py` PASS on pre and post with 6 expected flags each (both image checks,
both LPC patch probes, native `test_battery_warning`,
`test_battery_warning_integration`, `test_handoff_replay` 38 scenarios and new
`test_usb_report_handling`); `usb_metadata_check.py` PASS both targets;
`led_config_check.py` still PASS; `memory_report.py --stack-dir` exit 0.
Non-opted-in proof: a disposable copy of the board (`v1_5` under a unique
temporary parent, `USB_REPORT_METADATA_CONST` removed) built both targets;
`usb_driver.o`, `usb_endpoints.o`, `usb_report_handling.o` and `usb_main.o`
were byte-identical to the pre-change objects on both targets, sections
matched pre-change sizes, and `usb_metadata_check.py` failed placement while
passing `reference_semantic_graph`. The temporary copy was removed.

Stack evidence: separate before/after `-fstack-usage` builds
(`.build/snowfox-10-1-pre-stack-1797807171`,
`.build/snowfox-10-1-post-stack-1797808297`) both match production SHA-256
(`diagnostic_bin_matches_production: True` per target); 145/154 `.su` files,
1,075/1,155 lines and 666/771 static frames in both phases; all frame sizes
are identical (only line numbers in `usb_report_handling.c` shifted). Root
chains (main 580/612 B, keyboard_task 540/596 B, housekeeping_task_kb 564 B,
rgb_matrix_task 492 B, lighting_flush 452 B, Vector98 184 B) and reservations
(1,024 + 2,048 B) are unchanged. These are static estimates, not measured
high-water marks.

Flags vs `budget.json` (v0.9.8 baseline): post flash +28/+20 B (Phase 08
+60 B, Phase 10 −36 B, Phase 10.1 +4/−4 B), RAM margin +320/+352 B and
reference hashes differ on both targets (6 flags), all expected. Incremental
vs Phase 10: margin +64/+96 B, flash +4/−4 B, hashes changed; no budget edit.
Hardware acceptance is still required before proposing baseline updates; see
the owner checklist in `../qwen-prompts/results/10.1-usb-metadata.md`.
Limits: offline simulation only; enumeration, VIA remapping, typing, suspend/
resume, idle reports and Raw HID need physical verification. The shared
opt-in is revisited at Phase 17.1 and before upstream synchronization.

## Bounded USB report storage (Phase 10.2)

Phase 10.2 bounds the Snowfox cached USB HID report payload capacity to 32
bytes while keeping the historical 64-byte default for every other board.
The report objects stay writable RAM with the same four-byte alignment and the
same distinct ISR (`usb_get_report_cb`) and main-loop (`usb_idle_task`)
scratch lifetimes. USB endpoint packet sizes, queue depth (2), queue storage
(32-byte slots / 72-byte BQ buffers), descriptors, report IDs/lengths,
metadata placement and stack reservations are unchanged.

### Opt-in, assertions and runtime guards

- `keyboards/kemove/snowfox/v1_5/config.h` defines
  `USB_FS_REPORT_DATA_CAPACITY 32`. `usb_report_handling.h` keeps the default
  64-byte `usb_fs_report_t.data[64]` when the board does not define a capacity.
  Arm layout: 32 B capacity = 44 B object (length at offset 40); 64 B default =
  76 B object (length at offset 72).
- `usb_endpoints.c` enforces compile-time `_Static_assert` checks for every
  enabled report storage entry/feature combination under the board opt-in:
  shared/nonshared keyboard, shared/nonshared mouse, System/Consumer extrakey,
  programmable button, NKRO, shared/nonshared joystick and digitizer, Console,
  Raw HID and Plover HID. An oversized configuration (31 B capacity) fails to
  compile with `report_nkro_t exceeds USB_FS_REPORT_DATA_CAPACITY`.
- `usb_report_handling.c` rejects zero-length and oversized transfers before
  copying or changing cached state, and checks zero length before reading the
  shared report ID byte from `data[0]`. Shared/nonshared getters clamp a
  corrupted oversized cached length to the buffer capacity; reset clamps
  before zeroing; GET_REPORT and idle retransmission verify the scratch length
  before using it. Valid transfers up to the configured capacity are copied
  byte for byte as before; invalid inputs leave valid cached reports and
  adjacent memory intact. These runtime guards apply to the default path too.

### Checker and tests

`tools/snowfox/usb_metadata_check.py` now verifies the 32-byte Snowfox report
layout (44 B objects, length offset 40, 32-byte data capacity), derives
32/64-byte layouts separately for reference comparisons of logical report
graphs, and verifies compiled IN/OUT endpoint fields at their Arm offsets:
interrupt mode, callbacks, endpoint numbers, 32-byte maximum packet size,
32-byte queue buffer size, depth 2 and 72-byte BQ queue buffers (plus BIN/ELF
consistency). The full-size 64-byte layout remains a verified control. The
layout probe in `tests/test_usb_metadata_check.py` compiles against the real
ChibiOS headers to check the hard-coded field offsets; fixture mutations of
the IN max-packet field (offset 72) and queue buffer size field (offset 124)
fail. The test suite grew from 14 to 20 metadata tests (total 223).

`tools/snowfox/test_usb_report_handling.c` exercises guarded report objects,
lengths 0, 1, 31, 32, 33, 64 and 65, unsupported IDs, bad/NULL inputs,
alternating reports, reset, idle retransmission, suspend/resume and Raw HID
traffic, plus the boot 8-byte path and corrupted-length clamping. It passes at
32 bytes (default native run) and via `-DUSB_REPORT_TEST_CAPACITY=64` for the
full-size control, including ASan/UBSan runs. A disposable copy with the
`usb_set_report` bounds guard removed is caught by the guarded-object checks
(ASan global-buffer-overflow, exit 134). A valid-payload transcript compiled
against the pre-change snapshot and the new sources is byte-for-byte identical
(SHA-256 `4e63f59c…`, 59 lines).

### Phase 10.2 results (revision 09f1bf8b, offline)

Pre `.build/snowfox-10-2-pre-1797808859` reproduces the Phase 10.1 baseline
byte for byte (default `53cc5443…`, VIA `7fbfeea8262e…`). Post
`.build/snowfox-10-2-final-1797809831`:

| Quantity | default pre → post | VIA pre → post |
|---|---|---|
| bin SHA-256 | `53cc5443…` → `5133d9a745473ea54b6aa5602d742e5bbe48f932b2a7a7d69e853f4ea1b7b327` | `7fbfeea8…` → `fcc4d5507031edf44d53a6d84dede02ef3b0946d9e0fed2c6659163848404a2a` |
| ELF bytes | 111,532 → 111,404 | 128,084 → 127,924 |
| flash image | 44,400 → **44,336 B (−64)** | 52,220 → **52,156 B (−64)** |
| `.text` | 41,506 → 41,570 (+64) | 47,762 → 47,858 (+96) |
| `.rodata` | 2,168 → 2,168 | 3,364 → 3,364 |
| `.data` | 524 → 396 (−128) | 892 → 732 (−160) |
| `.bss` | 2,680 → 2,616 (−64) | 2,808 → 2,744 (−64) |
| RAM alignment gap | 4 → 4 B | 4 → 4 B |
| RAM margin | 1,368 → **1,560 B (+192)** | 872 → **1,096 B (+224)** |
| report entries / scratch | 4 × 44 B / 2 × 44 B | 5 × 44 B / 2 × 44 B |

The 192/224 B RAM savings are exactly 6/7 instances × 32 B with no alignment
loss: report entries leave `.data` (initialized ID/length), scratch reports
leave `.bss`, and the 4-byte gap is unchanged. Flash shrinks 64 B on both
targets because the `.data` LMA reduction (128/160 B) exceeds the guard code
growth (`.text` +64/+96 B); `.rodata` metadata placement is unchanged.
Changed code symbols (bytes, pre → post): default `usb_shared_set_report`
36→52, `usb_shared_get_report` 32→46, `usb_shared_reset_report` 42→52,
`usb_get_report_cb` 76→92, `usb_idle_task` 128→136; VIA `usb_set_report`
28→44, `usb_get_report` 26→40, `usb_reset_report` 32→40,
`usb_shared_set_report` 36→52, `usb_shared_get_report` 32→46,
`usb_shared_reset_report` 42→52, `usb_get_report_cb` 84→92, `usb_idle_task`
220→232.

`usb_metadata_check.py --reference-build-dir .build/snowfox-10-2-pre-1797808859`
passes both targets (32 B layout, endpoint fields, logical reference graph,
all 7/8 USB descriptor blobs unchanged, 0 metadata symbol bytes recovered
because Phase 10.1 already moved them). `led_config_check.py` still passes.
Non-opted-in proof: a disposable board copy with the capacity define removed
(`USB_REPORT_METADATA_CONST` kept) built both targets; normalized artifacts
`.build/snowfox-10-2-noopt-check-1797809961` pass the metadata checker at
expected 64 B capacity, with 76-byte report/scratch objects and `.data`/`.bss`
sizes matching pre-change (524/2,680 default, 892/2,808 VIA); valid behavior
is unchanged and only the guard code adds +64/+96 `.text` bytes. The temporary
board copy was removed.

Flags vs `budget.json` (v0.9.8 baseline): post flash-shrink −36/−44 B,
RAM-margin-growth +512/+576 B and reference hashes differ on both targets
(6 flags, all expected). Incremental vs Phase 10.1 pre: flash −64 B both,
RAM margin +192/+224 B, hashes changed; no budget edit. Baseline updates wait
for owner hardware verification.

Stack evidence: separate before/after `-fstack-usage` builds
(`.build/snowfox-10-2-pre-stack-1797808906`,
`.build/snowfox-10-2-post-stack-1797809865`) both reproduce production SHA-256
(`diagnostic_bin_matches_production: True` per target); 145/154 `.su` files,
1,075/1,155 lines, 666/771 static frames in both phases. After normalizing
build-dir path strings, every frame size is identical except VIA
`usb_get_report_cb` 24→16 B (smaller). Root chains (main 580/612 B,
keyboard_task 540/596 B, housekeeping_task_kb 564 B, rgb_matrix_task 492 B,
lighting_flush 452 B, Vector98 184 B) and reservations (1,024 + 2,048 B) are
unchanged. These are static estimates, not measured high-water marks.

Limits: offline simulation only; no enumeration, boot protocol, rollover,
media/System keys, VIA round trips, suspend/resume or reconnect has been
physically observed. See the owner checklist in
`../qwen-prompts/results/10.2-usb-report-capacity.md`; the shared opt-in is
revisited at Phase 17.1 and before upstream synchronization.

## VIA menu polish and read-only version fallback (Phase 16)

The VIA definition groups everyday controls apart from Bluetooth actions and
uses consistent Mac, Windows, Bluetooth slot and minute labels. Control IDs,
channel 0 values, remap positions, custom keycode order and defaults are
unchanged; the Fn Layout group keeps its firmware gate (`>= 2`) and the
"(replaces Fn edits)" warning.

The firmware release is exposed from the existing USB device descriptor:
`keyboard.json` `usb.device_version` -> generated `DEVICE_VER` ->
`DeviceDescriptor.ReleaseNumber`. For v0.9.8 that is `0x0098`, which decodes to
`0.9.8`. The native VIA UI has no verified read-only dynamic release field
offline (no VIA client, reader or V3 schema is available, and
`VIA_FIRMWARE_VERSION=2` is the control-gating counter, not the release), so no
new custom control or protocol was added. Use the read-only local fallback:

```sh
python3 tools/snowfox/firmware_version.py
python3 tools/snowfox/firmware_version.py \
    --build-dir .build/snowfox-check \
    --elf .build/snowfox-check/kemove_snowfox_v1_5_default.elf \
    --elf .build/snowfox-check/kemove_snowfox_v1_5_via.elf
```

It resolves `0.9.8` (`0x0098`) from existing source metadata and cross-checks
generated `info_config.h` and built ELF descriptors; mismatches or invalid BCD
values fail with a nonzero exit status. Tests in `tests/test_firmware_version.py`
cover a second version (`1.2.3` <-> `0x0123`), mismatch failure, the CLI and
the absence of a hard-coded version or fake version control in the definition.

## Check on the real keyboard after every flash

```sh
python3 tools/snowfox/board_check.py
```

A firmware change is not done until this passes. The fake tests only know the
hardware behaviour already written into them.

When the board does something the tests did not expect, record it first and add
it to the board model in `test_handoff_replay.c`, so the test fails before the
fix. The `board_unplug_*` scenarios model what an unplug looks like here.

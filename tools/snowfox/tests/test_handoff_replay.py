# SPDX-License-Identifier: GPL-2.0-or-later
"""Fixture and execution checks for the Phase 06 native handoff replay harness.

Reads repository sources only; also compiles and runs the native harness with
the host compiler when available. No build directory or device is required.

Run from the repository root:
    python3 -m unittest discover -s tools/snowfox/tests -v
"""

import json
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parents[3]
TOOLS = REPO_ROOT / "tools/snowfox"
C_TEST = TOOLS / "test_handoff_replay.c"
SUPPORT = TOOLS / "test_handoff_replay.d"
FAKE_QUANTUM = SUPPORT / "quantum.h"
BOARD = REPO_ROOT / "keyboards/kemove/snowfox/v1_5"
RADIO_C = BOARD / "radio.c"
PROFILES_C = BOARD / "profiles.c"
MATRIX_C = BOARD / "matrix.c"
REPORT_C = REPO_ROOT / "tmk_core/protocol/report.c"
KEYBOARD_JSON = BOARD / "keyboard.json"
RULES_MK = BOARD / "rules.mk"

EXPECTED_RADIO_CONSTANTS = {
    "STARTUP_MS": 12,
    "RATE_CHANGE_MS": 45,
    "RADIO_SETTLE_MS": 1800,
    "SLOT_SETTLE_MS": 650,
    "DISCONNECT_RETRY_MS": 900,
    "DISCONNECT_TIMEOUT_MS": 2500,
    "PAIR_HOLD_MS": 3000,
    "LINK_TIMEOUT_MS": 12000,
    "PAIR_TIMEOUT_MS": 60000,
    "RETRY_MIN_MS": 3000,
    "RETRY_MAX_MS": 48000,
    "FEEDBACK_MS": 1600,
    "RELEASE_REPEAT_MS": 24,
    "REPORT_QUEUE_SIZE": 8,
    "RX_LIMIT_PER_SCAN": 32,
}


def parse_int_define(text, name):
    match = re.search(rf"#\s*define\s+{name}\s+(\d+)", text)
    if not match:
        raise AssertionError(f"missing #define {name}")
    return int(match.group(1))


def pin_list(text, macro):
    match = re.search(rf"#\s*define\s+{macro}\s+\{{([^}}]*)\}}", text)
    if not match:
        raise AssertionError(f"missing {macro}")
    return [token.strip() for token in match.group(1).split(",") if token.strip()]


def radio_constants():
    text = RADIO_C.read_text()
    start = text.index("enum {")
    end = text.index("};", start)
    block = text[start:end]
    values = {}
    for name, value in re.findall(r"\b([A-Z][A-Z0-9_]+)\s*=\s*(\d+)", block):
        values[name] = int(value)
    return values


class HandoffHarnessFixtureTests(unittest.TestCase):
    def test_harness_compiles_real_production_sources(self):
        text = C_TEST.read_text()
        for relative in (
            "../../keyboards/kemove/snowfox/v1_5/radio.c",
            "../../keyboards/kemove/snowfox/v1_5/profiles.c",
            "../../keyboards/kemove/snowfox/v1_5/matrix.c",
            "../../tmk_core/protocol/report.c",
        ):
            self.assertIn(f'#include "{relative}"', text)
        for path in (RADIO_C, PROFILES_C, MATRIX_C, REPORT_C):
            self.assertTrue(path.is_file(), path)

    def test_fake_matrix_pins_match_keyboard_json(self):
        data = json.loads(KEYBOARD_JSON.read_text())
        rows = data["matrix_pins"]["rows"]
        cols = data["matrix_pins"]["cols"]
        fake = FAKE_QUANTUM.read_text()
        self.assertEqual(pin_list(fake, "MATRIX_ROW_PINS"), rows)
        self.assertEqual(pin_list(fake, "MATRIX_COL_PINS"), cols)
        self.assertEqual(parse_int_define(fake, "MATRIX_ROWS"), len(rows))
        self.assertEqual(parse_int_define(fake, "MATRIX_COLS"), len(cols))
        self.assertEqual(len(rows), 8)
        self.assertEqual(len(cols), 9)
        # 9 columns require a 9-bit row mask (quantum/matrix.h uses uint16_t).
        self.assertRegex(fake, r"typedef\s+uint16_t\s+matrix_row_t\s*;")

    def test_uart_capacity_matches_serial_buffer_size(self):
        rules = RULES_MK.read_text()
        match = re.search(r"-DSERIAL_BUFFERS_SIZE=(\d+)", rules)
        self.assertIsNotNone(match)
        capacity = int(re.search(r"#define\s+H_UART_CAPACITY\s+(\d+)",
                                 C_TEST.read_text()).group(1))
        self.assertEqual(capacity, int(match.group(1)))

    def test_radio_constants_match_harness_timing_assumptions(self):
        constants = radio_constants()
        for name, expected in EXPECTED_RADIO_CONSTANTS.items():
            with self.subTest(name=name):
                self.assertEqual(constants.get(name), expected)
        text = RADIO_C.read_text()
        self.assertIn("static const uint8_t payload_size[] = {7, 6, 1};", text)
        self.assertIn("+KEYBOARD:", text)

    def test_report_buffer_fix_invariants_still_present(self):
        text = REPORT_C.read_text()
        del_body = text[text.index("void del_key_from_report"):text.index("void clear_keys_from_report")]
        self.assertIn("del_key_bit(nkro_report, key);", del_body)
        self.assertIn("del_key_byte(keyboard_report, key);", del_body)
        self.assertNotIn("return;", del_body)
        clear_body = text[text.index("void clear_keys_from_report"):]
        self.assertIn("memset(nkro_report->bits, 0, sizeof(nkro_report->bits));", clear_body)
        self.assertIn("memset(keyboard_report->keys, 0, sizeof(keyboard_report->keys));", clear_body)

    def test_scenarios_are_labelled_and_registered(self):
        text = C_TEST.read_text()
        table = re.search(r"static const h_scenario_t h_scenarios\[\] = \{(.*?)\n\};",
                          text, re.S)
        self.assertIsNotNone(table)
        entries = re.findall(
            r'\{"([a-z0-9_]+)",\s*(scenario_[a-z0-9_]+),\s*(true|false)\}',
            table.group(1))
        self.assertGreaterEqual(len(entries), 30)
        names = [name for name, _func, _expected in entries]
        self.assertEqual(len(names), len(set(names)))
        self.assertIn("doc_v086_slot_handoff_timing", names)
        self.assertIn("doc_v083_reconnect_retest", names)
        self.assertIn("doc_v078_v079_stale_report_release", names)
        self.assertIn("known_stale_slot_after_handoff", names)
        for name, func, expected in entries:
            self.assertTrue(expected == "true" or name.startswith("known_"),
                            f"unexpected known-failure entry {name}")
            start = text.index(f"static int {func}(void)")
            comment = text[:start].rstrip().splitlines()
            block = []
            for line in reversed(comment):
                if line.strip().startswith("//"):
                    block.append(line.strip())
                else:
                    break
            label = "\n".join(reversed(block))
            self.assertTrue(
                any(token in label for token in ("RECORDED", "SYNTHETIC", "KNOWN FAILURE")),
                f"{func} missing RECORDED/SYNTHETIC/KNOWN FAILURE label (found {label!r})")
        self.assertIn('{"known_stale_slot_after_handoff", scenario_known_stale_slot_after_handoff, true}',
                      table.group(1))

    def test_stale_slot_recovery_transition_present(self):
        # Phase 08: service_link() must auto-recover a stale confirmed-slot
        # mismatch (the former Phase 06 known failure) instead of wedging until a
        # user retry. Guard the responsible transition so a revert is caught even
        # without running the native harness.
        text = RADIO_C.read_text()
        service_link = text[text.index("static void service_link(void)"):text.index("void bluetooth_init(void)")]
        self.assertRegex(
            service_link,
            r"action == RADIO_NO_ACTION && selected_slot && current_slot != selected_slot &&\s*"
            r"link == LINK_CONNECTED && !addressing_slot && !user_paused && !handoff_failed")
        self.assertRegex(service_link, r"reset_reports\(\);\s*action = RADIO_CONNECT;\s*return;")


class HandoffHarnessExecutionTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.cc = shutil.which("cc")
        if cls.cc is None:
            raise unittest.SkipTest("host C compiler 'cc' not found")
        cls.work = tempfile.TemporaryDirectory(prefix="snowfox-handoff-")
        cls.binary = Path(cls.work.name) / "test_handoff_replay"
        cmd = [
            cls.cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
            f"-I{BOARD}", f"-I{REPO_ROOT}", f"-I{SUPPORT}",
            str(C_TEST), "-o", str(cls.binary),
        ]
        proc = subprocess.run(cmd, cwd=REPO_ROOT, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True)
        if proc.returncode != 0:
            raise AssertionError(f"compile failed:\n{proc.stdout}")

    @classmethod
    def tearDownClass(cls):
        cls.work.cleanup()

    def test_full_suite_passes_with_stale_slot_regression(self):
        proc = subprocess.run([str(self.binary)], cwd=REPO_ROOT,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                              text=True)
        self.assertEqual(proc.returncode, 0, proc.stdout)
        self.assertIn("handoff replay suite: PASS", proc.stdout)
        self.assertIn("PASS doc_v086_slot_handoff_timing", proc.stdout)
        # The former Phase 06 known failure is a passing Phase 08 regression.
        self.assertIn("PASS known_stale_slot_after_handoff", proc.stdout)
        self.assertNotIn("KNOWN-FAIL", proc.stdout)
        self.assertNotIn("UNEXPECTED-PASS", proc.stdout)
        self.assertNotIn("FAIL slot_reply", proc.stdout)
        self.assertNotIn("CHECK FAIL", proc.stdout)

    def test_recorded_trace_replays_alone(self):
        proc = subprocess.run([str(self.binary), "--run", "doc_v086_slot_handoff_timing"],
                              cwd=REPO_ROOT, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True)
        self.assertEqual(proc.returncode, 0, proc.stdout)
        self.assertIn("scenario doc_v086_slot_handoff_timing: PASS", proc.stdout)

    def test_stale_slot_regression_recovers_automatically(self):
        # Isolated run of the reduced Phase 08 regression: the stale +KEYBOARD:1
        # after a confirmed handoff must trigger an automatic release/disconnect/
        # reselect (no user retry). The scenario asserts exactly one AT+DISCONN,
        # a neutral release burst first, no AT+DISCOVER and no wrong-host text;
        # reverting the service_link recovery makes it fail (detectable).
        proc = subprocess.run([str(self.binary), "--run", "known_stale_slot_after_handoff"],
                              cwd=REPO_ROOT, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True)
        self.assertEqual(proc.returncode, 0, proc.stdout)
        self.assertIn("scenario known_stale_slot_after_handoff: PASS", proc.stdout)
        self.assertNotIn("CHECK FAIL", proc.stdout)


if __name__ == "__main__":
    unittest.main()

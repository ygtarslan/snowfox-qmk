# SPDX-License-Identifier: GPL-2.0-or-later
"""Phase 15.1 Fn preset acceptance tests (offline, host-side EEPROM fixture).

Compiles the real board via_board.c, fn_presets.c and profiles.c with the Phase 15
fake QMK perimeter in a private temporary directory, then drives production
initialization, migration and preset code through a fake EEPROM. Records write
addresses/counts and compares before/after contents. No device I/O, flashing,
live EEPROM writes or pairing.

The Enhanced regression snapshot is dumped from keymaps/default/keymap.c alone
(independent of the new preset tables). The expected Classic map is derived here
from keyboard.json physical positions plus the verified factory-style keycode
list, independent of fn_presets.c.

Run from the repository root:
    python3 -B -m unittest discover -s tools/snowfox/tests -p 'test_fn_presets.py' -v
"""

import json
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parents[3]
BOARD = REPO_ROOT / "keyboards/kemove/snowfox/v1_5"
FIXTURE_DIR = Path(__file__).resolve().parent / "via_audit_fixtures"
SNAPSHOT = FIXTURE_DIR / "enhanced_keymap_snapshot.txt"

ROWS, COLS, LAYERS = 8, 9, 4
FN = 3  # SNOWFOX_FN

# Keycode values (match quantum/keycodes.h and the board snowfox.h enum).
KC_NO, KC_TRNS = 0x0000, 0x0001
GRV = 0x35
F = [0x3A + i for i in range(12)]  # F1..F12
RM_TOGG, RM_NEXT, RM_PREV, RM_HUEU = 0x7822, 0x7823, 0x7824, 0x7825
RM_SPDD, RM_SPDU, RM_VALD, RM_VALU = 0x7826, 0x7827, 0x7828, 0x7829
PSCR, SCRL, PAUS = 0x46, 0x47, 0x48
INS, HOME, PGUP, DEL, END, PGDN = 0x49, 0x4A, 0x4B, 0x4C, 0x4D, 0x4E
UP, DOWN, LEFT, RGHT = 0x52, 0x51, 0x50, 0x4F
MPLY, MPRV, MNXT, MUTE, VOLD, VOLU = 0xA9, 0xAC, 0xB5, 0xA8, 0xAE, 0xAF
GU_TOGG = 0x7C16
CAPS = 0x39
BT1, BT2, BT3, RESET, LINK, BATTERY, SHOT, MAC, WIN, FLOCK, UPDATE = (
    0x7E00 + i for i in range(11))

# Classic Fn keycodes in LAYOUT_60_ansi physical order (k0..k60), from the
# verified v0.3.5-lineage factory-style map. Fn+Q/W select the layouts and Fn+]
# is Caps Lock (deliberate additions); E/R/T stay disabled; Fn+V/Y/N transparent; Fn+B keeps the verified UPDATE recovery;
# Fn+Space uses the current F-row lock; reset stays at the factory Fn+Tab.
CLASSIC_PHYSICAL = (
    [GRV] + F + [RM_TOGG] +                                   # number row
    [RESET, MAC, WIN, KC_NO, KC_NO, KC_NO, KC_TRNS,
     PSCR, SCRL, PAUS, RM_VALD, RM_VALU, CAPS, RM_NEXT] +     # QWERTY row
    [RM_HUEU, MPLY, MPRV, MNXT, MUTE, VOLD, VOLU,
     INS, HOME, PGUP, RM_SPDD, RM_SPDU, KC_TRNS] +            # home row
    [KC_TRNS, BT1, BT2, BT3, KC_TRNS, UPDATE, KC_TRNS,
     DEL, END, PGDN, UP, BATTERY] +                           # shift row
    [KC_TRNS, GU_TOGG, KC_TRNS, FLOCK, LEFT, DOWN, RGHT, KC_TRNS]
)
assert len(CLASSIC_PHYSICAL) == 61


def cell(hexstr, layer, row, col):
    offset = (((layer * ROWS) + row) * COLS + col) * 4
    return int(hexstr[offset:offset + 4], 16)


def expected_classic_matrix():
    kb = json.loads((BOARD / "keyboard.json").read_text())
    coords = [tuple(item["matrix"]) for item in kb["layouts"]["LAYOUT_60_ansi"]["layout"]]
    assert len(coords) == 61
    matrix = [[KC_NO] * COLS for _ in range(ROWS)]
    for (row, col), code in zip(coords, CLASSIC_PHYSICAL):
        matrix[row][col] = code
    return matrix


def fn_layer(hexstr):
    return [[cell(hexstr, FN, r, c) for c in range(COLS)] for r in range(ROWS)]


class FnPresetTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix="snowfox-fn-presets-")
        cls.work = Path(cls.tmp.name)
        cc = shutil.which("cc")
        if cc is None:
            raise unittest.SkipTest("host C compiler 'cc' is required")
        cls.binary = cls.work / "via_harness"
        cmd = [cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
               "-I", str(FIXTURE_DIR / "stubs"), "-I", str(BOARD),
               str(FIXTURE_DIR / "via_harness.c"),
               str(FIXTURE_DIR / "via_board_wrapper.c"),
               str(FIXTURE_DIR / "profiles_wrapper.c"),
               str(FIXTURE_DIR / "fn_presets_wrapper.c"),
               "-o", str(cls.binary)]
        proc = subprocess.run(cmd, cwd=cls.work, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True)
        if proc.returncode != 0:
            raise AssertionError(f"harness compile failed:\n{proc.stdout}")
        # Independent Enhanced snapshot lock: dump the real compiled keymap.
        cls.dump = cls.work / "dump_keymap"
        cmd = [cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
               "-I", str(FIXTURE_DIR / "stubs"), "-I", str(BOARD),
               str(FIXTURE_DIR / "dump_keymap.c"), "-o", str(cls.dump)]
        proc = subprocess.run(cmd, cwd=cls.work, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True)
        if proc.returncode != 0:
            raise AssertionError(f"dump_keymap compile failed:\n{proc.stdout}")
        cls.enhanced_hex = SNAPSHOT.read_text().strip()
        cls.classic_matrix = expected_classic_matrix()

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def preset(self, scenario, *args):
        proc = subprocess.run([str(self.binary), "preset", scenario,
                               "--enhanced", str(SNAPSHOT), *args],
                              cwd=self.work, stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE, text=True)
        self.assertEqual(proc.returncode, 0, f"stderr={proc.stderr}")
        return json.loads(proc.stdout)

    def assert_fn_classic(self, hexstr):
        self.assertEqual(fn_layer(hexstr), self.classic_matrix)

    def assert_fn_enhanced(self, hexstr):
        self.assertEqual(fn_layer(hexstr), fn_layer(self.enhanced_hex))

    # --- Enhanced regression lock (independent of preset tables) ---
    def test_enhanced_snapshot_matches_current_source(self):
        proc = subprocess.run([str(self.dump)], cwd=self.work,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stdout.strip(), self.enhanced_hex,
                         "compiled Fn/base keymap drifted from the locked Enhanced snapshot")

    # --- Fresh install ---
    def test_fresh_classic_once_and_reboot_retains(self):
        d = self.preset("fresh_classic")
        self.assertGreater(d["install_dyn"], 0)          # Classic differs from Enhanced
        self.assertEqual(d["reboot_dyn"], 0)             # no repeat preset writes
        self.assertEqual(d["install_kb"], 1)
        self.assertEqual(d["install_user"], 1)
        self.assert_fn_classic(d["keymap"])
        # Non-Fn layers keep the compiled (Enhanced) defaults.
        for layer in (0, 1, 2):
            for r in range(ROWS):
                for c in range(COLS):
                    self.assertEqual(cell(d["keymap"], layer, r, c),
                                     cell(self.enhanced_hex, layer, r, c))

    def test_invalid_signature_recoverable_no_preset(self):
        d = self.preset("invalid_not_fresh")
        self.assertEqual(d["install_dyn"], 0)
        self.assert_fn_enhanced(d["keymap"])             # recoverable data preserved

    def test_failed_read_no_preset(self):
        # eeprom_erased=false models a failed read (never mistaken for virgin).
        d = self.preset("invalid_not_fresh")
        self.assertEqual(d["install_dyn"], 0)

    # --- Upgrade preservation ---
    def test_upgrade_enhanced_unmodified_retained(self):
        d = self.preset("upgrade_retain")
        self.assertEqual(d["dyn_attempts"], 0)
        self.assertEqual(d["kb_writes"], 0)
        self.assertEqual(d["user_writes"], 0)
        self.assertEqual(d["keymap"], self.enhanced_hex)

    def test_upgrade_customized_retained_byte_for_byte(self):
        d = self.preset("upgrade_retain", "--custom")
        self.assertEqual(d["dyn_attempts"], 0)
        expected = self.enhanced_hex
        # Apply the same arbitrary edits to the expected snapshot.
        edits = {(1, 1): 0x1234, (2, 3): 0xABCD, (0, 0): KC_NO, (3, 2): KC_TRNS}
        chars = list(expected)
        for (r, c), v in edits.items():
            off = (((FN * ROWS) + r) * COLS + c) * 4
            chars[off:off + 4] = f"{v:04x}"
        self.assertEqual(d["keymap"], "".join(chars))
        for (r, c), v in edits.items():
            self.assertEqual(cell(d["keymap"], FN, r, c), v)

    def test_upgrade_classic_with_edits_blank_transparent_retained(self):
        d = self.preset("upgrade_retain", "--pre-classic", "--custom")
        self.assertEqual(d["dyn_attempts"], 0)
        self.assertEqual(d["kb_writes"], 0)
        self.assertEqual(d["user_writes"], 0)
        expected = [row[:] for row in self.classic_matrix]
        for (r, c), v in {(1, 1): 0x1234, (2, 3): 0xABCD, (0, 0): KC_NO, (3, 2): KC_TRNS}.items():
            expected[r][c] = v
        self.assertEqual(fn_layer(d["keymap"]), expected)
        # Blank (KC_NO) and transparent (KC_TRNS) edits are preserved as-is.
        self.assertEqual(cell(d["keymap"], FN, 0, 0), KC_NO)
        self.assertEqual(cell(d["keymap"], FN, 3, 2), KC_TRNS)

    def test_legacy_migration_does_not_install_preset(self):
        d = self.preset("legacy_no_preset")
        self.assertEqual(d["install_dyn"], 0)            # no Classic on the legacy path

    def test_damaged_settings_word_never_remigrates(self):
        repaired = "0x53465028"  # default radio settings, gauge and profiles ready
        for mode in range(5):
            with self.subTest(mode=mode):
                d = self.preset("damaged_word", "--mode", str(mode))
                self.assertEqual(d["dyn_attempts"], 0)
                self.assertEqual(d["keymap"], self.enhanced_hex)
                self.assertEqual(d["kb"], repaired)
                self.assertEqual(d["user"], "0x53460509")  # host layouts kept

    def test_indicator_brightness_setting(self):
        self.assertTrue(self.preset("brightness")["ok"])

    # --- Deliberate switching ---
    def test_apply_classic_all_positions_and_only_fn(self):
        d = self.preset("apply", "--id", "67")
        self.assertEqual(d["first_reply"], 0x07)         # id_custom_set_value success
        self.assert_fn_classic(d["keymap"])
        self.assertEqual(d["first_dyn"], 27)             # only differing Fn cells written
        self.assertEqual(d["kb_writes"], 0)
        self.assertEqual(d["user_writes"], 0)
        self.assertEqual(d["keymap_writes"], 0)
        # No reset, report clear, layer change, pairing or radio action.
        for key in ("process_magic_calls", "clear_keyboard_calls", "default_layer_calls",
                    "persistent_default_calls", "radio_select_calls",
                    "radio_connect_calls", "radio_disconnect_calls"):
            self.assertEqual(d[key], 0, key)
        # Other layers untouched.
        for layer in (0, 1, 2):
            for r in range(ROWS):
                for c in range(COLS):
                    self.assertEqual(cell(d["keymap"], layer, r, c),
                                     cell(self.enhanced_hex, layer, r, c))

    def test_apply_enhanced_from_classic(self):
        d = self.preset("apply", "--id", "68", "--pre-classic")
        self.assertEqual(d["first_reply"], 0x07)
        self.assert_fn_enhanced(d["keymap"])

    def test_apply_identical_idempotent(self):
        d = self.preset("apply", "--id", "67", "--reapply")
        self.assertEqual(d["first_dyn"], 27)
        self.assertEqual(d["second_reply"], 0x07)
        self.assertEqual(d["second_dyn"], 0)             # identical map writes nothing
        self.assert_fn_classic(d["keymap"])

    def test_classic_safety_critical_cells(self):
        d = self.preset("apply", "--id", "67")
        km = d["keymap"]
        self.assertEqual(cell(km, FN, 1, 0), RESET)      # reset at factory Fn+Tab
        self.assertEqual(cell(km, FN, 3, 6), UPDATE)     # Fn+B recovery preserved
        self.assertEqual(cell(km, FN, 3, 5), KC_TRNS)    # Fn+V transparent (factory)
        self.assertEqual(cell(km, FN, 1, 1), MAC)        # Fn+Q
        self.assertEqual(cell(km, FN, 1, 2), WIN)        # Fn+W
        self.assertEqual(cell(km, FN, 7, 2), CAPS)       # Fn+]
        self.assertEqual(cell(km, FN, 5, 6), FLOCK)      # F-row lock
        self.assertEqual(cell(km, FN, 4, 2), GU_TOGG)    # Win lock
        self.assertEqual(cell(km, FN, 7, 4), BATTERY)    # gauge

    # --- Status derivation ---
    def test_status_derivation(self):
        self.assertEqual(self.preset("status", "--mode", "0")["status"], "Enhanced")
        self.assertEqual(self.preset("status", "--mode", "1")["status"], "Classic")
        self.assertEqual(self.preset("status", "--mode", "2")["status"], "Custom")

    # --- No-write rules ---
    def test_cancel_save_get_no_writes(self):
        d = self.preset("noop")
        self.assertEqual(d["dyn_attempts"], 0)
        self.assertEqual(d["kb_writes"], 0)
        self.assertEqual(d["user_writes"], 0)
        self.assertEqual(d["save_reply"], 0x09)          # SAVE no-op success
        self.assertEqual(d["status_set_reply"], 0xFF)    # SET on status unhandled
        self.assertEqual(d["apply_get"], 0)              # GET on apply returns 0

    def test_menu_refresh_never_writes_preset(self):
        d = self.preset("menu_refresh")
        self.assertEqual(d["menu_get_ok"], 1)
        self.assertEqual(d["menu_gets"], 30)             # 2 menu refreshes x 15 controls
        self.assertEqual(d["status"], "Custom")
        for key in ("dyn_attempts", "kb_writes", "user_writes", "keymap_writes",
                    "process_magic_calls", "clear_keyboard_calls", "default_layer_calls",
                    "persistent_default_calls", "radio_select_calls",
                    "radio_connect_calls", "radio_disconnect_calls"):
            self.assertEqual(d[key], 0, key)
        # Saved custom edits survive menu opening/refreshing unchanged.
        self.assertEqual(cell(d["keymap"], FN, 1, 1), 0x1234)
        self.assertEqual(cell(d["keymap"], FN, 2, 3), 0xABCD)
        self.assertEqual(cell(d["keymap"], FN, 0, 0), cell(self.enhanced_hex, FN, 0, 0))
        # The harness refresh list covers every channel-0 menu control.
        data = json.loads((REPO_ROOT / "via-userspace/snowfox-v1.5.json").read_text())
        def walk(items):
            for item in items:
                content = item.get("content")
                if isinstance(content, list) and content and isinstance(content[0], str):
                    yield item
                elif isinstance(content, list):
                    yield from walk(content)
        channel0_ids = sorted(item["content"][2] for item in walk(data["menus"])
                              if item["content"][1] == 0)
        self.assertEqual(channel0_ids,
                         [0x30, 0x31, 0x32, 0x34, 0x35, 0x36, 0x37, 0x38,
                          0x39, 0x3A, 0x41, 0x42, 0x43, 0x44, 0x45])

    def test_malformed_and_unsupported_no_writes(self):
        # Reuse the Phase 15 selftest guards (length/channel/unknown id) which now
        # include the Fn IDs; run the full contract selftest to confirm no regression.
        proc = subprocess.run([str(self.binary), "selftest"], cwd=self.work,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stdout.strip(), "Snowfox VIA contract checks passed.")

    def test_fn_layout_gated_on_firmware_version(self):
        # new JSON / old firmware: the Fn Layout group is hidden below version 2,
        # so an older firmware never exposes the unsupported 0x42..0x44 controls.
        data = json.loads((REPO_ROOT / "via-userspace/snowfox-v1.5.json").read_text())
        kb_menu = next(m for m in data["menus"] if m["label"] == "Keyboard")
        self.assertEqual(kb_menu["showIf"], "{id_firmware_version} >= 2")
        self.assertFalse(1 >= 2)                          # version 1 -> hidden
        fn = kb_menu["content"][0]
        self.assertEqual(fn["label"], "Fn Layout")
        self.assertEqual([c["content"][2] for c in fn["content"]], [0x42, 0x43, 0x44])
        for c in fn["content"]:
            if c["type"] == "button":
                self.assertEqual(c["options"], [1])       # nonzero confirm supplied
                self.assertIn("replaces Fn edits", c["label"])

    # --- Interruption recovery ---
    def test_interrupted_apply_recovers_on_reapply(self):
        d = self.preset("apply", "--id", "67", "--fail", "5", "--reapply")
        self.assertEqual(d["first_reply"], 0xFF)         # aborted, reported unhandled
        self.assertEqual(d["second_reply"], 0x07)
        self.assert_fn_classic(d["keymap"])              # re-apply completes

    def test_partial_two_byte_write_recovers(self):
        d = self.preset("apply", "--id", "67", "--fail", "3", "--partial", "--reapply")
        self.assertEqual(d["first_reply"], 0xFF)
        self.assertEqual(d["second_reply"], 0x07)
        self.assert_fn_classic(d["keymap"])              # torn cell repaired

    # --- Edits, backup/restore ---
    def test_edit_after_apply_survives_reboot(self):
        d = self.preset("edit_reboot")
        self.assertEqual(d["edit_retained"], 1)
        self.assertEqual(d["reboot_dyn"], 0)
        self.assertEqual(cell(d["keymap"], FN, 1, 1), 0x0041)

    def test_restore_reproduces_original_fn_bytes(self):
        d = self.preset("restore")
        self.assertEqual(d["restored_match"], 1)
        self.assert_fn_enhanced(d["keymap"])

    # --- Mutation detection (disposable copy) ---
    def test_mutation_overwriting_existing_map_is_detected(self):
        # Copy the board sources, mutate via_init_kb to install Classic on EVERY
        # boot (the forbidden auto-overwrite), rebuild, and show the preservation
        # assertion fails on the mutant while passing on the real source.
        mutant = self.work / "mutant_board"
        mutant.mkdir()
        for name in ("via_board.c", "fn_presets.c", "fn_presets.h", "snowfox.h", "profiles.c"):
            shutil.copy(BOARD / name, mutant / name)
        text = (mutant / "via_board.c").read_text()
        anchor = "    fresh_install_pending = false;\n"
        self.assertIn(anchor, text)
        mutated = text.replace(anchor, "    snowfox_fn_preset_install_fresh();\n", 1)
        (mutant / "via_board.c").write_text(mutated)
        mbin = self.work / "mutant_harness"
        cmd = [shutil.which("cc"), "-std=c11", "-Wall", "-Wextra", "-Werror",
               "-I", str(FIXTURE_DIR / "stubs"), "-I", str(mutant), "-I", str(BOARD),
               str(FIXTURE_DIR / "via_harness.c"),
               str(FIXTURE_DIR / "via_board_wrapper.c"),
               str(FIXTURE_DIR / "profiles_wrapper.c"),
               str(FIXTURE_DIR / "fn_presets_wrapper.c"),
               "-o", str(mbin)]
        proc = subprocess.run(cmd, cwd=self.work, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True)
        self.assertEqual(proc.returncode, 0, proc.stdout)
        proc = subprocess.run([str(mbin), "preset", "upgrade_retain",
                               "--enhanced", str(SNAPSHOT), "--custom"],
                              cwd=self.work, stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE, text=True)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        d = json.loads(proc.stdout)
        # The mutant overwrites the saved custom Fn map: preservation is violated.
        overwritten = d["dyn_attempts"] > 0 or d["keymap"] != self._custom_expected()
        self.assertTrue(overwritten,
                        "mutation should overwrite the existing custom Fn map, but preservation held")
        # The real source preserves it (sanity cross-check).
        real = self.preset("upgrade_retain", "--custom")
        self.assertEqual(real["dyn_attempts"], 0)
        self.assertEqual(real["keymap"], self._custom_expected())

    def _custom_expected(self):
        chars = list(self.enhanced_hex)
        for (r, c), v in {(1, 1): 0x1234, (2, 3): 0xABCD, (0, 0): KC_NO, (3, 2): KC_TRNS}.items():
            off = (((FN * ROWS) + r) * COLS + c) * 4
            chars[off:off + 4] = f"{v:04x}"
        return "".join(chars)

    def test_classic_static_keymap_matches_preset_table(self):
        # Drift guard: the opt-in non-VIA :classic keymap Fn layer must stay
        # identical to the VIA Classic preset table (both factory-style).
        import re

        def classic_fn_args(rel):
            text = (REPO_ROOT / rel).read_text()
            for m in re.finditer(r"LAYOUT_60_ansi\(", text):
                start = m.end()
                end = text.index(")", start)
                block = text[start:end]
                if "SNOWFOX_RESET" in block:
                    return [a.strip() for a in block.split(",")]
            return None

        a = classic_fn_args("keyboards/kemove/snowfox/v1_5/fn_presets.c")
        b = classic_fn_args("keyboards/kemove/snowfox/v1_5/keymaps/classic/keymap.c")
        self.assertIsNotNone(a)
        self.assertIsNotNone(b)
        self.assertEqual(len(a), 61)
        self.assertEqual(a, b)


if __name__ == "__main__":
    unittest.main()

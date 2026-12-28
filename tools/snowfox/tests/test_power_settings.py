# SPDX-License-Identifier: GPL-2.0-or-later
"""Phase 17 power-settings exposure guards (offline, read-only).

Low-charge dimming stays compile-time only (default off) while the Phase 15.1
preservation acceptance and the VIA client/schema gates are open. These
fixtures lock that decision against drift: no persistent bit is allocated, no
VIA control is added, the Power menu keeps only the existing idle timeout, and
the rollback hazard that blocks a keyboard-word allocation is demonstrated
from the real masks. They also pin the unchanged backup surface so the Phase
15 backup-coverage analysis still applies byte for byte.
"""

import json
from pathlib import Path
import re
import unittest

REPO_ROOT = Path(__file__).resolve().parents[3]
BOARD = REPO_ROOT / "keyboards/kemove/snowfox/v1_5"
SNOWFOX_H = BOARD / "snowfox.h"
CONFIG_H = BOARD / "config.h"
RULES_MK = BOARD / "rules.mk"
VIA_BOARD = BOARD / "via_board.c"
VIA_JSON = REPO_ROOT / "via-userspace/snowfox-v1.5.json"
C_TEST = REPO_ROOT / "tools/snowfox/test_battery_dimming.c"

# The 18 controls audited in Phases 15/15.1/16. Phase 17 adds none.
KNOWN_CONTENT_IDS = {
    "id_qmk_rgb_matrix_brightness", "id_qmk_rgb_matrix_effect",
    "id_qmk_rgb_matrix_effect_speed", "id_qmk_rgb_matrix_color",
    "snowfox_rgb_idle_timeout", "snowfox_usb_rollover",
    "snowfox_radio_status", "snowfox_radio_slot", "snowfox_radio_pair",
    "snowfox_radio_connect", "snowfox_radio_disconnect",
    "snowfox_usb_profile", "snowfox_bt1_profile", "snowfox_bt2_profile",
    "snowfox_bt3_profile", "snowfox_fn_layout_status",
    "snowfox_fn_apply_classic", "snowfox_fn_apply_enhanced",
    "snowfox_indicator_brightness",
}
# Channel-0 value IDs handled by via_board.c (0x36 covers hosts 0..3).
KNOWN_VALUE_IDS = {0x30, 0x31, 0x32, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39,
                   0x3A, 0x41, 0x42, 0x43, 0x44, 0x45}
# Persistent board settings covered by the Phase 15 backup analysis
# (v0.9.5 snapshot IDs plus keymap/macros/layout/RGB).
PERSISTENT_BOARD_IDS = {0x31, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x41, 0x45}
KEYMAP_ONLY_IDS = {0x42, 0x43, 0x44}


def parse_hex_define(text, name):
    match = re.search(rf"#\s*define\s+{re.escape(name)}\s+(0x[0-9a-fA-F]+)u?\b", text)
    if not match:
        raise AssertionError(f"missing hex #define {name}")
    return int(match.group(1), 16)


def walk_controls(items, path=()):
    for item in items:
        if not isinstance(item, dict):
            continue
        label = item.get("label", "")
        content = item.get("content")
        if isinstance(content, list) and content and isinstance(content[0], str):
            yield list(path), label, item
        elif isinstance(content, list):
            yield from walk_controls(content, path + (label,))


def parse_custom_value_ids(text):
    match = re.search(r"enum\s*\{(.*?)\};", re.sub(r"//[^\n]*", "", text), re.S)
    if not match:
        raise AssertionError("missing via_board custom value enum")
    ids = set()
    for line in match.group(1).splitlines():
        line = line.strip().rstrip(",")
        if "=" not in line:
            continue
        name, expr = [part.strip() for part in line.split("=", 1)]
        value = int(expr, 0)
        if name == "HOST_PROFILE_USB":
            ids.update(range(value, value + 4))
        else:
            ids.add(value)
    return ids


class CompileTimeOnlyStorageTests(unittest.TestCase):
    def test_dimming_has_no_persistent_bit_or_via_control(self):
        snowfox_h = SNOWFOX_H.read_text()
        # No dimming bit/mask is defined in the settings header, and the
        # keyboard-word allocation expression is exactly the Phase 15 one.
        self.assertNotRegex(snowfox_h, r"(?i)#\s*define\s+\w*DIM")
        self.assertIn(
            "#define SNOWFOX_SETTINGS_BITS (SNOWFOX_RADIO_SELECTION_BITS | "
            "SNOWFOX_GAUGE_MIGRATION_BITS | SNOWFOX_PROFILE_READY | SNOWFOX_RGB_IDLE_BITS)",
            snowfox_h)
        self.assertEqual(parse_custom_value_ids(VIA_BOARD.read_text()), KNOWN_VALUE_IDS)
        data = json.loads(VIA_JSON.read_text())
        found = {content[0] for _, _, item in walk_controls(data["menus"])
                 for content in [item["content"]]}
        self.assertEqual(found, KNOWN_CONTENT_IDS)
        # Dimming remains a header-only compile option, not a new source.
        self.assertNotIn("battery_dimming.c", RULES_MK.read_text())

    def test_keyboard_word_bit9_would_break_rollback(self):
        text = SNOWFOX_H.read_text()
        signature = parse_hex_define(text, "SNOWFOX_RADIO_SETTINGS")
        selection = parse_hex_define(text, "SNOWFOX_RADIO_SELECTION_BITS")
        gauge_ready = parse_hex_define(text, "SNOWFOX_GAUGE_READY")
        gauge_pending = parse_hex_define(text, "SNOWFOX_GAUGE_PENDING")
        profile_ready = parse_hex_define(text, "SNOWFOX_PROFILE_READY")
        idle_shift = int(re.search(r"#\s*define\s+SNOWFOX_RGB_IDLE_SHIFT\s+(\d+)", text).group(1))
        idle_expr = re.search(
            r"#\s*define\s+SNOWFOX_RGB_IDLE_BITS\s+\(0x([0-9a-fA-F]+)u\s*<<\s*SNOWFOX_RGB_IDLE_SHIFT\)", text)
        if not idle_expr:
            raise AssertionError("SNOWFOX_RGB_IDLE_BITS expression changed")
        idle_bits = int(idle_expr.group(1), 16) << idle_shift
        allocated = selection | gauge_ready | gauge_pending | profile_ready | idle_bits
        self.assertEqual(signature, 0x53465000)
        self.assertEqual(allocated, 0x01FF)
        self.assertEqual(idle_bits, 0x07 << idle_shift)

        def old_firmware_valid(word):
            # The pre-17 validity check baked into every shipped image.
            return (word & ~0x01FF) == 0x53465000

        healthy = signature | 1 | gauge_ready | profile_ready | (3 << idle_shift)
        self.assertTrue(old_firmware_valid(healthy))
        # Allocating KB bit 9 for a dimming toggle would make every saved
        # word with the toggle on fail the old check: a downgrade would enter
        # migrate_legacy_settings and rewrite settings/Fn defaults. Bits
        # 9..11 must therefore stay zero while old images remain in the field.
        self.assertFalse(old_firmware_valid(healthy | 0x200))
        self.assertEqual(allocated & 0x0E00, 0)

    def test_user_word_reserved_bits_stay_unallocated(self):
        text = SNOWFOX_H.read_text()
        self.assertEqual(parse_hex_define(text, "SNOWFOX_VIA_SETTINGS"), 0x53460000)
        self.assertEqual(parse_hex_define(text, "SNOWFOX_HOST_PROFILES_BITS"), 0xFF)
        self.assertIn("(settings & 0xffff0000u) == SNOWFOX_VIA_SETTINGS", text)
        # Bit 11 is the indicator brightness choice. Bits 12..15 stay reserved
        # (preserved by writers); a new mask needs a signature decision.
        self.assertIn("#    define SNOWFOX_CUE_MATCH_BIT (1u << 11)", text)
        defines = set(re.findall(r"#\s*define\s+(SNOWFOX_\w+)", text))
        self.assertEqual(defines, {
            "SNOWFOX_RADIO_SETTINGS", "SNOWFOX_RADIO_SELECTION_BITS",
            "SNOWFOX_GAUGE_READY", "SNOWFOX_GAUGE_PENDING",
            "SNOWFOX_GAUGE_MIGRATION_BITS", "SNOWFOX_PROFILE_READY",
            "SNOWFOX_RGB_IDLE_SHIFT", "SNOWFOX_RGB_IDLE_BITS",
            "SNOWFOX_SETTINGS_BITS", "SNOWFOX_VIA_SETTINGS",
            "SNOWFOX_HOST_PROFILES_BITS", "SNOWFOX_LABEL_MIGRATION_SHIFT",
            "SNOWFOX_LABEL_MIGRATION_BITS", "SNOWFOX_HOST_PROFILE_COUNT",
            "SNOWFOX_CUE_MATCH_BIT", "SNOWFOX_FACTORY_RESET_HOLD_MS", "SNOWFOX_UPDATE_HOLD_MS", "SNOWFOX_PAIR_HOLD_MS",
        })


class PowerMenuContractTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.data = json.loads(VIA_JSON.read_text())
        cls.controls = list(walk_controls(cls.data["menus"]))

    def test_power_menu_keeps_only_idle_timeout(self):
        battery = [(path, label, item) for path, label, item in self.controls
                   if path[:2] == ["Power", "Battery"]]
        self.assertEqual(len(battery), 1)
        path, label, item = battery[0]
        self.assertEqual(label, "Backlight idle timeout")
        self.assertEqual(item["content"], ["snowfox_rgb_idle_timeout", 0, 65])
        self.assertEqual(item["type"], "dropdown")
        self.assertEqual(item["options"], [["Off", 1], ["1 minute", 2],
                                           ["3 minutes", 0], ["5 minutes", 3],
                                           ["10 minutes", 4]])

    def test_no_dimming_sleep_percentage_or_cutoff_control(self):
        banned = re.compile(r"dim|sleep|cutoff|percent|charge", re.I)
        for path, label, item in self.controls:
            with self.subTest(control=label):
                self.assertIsNone(banned.search(label))
                self.assertIsNone(banned.search(item["content"][0]))
        # Custom keycodes expose the gauge only, never a charge percentage.
        for entry in self.data["customKeycodes"]:
            self.assertIsNone(banned.search(entry["name"]))

    def test_version_and_signature_unchanged_for_rollback(self):
        text = CONFIG_H.read_text()
        self.assertEqual(parse_hex_define(text, "VIA_EEPROM_SIGNATURE"), 0x534601)
        version = re.search(r"#\s*define\s+VIA_FIRMWARE_VERSION\s+(\d+)u?", text)
        self.assertEqual(int(version.group(1)), 3)
        # Gate 3 hides Indicator brightness on older firmware; the signature
        # is unchanged, so rollback keeps keymaps and settings.
        self.assertEqual(parse_custom_value_ids(VIA_BOARD.read_text()) - KNOWN_VALUE_IDS, set())

    def test_backup_surface_unchanged(self):
        channel0 = {item["content"][2]: item for _, _, item in self.controls
                    if item["content"][1] == 0}
        self.assertEqual(set(channel0), KNOWN_VALUE_IDS)
        persistent = {vid for vid in channel0 if vid in PERSISTENT_BOARD_IDS}
        self.assertEqual(persistent, PERSISTENT_BOARD_IDS)
        # Fn Layout status/apply persist only through the dynamic keymap,
        # which VIA keymap export already covers; radio bonds live in the
        # radio module. Dimming adds no stored state, so the Phase 15
        # backup coverage (keymap/macros/layout/RGB/board IDs) is unchanged.
        for vid in KEYMAP_ONLY_IDS:
            self.assertIn(channel0[vid]["type"], ("label", "button"))
        self.assertNotIn("snowfox_low_battery_dimming",
                         {item["content"][0] for _, _, item in self.controls})


class EnabledPathCoverageTests(unittest.TestCase):
    def test_idle_blanking_wake_scenario_registered(self):
        text = C_TEST.read_text()
        self.assertIn("static void scenario_idle_blanking_qualification_and_wake(void)", text)
        self.assertIsNotNone(re.search(
            r"int main\(void\).*scenario_idle_blanking_qualification_and_wake\(\);", text, re.S))
        # The scenario must keep the production flush-suppression model and
        # the first-frame/rebound assertions that detect the Phase 13 gap.
        self.assertIn("auto_render = false;", text)
        self.assertIn("assert(dim_target == UINT8_MAX);", text)
        self.assertIn("scenario_feedback_loop_high_load();", text)


if __name__ == "__main__":
    unittest.main()

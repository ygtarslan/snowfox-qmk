# SPDX-License-Identifier: GPL-2.0-or-later
"""Focused Phase 15 VIA contract audit tests.

Static checks read the real definition, keymap, board firmware and QMK VIA
sources. The native harness compiles the real board via_board.c and profiles.c
with minimised fake QMK headers under via_audit_fixtures/stubs in a private
temporary directory, then exercises request guards, EEPROM words, controls and
migration fixtures. No device I/O, flashing, EEPROM writes or builds.

Run from the repository root:
    python3 -B -m unittest discover -s tools/snowfox/tests -p 'test_via_audit.py' -v
"""

import copy
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

TOOLS = Path(__file__).resolve().parents[1]
REPO_ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(TOOLS))
import via_audit  # noqa: E402

FIXTURE_DIR = Path(__file__).resolve().parent / "via_audit_fixtures"
FIXTURES = json.loads((FIXTURE_DIR / "fixtures.json").read_text())
BOARD = REPO_ROOT / "keyboards/kemove/snowfox/v1_5"


def fixture_cell(keymap_hex, layer, row, col):
    offset = (((layer * 8) + row) * 9 + col) * 4
    return int(keymap_hex[offset:offset + 4], 16)


class StaticContractTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.result = via_audit.audit(REPO_ROOT)
        cls.via_data = json.loads((REPO_ROOT / via_audit.VIA_JSON).read_text())
        cls.kb = json.loads((REPO_ROOT / via_audit.KEYBOARD_JSON).read_text())

    def test_audit_passes_and_records_hashes(self):
        self.assertEqual(self.result["status"], "PASS", self.result["failures"])
        self.assertEqual(self.result["failures"], [])
        hashes = self.result["hashes"]
        for key in (
            "via-userspace/snowfox-v1.5.json",
            "via-userspace/keyboards/kemove/snowfox/v1_5/keymaps/via/keymap.c",
            "keyboards/kemove/snowfox/v1_5/keyboard.json",
            "keyboards/kemove/snowfox/v1_5/via_board.c",
            "keyboards/kemove/snowfox/v1_5/snowfox.h",
            "keyboards/kemove/snowfox/v1_5/profiles.c",
            "keyboards/kemove/snowfox/v1_5/indicators.c",
            "keyboards/kemove/snowfox/v1_5/radio.c",
            "keyboards/kemove/snowfox/v1_5/eeprom.c",
            "keyboards/kemove/snowfox/v1_5/config.h",
            "quantum/via.c",
            "quantum/via.h",
            "tools/snowfox/firmware_version.py",
            "via/kemove_dk61_snowfox_v1_5_1ea7_9005.json",
        ):
            with self.subTest(key=key):
                self.assertIn(key, hashes)
                self.assertRegex(hashes[key], r"^[0-9a-f]{64}$")

    def test_matrix_is_61_unique_equal_positions(self):
        matrix = self.result["matrix"]
        self.assertEqual(matrix["count"], 61)
        self.assertEqual(matrix["unique"], 61)
        self.assertTrue(matrix["equal_order"])
        self.assertTrue(matrix["equal_rgb_set"])
        self.assertEqual((matrix["rows"], matrix["cols"]), (8, 9))
        self.assertEqual(matrix["failures"], [])
        kb_coords = [tuple(item["matrix"]) for item in self.kb["layouts"]["LAYOUT_60_ansi"]["layout"]]
        via_coords = matrix["coordinates"]
        self.assertEqual(len(via_coords), 61)
        self.assertEqual(len(set(map(tuple, via_coords))), 61)
        self.assertEqual([tuple(c) for c in via_coords], kb_coords)
        self.assertEqual(len(set(kb_coords)), 61)
        # Negative control: duplicate and missing matrix positions fail.
        bad_data = copy.deepcopy(self.via_data)
        keymap = bad_data["layouts"]["keymap"]
        first = next(cell for cell in keymap[0] if isinstance(cell, str))
        keymap[0] = [first if cell == first else cell for cell in keymap[0]]
        keymap[0][0] = "0,0"
        keymap[0][1] = "0,0"
        self.assertTrue(via_audit.audit_matrix(REPO_ROOT, bad_data, [], self.kb)["failures"])

    def test_custom_keycode_order_and_numeric_values(self):
        mapping = self.result["keycodes"]["mapping"]
        self.assertEqual(len(mapping), 11)
        self.assertEqual(self.result["keycodes"]["failures"], [])
        for index, row in enumerate(mapping):
            self.assertEqual(row["index"], index)
            self.assertEqual(row["value"], 0x7E00 + index)
            self.assertEqual(row["hex"], f"0x{0x7E00 + index:04X}")
            self.assertEqual(FIXTURES["custom_codes"][row["enum"]], row["value"])
        self.assertEqual([row["enum"] for row in mapping], [
            "SNOWFOX_BT_1", "SNOWFOX_BT_2", "SNOWFOX_BT_3", "SNOWFOX_RESET",
            "SNOWFOX_BT_LINK", "SNOWFOX_BATTERY", "SNOWFOX_SCREENSHOT",
            "SNOWFOX_PROFILE_MAC", "SNOWFOX_PROFILE_WINDOWS", "SNOWFOX_F_ROW_LOCK",
            "SNOWFOX_UPDATE",
        ])
        # Negative control: swapping two JSON custom keycodes is detected.
        bad = copy.deepcopy(self.via_data)
        bad["customKeycodes"][3], bad["customKeycodes"][4] = (
            bad["customKeycodes"][4], bad["customKeycodes"][3])
        failures = via_audit.audit_keycodes(REPO_ROOT, bad)["failures"]
        self.assertTrue(any("customKeycodes[3]" in item or "customKeycodes[4]" in item
                            for item in failures), failures)
        # Negative control: inserting an extra keycode fails.
        bad["customKeycodes"].append({"name": "Extra", "title": "x", "shortName": "X"})
        self.assertTrue(via_audit.audit_keycodes(REPO_ROOT, bad)["failures"])

    def test_control_bindings_and_contract(self):
        controls = self.result["controls"]
        self.assertEqual(len(controls), 19)
        by_id = {row["content"]: row for row in controls}
        self.assertEqual(set(by_id), set(via_audit.CONTROL_META))
        for content_id, row in by_id.items():
            meta = via_audit.CONTROL_META[content_id]
            self.assertEqual((row["channel"], row["value_id"]), (meta["channel"], meta["value_id"]))
            self.assertEqual(row["type"], meta["type"])
            self.assertTrue(row["semantics"])
            self.assertTrue(row["persistence"])
        # Pairing/disconnect identification.
        self.assertTrue(by_id["snowfox_radio_pair"]["triggers_pairing"])
        self.assertTrue(by_id["snowfox_radio_pair"]["triggers_disconnect"])
        self.assertTrue(by_id["snowfox_radio_disconnect"]["triggers_disconnect"])
        self.assertFalse(by_id["snowfox_radio_disconnect"]["triggers_pairing"])
        self.assertTrue(by_id["snowfox_radio_slot"]["triggers_disconnect"])
        self.assertTrue(by_id["snowfox_radio_connect"]["triggers_disconnect"])
        for content_id in ("snowfox_rgb_idle_timeout", "snowfox_usb_rollover",
                           "snowfox_radio_status", "snowfox_usb_profile",
                           "snowfox_bt1_profile", "snowfox_bt2_profile", "snowfox_bt3_profile",
                           "id_qmk_rgb_matrix_brightness", "id_qmk_rgb_matrix_effect",
                           "id_qmk_rgb_matrix_effect_speed", "id_qmk_rgb_matrix_color"):
            self.assertFalse(by_id[content_id]["triggers_pairing"])
            self.assertFalse(by_id[content_id]["triggers_disconnect"])
        # Visible labels and options/defaults.
        self.assertEqual(by_id["snowfox_rgb_idle_timeout"]["label"], "Backlight idle timeout")
        self.assertEqual(by_id["snowfox_rgb_idle_timeout"]["menu"], "Power > Battery")
        self.assertEqual(by_id["snowfox_rgb_idle_timeout"]["options"],
                         [["Off", 1], ["1 minute", 2], ["3 minutes", 0],
                          ["5 minutes", 3], ["10 minutes", 4]])
        self.assertIn("3 minutes", by_id["snowfox_rgb_idle_timeout"]["default"])
        self.assertEqual(by_id["snowfox_usb_rollover"]["label"], "Key rollover")
        self.assertEqual(by_id["snowfox_usb_rollover"]["menu"], "Connections > USB")
        self.assertEqual(by_id["snowfox_usb_rollover"]["showIf"], "{id_firmware_version} >= 1")
        self.assertEqual(by_id["snowfox_radio_status"]["type"], "label")
        self.assertEqual([row["value_id"] for row in controls
                          if row["content"].endswith("_profile")],
                         [0x36, 0x37, 0x38, 0x39])
        self.assertEqual(by_id["id_qmk_rgb_matrix_effect"]["options"][0], ["Off", 0])
        self.assertEqual(by_id["id_qmk_rgb_matrix_effect"]["options"][1], ["Solid Color", 1])
        self.assertEqual(len(by_id["id_qmk_rgb_matrix_effect"]["options"]), 18)
        self.assertEqual(self.result["firmware_custom_ids"],
                         ["0x30", "0x31", "0x32", "0x34", "0x35", "0x36", "0x37",
                          "0x38", "0x39", "0x3A", "0x41", "0x42", "0x43", "0x44", "0x45"])
        # Native menu paths stay clean and grouped by purpose.
        self.assertEqual(by_id["id_qmk_rgb_matrix_brightness"]["menu"],
                         "Lighting > Backlight")
        self.assertEqual(by_id["id_qmk_rgb_matrix_effect_speed"]["label"], "Effect speed")
        self.assertEqual(by_id["snowfox_radio_status"]["menu"],
                         "Connections > Bluetooth")
        self.assertEqual(by_id["snowfox_radio_slot"]["menu"],
                         "Connections > Bluetooth")
        self.assertEqual(by_id["snowfox_radio_slot"]["label"], "Bluetooth slot")
        self.assertEqual(by_id["snowfox_radio_slot"]["options"],
                         [["Bluetooth slot 1", 1], ["Bluetooth slot 2", 2],
                          ["Bluetooth slot 3", 3]])
        for content_id in ("snowfox_radio_pair", "snowfox_radio_connect",
                           "snowfox_radio_disconnect"):
            self.assertEqual(by_id[content_id]["menu"],
                             "Connections > Bluetooth actions")
            self.assertEqual(by_id[content_id]["options"], [1])
        self.assertEqual(by_id["snowfox_usb_profile"]["menu"],
                         "Connections > Mac / Windows layouts")
        self.assertEqual(by_id["snowfox_usb_profile"]["label"], "USB layout")
        self.assertEqual(by_id["snowfox_usb_profile"]["options"],
                         [["Remember USB layout", 0], ["Mac", 1], ["Windows", 2]])
        for index, content_id in enumerate(("snowfox_bt1_profile", "snowfox_bt2_profile",
                                            "snowfox_bt3_profile"), 1):
            self.assertEqual(by_id[content_id]["menu"],
                             "Connections > Mac / Windows layouts")
            self.assertEqual(by_id[content_id]["label"],
                             f"Bluetooth slot {index} layout")
            self.assertEqual(by_id[content_id]["options"],
                             [["Keep current layout", 0], ["Mac", 1], ["Windows", 2]])
        self.assertEqual(by_id["snowfox_fn_layout_status"]["menu"],
                         "Keyboard > Fn Layout")
        self.assertEqual(by_id["snowfox_fn_layout_status"]["showIf"],
                         "{id_firmware_version} >= 2")
        for content_id in ("snowfox_fn_apply_classic", "snowfox_fn_apply_enhanced"):
            self.assertIn("replaces Fn edits", by_id[content_id]["label"])
            self.assertEqual(by_id[content_id]["options"], [1])
            self.assertEqual(by_id[content_id]["showIf"], "{id_firmware_version} >= 2")
        # Every action button supplies the explicit nonzero option value.
        button_warnings = [w for w in self.result["warnings"] if "button omits options" in w]
        self.assertEqual(button_warnings, [])
        # Slot naming is consistent across menus, options and keycode titles.
        menu_text = json.dumps(self.via_data)
        self.assertNotIn("Host slot", menu_text)
        self.assertNotIn("Bluetooth host", menu_text)
        self.assertNotIn("selected host", menu_text)

    def test_control_binding_negative_detection(self):
        kb = self.kb
        firmware = {"via_firmware_version": 1}
        bad = copy.deepcopy(self.via_data)
        menus = list(via_audit.walk_menu(bad["menus"]))
        target = next(node for node in menus if node["label"] == "Brightness")
        target["item"]["content"][1] = 2
        _, failures, _, _, _ = via_audit.audit_controls(REPO_ROOT, bad, menus, kb, firmware)
        self.assertTrue(any("Brightness" in f or "channel/value" in f for f in failures), failures)
        bad = copy.deepcopy(self.via_data)
        menus = list(via_audit.walk_menu(bad["menus"]))
        # Remove the idle control: firmware id 0x41 becomes unexposed.
        bad["menus"][1]["content"][0]["content"].pop()
        menus = list(via_audit.walk_menu(bad["menus"]))
        _, failures, _, _, _ = via_audit.audit_controls(REPO_ROOT, bad, menus, kb, firmware)
        self.assertTrue(any("not exposed" in f for f in failures), failures)
        # A button with a zero option value is rejected (firmware requires nonzero).
        bad = copy.deepcopy(self.via_data)
        pair = next(row for row in via_audit.walk_menu(bad["menus"])
                    if row["label"] == "Pair selected Bluetooth slot")
        pair["item"]["options"] = [0]
        menus = list(via_audit.walk_menu(bad["menus"]))
        _, failures, _, _, _ = via_audit.audit_controls(REPO_ROOT, bad, menus, kb, firmware)
        self.assertTrue(any("snowfox_radio_pair" in f and "button options" in f for f in failures),
                        failures)
        # Unknown showIf reference is detected.
        errors = via_audit.validate_show_if("{id_does_not_exist} > 0",
                                            {"id_qmk_rgb_matrix_effect"}, {})
        self.assertTrue(errors)
        # Malformed structure is detected locally.
        bad = copy.deepcopy(self.via_data)
        bad["menus"][0]["content"][0]["content"][0]["type"] = "slider"
        errors, _ = via_audit.check_local_structure(bad, list(via_audit.walk_menu(bad["menus"])))
        self.assertTrue(any("unknown type" in e for e in errors), errors)

    def test_firmware_versions_and_read_only_field(self):
        metadata = REPO_ROOT / "keyboards/kemove/snowfox/v1_5/keyboard.json"
        release = json.loads(metadata.read_text())["usb"]["device_version"]
        release_bcd = int("".join(part for part in release.split(".")), 16)
        versions = self.result["firmware"]["versions"]
        self.assertEqual(versions["usb_device_version"]["text"], release)
        self.assertEqual(versions["usb_device_version"]["bcd_device"], release_bcd)
        self.assertEqual(versions["usb_device_version"]["decoded"], release)
        self.assertEqual(versions["via_firmware_version"]["value"], 3)
        self.assertEqual(versions["via_protocol_version"]["value"], 13)
        self.assertEqual(versions["qmk_keycodes_version_bcd"]["value"], 9)
        self.assertEqual(versions["via_eeprom_signature"]["value"], 0x534601)
        self.assertEqual(versions["dynamic_layers"]["value"], 4)
        self.assertEqual(versions["macro_slots"]["value"], 16)
        guards = self.result["firmware"]["dispatch_guards"]
        self.assertTrue(guards["via_board_length_channel_guard"])
        self.assertTrue(guards["via_c_buffer_guard_present"])
        self.assertEqual(guards["raw_hid_report_length"], 32)
        read_only = self.result["firmware"]["read_only_field"]
        self.assertFalse(read_only["definition_has_explicit_readonly_key"])
        self.assertFalse(read_only["client_support_verified_offline"])
        self.assertEqual(len(read_only["label_controls"]), 2)
        self.assertEqual([item["content"] for item in read_only["label_controls"]],
                         ["snowfox_radio_status", "snowfox_fn_layout_status"])
        for item in read_only["label_controls"]:
            self.assertTrue(item["firmware_get"])
            self.assertEqual(item["firmware_set"], "id_unhandled")
        display = self.result["firmware"]["version_display"]
        self.assertEqual(display["release"], release)
        self.assertEqual(display["decoded"], release)
        self.assertEqual(display["bcd_device"], f"0x{release_bcd:04X}")
        self.assertTrue(display["bcd_roundtrip"])
        self.assertEqual(display["bcd_0x0098_decodes_to"], "0.9.8")
        self.assertEqual(display["definition_hardcoded_version_literals"], [])
        self.assertEqual(display["definition_version_controls"], [])
        self.assertFalse(display["native_via_ui_verified_offline"])
        self.assertTrue(display["local_fallback_available"])
        self.assertEqual(display["local_fallback_tool"], "tools/snowfox/firmware_version.py")
        self.assertIn("not verified offline", display["ui_limitation"])

    def test_eeprom_layout_and_bit_ownership(self):
        eeprom = self.result["eeprom"]
        self.assertEqual(eeprom["failures"], [])
        fixture = FIXTURES["eeprom_layout"]
        self.assertEqual(eeprom["core_offsets"], fixture["core_offsets"])
        physical = eeprom["physical"]
        self.assertEqual(physical["base"], int(fixture["physical_base"], 0))
        self.assertEqual(physical["size"], fixture["logical_size"])
        self.assertEqual(physical["end_inclusive"], int(fixture["physical_end"], 0))
        self.assertEqual(physical["reserved_tail"], [int(x, 0) for x in fixture["reserved_tail"]])
        self.assertEqual(physical["base"], 0x800)
        self.assertEqual(physical["size"], 1984)
        self.assertEqual(physical["end_inclusive"], 0xFBF)
        self.assertEqual(physical["pages"], 31)
        self.assertEqual(physical["page_bytes"], 64)
        self.assertEqual(physical["legacy_range"], [0, 2047])
        self.assertEqual(eeprom["via"], fixture["via"])
        self.assertEqual(eeprom["via"]["dynamic_keymap"], 41)
        self.assertEqual(eeprom["via"]["macro"], 617)
        self.assertEqual(eeprom["via"]["macro_bytes"], 1367)
        self.assertEqual(eeprom["kb_word"]["signature"], "0x53465000")
        self.assertEqual(eeprom["kb_word"]["allocated_mask"], "0x01FF")
        self.assertEqual(eeprom["user_word"]["signature"], "0x53460000")
        self.assertEqual(eeprom["user_word"]["host_profiles_mask"], "0xFF")
        self.assertEqual(eeprom["user_word"]["label_migration_shift"], 8)
        self.assertEqual(eeprom["user_word"]["label_migration_mask"], "0x700")
        # Every lower bit of the KB word is either allocated, signature, or
        # explicitly reserved-zero; user bits 11..15 are preserved, not free.
        kb_bits = eeprom["kb_word"]["bits"]
        self.assertIn("9-11", kb_bits)
        self.assertIn("12-15", kb_bits)
        self.assertIn("16-31", kb_bits)
        self.assertIn("11-15", eeprom["user_word"]["bits"])
        self.assertIn("do not allocate", eeprom["user_word"]["bits"]["11-15"])
        self.assertEqual(eeprom["profile_journal"]["tag"], "0xA0000000")
        self.assertEqual(eeprom["profile_journal"]["mask"], "0xE0000000")
        self.assertEqual(eeprom["legacy_tags"], {
            "FN_MIGRATION_KEEP_F_ROW": "0x53464D00",
            "FN_MIGRATION_ADD_F_ROW": "0x53464E00",
            "FN_MIGRATION_DONE": "0x53464F00",
            "RADIO_LINK_MIGRATION_PENDING": "0x53464F01",
        })

    def test_older_same_vid_pid_compatibility(self):
        compat = self.result["older_compatibility"]
        defs = {Path(d["file"]).name: d for d in compat["legacy_definitions"]}
        self.assertEqual(set(defs), {"kemove_dk61_snowfox_v1_5.json",
                                     "kemove_dk61_snowfox_v1_5_1ea7_9005.json"})
        for name, record in defs.items():
            with self.subTest(name=name):
                self.assertTrue(record["matrix_equal_current"])
                self.assertEqual(record["matrix_count"], 61)
                self.assertEqual(record["old_control_ids"], list(range(1, 12)))
                self.assertEqual(record["old_ids_handled_by_current_firmware"], [])
                self.assertEqual(record["new_ids_handled_by_old_firmware"], [])
                self.assertFalse(record["custom_keycode_mismatches"] == [])
                self.assertFalse(record["read_only"].startswith("has"))
                mismatches = {m["index"]: m for m in record["custom_keycode_mismatches"]}
                self.assertEqual(set(mismatches), {3, 4, 5, 6, 7, 8, 9, 10})
                self.assertEqual(mismatches[3]["old_short"], "Batt")
                self.assertEqual(mismatches[3]["new_short"], "Reset")
                self.assertEqual(mismatches[4]["old_short"], "Reset")
                self.assertEqual(mismatches[4]["new_short"], "Link")
        self.assertFalse(defs["kemove_dk61_snowfox_v1_5.json"]["same_vid_pid_as_current"])
        self.assertTrue(defs["kemove_dk61_snowfox_v1_5_1ea7_9005.json"]["same_vid_pid_as_current"])
        self.assertEqual(len(compat["same_vid_pid_files"]), 1)
        self.assertTrue(compat["same_vid_pid_files"][0].endswith(
            "kemove_dk61_snowfox_v1_5_1ea7_9005.json"))
        self.assertEqual(compat["old_firmware_source"]["usb"]["vid"], "0xFEED")
        self.assertEqual(compat["old_firmware_source"]["usb"]["pid"], "0x4B61")
        self.assertEqual(compat["old_firmware_source"]["via_firmware_version"], 0)
        self.assertEqual(compat["old_firmware_source"]["dynamic_layers"], 8)
        self.assertEqual(set(compat["old_firmware_source"]["source_via_ids"].values()),
                         set(range(1, 12)))
        compat_matrix = compat["old_vs_new_definition_compatible"]
        self.assertTrue(compat_matrix["matrix_compatible"])
        self.assertFalse(compat_matrix["control_id_overlap"])
        self.assertFalse(compat_matrix["custom_keycode_order_compatible"])
        self.assertTrue(compat_matrix["same_vid_pid_collision"])
        self.assertFalse(compat_matrix["old_definition_usable_with_current_firmware"])
        self.assertFalse(compat_matrix["new_definition_usable_with_old_firmware"])

    def test_backup_tools_preserve_what(self):
        tools = {Path(t["path"]).name: t for t in self.result["backup_tools"]["tools"]}
        self.assertIn("snowfox-keymap.py", tools)
        self.assertIn("via-read.c", tools)
        keymap = tools["snowfox-keymap.py"]
        self.assertFalse(keymap["compatible_with_current_firmware"])
        self.assertEqual(keymap["layers_assumed"], 8)
        self.assertEqual(keymap["map_bytes_assumed"], 1152)
        self.assertIn("0x09", keymap["old_query_ids"])
        self.assertIn("0x0A", keymap["old_query_ids"])
        self.assertEqual(keymap["restores"], ["rawKeymap bytes only"])
        for missing in ("macros", "layout options", "RGB idle timeout",
                        "host profiles", "USB rollover"):
            self.assertIn(missing, keymap["does_not_preserve"])
        self.assertEqual(keymap["saved_json_fields"],
                         ["vendorProductId", "profile", "backSwitchMode", "rawKeymap"])
        probe = tools["via-read.c"]
        self.assertFalse(probe["compatible_with_current_firmware"])
        self.assertEqual(probe["old_query_ids"], ["0x01", "0x02", "0x03"])
        self.assertEqual(probe["preserves"], [])
        if "via-settings.py" in tools:
            snapshot = tools["via-settings.py"]
            self.assertTrue(snapshot["compatible_with_current_firmware"])
            self.assertEqual(snapshot["restores"], [])
            joined = " ".join(snapshot["preserves"])
            for token in ("keymap", "macro", "layout options", "RGB", "0x31"):
                self.assertIn(token, joined)
            self.assertTrue(snapshot["board_ids_match_current"])

    def test_v3_schema_unavailable_reported_separately(self):
        schema = self.result["schema_validation"]
        self.assertFalse(schema["available"])
        self.assertEqual(schema["status"], "unavailable")
        self.assertTrue(schema["reasons"])
        self.assertEqual(self.result["local_structure_validation"]["status"], "pass")
        self.assertTrue(any(item["name"] == "VIA V3 schema validation"
                            for item in self.result["unavailable"]))
        self.assertIn("1.14.4", schema["note"])

    def test_fixtures_are_consistent_with_sources(self):
        legacy = (FIXTURE_DIR / FIXTURES["legacy_keymap_file"]).read_text().strip()
        custom = (FIXTURE_DIR / FIXTURES["custom_bindings_file"]).read_text().strip()
        self.assertEqual(len(legacy), 4 * 8 * 9 * 4)
        self.assertEqual(len(custom), 4 * 8 * 9 * 4)
        # Legacy fixture has custom cells and earlier-transparent legacy defaults.
        legacy_km = legacy
        self.assertEqual(fixture_cell(legacy_km, 0, 0, 0), 0x0004)
        self.assertEqual(fixture_cell(legacy_km, 0, 0, 2), 0x001F)
        self.assertEqual(fixture_cell(legacy_km, 1, 1, 1), 0x0001)
        self.assertEqual(fixture_cell(legacy_km, 1, 0, 4), 0x7E06)
        self.assertEqual(fixture_cell(legacy_km, 1, 1, 4), 0x0005)
        self.assertEqual(fixture_cell(legacy_km, 1, 2, 3), 0x7E01)
        self.assertEqual(fixture_cell(legacy_km, 2, 0, 1), 0x0043)
        for layer, row, col, value in FIXTURES["custom_bindings"]["expect"]["custom_cells"]:
            self.assertEqual(fixture_cell(custom, layer, row, col), value)
        seen = {fixture_cell(custom, l, r, c) for l in range(4) for r in range(8) for c in range(9)}
        for code in FIXTURES["custom_codes"].values():
            self.assertIn(code, seen)


class NativeHarnessTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix="snowfox-via-audit-")
        cls.work = Path(cls.tmp.name)
        cc = shutil.which("cc")
        if cc is None:
            raise unittest.SkipTest("host C compiler 'cc' is required for VIA harness")
        cls.binary = cls.work / "via_harness"
        cmd = [
            cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
            "-I", str(FIXTURE_DIR / "stubs"),
            "-I", str(BOARD),
            str(FIXTURE_DIR / "via_harness.c"),
            str(FIXTURE_DIR / "via_board_wrapper.c"),
            str(FIXTURE_DIR / "profiles_wrapper.c"),
            str(FIXTURE_DIR / "fn_presets_wrapper.c"),
            "-o", str(cls.binary),
        ]
        proc = subprocess.run(cmd, cwd=cls.work, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True)
        if proc.returncode != 0:
            raise AssertionError(f"VIA harness compile failed:\n{proc.stdout}")

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_harness(self, *args):
        proc = subprocess.run([str(self.binary), *args], cwd=self.work,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        self.assertEqual(proc.returncode, 0, f"stdout={proc.stdout}\nstderr={proc.stderr}")
        return proc

    def run_migrate(self, kb, user, keymap=None, via_valid=1, keymap_word=0,
                    fail_kb=0, fail_dyn=0, fail_user=0, partial_dyn=0):
        args = ["migrate", "--kb", str(kb), "--user", str(user),
                "--via-valid", str(via_valid), "--keymap-word", str(keymap_word)]
        if keymap is not None:
            args += ["--keymap", str(keymap)]
        if fail_kb:
            args += ["--fail-kb", str(fail_kb)]
        if fail_dyn:
            args += ["--fail-dyn", str(fail_dyn)]
        if fail_user:
            args += ["--fail-user", str(fail_user)]
        if partial_dyn:
            args += ["--partial-dyn", "1"]
        proc = self.run_harness(*args)
        return json.loads(proc.stdout)

    def test_harness_selftest_real_sources(self):
        wrapper = (FIXTURE_DIR / "via_board_wrapper.c").read_text()
        self.assertIn('#include "via_board.c"', wrapper)
        self.assertIn('#define VIA_ENABLE 1', wrapper)
        profiles = (FIXTURE_DIR / "profiles_wrapper.c").read_text()
        self.assertIn('#include "profiles.c"', profiles)
        self.assertTrue((BOARD / "via_board.c").is_file())
        self.assertTrue((BOARD / "profiles.c").is_file())
        proc = self.run_harness("selftest")
        self.assertEqual(proc.stdout.strip(), "Snowfox VIA contract checks passed.")
        self.assertEqual(proc.stderr, "")

    def test_fixture_legacy_migration(self):
        legacy = FIXTURE_DIR / FIXTURES["legacy_keymap_file"]
        run = self.run_migrate(FIXTURES["legacy_migration"]["kb_in"],
                               FIXTURES["legacy_migration"]["user_in"],
                               keymap=legacy)
        expect = FIXTURES["legacy_migration"]["expect"]
        self.assertEqual(int(run["kb"], 16), expect["kb"])
        self.assertEqual(int(run["user"], 16), expect["user"])
        self.assertEqual(int(run["default_layer"], 16), expect["default_layer"])
        self.assertEqual(run["user_writes"], 0)
        self.assertGreater(run["kb_writes"], 0)
        self.assertGreater(run["dyn_attempts"], 0)
        for layer, row, col, value, _note in expect["cells"]:
            with self.subTest(cell=(layer, row, col)):
                self.assertEqual(fixture_cell(run["keymap"], layer, row, col), value)

    def test_fixture_custom_bindings_preserved_through_label_migration(self):
        custom = FIXTURE_DIR / FIXTURES["custom_bindings_file"]
        run = self.run_migrate(FIXTURES["custom_bindings"]["kb_in"],
                               FIXTURES["custom_bindings"]["user_in"],
                               keymap=custom)
        expect = FIXTURES["custom_bindings"]["expect"]
        self.assertEqual(int(run["kb"], 16), expect["kb"])
        self.assertEqual(int(run["user"], 16), expect["user"])
        self.assertEqual(int(run["default_layer"], 16), expect["default_layer"])
        self.assertEqual(run["user_writes"], 1)
        self.assertEqual(run["dyn_attempts"], 0)
        if expect["unchanged_keymap"]:
            self.assertEqual(run["keymap"], custom.read_text().strip())
        for layer, row, col, value in expect["custom_cells"]:
            with self.subTest(cell=(layer, row, col)):
                self.assertEqual(fixture_cell(run["keymap"], layer, row, col), value)

    def test_fixture_legacy_interrupted_resume(self):
        legacy = FIXTURE_DIR / FIXTURES["legacy_keymap_file"]
        golden = self.run_migrate(0, 0xFFFFFFFF, keymap=legacy)
        first = self.run_migrate(0, 0xFFFFFFFF, keymap=legacy, fail_kb=7, fail_dyn=15)
        # Interrupted state retains a journal/settings word and is not final.
        self.assertNotEqual(int(first["kb"], 16), 0x53465028)
        intermediate_map = self.work / "interrupted.hex"
        intermediate_map.write_text(first["keymap"] + "\n")
        second = self.run_migrate(int(first["kb"], 16), int(first["user"], 16),
                                  keymap=intermediate_map)
        self.assertEqual(int(second["kb"], 16), int(golden["kb"], 16))
        self.assertEqual(int(second["user"], 16), int(golden["user"], 16))
        self.assertEqual(int(second["default_layer"], 16), int(golden["default_layer"], 16))
        self.assertEqual(second["keymap"], golden["keymap"])
        # Partial two-byte keycode writes also resume to the same golden state.
        partial = self.run_migrate(0, 0xFFFFFFFF, keymap=legacy, fail_dyn=5, partial_dyn=1)
        partial_map = self.work / "partial.hex"
        partial_map.write_text(partial["keymap"] + "\n")
        resumed = self.run_migrate(int(partial["kb"], 16), int(partial["user"], 16),
                                   keymap=partial_map)
        self.assertEqual(resumed["keymap"], golden["keymap"])
        self.assertEqual(int(resumed["kb"], 16), int(golden["kb"], 16))

    def test_fixture_legacy_preserves_qmk_keymap_word_bits(self):
        legacy = FIXTURE_DIR / FIXTURES["legacy_keymap_file"]
        run = self.run_migrate(0, 0xFFFFFFFF, keymap=legacy, keymap_word=0x0F55)
        self.assertEqual(int(run["keymap_word"], 16), 0x0F45)
        self.assertEqual(int(run["kb"], 16), 0x53465028)


if __name__ == "__main__":
    unittest.main()

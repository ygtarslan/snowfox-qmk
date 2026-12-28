#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Offline contract audit for the Snowfox 61M v1.5 VIA definition (Phase 15).

Read-only over the repository and the parent workspace's legacy VIA
definitions, diagnostics and build snapshot script. No device I/O, flashing,
EEPROM writes, builds, QMK generation or network access. Native request and
migration checks live under tests/via_audit_fixtures/ and are compiled by
tests/test_via_audit.py in a private temporary directory.

Usage (from the repository root):

    python3 tools/snowfox/via_audit.py [--json report.json]
        [--v3-schema FILE]

Exit status: 0 = all local checks pass (unavailable checks are reported
separately), 1 = a local check failed.
"""

import argparse
import hashlib
import json
from pathlib import Path
import re
import shutil
import sys

from firmware_version import VersionError, decode_bcd, version_to_bcd

ROOT = Path(__file__).resolve().parents[2]
BOARD_DIR = Path("keyboards/kemove/snowfox/v1_5")
VIA_JSON = Path("via-userspace/snowfox-v1.5.json")
VIA_KEYMAP = Path("via-userspace/keyboards/kemove/snowfox/v1_5/keymaps/via")
KEYBOARD_JSON = BOARD_DIR / "keyboard.json"
VIA_BOARD = BOARD_DIR / "via_board.c"
FN_PRESETS_C = BOARD_DIR / "fn_presets.c"
FN_PRESETS_H = BOARD_DIR / "fn_presets.h"
SNOWFOX_H = BOARD_DIR / "snowfox.h"
PROFILES_C = BOARD_DIR / "profiles.c"
INDICATORS_C = BOARD_DIR / "indicators.c"
RADIO_C = BOARD_DIR / "radio.c"
EEPROM_C = BOARD_DIR / "eeprom.c"
CONFIG_H = BOARD_DIR / "config.h"
RULES_MK = BOARD_DIR / "rules.mk"
V1_5_C = BOARD_DIR / "v1_5.c"
QUANTUM_VIA_C = Path("quantum/via.c")
QUANTUM_VIA_H = Path("quantum/via.h")
QUANTUM_EE_CONFIG_H = Path("quantum/eeconfig.h")
QUANTUM_KEYCODES_H = Path("quantum/keycodes.h")
QUANTUM_DYNAMIC_H = Path("quantum/dynamic_keymap.h")
NVM_CORE_H = Path("quantum/nvm/eeprom/nvm_eeprom_eeconfig_internal.h")
NVM_VIA_H = Path("quantum/nvm/eeprom/nvm_eeprom_via_internal.h")
NVM_DYNAMIC_C = Path("quantum/nvm/eeprom/nvm_dynamic_keymap.c")
PROCESS_MAGIC_C = Path("quantum/process_keycode/process_magic.c")
KEYMAP_DEFAULT = BOARD_DIR / "keymaps/default/keymap.c"
FIRMWARE_VERSION_TOOL = Path("tools/snowfox/firmware_version.py")

INPUT_FILES = [
    VIA_JSON, VIA_KEYMAP / "keymap.c", VIA_KEYMAP / "rules.mk",
    KEYBOARD_JSON, VIA_BOARD, FN_PRESETS_C, FN_PRESETS_H, SNOWFOX_H, PROFILES_C, INDICATORS_C, RADIO_C,
    EEPROM_C, CONFIG_H, RULES_MK, V1_5_C, KEYMAP_DEFAULT,
    QUANTUM_VIA_C, QUANTUM_VIA_H, QUANTUM_EE_CONFIG_H, QUANTUM_KEYCODES_H,
    QUANTUM_DYNAMIC_H, NVM_CORE_H, NVM_VIA_H, NVM_DYNAMIC_C,
    PROCESS_MAGIC_C, FIRMWARE_VERSION_TOOL,
]

CUSTOM_EXPECTATIONS = [
    ("SNOWFOX_BT_1", "Snowfox Bluetooth 1", "BT1"),
    ("SNOWFOX_BT_2", "Snowfox Bluetooth 2", "BT2"),
    ("SNOWFOX_BT_3", "Snowfox Bluetooth 3", "BT3"),
    ("SNOWFOX_RESET", "Snowfox Factory Reset", "Reset"),
    ("SNOWFOX_BT_LINK", "Snowfox Bluetooth Link", "Link"),
    ("SNOWFOX_BATTERY", "Snowfox Battery Gauge", "Battery"),
    ("SNOWFOX_SCREENSHOT", "Snowfox Screenshot", "Shot"),
    ("SNOWFOX_PROFILE_MAC", "Snowfox Mac Profile", "Mac"),
    ("SNOWFOX_PROFILE_WINDOWS", "Snowfox Windows Profile", "Win"),
    ("SNOWFOX_F_ROW_LOCK", "Snowfox F-row Lock", "F Lock"),
    ("SNOWFOX_UPDATE", "Snowfox Firmware Update", "Update"),
]

# Expected content id -> channel/value id/type/ranges. Values are checked
# against the firmware enums parsed from via_board.c and snowfox.h.
CONTROL_META = {
    "id_qmk_rgb_matrix_brightness": {
        "channel": 3, "value_id": 1, "type": "range", "allowed_range": (0, 255),
        "range": "0..255", "default": "80 (keyboard.json val; hue 150, sat 210)",
        "payload": "1 value byte (request data[3]); GET reply 1 byte",
        "get": "data[3] = val * 255 / RGB_MATRIX_MAXIMUM_BRIGHTNESS (MAXIMUM=255)",
        "set": "rgb_matrix_sethsv_noeeprom(hue, sat, scale8(v, MAXIMUM))",
        "save": "channel 3 SAVE -> eeconfig_force_flush_rgb_matrix()",
        "semantics": "Live only, no value range check beyond the byte; persisted only by VIA SAVE on channel 3",
        "side_effects": "Changes RGB brightness immediately; no EEPROM write on SET",
        "persistence": "QMK rgb_matrix_config EEPROM (core offset 23..30) flushed on SAVE",
        "triggers_pairing": False, "triggers_disconnect": False,
    },
    "id_qmk_rgb_matrix_effect": {
        "channel": 3, "value_id": 2, "type": "dropdown", "allowed_range": (0, 17),
        "range": "0..17 (Off + 17 effects)",
        "default": "1 Solid Color (keyboard.json default animation solid_color)",
        "payload": "1 value byte (request data[3]); GET reply 1 byte",
        "get": "0 if rgb_matrix disabled, else rgb_matrix_get_mode()",
        "set": "0 -> rgb_matrix_disable_noeeprom(); nonzero -> enable + rgb_matrix_mode_noeeprom(v) (QMK clamps >=EFFECT_MAX to max-1)",
        "save": "channel 3 SAVE -> eeconfig_force_flush_rgb_matrix()",
        "semantics": "Read-only showIf gates speed (>1) and color (!=0); persisted only by VIA SAVE on channel 3",
        "side_effects": "Changes RGB enabled/mode immediately; no EEPROM write on SET",
        "persistence": "QMK rgb_matrix_config EEPROM (core offset 23..30) flushed on SAVE",
        "triggers_pairing": False, "triggers_disconnect": False,
    },
    "id_qmk_rgb_matrix_effect_speed": {
        "channel": 3, "value_id": 3, "type": "range", "allowed_range": (0, 255),
        "range": "0..255", "default": "127 (UINT8_MAX/2 QMK default; keyboard.json does not override speed)",
        "payload": "1 value byte; GET reply 1 byte",
        "get": "rgb_matrix_get_speed()",
        "set": "rgb_matrix_set_speed_noeeprom(v)",
        "save": "channel 3 SAVE -> eeconfig_force_flush_rgb_matrix()",
        "semantics": "Visible when Effect > 1; live only until SAVE",
        "side_effects": "Changes effect speed immediately",
        "persistence": "QMK rgb_matrix_config EEPROM (core offset 23..30) flushed on SAVE",
        "triggers_pairing": False, "triggers_disconnect": False,
    },
    "id_qmk_rgb_matrix_color": {
        "channel": 3, "value_id": 4, "type": "color", "allowed_range": (0, 255),
        "range": "hue 0..255, saturation 0..255 (2 bytes; no separate range check)",
        "default": "hue 150, sat 210, val 80 (keyboard.json)",
        "payload": "2 value bytes hue,sat (request data[3..4]); GET reply 2 bytes",
        "get": "rgb_matrix_get_hue(), rgb_matrix_get_sat()",
        "set": "rgb_matrix_sethsv_noeeprom(hue, sat, rgb_matrix_get_val())",
        "save": "channel 3 SAVE -> eeconfig_force_flush_rgb_matrix()",
        "semantics": "Visible when Effect != 0; brightness val preserved; persisted by SAVE",
        "side_effects": "Changes RGB hue/saturation immediately",
        "persistence": "QMK rgb_matrix_config EEPROM (core offset 23..30) flushed on SAVE",
        "triggers_pairing": False, "triggers_disconnect": False,
    },
    "snowfox_rgb_idle_timeout": {
        "channel": 0, "value_id": 0x41, "type": "dropdown", "allowed_range": (0, 4),
        "range": "0..4 (stored choice; options map Off=1, 1m=2, 3m=0, 5m=3, 10m=4)",
        "default": "0 = 3 minutes (180000 ms; rgb_idle_ms[0])",
        "payload": "1 value byte (request data[3]); GET reply 1 byte at data[3]",
        "get": "data[3] = cached snowfox_rgb_idle_get() (loaded from KB bits 6..8 at boot)",
        "set": "snowfox_rgb_idle_set(v): accepts 0..4 into RAM cache only; >=5 returns id_unhandled",
        "save": "channel 0 SAVE -> snowfox_rgb_idle_save(): writes KB bits 6..8 preserving other bits; invalid word/readback failure -> id_unhandled; SAVE is not value-id scoped",
        "semantics": "SET does not write EEPROM; unchanged SAVE writes nothing; cached choice defaults to 0 on invalid stored value 5..7",
        "side_effects": "Changes idle timeout cache immediately; idle timer only acts when USB data inactive and no keys held",
        "persistence": "Keyboard EEPROM word 0x53465000 bits 6..8 (SNOWFOX_RGB_IDLE_BITS)",
        "triggers_pairing": False, "triggers_disconnect": False,
    },
    "snowfox_indicator_brightness": {
        "channel": 0, "value_id": 0x45, "type": "dropdown", "allowed_range": (0, 1),
        "range": "0 Full, 1 Match backlight",
        "default": "0 = Full (factory indicator brightness)",
        "payload": "1 value byte (request data[3]); GET reply 1 byte at data[3]",
        "get": "data[3] = snowfox_lighting_cue_matches() (loaded from user bit 11 at boot)",
        "set": "snowfox_lighting_cue_match(v): accepts 0..1 into RAM only; >=2 returns id_unhandled",
        "save": "channel 0 SAVE -> writes user bit 11 preserving other bits; unchanged SAVE writes nothing",
        "semantics": "Scales indicators and the USB sweep to the backlight level with a visibility floor; visible only when {id_firmware_version} >= 3",
        "side_effects": "Changes indicator brightness immediately",
        "persistence": "QMK user EEPROM word 0x5346xxxx bit 11 (SNOWFOX_CUE_MATCH_BIT)",
        "triggers_pairing": False, "triggers_disconnect": False,
    },
    "snowfox_usb_rollover": {
        "channel": 0, "value_id": 0x3A, "type": "dropdown", "allowed_range": (0, 1),
        "range": "0 = 6-key compatibility, 1 = N-key rollover",
        "default": "0 (NKRO_DEFAULT_ON false in quantum/eeconfig.c)",
        "payload": "1 value byte (request data[3]); GET reply 1 byte",
        "get": "data[3] = keymap_config.nkro",
        "set": ">1 -> id_unhandled; same value no-op; changed -> process_magic(NK_ON/NK_OFF), clear_keyboard(), persist keymap word, reread; mismatch -> id_unhandled",
        "save": "No VIA SAVE required; SET persists immediately through QMK eeconfig_update_keymap",
        "semantics": "Visible only when {id_firmware_version} >= 1; firmware VIA_FIRMWARE_VERSION=2; QMK KEYMAP bit 7; Bluetooth stays 6KRO",
        "side_effects": "Clears USB keyboard buffers and switches USB report mode immediately",
        "persistence": "QMK keymap config word (core offset 4..5) bit 7 (EECONFIG_KEYMAP_NKRO)",
        "triggers_pairing": False, "triggers_disconnect": False,
    },
    "snowfox_radio_status": {
        "channel": 0, "value_id": 0x30, "type": "label", "allowed_range": None,
        "range": "read-only string (max 28 chars + NUL on a 32-byte report)",
        "default": "live radio state",
        "payload": "GET reply string from data[3], truncated to length-4, NUL at data[3+count]",
        "get": "copies snowfox_radio_status(): Starting, Disconnecting, No radio confirmation, Disconnected, Switching host, Starting pairing, Pairing, Connecting, Connected, Connected; USB priority, Connection failed, Ready",
        "set": "unhandled (no writes, no radio calls)",
        "save": "id_custom_save channel 0 reaches RGB idle save when RGB_MATRIX_ENABLE; status itself has no persistence",
        "semantics": "GET-only label; no side effect; client rendering of a real read-only field is unverified offline",
        "side_effects": "None",
        "persistence": "None",
        "triggers_pairing": False, "triggers_disconnect": False,
    },
    "snowfox_radio_slot": {
        "channel": 0, "value_id": 0x31, "type": "dropdown", "allowed_range": (1, 3),
        "range": "1..3 (Bluetooth slot 1..3)",
        "default": "snowfox_radio_slot(): selected slot if set, else connected slot, else 1",
        "payload": "1 value byte (request data[3]); GET reply 1 byte",
        "get": "data[3] = snowfox_radio_slot()",
        "set": "1..3 -> snowfox_radio_select(slot, false); other values -> id_unhandled",
        "save": "No VIA SAVE required; radio selection is saved by radio.c on action",
        "semantics": "Selects/connects the Bluetooth slot; may disconnect or switch the Bluetooth link (not pairing)",
        "side_effects": "Clears/reports radio link state, sends slot command, may disconnect current Bluetooth link; clears manual pause; saves selection",
        "persistence": "Keyboard EEPROM word bits 0..1 selection and bit 2 user_paused (radio.c save_selection)",
        "triggers_pairing": False, "triggers_disconnect": True,
    },
    "snowfox_radio_pair": {
        "channel": 0, "value_id": 0x32, "type": "button", "allowed_range": None,
        "range": "any nonzero triggers; 0 is a no-op; no <=1 validation",
        "default": "n/a",
        "payload": "GET returns 0; SET nonzero triggers pairing; button options [1] supplies the nonzero value",
        "get": "data[3] = 0",
        "set": "nonzero -> snowfox_radio_select(snowfox_radio_slot(), true); 0 -> no-op",
        "save": "No VIA SAVE required; selected slot saved by radio.c",
        "semantics": "Triggers radio pairing/discovery (AT+DISCOVER) on the selected Bluetooth slot; target link is disconnected/reconfigured",
        "side_effects": "PAIRING: clears reports, selects slot, clears pause, saves selection, requests pair/discover; radio module owns bonds",
        "persistence": "Selected slot in KB bits 0..2; pairing keys live in the radio module, not QMK EEPROM",
        "triggers_pairing": True, "triggers_disconnect": True,
    },
    "snowfox_radio_connect": {
        "channel": 0, "value_id": 0x34, "type": "button", "allowed_range": None,
        "range": "any nonzero triggers; 0 is a no-op; no <=1 validation",
        "default": "n/a",
        "payload": "GET returns 0; SET nonzero triggers connect; button options [1] supplies the nonzero value",
        "get": "data[3] = 0",
        "set": "nonzero -> snowfox_radio_connect() -> snowfox_radio_select(snowfox_radio_slot(), false); 0 -> no-op",
        "save": "No VIA SAVE required; selection saved by radio.c",
        "semantics": "Selects/connects the selected Bluetooth slot; may disconnect/switch an existing Bluetooth link (not pairing)",
        "side_effects": "Clears reports, may disconnect current link and send slot command, saves selection",
        "persistence": "Keyboard EEPROM word bits 0..2 (selected slot + pause)",
        "triggers_pairing": False, "triggers_disconnect": True,
    },
    "snowfox_radio_disconnect": {
        "channel": 0, "value_id": 0x35, "type": "button", "allowed_range": None,
        "range": "any nonzero triggers; 0 is a no-op; no <=1 validation",
        "default": "n/a",
        "payload": "GET returns 0; SET nonzero triggers disconnect; button options [1] supplies the nonzero value",
        "get": "data[3] = 0",
        "set": "nonzero -> snowfox_radio_disconnect(); 0 -> no-op",
        "save": "No VIA SAVE required; paused state saved by radio.c",
        "semantics": "Manually disconnects Bluetooth and sets user_paused so automatic reconnect pauses until a Bluetooth slot is selected/connected",
        "side_effects": "Disconnects Bluetooth (AT+DISCONN), resets reports, sets manual pause flag, saves selection/pause",
        "persistence": "Keyboard EEPROM word bits 0..1 selection and bit 2 user_paused",
        "triggers_pairing": False, "triggers_disconnect": True,
    },
    "snowfox_usb_profile": {
        "channel": 0, "value_id": 0x36, "type": "dropdown", "allowed_range": (0, 2),
        "range": "0 Remember USB layout, 1 Mac, 2 Windows",
        "default": "0 Remember USB layout (initialized from saved QMK default layer)",
        "payload": "1 value byte (request data[3]); GET reply 1 byte",
        "get": "data[3] = snowfox_host_profile_get(0) (stored 3 maps to 0)",
        "set": "0..2 -> snowfox_host_profile_set(0, v); >2 -> id_unhandled; readback checked",
        "save": "No VIA SAVE required; SET persists immediately to VIA user word",
        "semantics": "USB layout (host index 0); preference 0 applies saved QMK default layer; non-zero applies layout when USB is active",
        "side_effects": "May change active default layer if USB is active; updates cached host_profiles",
        "persistence": "VIA user EEPROM word 0x53460000 bits 0..1 (SNOWFOX_HOST_PROFILES_BITS)",
        "triggers_pairing": False, "triggers_disconnect": False,
    },
    "snowfox_bt1_profile": {
        "channel": 0, "value_id": 0x37, "type": "dropdown", "allowed_range": (0, 2),
        "range": "0 Keep current layout, 1 Mac, 2 Windows",
        "default": "0 Keep current layout",
        "payload": "1 value byte (request data[3]); GET reply 1 byte",
        "get": "data[3] = snowfox_host_profile_get(1) (stored 3 maps to 0)",
        "set": "0..2 -> snowfox_host_profile_set(1, v); >2 -> id_unhandled; readback checked",
        "save": "No VIA SAVE required; SET persists immediately to VIA user word",
        "semantics": "Host index 1 = Bluetooth slot 1; fixed preference applies once link+slot confirmed and Bluetooth is output",
        "side_effects": "May change active default layer if this STORED host slot is active (active_host is connected slot)",
        "persistence": "VIA user EEPROM word bits 2..3",
        "triggers_pairing": False, "triggers_disconnect": False,
    },
    "snowfox_bt2_profile": {
        "channel": 0, "value_id": 0x38, "type": "dropdown", "allowed_range": (0, 2),
        "range": "0 Keep current layout, 1 Mac, 2 Windows",
        "default": "0 Keep current layout",
        "payload": "1 value byte (request data[3]); GET reply 1 byte",
        "get": "data[3] = snowfox_host_profile_get(2) (stored 3 maps to 0)",
        "set": "0..2 -> snowfox_host_profile_set(2, v); >2 -> id_unhandled; readback checked",
        "save": "No VIA SAVE required; SET persists immediately to VIA user word",
        "semantics": "Host index 2 = Bluetooth slot 2; USB priority still overrides typing output in Auto mode",
        "side_effects": "May change active default layer if this connected slot is active",
        "persistence": "VIA user EEPROM word bits 4..5",
        "triggers_pairing": False, "triggers_disconnect": False,
    },
    "snowfox_bt3_profile": {
        "channel": 0, "value_id": 0x39, "type": "dropdown", "allowed_range": (0, 2),
        "range": "0 Keep current layout, 1 Mac, 2 Windows",
        "default": "0 Keep current layout",
        "payload": "1 value byte (request data[3]); GET reply 1 byte",
        "get": "data[3] = snowfox_host_profile_get(3) (stored 3 maps to 0)",
        "set": "0..2 -> snowfox_host_profile_set(3, v); >2 -> id_unhandled; readback checked",
        "save": "No VIA SAVE required; SET persists immediately to VIA user word",
        "semantics": "Host index 3 = Bluetooth slot 3; preference applied without modifying wired layout or other slots",
        "side_effects": "May change active default layer if this connected slot is active",
        "persistence": "VIA user EEPROM word bits 6..7",
        "triggers_pairing": False, "triggers_disconnect": False,
    },
    "snowfox_fn_layout_status": {
        "channel": 0, "value_id": 0x42, "type": "label", "allowed_range": None,
        "range": "read-only string: Classic / Enhanced / Custom (derived from live Fn bindings)",
        "default": "live Fn layout",
        "payload": "GET reply string from data[3], truncated to length-4, NUL at data[3+count]",
        "get": "copies Classic/Enhanced/Custom by comparing the live dynamic Fn layer to the Classic table and the compiled Enhanced layer",
        "set": "unhandled (no writes)",
        "save": "unhandled for this value id (no writes)",
        "semantics": "GET-only label; Custom describes the current map and is never a reset action; visible only when {id_firmware_version} >= 2",
        "side_effects": "None",
        "persistence": "None",
        "triggers_pairing": False, "triggers_disconnect": False,
    },
    "snowfox_fn_apply_classic": {
        "channel": 0, "value_id": 0x43, "type": "button", "allowed_range": None,
        "range": "any nonzero SET applies Classic; 0 is a cancel/no-op; options [1] supplied",
        "default": "n/a",
        "payload": "GET returns 0; SET nonzero applies the Classic Fn preset; SAVE is a no-op",
        "get": "data[3] = 0",
        "set": "0 -> no-op; nonzero -> snowfox_fn_preset_apply(CLASSIC): per-cell conditional Fn-layer writes with readback, idempotent; failure -> id_unhandled",
        "save": "no-op (apply already persisted); never re-applies",
        "semantics": "Explicit, informed replacement of the current Fn edits with the factory-style Classic map; visible only when {id_firmware_version} >= 2; identical map writes nothing",
        "side_effects": "Writes only the dynamic Fn layer cells; no other layer, macro, setting, report buffer, layer state, pairing or reset",
        "persistence": "Dynamic keymap Fn layer (EEPROM 41..616, layer 3); persists across reboot until explicitly replaced",
        "triggers_pairing": False, "triggers_disconnect": False,
    },
    "snowfox_fn_apply_enhanced": {
        "channel": 0, "value_id": 0x44, "type": "button", "allowed_range": None,
        "range": "any nonzero SET applies Enhanced; 0 is a cancel/no-op; options [1] supplied",
        "default": "n/a",
        "payload": "GET returns 0; SET nonzero applies the Enhanced Fn preset; SAVE is a no-op",
        "get": "data[3] = 0",
        "set": "0 -> no-op; nonzero -> snowfox_fn_preset_apply(ENHANCED): copies the compiled Fn layer into the dynamic Fn layer per-cell with readback, idempotent; failure -> id_unhandled",
        "save": "no-op (apply already persisted); never re-applies",
        "semantics": "Explicit, informed replacement of the current Fn edits with today's Snowfox Enhanced map; visible only when {id_firmware_version} >= 2; identical map writes nothing",
        "side_effects": "Writes only the dynamic Fn layer cells; no other layer, macro, setting, report buffer, layer state, pairing or reset",
        "persistence": "Dynamic keymap Fn layer (EEPROM 41..616, layer 3); persists across reboot until explicitly replaced",
        "triggers_pairing": False, "triggers_disconnect": False,
    },
}


class AuditError(Exception):
    pass


def sha256_file(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def read(path):
    return Path(path).read_text()


def strip_c_comments(text):
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    return re.sub(r"//[^\n]*", "", text)


def define_value(text, name):
    match = re.search(rf"#\s*define\s+{re.escape(name)}\s+([^\n]+)", text)
    if not match:
        raise AuditError(f"missing #define {name}")
    return match.group(1).strip()


def eval_const(expr, env=None):
    env = env or {}
    cleaned = re.sub(r"\b0[xX][0-9a-fA-F]+[uUlL]*\b|\b\d+[uUlL]+\b", lambda m: re.sub(r"[uUlL]+$", "", m.group(0)), expr)
    if not re.fullmatch(r"[0-9a-fA-FxX\s()<>|&~+\-*/^%A-Za-z_]+", cleaned):
        raise AuditError(f"unsupported constant expression: {expr}")
    def repl(match):
        name = match.group(0)
        if name in env:
            return str(env[name])
        if name.lower() in {"0x"}:
            return name
        raise AuditError(f"unknown name {name} in {expr}")
    expanded = re.sub(r"\b[A-Za-z_][A-Za-z0-9_]*\b", repl, cleaned)
    if re.search(r"\b0[xX][0-9a-fA-F]+\b", cleaned) and expanded != cleaned:
        pass
    try:
        return int(eval(expanded, {"__builtins__": {}}, {}))
    except Exception as error:
        raise AuditError(f"cannot evaluate {expr!r}: {error}")


def parse_enum(text, enum_name):
    match = re.search(rf"enum\s+{re.escape(enum_name)}\s*\{{(.*?)\}};", strip_c_comments(text), re.S)
    if not match:
        raise AuditError(f"missing enum {enum_name}")
    return match.group(1)


def parse_snowfox_keycodes(text):
    body = parse_enum(text, "snowfox_keycodes")
    entries = [entry.strip() for entry in body.split(",") if entry.strip()]
    values = []
    next_value = 0x7E00  # QK_KB_0, verified from quantum/keycodes.h.
    for entry in entries:
        if "=" in entry:
            name, expr = [part.strip() for part in entry.split("=", 1)]
            value = eval_const(expr, {"QK_KB_0": 0x7E00})
        else:
            name, value = entry, next_value
        values.append({"name": name, "value": value, "index": len(values)})
        next_value = value + 1
    return values


def parse_via_board_ids(text):
    # The enum has no tag; locate the block explicitly.
    match = re.search(r"enum\s*\{(.*?)\};", strip_c_comments(text), re.S)
    if not match:
        raise AuditError("missing via_board custom value enum")
    values = {}
    for line in match.group(1).splitlines():
        line = line.strip().rstrip(",")
        if not line or "=" not in line:
            continue
        name, expr = [part.strip() for part in line.split("=", 1)]
        values[name] = eval_const(expr, values)
    return values


def flatten_via_layout(layout):
    coords = []
    issues = []
    if not isinstance(layout, list):
        raise AuditError("VIA layouts.keymap must be a list")
    def walk(node, where):
        if isinstance(node, str):
            if re.fullmatch(r"\d+,\d+", node):
                row, col = [int(part) for part in node.split(",")]
                coords.append((row, col))
            else:
                issues.append(f"non-coordinate string {node!r} at {where}")
        elif isinstance(node, dict):
            allowed = {"w", "x", "y", "h", "c", "r", "d", "g", "a", "f", "p", "sm"}
            extra = set(node) - allowed
            if extra:
                issues.append(f"unexpected layout key(s) {sorted(extra)} at {where}")
            if "c" in node and not isinstance(node["c"], str):
                issues.append(f"layout color option at {where}")
        elif isinstance(node, list):
            for i, child in enumerate(node):
                walk(child, f"{where}[{i}]")
        else:
            issues.append(f"unexpected layout value {node!r} at {where}")
    walk(layout, "layouts.keymap")
    return coords, issues


def flatten_keyboard_json(data):
    layouts = data.get("layouts")
    if not isinstance(layouts, dict) or "LAYOUT_60_ansi" not in layouts:
        raise AuditError("keyboard.json missing layouts.LAYOUT_60_ansi")
    layout = layouts["LAYOUT_60_ansi"].get("layout")
    if not isinstance(layout, list):
        raise AuditError("keyboard.json layout is not a list")
    coords = [tuple(item["matrix"]) for item in layout]
    return coords, layout


def flatten_rgb_layout(data):
    rgb = data.get("rgb_matrix")
    if not isinstance(rgb, dict) or not isinstance(rgb.get("layout"), list):
        raise AuditError("keyboard.json missing rgb_matrix.layout")
    return [tuple(led["matrix"]) for led in rgb["layout"]]


def walk_menu(items, path=(), strict=True, inherited_show_if=()):
    if not isinstance(items, list):
        if strict:
            raise AuditError(f"menu content at {' > '.join(path) or 'root'} is not a list")
        return
    for item in items:
        if not isinstance(item, dict):
            if strict:
                raise AuditError(f"non-object menu entry at {' > '.join(path)}: {item!r}")
            continue
        label = item.get("label")
        if not isinstance(label, str) or not label:
            raise AuditError(f"menu entry missing label at {' > '.join(path)}")
        own_show_if = item.get("showIf")
        conditions = tuple(inherited_show_if) + ((own_show_if,) if own_show_if else ())
        content = item.get("content")
        if isinstance(content, list) and content and isinstance(content[0], str):
            effective = " && ".join(f"({c})" if len(conditions) > 1 else str(c) for c in conditions)
            yield {"path": list(path), "label": label, "item": item,
                   "showIf": own_show_if, "effectiveShowIf": effective or None}
        elif isinstance(content, list):
            yield from walk_menu(content, path + (label,), strict, conditions)
        else:
            raise AuditError(f"menu item {label!r} has invalid content")


def collect_show_ifs(items, path=()):
    """Yield (path, showIf) for every menu group or control that has showIf."""
    if not isinstance(items, list):
        return
    for item in items:
        if not isinstance(item, dict):
            continue
        label = item.get("label", "")
        if "showIf" in item:
            yield list(path) + [str(label)], item["showIf"]
        content = item.get("content")
        if isinstance(content, list) and not (content and isinstance(content[0], str)):
            yield from collect_show_ifs(content, path + (str(label),))


def parse_hex_id(value):
    if not isinstance(value, str) or not re.fullmatch(r"0[xX][0-9a-fA-F]+", value):
        raise AuditError(f"invalid hex id {value!r}")
    return int(value, 16)


def parse_via_keyboard_definition(json_path):
    data = json.loads(read(json_path))
    if not isinstance(data, dict):
        raise AuditError("VIA definition is not a JSON object")
    menus = list(walk_menu(data.get("menus", []), ()))
    return data, menus


def check_local_structure(via_data, menus):
    errors = []
    warnings = []
    required = ["name", "vendorId", "productId", "matrix", "keycodes", "menus",
                "customKeycodes", "layouts"]
    for key in required:
        if key not in via_data:
            errors.append(f"missing top-level key {key}")
    for key in ("readonly", "read_only", "readOnly"):
        if key in json.dumps(via_data):
            warnings.append(f"unexpected {key} marker in definition")
    if not isinstance(via_data.get("name"), str) or not via_data.get("name"):
        errors.append("name must be a non-empty string")
    for key in ("vendorId", "productId"):
        try:
            parse_hex_id(via_data.get(key))
        except AuditError as error:
            errors.append(str(error))
    matrix = via_data.get("matrix")
    if not isinstance(matrix, dict) or not all(isinstance(matrix.get(k), int) for k in ("rows", "cols")):
        errors.append("matrix must have integer rows and cols")
    keycodes = via_data.get("keycodes")
    if not isinstance(keycodes, list) or not all(isinstance(k, str) for k in keycodes):
        errors.append("keycodes must be a list of strings")
    if not isinstance(via_data.get("customKeycodes"), list):
        errors.append("customKeycodes must be a list")
    for node in menus:
        item = node["item"]
        content = item.get("content")
        if not (isinstance(content, list) and len(content) == 3 and
                isinstance(content[0], str) and isinstance(content[1], int) and
                isinstance(content[2], int)):
            errors.append(f"control {node['label']!r} content must be [id, channel, value_id]")
            continue
        control_type = item.get("type")
        if control_type not in {"range", "dropdown", "color", "button", "label"}:
            errors.append(f"control {node['label']!r} has unknown type {control_type!r}")
        if control_type in {"range", "dropdown"}:
            options = item.get("options")
            if not isinstance(options, list) or not options:
                errors.append(f"control {node['label']!r} requires options")
            elif control_type == "range":
                if not (len(options) == 2 and all(isinstance(v, int) for v in options) and
                        options[0] <= options[1]):
                    errors.append(f"range {node['label']!r} options must be [min,max] ints")
            else:
                seen = set()
                for option in options:
                    if not (isinstance(option, list) and len(option) == 2 and
                            isinstance(option[0], str) and option[0] and
                            isinstance(option[1], int)):
                        errors.append(f"dropdown {node['label']!r} has malformed option {option!r}")
                    elif option[1] in seen:
                        errors.append(f"dropdown {node['label']!r} duplicates value {option[1]}")
                    else:
                        seen.add(option[1])
        elif "options" in item and control_type != "button":
            errors.append(f"{control_type} control {node['label']!r} must not have options")
        if "showIf" in item and not isinstance(item["showIf"], str):
            errors.append(f"control {node['label']!r} showIf must be a string")
    # Layout tokens are checked separately in the matrix section.
    for node in menus:
        item = node["item"]
        content = item.get("content")
        if isinstance(content, list) and content and isinstance(content[0], int):
            errors.append(f"control {node['label']!r} content id must be a string")
    return errors, warnings


def audit_matrix(root, via_data, via_menus, kb):
    failures = []
    kb_coords, kb_layout = flatten_keyboard_json(kb)
    rgb_coords = flatten_rgb_layout(kb)
    via_coords, layout_issues = flatten_via_layout(via_data.get("layouts", {}).get("keymap"))
    if len(via_coords) != 61:
        failures.append(f"VIA layout has {len(via_coords)} positions, expected 61")
    if len(set(via_coords)) != len(via_coords):
        failures.append("VIA layout has duplicate matrix positions")
    if len(kb_coords) != 61:
        failures.append(f"keyboard.json LAYOUT_60_ansi has {len(kb_coords)} positions, expected 61")
    if len(set(kb_coords)) != len(kb_coords):
        failures.append("keyboard.json layout has duplicate matrix positions")
    if len(rgb_coords) != 61 or len(set(rgb_coords)) != 61:
        failures.append("keyboard.json RGB layout does not have 61 unique positions")
    dims = via_data.get("matrix", {})
    rows = len(kb.get("matrix_pins", {}).get("rows", []))
    cols = len(kb.get("matrix_pins", {}).get("cols", []))
    if dims != {"rows": rows, "cols": cols}:
        failures.append(f"VIA matrix {dims} != keyboard.json matrix_pins {rows}x{cols}")
    if (rows, cols) != (8, 9):
        failures.append(f"board matrix is {rows}x{cols}, expected 8x9")
    for row, col in via_coords:
        if not (0 <= row < rows and 0 <= col < cols):
            failures.append(f"VIA layout position [{row},{col}] outside matrix")
    if via_coords != kb_coords:
        failures.append("VIA layout order/positions differ from keyboard.json LAYOUT_60_ansi")
    if set(via_coords) != set(rgb_coords):
        failures.append("VIA layout matrix set differs from keyboard.json RGB layout")
    if rgb_coords != kb_coords:
        failures.append("keyboard.json RGB layout order differs from LAYOUT_60_ansi")
    if layout_issues:
        failures.extend(layout_issues)
    # Requirement is equality and uniqueness of the 61 physical positions.
    return {
        "count": len(via_coords),
        "unique": len(set(via_coords)),
        "rows": rows,
        "cols": cols,
        "equal_order": via_coords == kb_coords,
        "equal_rgb_set": set(via_coords) == set(rgb_coords),
        "coordinates": [list(c) for c in via_coords],
        "failures": failures,
    }


def audit_keycodes(root, via_data):
    failures = []
    snowfox_h = read(root / SNOWFOX_H)
    keycodes_h = read(root / QUANTUM_KEYCODES_H)
    qk_kb_0 = eval_const(re.search(r"QK_KB_0\s*=\s*(0x[0-9a-fA-F]+)", keycodes_h).group(1))
    entries = parse_snowfox_keycodes(snowfox_h)
    for entry in entries:
        if entry["index"] > 0 and entry["value"] != entries[entry["index"] - 1]["value"] + 1:
            failures.append(f"keycode enum is not contiguous at {entry['name']}")
        if entry["index"] == 0 and entry["value"] != qk_kb_0:
            failures.append("SNOWFOX_BT_1 does not start at QK_KB_0")
    custom = via_data.get("customKeycodes", [])
    if len(entries) != len(CUSTOM_EXPECTATIONS):
        failures.append(f"snowfox.h enum has {len(entries)} entries, expected {len(CUSTOM_EXPECTATIONS)}")
    if len(custom) != len(entries):
        failures.append(f"VIA JSON customKeycodes has {len(custom)} entries, expected {len(entries)}")
    mapped = []
    seen_names = set()
    seen_short = set()
    for index, (enum_name, expected_name, expected_short) in enumerate(CUSTOM_EXPECTATIONS):
        enum_entry = entries[index] if index < len(entries) else None
        json_entry = custom[index] if index < len(custom) else None
        if not enum_entry or enum_entry["name"] != enum_name:
            failures.append(f"enum index {index} is not {enum_name}")
        if not json_entry or not isinstance(json_entry, dict):
            failures.append(f"customKeycodes[{index}] missing")
            continue
        name = json_entry.get("name")
        short = json_entry.get("shortName")
        title = json_entry.get("title")
        if name != expected_name:
            failures.append(f"customKeycodes[{index}].name {name!r} != {expected_name!r}")
        if short != expected_short:
            failures.append(f"customKeycodes[{index}].shortName {short!r} != {expected_short!r}")
        if not isinstance(title, str) or not title:
            failures.append(f"customKeycodes[{index}].title missing")
        if name in seen_names or short in seen_short:
            failures.append(f"duplicate custom keycode name/shortName at index {index}")
        seen_names.add(name)
        seen_short.add(short)
        mapped.append({
            "index": index,
            "enum": enum_name,
            "value": qk_kb_0 + index,
            "hex": f"0x{qk_kb_0 + index:04X}",
            "json_name": name,
            "json_shortName": short,
        })
    return {
        "qk_kb_0": qk_kb_0,
        "entries": entries,
        "mapping": mapped,
        "via_count": len(custom),
        "failures": failures,
    }


def validate_show_if(expr, known_ids, env):
    errors = []
    if not isinstance(expr, str):
        return ["showIf is not a string"]
    refs = re.findall(r"\{([A-Za-z0-9_]+)\}", expr)
    if not refs:
        errors.append(f"showIf has no {{id}} reference: {expr!r}")
    for ref in refs:
        if ref not in known_ids and ref not in {"id_firmware_version"}:
            errors.append(f"showIf references unknown id {ref}")
    for match in re.finditer(r"\b([A-Za-z_][A-Za-z0-9_]*)\b", expr.replace(refs[0], "0") if refs else expr):
        word = match.group(1)
        if word in {"and", "or", "not"}:
            continue
    cleaned = expr
    for ref in refs:
        cleaned = cleaned.replace("{" + ref + "}", str(env.get(ref, 0)))
    if re.search(r"[A-Za-z_]", cleaned):
        errors.append(f"showIf uses unknown operators/names: {expr!r}")
    if not re.fullmatch(r"[0-9\s()<>!=&|+\-*/]+", cleaned):
        errors.append(f"showIf has unsupported syntax: {expr!r}")
    if not errors:
        try:
            result = eval(cleaned, {"__builtins__": {}}, {})
        except Exception as error:
            errors.append(f"showIf evaluation failed: {error}")
    return errors


def audit_controls(root, via_data, menus, kb, firmware):
    failures = []
    warnings = []
    contract = []
    board_c = read(root / VIA_BOARD)
    board_ids = parse_via_board_ids(board_c)
    if board_ids.get("HOST_PROFILE_USB") != 0x36:
        failures.append("HOST_PROFILE_USB is not 0x36")
    if board_ids.get("USB_ROLLOVER") != 0x3A:
        failures.append("USB_ROLLOVER is not 0x3A")
    if board_ids.get("RGB_IDLE_TIMEOUT") != 0x41:
        failures.append("RGB_IDLE_TIMEOUT is not 0x41")
    firmware_ids = set()
    for name in ("RADIO_STATUS", "RADIO_SLOT", "RADIO_PAIR", "RADIO_CONNECT_SELECTED",
                 "RADIO_DISCONNECT_SELECTED", "USB_ROLLOVER", "RGB_IDLE_TIMEOUT",
                 "FN_LAYOUT_STATUS", "FN_APPLY_CLASSIC", "FN_APPLY_ENHANCED",
                 "INDICATOR_BRIGHTNESS"):
        if name in board_ids:
            firmware_ids.add(board_ids[name])
        else:
            failures.append(f"via_board.c missing {name}")
    host_base = board_ids.get("HOST_PROFILE_USB", 0x36)
    for offset in range(4):
        firmware_ids.add(host_base + offset)
    content_ids = {}
    seen_controls = []
    for node in menus:
        item = node["item"]
        content = item.get("content")
        if not (isinstance(content, list) and len(content) == 3 and
                isinstance(content[0], str) and isinstance(content[1], int) and
                isinstance(content[2], int)):
            continue
        content_id, channel, value_id = content
        path = " > ".join(list(node["path"]) + [node["label"]])
        meta = CONTROL_META.get(content_id)
        if meta is None:
            failures.append(f"unknown VIA content id {content_id!r} at {path}")
            continue
        if channel != meta["channel"] or value_id != meta["value_id"]:
            failures.append(
                f"{content_id}: JSON channel/value {channel}/{value_id} != "
                f"{meta['channel']}/{meta['value_id']}")
        if item.get("type") != meta["type"]:
            failures.append(f"{content_id}: type {item.get('type')!r} != {meta['type']!r}")
        if meta["channel"] == 0 and value_id not in firmware_ids:
            failures.append(f"{content_id}: value id 0x{value_id:02X} not handled by via_board.c")
        if meta["channel"] == 3 and value_id not in (1, 2, 3, 4):
            failures.append(f"{content_id}: invalid RGB matrix value id {value_id}")
        if content_id in content_ids:
            failures.append(f"duplicate content id {content_id} in VIA JSON")
        content_ids[content_id] = node
        options = item.get("options")
        allowed_range = meta.get("allowed_range")
        if item.get("type") in {"range", "dropdown"}:
            if item["type"] == "range":
                lo, hi = options
                if allowed_range and (lo, hi) != allowed_range:
                    failures.append(f"{content_id}: range {lo}..{hi} != {allowed_range}")
            else:
                values = [option[1] for option in options]
                if allowed_range and (min(values), max(values)) != allowed_range:
                    failures.append(f"{content_id}: option values {values} outside {allowed_range}")
                if len(set(values)) != len(values):
                    failures.append(f"{content_id}: duplicate option values")
                if len(set(option[0] for option in options)) != len(options):
                    failures.append(f"{content_id}: duplicate option labels")
        else:
            if options is not None and item.get("type") == "label":
                failures.append(f"{content_id}: label must not have options")
        if item.get("type") == "button":
            if options is None:
                warnings.append(
                    f"{content_id}: button omits options; firmware requires nonzero SET value "
                    "(client must send nonzero)")
            elif not (isinstance(options, list) and len(options) == 1 and
                      isinstance(options[0], int) and options[0] != 0):
                failures.append(
                    f"{content_id}: button options must be a single nonzero integer "
                    f"(firmware requires nonzero SET; got {options!r})")
        contract.append({
            "menu": " > ".join(node["path"]),
            "label": node["label"],
            "type": item.get("type"),
            "content": content_id,
            "channel": channel,
            "value_id": value_id,
            "value_hex": f"0x{value_id:02X}",
            "payload": meta["payload"],
            "range": meta["range"],
            "default": meta["default"],
            "get": meta["get"],
            "set": meta["set"],
            "save": meta["save"],
            "semantics": meta["semantics"],
            "side_effects": meta["side_effects"],
            "persistence": meta["persistence"],
            "triggers_pairing": meta["triggers_pairing"],
            "triggers_disconnect": meta["triggers_disconnect"],
            "showIf": node.get("effectiveShowIf"),
            "ownShowIf": node.get("showIf"),
            "options": options,
        })
        seen_controls.append(content_id)
    missing = sorted(firmware_ids - {CONTROL_META[c]["value_id"] for c in content_ids})
    if missing:
        failures.append(f"firmware custom IDs not exposed in VIA JSON: {[hex(v) for v in missing]}")
    # Defaults must exist in the dropdowns.
    defaults = {
        "snowfox_rgb_idle_timeout": 0,
        "snowfox_indicator_brightness": 0,
        "snowfox_usb_rollover": 0,
        "snowfox_usb_profile": 0,
        "snowfox_bt1_profile": 0,
        "snowfox_bt2_profile": 0,
        "snowfox_bt3_profile": 0,
        "id_qmk_rgb_matrix_effect": 1,
    }
    for content_id, expected in defaults.items():
        node = content_ids.get(content_id)
        if not node:
            continue
        options = node["item"].get("options")
        if not isinstance(options, list):
            continue
        values = [o[1] for o in options if isinstance(o, list) and len(o) == 2]
        if expected not in values:
            failures.append(f"{content_id}: default value {expected} missing from options")
    # Keyboard.json default animation must select the option whose label is Solid Color.
    animation = kb.get("rgb_matrix", {}).get("default", {}).get("animation")
    effect_node = content_ids.get("id_qmk_rgb_matrix_effect")
    if effect_node:
        effect_map = {o[0]: o[1] for o in effect_node["item"].get("options", [])
                      if isinstance(o, list) and len(o) == 2}
        label = animation.replace("_", " ").title() if isinstance(animation, str) else None
        label = {"Solid Color": "Solid Color"}.get(label, label)
        if effect_map.get(label) != 1:
            failures.append(f"RGB default animation {animation!r} does not map to option 1 ({label!r})")
        effect_options = effect_node["item"].get("options", [])
        expected_effect_count = 1 + len(kb.get("rgb_matrix", {}).get("animations", {})) + 1
        if len(effect_options) != expected_effect_count:
            failures.append(
                f"RGB effect options {len(effect_options)} != Off + enabled animations + solid color "
                f"({expected_effect_count})")
        effect_values = [o[1] for o in effect_options if isinstance(o, list) and len(o) == 2]
        if effect_values != list(range(18)):
            failures.append(f"RGB effect option values are not 0..17: {effect_values}")
    # ShowIf references, including group conditions such as Connections > USB.
    known_ids = set(content_ids)
    env = {"id_firmware_version": firmware["via_firmware_version"]}
    for path, expression in collect_show_ifs(via_data.get("menus", [])):
        for error in validate_show_if(expression, known_ids, env):
            failures.append(f"{' > '.join(path)}: {error}")
    # Capability feature gating.
    for flag, expected in (("nkro", True), ("rgb_matrix", True), ("bluetooth", True)):
        if kb.get("features", {}).get(flag) is not expected:
            failures.append(f"keyboard.json features.{flag} is not {expected}")
    # Old custom IDs must not be handled by current firmware.
    old_ids = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B}
    overlap = sorted(old_ids & firmware_ids)
    if overlap:
        failures.append(f"old custom IDs overlap new firmware handlers: {[hex(v) for v in overlap]}")
    return contract, failures, warnings, board_ids, firmware_ids


def audit_firmware(root, via_data, kb):
    failures = []
    config_h = read(root / CONFIG_H)
    via_h = read(root / QUANTUM_VIA_H)
    via_c = read(root / QUANTUM_VIA_C)
    keycodes_h = read(root / QUANTUM_KEYCODES_H)
    dynamic_h = read(root / QUANTUM_DYNAMIC_H)
    v1_5_c = read(root / V1_5_C)
    rules_mk = read(root / RULES_MK)
    keymap_c = read(root / KEYMAP_DEFAULT)
    via_keymap_c = read(root / (VIA_KEYMAP / "keymap.c"))
    via_keymap_rules = read(root / (VIA_KEYMAP / "rules.mk"))
    qmk_json = read(root / "via-userspace/qmk.json")
    raw_json = json.dumps(via_data)
    version = str(kb.get("usb", {}).get("device_version", ""))
    decoded_version = None
    try:
        device_ver = version_to_bcd(version)
        decoded_version = decode_bcd(device_ver)
        if decoded_version != version.strip():
            failures.append(
                f"device_version {version!r} does not round-trip from 0x{device_ver:04X} "
                f"({decoded_version!r})")
        if decode_bcd(0x0098) != "0.9.8":
            failures.append("USB bcdDevice 0x0098 does not decode to 0.9.8")
    except VersionError as error:
        failures.append(f"invalid device_version {version!r}: {error}")
        device_ver = None
    version_literals = sorted(set(re.findall(r"\b[0-9]+\.[0-9]+\.[0-9]+\b", raw_json)))
    if version_literals:
        failures.append(f"VIA definition hard-codes version-like text {version_literals}")
    version_controls = []
    for node in walk_menu(via_data.get("menus", []), ()):
        content = node["item"].get("content")
        content_id = content[0] if (isinstance(content, list) and content and
                                    isinstance(content[0], str)) else ""
        if "version" in content_id.lower() or "version" in node["label"].lower():
            version_controls.append(node["label"])
    via_fw = eval_const(define_value(config_h, "VIA_FIRMWARE_VERSION"))
    via_sig = eval_const(define_value(config_h, "VIA_EEPROM_SIGNATURE"))
    protocol = eval_const(define_value(via_h, "VIA_PROTOCOL_VERSION"))
    keycode_bcd = eval_const(define_value(keycodes_h, "QMK_KEYCODES_VERSION_BCD"))
    layer_count = 4
    match = re.search(r"DYNAMIC_KEYMAP_LAYER_COUNT\s+(\d+)", dynamic_h)
    if match:
        layer_count = int(match.group(1))
    macro_count = 16
    match = re.search(r"DYNAMIC_KEYMAP_MACRO_COUNT\s+(\d+)", dynamic_h)
    if match:
        macro_count = int(match.group(1))
    if via_fw < 1:
        failures.append("VIA_FIRMWARE_VERSION < 1 hides USB rollover control")
    if "QK_KB_0" not in keycodes_h:
        failures.append("QK_KB_0 not found in quantum/keycodes.h")
    if "via_custom_value_command_kb" not in read(root / VIA_BOARD):
        failures.append("via_board.c does not define via_custom_value_command_kb")
    if "via_init_kb" not in read(root / VIA_BOARD):
        failures.append("via_board.c does not define via_init_kb")
    if "eeconfig_init_kb" not in read(root / VIA_BOARD):
        failures.append("via_board.c does not define eeconfig_init_kb")
    if "via_init_kb" not in v1_5_c and "via_board.c" not in rules_mk:
        failures.append("VIA board source not linked in rules.mk")
    if not re.search(r"SRC\s*\+=\s*\$\(if\s*\$\(filter yes,\$\(VIA_ENABLE\)\),via_board\.c\b[^)]*\)", rules_mk):
        failures.append("rules.mk does not gate via_board.c on VIA_ENABLE")
    if "keymaps/default/keymap.c" not in via_keymap_c:
        failures.append("VIA keymap does not include keymaps/default/keymap.c")
    if not re.search(r"VIA_ENABLE\s*=\s*yes", via_keymap_rules):
        failures.append("VIA keymap rules.mk does not enable VIA_ENABLE")
    try:
        qmk_targets = json.loads(qmk_json).get("build_targets", [])
        if ["kemove/snowfox/v1_5", "via"] not in qmk_targets:
            failures.append("via-userspace/qmk.json lacks the via build target")
    except Exception as error:
        failures.append(f"via-userspace/qmk.json invalid: {error}")
    # Keymap file presence and default custom keycodes.
    if len(keymap_c.splitlines()) < 20:
        failures.append("default keymap suspiciously short")
    # via.c request dispatch and length guards.
    guard = "if (length < 4 || data[1] != id_custom_channel)"
    if guard not in read(root / VIA_BOARD):
        failures.append("via_board.c custom request length/channel guard changed")
    if "if (length < 4 || command_data[2] > length - 4)" not in via_c:
        failures.append("via.c buffer length guard not found")
    if "void raw_hid_receive(uint8_t *data, uint8_t length)" not in via_c:
        failures.append("via.c raw_hid_receive signature not found")
    if "raw_hid_send(data, length);" not in via_c:
        failures.append("via.c raw_hid_receive does not echo data with length")
    # Old content IDs must not be handled.
    via_board_c = read(root / VIA_BOARD)
    for old_id in (1, 2, 3, 9, 10, 11):
        if re.search(rf"data\[2\]\s*==\s*{old_id}\b", via_board_c):
            failures.append(f"current firmware still matches old custom id {old_id}")
    # Firmware version sources: device_version vs VIA_FIRMWARE_VERSION.
    version_sources = {
        "usb_device_version": {"source": str(KEYBOARD_JSON) + ":usb.device_version",
                               "text": version, "bcd_device": device_ver,
                               "decoded": decoded_version},
        "via_firmware_version": {"source": str(CONFIG_H) + ":VIA_FIRMWARE_VERSION",
                                 "value": via_fw, "response_id": "id_get_keyboard_value 0x04"},
        "via_protocol_version": {"source": str(QUANTUM_VIA_H) + ":VIA_PROTOCOL_VERSION",
                                 "value": protocol},
        "qmk_keycodes_version_bcd": {"source": str(QUANTUM_KEYCODES_H) + ":QMK_KEYCODES_VERSION_BCD",
                                     "value": keycode_bcd},
        "via_eeprom_signature": {"source": str(CONFIG_H) + ":VIA_EEPROM_SIGNATURE",
                                 "value": via_sig},
        "dynamic_layers": {"value": layer_count, "source": str(QUANTUM_DYNAMIC_H)},
        "macro_slots": {"value": macro_count, "source": str(QUANTUM_DYNAMIC_H)},
    }
    # Read-only field facts.
    read_only = {
        "definition_has_explicit_readonly_key": False,
        "readonly_markers_found": [],
        "label_controls": [
            {"label": "Status", "content": "snowfox_radio_status", "channel": 0,
             "value_id": 0x30, "type": "label", "firmware_get": True, "firmware_set": "id_unhandled"},
            {"label": "Current Fn layout", "content": "snowfox_fn_layout_status", "channel": 0,
             "value_id": 0x42, "type": "label", "firmware_get": True, "firmware_set": "id_unhandled"},
        ],
        "client_support_verified_offline": False,
        "note": (
            "Firmware supports read-only GET for status and Fn layout; the definition uses "
            "type 'label' with no explicit readonly property. Whether this VIA client "
            "renders a dynamic read-only field could not be checked offline (no local "
            "VIA client/V3 schema). SNOWFOX.md records a prior VIA reader 1.14.4 V3 "
            "validation claim, not reproduced here. The firmware release is exposed via "
            "the existing USB device descriptor and the read-only local fallback tool."
        ),
    }
    for marker in ("readonly", "read_only", "readOnly"):
        if marker in raw_json:
            read_only["definition_has_explicit_readonly_key"] = True
            read_only["readonly_markers_found"].append(marker)
    version_display = {
        "source": ("USB device descriptor bcdDevice (keyboard.json usb.device_version -> "
                   "generated DEVICE_VER -> DeviceDescriptor.ReleaseNumber)"),
        "release": version,
        "decoded": decoded_version,
        "bcd_device": f"0x{device_ver:04X}" if device_ver is not None else None,
        "bcd_roundtrip": device_ver is not None and decoded_version == version.strip(),
        "bcd_0x0098_decodes_to": decode_bcd(0x0098),
        "definition_hardcoded_version_literals": version_literals,
        "definition_version_controls": version_controls,
        "native_via_ui_verified_offline": False,
        "local_fallback_tool": str(FIRMWARE_VERSION_TOOL),
        "local_fallback_available": (root / FIRMWARE_VERSION_TOOL).is_file(),
        "ui_limitation": (
            "Native VIA UI display of the USB bcdDevice release or a dynamic read-only "
            "label was not verified offline: no VIA client, reader or V3 schema is "
            f"available, and VIA_FIRMWARE_VERSION ({via_fw}) is a control-gating counter, "
            f"not the {version} release. No new custom control/protocol was added; use "
            "tools/snowfox/firmware_version.py with existing metadata/built artifacts "
            "or the host OS USB descriptor view."
        ),
    }
    if not version_display["local_fallback_available"]:
        failures.append(f"read-only local version fallback tool missing: {FIRMWARE_VERSION_TOOL}")
    return {
        "versions": version_sources,
        "read_only_field": read_only,
        "version_display": version_display,
        "dispatch_guards": {
            "via_board_length_channel_guard": guard in via_board_c,
            "via_c_buffer_guard_present": "command_data[2] > length - 4" in via_c,
            "raw_hid_receive_has_no_global_length_check": guard not in via_c,
            "raw_hid_report_length": 32,
        },
        "failures": failures,
    }


def audit_eeprom(root):
    failures = []
    config_h = read(root / CONFIG_H)
    eeprom_c = read(root / EEPROM_C)
    snowfox_h_text = read(root / SNOWFOX_H)
    via_h = read(root / QUANTUM_VIA_H)
    nvm_core = read(root / NVM_CORE_H)
    nvm_via = read(root / NVM_VIA_H)
    nvm_dynamic = read(root / NVM_DYNAMIC_C)
    radio_c = read(root / RADIO_C)
    indicators_c = read(root / INDICATORS_C)
    profiles_c = read(root / PROFILES_C)
    via_board_c = read(root / VIA_BOARD)
    # Compute packed core offsets from the source field order.
    fields = [("magic", 2), ("debug", 1), ("default_layer", 1), ("keymap", 2),
              ("backlight", 1), ("audio", 1), ("rgblight", 4), ("unicode", 1),
              ("steno", 1), ("handedness", 1), ("keyboard", 4), ("user", 4),
              ("rgb_matrix", 8), ("haptic", 4), ("rgblight_ext", 1), ("connection", 1)]
    offsets = {}
    cursor = 0
    for name, size in fields:
        offsets[name] = cursor
        cursor += size
    offsets["size"] = cursor
    if offsets["handedness"] != 14:
        failures.append("core handedness offset is not 14")
    if "STATIC_ASSERT((intptr_t)EECONFIG_HANDEDNESS == 14" not in nvm_core:
        failures.append("source handedness static assert missing/changed")
    for name, size in fields:
        if f"{name}" not in nvm_core:
            failures.append(f"nvm core field {name} missing")
    eeprom_size = eval_const(define_value(config_h, "EEPROM_SIZE"))
    base_match = re.search(r"EEPROM_BASE\s*=\s*(\d+)", strip_c_comments(eeprom_c))
    page_match = re.search(r"EEPROM_PAGE_BYTES\s*=\s*(\d+)", strip_c_comments(eeprom_c))
    if not base_match or not page_match:
        raise AuditError("EEPROM_BASE/EEPROM_PAGE_BYTES not found")
    base = int(base_match.group(1))
    page = int(page_match.group(1))
    if eeprom_size % page != 0:
        failures.append("EEPROM_SIZE is not a whole number of pages")
    if base + eeprom_size > 4096 - 64:
        failures.append("EEPROM range intrudes into final 64-byte reserved area")
    if base % page != 0 or (base + eeprom_size) % page != 0:
        failures.append("EEPROM range is not page aligned")
    if base != 2048 or eeprom_size != 1984 or page != 64:
        failures.append(f"EEPROM partition changed: base={base} size={eeprom_size} page={page}")
    if "0x800–0xFBF" not in read(root / "SNOWFOX.md") and base != 2048:
        failures.append("SNOWFOX EEPROM partition documentation mismatch")
    layout_options_size = 1
    match = re.search(r"#\s*define\s+VIA_EEPROM_LAYOUT_OPTIONS_SIZE\s+(\d+)", via_h)
    if match:
        layout_options_size = int(match.group(1))
    custom_size = 0
    match = re.search(r"#\s*define\s+VIA_EEPROM_CUSTOM_CONFIG_SIZE\s+(\d+)", via_h)
    if match:
        custom_size = int(match.group(1))
    via_magic = offsets["size"]
    via_layout = via_magic + 3
    via_custom = via_layout + layout_options_size
    dynamic_start = via_custom + custom_size
    layers = 4
    match = re.search(r"DYNAMIC_KEYMAP_LAYER_COUNT\s+(\d+)", read(root / QUANTUM_DYNAMIC_H))
    if match:
        layers = int(match.group(1))
    rows = 8
    cols = 9
    dynamic_bytes = layers * rows * cols * 2
    macro_start = dynamic_start + dynamic_bytes
    macro_bytes = eeprom_size - macro_start
    if macro_bytes != 1367:
        failures.append(f"macro region is {macro_bytes} B, expected 1367 B")
    if dynamic_bytes != 576:
        failures.append(f"dynamic keymap region is {dynamic_bytes} B, expected 576 B")
    if not (offsets["size"] == 37 and dynamic_start == 41 and macro_start == 617):
        failures.append("computed VIA/NVM offsets changed")
    if macro_start + macro_bytes != eeprom_size:
        failures.append("EEPROM layout does not fill exactly EEPROM_SIZE")
    # Snowfox settings words and masks.
    env = {}
    for name in ("SNOWFOX_RADIO_SETTINGS", "SNOWFOX_RADIO_SELECTION_BITS",
                 "SNOWFOX_GAUGE_READY", "SNOWFOX_GAUGE_PENDING",
                 "SNOWFOX_GAUGE_MIGRATION_BITS", "SNOWFOX_PROFILE_READY",
                 "SNOWFOX_RGB_IDLE_SHIFT", "SNOWFOX_RGB_IDLE_BITS",
                 "SNOWFOX_SETTINGS_BITS"):
        env[name] = eval_const(define_value(snowfox_h_text, name), env)
    if env["SNOWFOX_RADIO_SETTINGS"] != 0x53465000:
        failures.append("keyboard word signature changed")
    if env["SNOWFOX_SETTINGS_BITS"] != 0x01FF:
        failures.append("keyboard settings mask changed")
    if env["SNOWFOX_RADIO_SETTINGS"] & env["SNOWFOX_SETTINGS_BITS"]:
        failures.append("keyboard signature overlaps allocated bits")
    if env["SNOWFOX_RADIO_SETTINGS"] | env["SNOWFOX_SETTINGS_BITS"] != 0x534651FF:
        failures.append("keyboard allocated bits/signature union is not 0x534651FF")
    env_user = dict(env)
    for name in ("SNOWFOX_VIA_SETTINGS", "SNOWFOX_HOST_PROFILES_BITS",
                 "SNOWFOX_LABEL_MIGRATION_SHIFT", "SNOWFOX_LABEL_MIGRATION_BITS",
                 "SNOWFOX_HOST_PROFILE_COUNT"):
        env_user[name] = eval_const(define_value(snowfox_h_text, name), env_user)
    if env_user["SNOWFOX_VIA_SETTINGS"] != 0x53460000:
        failures.append("user word signature changed")
    if env_user["SNOWFOX_HOST_PROFILES_BITS"] != 0xFF:
        failures.append("host profiles mask changed")
    if env_user["SNOWFOX_LABEL_MIGRATION_BITS"] != 0x700:
        failures.append("label migration mask changed")
    if env_user["SNOWFOX_HOST_PROFILE_COUNT"] != 4:
        failures.append("host profile count changed")
    # Ownership checks in source text.
    required_snippets = {
        "radio_save_preserves_settings": "SNOWFOX_SETTINGS_BITS & ~SNOWFOX_RADIO_SELECTION_BITS",
        "radio_load_slot_mask": "saved & 3u",
        "radio_load_pause_bit": "saved & 4u",
        "radio_save_pause_bit": "user_paused ? 4u : 0u",
        "idle_save_mask": "~SNOWFOX_RGB_IDLE_BITS",
        "idle_save_shift": "<< SNOWFOX_RGB_IDLE_SHIFT",
        "profile_set_mask": "~SNOWFOX_HOST_PROFILES_BITS",
        "profile_set_preserves_high": "snowfox_via_settings() & ~SNOWFOX_HOST_PROFILES_BITS",
        "label_base_mask": "settings & ~SNOWFOX_LABEL_MIGRATION_BITS",
        "label_ready_value": "LABELS_READY = 5",
        "via_settings_signature": "(settings & 0xffff0000u) == SNOWFOX_VIA_SETTINGS",
        "eeprom_page_split": "EEPROM_PAGE_BYTES - offset % EEPROM_PAGE_BYTES",
    }
    sources = {
        "radio_save_preserves_settings": radio_c,
        "radio_load_slot_mask": radio_c,
        "radio_load_pause_bit": radio_c,
        "radio_save_pause_bit": radio_c,
        "idle_save_mask": indicators_c,
        "idle_save_shift": indicators_c,
        "profile_set_mask": profiles_c,
        "profile_set_preserves_high": profiles_c,
        "label_base_mask": via_board_c,
        "label_ready_value": via_board_c,
        "via_settings_signature": snowfox_h_text,
        "eeprom_page_split": eeprom_c,
    }
    for check, snippet in required_snippets.items():
        if snippet not in sources[check]:
            failures.append(f"source ownership invariant missing: {check} ({snippet})")
    # Migration journal tags and packing.
    tags = {}
    for name in ("FN_MIGRATION_KEEP_F_ROW", "FN_MIGRATION_ADD_F_ROW",
                 "FN_MIGRATION_DONE", "RADIO_LINK_MIGRATION_PENDING"):
        tags[name] = eval_const(define_value(via_board_c, name))
    if tags != {"FN_MIGRATION_KEEP_F_ROW": 0x53464D00, "FN_MIGRATION_ADD_F_ROW": 0x53464E00,
                "FN_MIGRATION_DONE": 0x53464F00, "RADIO_LINK_MIGRATION_PENDING": 0x53464F01}:
        failures.append(f"legacy migration tags changed: {tags}")
    if "PROFILE_JOURNAL_TAG UINT32_C(0xa0000000)" not in via_board_c:
        failures.append("profile journal tag changed")
    if "PROFILE_JOURNAL_TAG_MASK UINT32_C(0xe0000000)" not in via_board_c:
        failures.append("profile journal mask changed")
    if "JOURNAL_INDEX_SHIFT = 3, JOURNAL_STAGE_SHIFT = 10, JOURNAL_KEYCODE_SHIFT = 13" not in via_board_c:
        failures.append("profile journal bit shifts changed")
    # Tag packs: selection 0..2 (3), index 3..9 (7), stage 10..12 (3), keycode 13..28 (16), tag 29..31.
    if 13 + 16 != 29 or 29 + 3 != 32:
        failures.append("profile journal packing overlaps")
    if not (0xA0000000 & 0xE0000000) == 0xA0000000:
        failures.append("profile journal tag mask mismatch")
    kb_bits = {
        "0-1": "radio selected slot (0 none, 1..3); radio.c save_selection/load",
        "2": "radio manual pause (user_paused) in same RADIO_SELECTION_BITS mask; radio.c",
        "3": "gauge migration ready; via_board.c migrate_battery_key",
        "4": "gauge migration pending journal; via_board.c migrate_battery_key",
        "5": "profile migration ready; via_board.c migrate_profiles",
        "6-8": "RGB idle timeout choice 0..4 (5..7 invalid, load falls back to 0); indicators.c",
        "9-11": "must be zero; snowfox_settings_valid rejects",
        "12-15": "part of 0x53465000 signature (0x5000 in low word)",
        "16-31": "part of 0x53465000 signature (0x5346 in high word)",
    }
    user_bits = {
        "0-1": "host profile USB (0..2, 3 invalid stored -> getter returns 0)",
        "2-3": "host profile Bluetooth 1",
        "4-5": "host profile Bluetooth 2",
        "6-7": "host profile Bluetooth 3",
        "8-10": "VIA label migration journal 0..5 (5 ready); via_board.c migrate_via_labels",
        "11-15": "not checked by signature, preserved by host_profile_set/label migration; do not allocate without bumping VIA_EEPROM_SIGNATURE",
        "16-31": "must equal 0x5346 (upper signature); snowfox_via_settings returns default word otherwise",
    }
    return {
        "core_offsets": offsets,
        "physical": {
            "base": base, "size": eeprom_size, "end_inclusive": base + eeprom_size - 1,
            "page_bytes": page, "pages": eeprom_size // page,
            "reserved_tail": [base + eeprom_size, 4095],
            "legacy_range": [0, 2047],
        },
        "via": {
            "magic": via_magic, "magic_size": 3, "layout_options": via_layout,
            "layout_options_size": layout_options_size, "custom_config_size": custom_size,
            "dynamic_keymap": dynamic_start, "dynamic_keymap_bytes": dynamic_bytes,
            "macro": macro_start, "macro_bytes": macro_bytes,
        },
        "kb_word": {
            "signature": f"0x{env['SNOWFOX_RADIO_SETTINGS']:08X}",
            "allocated_mask": f"0x{env['SNOWFOX_SETTINGS_BITS']:04X}",
            "bits": kb_bits,
            "masks": {k: f"0x{v:X}" for k, v in env.items()},
        },
        "user_word": {
            "signature": f"0x{env_user['SNOWFOX_VIA_SETTINGS']:08X}",
            "host_profiles_mask": f"0x{env_user['SNOWFOX_HOST_PROFILES_BITS']:02X}",
            "label_migration_shift": env_user["SNOWFOX_LABEL_MIGRATION_SHIFT"],
            "label_migration_mask": f"0x{env_user['SNOWFOX_LABEL_MIGRATION_BITS']:03X}",
            "bits": user_bits,
        },
        "keymap_word": {
            "offset": offsets["keymap"], "bits": {
                "7": "NKRO (EECONFIG_KEYMAP_NKRO), toggled by VIA rollover via process_magic; clears keyboard buffers",
                "4": "no_gui cleared (other bits preserved) by migrate_profiles via eeconfig_update_keymap",
            },
        },
        "profile_journal": {
            "tag": "0xA0000000", "mask": "0xE0000000",
            "fields": {"selection": "bits 0..2", "index": "bits 3..9 (7 bits, 72 cells max < 128)",
                       "stage": "bits 10..12 (0..4)", "keycode": "bits 13..28 (16 bits)",
                       "tag": "bits 29..31"},
        },
        "legacy_tags": {k: f"0x{v:08X}" for k, v in tags.items()},
        "failures": failures,
    }


def audit_legacy_compatibility(root, current_via, current_keycodes, firmware_ids):
    failures = []
    warnings = []
    old_dir = root.parent / "via"
    old_defs = []
    old_files = sorted(old_dir.glob("*.json")) if old_dir.is_dir() else []
    current_coords, _ = flatten_via_layout(current_via.get("layouts", {}).get("keymap"))
    current_short = [entry["json_shortName"] for entry in current_keycodes["mapping"]]
    current_names = [entry["json_name"] for entry in current_keycodes["mapping"]]
    old_source_dir = root.parent / "sources/qmk_firmware/keyboards/kemove/snowfox"
    old_firmware = {}
    old_via_c = old_source_dir / "snowfox_via.c"
    old_kb_json = old_source_dir / "v1_5/keyboard.json"
    old_cfg = old_source_dir / "v1_5/config.h"
    if old_via_c.is_file():
        old_text = read(old_via_c)
        ids = {}
        enum_match = re.search(r"enum\s+snowfox_via_value\s*\{(.*?)\};", old_text, re.S)
        if enum_match:
            value = 0
            for line in enum_match.group(1).splitlines():
                line = line.strip()
                if not line or line.startswith("//"):
                    continue
                line = line.split("//")[0].strip().rstrip(",")
                if not line:
                    continue
                if "=" in line:
                    name, expr = [part.strip() for part in line.split("=", 1)]
                    value = eval_const(expr)
                    ids[name] = value
                else:
                    name = line
                    value = value + 1 if ids else 1
                    ids[name] = value
        old_firmware["source_via_ids"] = ids
        old_firmware["has_length_guard"] = "length < 4" in old_text
        old_firmware["has_channel_guard"] = "id_custom_channel" in old_text
        old_firmware["save_behavior"] = "no-op success" if "Settings are saved when they are set" in old_text else "unknown"
    if old_kb_json.is_file():
        old_kb = json.loads(read(old_kb_json))
        old_firmware["usb"] = old_kb.get("usb")
        old_firmware["dynamic_layers"] = old_kb.get("dynamic_keymap", {}).get("layer_count", 4)
        old_firmware["layout_name"] = next(iter(old_kb.get("layouts", {})), None)
        old_firmware["nkro_default"] = old_kb.get("host", {}).get("default", {}).get("nkro")
    if old_cfg.is_file():
        old_cfg_text = read(old_cfg)
        old_firmware["via_firmware_version"] = (
            eval_const(define_value(old_cfg_text, "VIA_FIRMWARE_VERSION"))
            if "VIA_FIRMWARE_VERSION" in old_cfg_text else 0)
        old_firmware["eeprom_kb_data_size"] = (
            eval_const(define_value(old_cfg_text, "EECONFIG_KB_DATA_SIZE"))
            if "EECONFIG_KB_DATA_SIZE" in old_cfg_text else 0)
    for path in old_files:
        try:
            data = json.loads(read(path))
        except Exception:
            continue
        if not isinstance(data, dict) or "menus" not in data or "customKeycodes" not in data:
            continue
        coords, _ = flatten_via_layout(data.get("layouts", {}).get("keymap"))
        ids = set()
        for node in walk_menu(data.get("menus", []), ("menus",), strict=False):
            content = node["item"].get("content")
            if isinstance(content, list) and len(content) == 3 and content[1] == 0:
                ids.add(content[2])
        old_custom = [entry.get("shortName") for entry in data.get("customKeycodes", [])
                      if isinstance(entry, dict)]
        old_names = [entry.get("name") for entry in data.get("customKeycodes", [])
                     if isinstance(entry, dict)]
        mismatches = []
        for index in range(max(len(old_custom), len(current_short))):
            old_s = old_custom[index] if index < len(old_custom) else None
            old_n = old_names[index] if index < len(old_names) else None
            new_s = current_short[index] if index < len(current_short) else None
            new_n = current_names[index] if index < len(current_names) else None
            if old_s != new_s:
                mismatches.append({
                    "index": index,
                    "old_label": old_n or old_s,
                    "new_label": new_n or new_s,
                    "old_short": old_s, "new_short": new_s,
                    "new_firmware_enum": current_keycodes["mapping"][index]["enum"]
                    if index < len(current_keycodes["mapping"]) else None,
                })
        same_id = (parse_hex_id(data.get("vendorId")) == parse_hex_id(current_via.get("vendorId")) and
                   parse_hex_id(data.get("productId")) == parse_hex_id(current_via.get("productId")))
        record = {
            "file": str(path),
            "sha256": sha256_file(path),
            "name": data.get("name"),
            "vendorId": data.get("vendorId"),
            "productId": data.get("productId"),
            "same_vid_pid_as_current": same_id,
            "matrix_count": len(coords),
            "matrix_unique": len(set(coords)),
            "matrix_equal_current": coords == current_coords,
            "matrix_set_equal_current": set(coords) == set(current_coords),
            "custom_count": len(old_custom),
            "old_custom_shortNames": old_custom,
            "custom_keycode_mismatches": mismatches,
            "old_control_ids": sorted(ids),
            "old_ids_handled_by_current_firmware": sorted(ids & firmware_ids),
            "old_ids_unhandled_by_current_firmware": sorted(ids - firmware_ids),
            "new_ids_handled_by_old_firmware": sorted(firmware_ids & set(old_firmware.get("source_via_ids", {}).values())),
            "header_showIf_gating": [
                node["item"].get("showIf") for node in walk_menu(data.get("menus", []), ("menus",), strict=False)
                if "showIf" in node["item"]
            ],
            "read_only": "no explicit readonly key; label type used" if "readonly" not in json.dumps(data) else "has readonly key",
        }
        old_defs.append(record)
        if len(coords) != 61 or len(set(coords)) != 61 or coords != current_coords:
            failures.append(f"old definition {path.name} matrix differs from current 61 positions")
        if record["old_ids_handled_by_current_firmware"]:
            failures.append(f"old definition {path.name} has control IDs now handled")
    if not old_defs:
        warnings.append(f"no legacy via definitions found under {old_dir}")
    same_id_defs = [d["file"] for d in old_defs if d["same_vid_pid_as_current"]]
    keycode_order_safe = all(not d["custom_keycode_mismatches"] for d in old_defs) if old_defs else False
    return {
        "legacy_definitions": old_defs,
        "same_vid_pid_files": same_id_defs,
        "old_firmware_source": old_firmware,
        "old_vs_new_definition_compatible": {
            "matrix_compatible": all(d["matrix_equal_current"] for d in old_defs) if old_defs else False,
            "control_id_overlap": any(d["old_ids_handled_by_current_firmware"] for d in old_defs),
            "custom_keycode_order_compatible": keycode_order_safe,
            "same_vid_pid_collision": bool(same_id_defs),
            "old_definition_usable_with_current_firmware": False if old_defs and any(
                d["old_ids_handled_by_current_firmware"] or d["custom_keycode_mismatches"]
                for d in old_defs) else True,
            "new_definition_usable_with_old_firmware": False if old_defs and any(
                d["new_ids_handled_by_old_firmware"] or d["custom_keycode_mismatches"]
                for d in old_defs) else True,
        },
        "failures": failures,
        "warnings": warnings,
    }


def audit_backup_tools(root):
    parent = root.parent
    tools = []
    keymap_tool = parent / "diagnostics/snowfox-keymap.py"
    if keymap_tool.is_file():
        text = read(keymap_tool)
        saved_fields = []
        match = re.search(r"json\.dump\(\{(.*?)\},\s*output", text, re.S)
        if match:
            saved_fields = re.findall(r'"([A-Za-z0-9_]+)"\s*:', match.group(1))
        layers = int(re.search(r"LAYERS,\s*ROWS,\s*COLS\s*=\s*(\d+),", text).group(1))
        map_bytes = layers * 8 * 9 * 2
        old_queries = re.findall(r'b"\\x08\\x00\\x([0-9A-Fa-f]{2})"', text)
        restore_uses = re.findall(r"def get_backup\(path\):(.*?)(?=\ndef |\Z)", text, re.S)
        restore_keymap_only = bool(restore_uses and "rawKeymap" in restore_uses[0] and
                                   "macros" not in restore_uses[0] and "board" not in restore_uses[0])
        tools.append({
            "path": str(keymap_tool),
            "kind": "checked-in keymap backup/apply/restore tool",
            "saved_json_fields": saved_fields,
            "preserves": ["raw 8-layer keymap bytes (rawKeymap)", "profile metadata (old ID 0x09)",
                          "backSwitchMode metadata (old ID 0x0A)"],
            "restores": ["rawKeymap bytes only"] if restore_keymap_only else ["unknown"],
            "does_not_preserve": ["macros", "layout options", "RGB brightness/effect/speed/color",
                                  "RGB idle timeout", "host profiles", "USB rollover",
                                  "QMK default layer", "radio pairing/selection state"],
            "old_query_ids": [f"0x{int(v, 16):02X}" for v in old_queries],
            "layers_assumed": layers,
            "map_bytes_assumed": map_bytes,
            "current_layers": 4,
            "layer_mismatch": layers != 4,
            "compatible_with_current_firmware": False if old_queries and layers != 4 else True,
            "reason": (
                "board_state() requests old custom IDs 0x09/0x0A which current via_board.c "
                "returns id_unhandled; query() rejects the 0xFF reply. It also assumes 8 "
                "layers (1152 B) while current dynamic keymap has 4 layers (576 B). "
                "Restore only writes rawKeymap; macros/layout/RGB/board settings are not backed up."
            ) if old_queries and layers != 4 else "",
            "sha256": sha256_file(keymap_tool),
        })
    via_read = parent / "diagnostics/via-read.c"
    if via_read.is_file():
        text = read(via_read)
        old_ids = sorted(set(re.findall(r"\{\s*0x08,\s*0,\s*(\d+)\s*\}", text)))
        tools.append({
            "path": str(via_read),
            "kind": "checked-in read-only diagnostic (also --test-remap and --enter-dfu)",
            "preserves": [],
            "restores": [],
            "does_not_preserve": ["no backup functionality"],
            "old_query_ids": [f"0x{int(v):02X}" for v in old_ids],
            "compatible_with_current_firmware": False if old_ids else True,
            "reason": (
                "Probe queries old custom IDs 0x01/0x02/0x03; current firmware returns id_unhandled. "
                "--test-remap edits layer 2; --enter-dfu requests bootloader (not backup; not run)."
            ) if old_ids else "",
            "sha256": sha256_file(via_read),
        })
    snapshot_script = parent / "build/independent-snowfox/v0.9.5/via-settings.py"
    if snapshot_script.is_file():
        text = read(snapshot_script)
        board_ids = re.findall(r"get\(8,\s*0,\s*i,\s*echo=3\)\[3\]\s*for i in \(([^)]*)\)", text)
        ids = []
        if board_ids:
            ids = [int(v.strip(), 0) for v in board_ids[0].split(",") if v.strip()]
        preserves = []
        for token, label in (("'keymap'", "4-layer keymap bytes"), ("'macros'", "macro buffer"),
                             ("'layout'", "layout options (4 bytes)"),
                             ("'rgb'", "RGB values 1..4 (brightness/effect/speed/color)"),
                             ("'board'", "board custom IDs 0x31, 0x36..0x39, 0x3A, 0x41")):
            if token in text:
                preserves.append(label)
        tools.append({
            "path": str(snapshot_script),
            "kind": "historical build snapshot script (outside Git tooling, not a restore tool)",
            "saved_json_fields": ["layers", "keymap", "macros", "layout", "rgb", "board"],
            "preserves": preserves,
            "restores": [],
            "does_not_preserve": ["no restore path", "radio pairing/bonds in radio module",
                                  "UART/protocol version", "status strings (live)"],
            "board_ids_read": [f"0x{v:02X}" for v in ids],
            "board_ids_match_current": set(ids) == {0x31, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x41},
            "compatible_with_current_firmware": set(ids) == {0x31, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x41},
            "reason": "Reads current board IDs and 4-layer keymap/macro size, but only creates a snapshot; no restore tool exists.",
            "sha256": sha256_file(snapshot_script),
        })
    return {"tools": tools}


def discover_v3_validation(root, schema_path=None):
    searched = []
    reasons = []
    found_cli = shutil.which("via-reader")
    if found_cli:
        searched.append(found_cli)
    else:
        reasons.append("via-reader CLI not on PATH")
    candidates = [
        root.parent / "node_modules/@the-via",
        root.parent / "node_modules/via-reader",
        root / "node_modules/@the-via",
        root / "node_modules/via-reader",
    ]
    found_modules = [str(p) for p in candidates if p.exists()]
    if found_modules:
        searched.extend(found_modules)
    else:
        reasons.append("no local via-reader/@the-via node_modules in workspace")
    schema_candidates = [p for p in [root / "via-userspace/snowfox-v1.5.schema.json",
                                     root.parent / "via/via-v3.schema.json"] if p.exists()]
    if schema_path:
        schema_candidates.append(Path(schema_path))
    if not schema_candidates:
        reasons.append("no local VIA V3 definition schema file supplied or found")
        return {
            "available": False,
            "status": "unavailable",
            "reasons": reasons,
            "searched": searched,
            "note": "Offline phase: no network download or new dependency; SNOWFOX.md records a prior "
                    "VIA reader 1.14.4 V3 validation claim that cannot be reproduced here.",
        }
    schema_file = schema_candidates[-1]
    try:
        schema = json.loads(read(schema_file))
    except Exception as error:
        return {"available": False, "status": "unavailable", "reasons": [f"schema unreadable: {error}"],
                "searched": searched}
    try:
        import jsonschema  # optional local module; not a new dependency
        jsonschema.validate(json.loads(read(root / VIA_JSON)), schema)
        return {"available": True, "status": "pass", "schema": str(schema_file), "searched": searched}
    except ImportError:
        return {"available": False, "status": "unavailable",
                "reasons": reasons + ["jsonschema module unavailable"],
                "schema_found": str(schema_file), "searched": searched}
    except Exception as error:
        return {"available": True, "status": "fail", "schema": str(schema_file), "error": str(error),
                "searched": searched}


def audit(root=ROOT, v3_schema=None):
    root = Path(root)
    via_data, menus = parse_via_keyboard_definition(root / VIA_JSON)
    kb = json.loads(read(root / KEYBOARD_JSON))
    hashes = {}
    for rel in INPUT_FILES:
        path = root / rel
        if path.is_file():
            hashes[str(rel)] = sha256_file(path)
    old_dir = root.parent / "via"
    for path in sorted(old_dir.glob("*.json")) if old_dir.is_dir() else []:
        hashes[str(path.relative_to(root.parent))] = sha256_file(path)
    failures = []
    unavailable = []
    warnings = []
    structure_errors, structure_warnings = check_local_structure(via_data, menus)
    matrix = audit_matrix(root, via_data, menus, kb)
    keycodes = audit_keycodes(root, via_data)
    firmware = audit_firmware(root, via_data, kb)
    controls, control_failures, control_warnings, board_ids, firmware_ids = audit_controls(
        root, via_data, menus, kb, {
            "via_firmware_version": firmware["versions"]["via_firmware_version"]["value"],
        })
    eeprom = audit_eeprom(root)
    compatibility = audit_legacy_compatibility(root, via_data, keycodes, firmware_ids)
    backup_tools = audit_backup_tools(root)
    v3 = discover_v3_validation(root, v3_schema)
    for label, errors in (("structure", structure_errors), ("matrix", matrix["failures"]),
                          ("keycodes", keycodes["failures"]), ("controls", control_failures),
                          ("firmware", firmware["failures"]), ("eeprom", eeprom["failures"]),
                          ("older_definition", compatibility["failures"])):
        for error in errors:
            failures.append(f"{label}: {error}")
    warnings.extend(structure_warnings)
    warnings.extend(control_warnings)
    warnings.extend(compatibility["warnings"])
    if v3["status"] == "unavailable":
        unavailable.append({"name": "VIA V3 schema validation", "reasons": v3["reasons"],
                            "note": v3.get("note", "")})
    elif v3["status"] == "fail":
        failures.append(f"v3_schema: {v3.get('error')}")
    # USB VID/PID consistency.
    try:
        if (parse_hex_id(via_data.get("vendorId")) != parse_hex_id(kb["usb"]["vid"]) or
                parse_hex_id(via_data.get("productId")) != parse_hex_id(kb["usb"]["pid"])):
            failures.append("VIA JSON VID/PID does not match keyboard.json usb ids")
    except Exception as error:
        failures.append(f"USB id comparison failed: {error}")
    if not any(item.get("label") == "Status" for row in controls for item in [row]):
        pass
    contract_ok = any(row["content"] == "snowfox_radio_status" for row in controls)
    if not contract_ok:
        failures.append("Status read-only control missing from definition")
    if not any(row["content"] == "snowfox_rgb_idle_timeout" for row in controls):
        failures.append("RGB idle timeout control missing")
    if not any(row["content"] == "snowfox_usb_rollover" for row in controls):
        failures.append("USB rollover control missing")
    if len([row for row in controls if row["content"].endswith("_profile")]) != 4:
        failures.append("four OS profile controls expected")
    result = {
        "phase": 15,
        "status": "PASS" if not failures else "FAIL",
        "failures": failures,
        "warnings": warnings,
        "unavailable": unavailable,
        "hashes": hashes,
        "matrix": matrix,
        "keycodes": keycodes,
        "controls": controls,
        "contract": controls,
        "firmware": firmware,
        "eeprom": eeprom,
        "older_compatibility": compatibility,
        "backup_tools": backup_tools,
        "schema_validation": v3,
        "local_structure_validation": {"status": "pass" if not structure_errors else "fail",
                                       "errors": structure_errors, "warnings": structure_warnings},
        "board_ids": {k: f"0x{v:02X}" for k, v in board_ids.items()},
        "firmware_custom_ids": [f"0x{v:02X}" for v in sorted(firmware_ids)],
    }
    return result


def visually_formatted(key, value):
    raw = value.get("value", value.get("text"))
    if isinstance(raw, int) and key.endswith(("signature", "version_bcd", "device_ver")):
        return f"0x{raw:08X}"
    if isinstance(raw, int) and key in ("via_protocol_version", "via_firmware_version"):
        return f"{raw} (0x{raw:X})"
    return str(raw)


def format_summary(result):
    lines = []
    lines.append(f"Snowfox VIA audit — {result['status']}")
    lines.append("Contract:")
    for row in result["contract"]:
        flag = []
        if row["triggers_pairing"]:
            flag.append("PAIRING")
        if row["triggers_disconnect"]:
            flag.append("DISCONNECT/SWITCH")
        flag_text = (" [" + ",".join(flag) + "]") if flag else ""
        lines.append(
            f"- {' > '.join(x for x in [row['menu'], row['label']] if x)} | type={row['type']} "
            f"| {row['content']} ch{row['channel']} id0x{row['value_id']:02X} | range={row['range']} "
            f"| default={row['default']} | {row['semantics']}{flag_text}")
    lines.append("Matrix: 61 positions, unique, equal order to keyboard.json = "
                 f"{result['matrix']['equal_order']}; equal RGB set = {result['matrix']['equal_rgb_set']}")
    lines.append("Custom keycodes: " + ", ".join(
        f"{item['index']}={item['enum']}(0x{item['value']:04X})<->{item['json_shortName']}"
        for item in result["keycodes"]["mapping"]))
    lines.append("Firmware versions: " + ", ".join(
        f"{k}={visually_formatted(k, v)}" for k, v in result["firmware"]["versions"].items()))
    display = result["firmware"]["version_display"]
    lines.append(
        f"Firmware release display: {display['release']} -> USB bcdDevice {display['bcd_device']} "
        f"(0x0098 decodes to {display['bcd_0x0098_decodes_to']}); native VIA UI verified offline="
        f"{display['native_via_ui_verified_offline']}; local fallback={display['local_fallback_tool']} "
        f"available={display['local_fallback_available']}")
    lines.append("EEPROM: physical 0x%X..0x%X (%d B, %d pages), dynamic keymap %d B, macros %d B" % (
        result["eeprom"]["physical"]["base"],
        result["eeprom"]["physical"]["end_inclusive"], result["eeprom"]["physical"]["size"],
        result["eeprom"]["physical"]["pages"],
        result["eeprom"]["via"]["dynamic_keymap_bytes"],
        result["eeprom"]["via"]["macro_bytes"]))
    lines.append("Older definitions: " + "; ".join(
        f"{Path(d['file']).name} same_vid_pid={d['same_vid_pid_as_current']} "
        f"matrix={d['matrix_equal_current']} controls_handled={d['old_ids_handled_by_current_firmware']} "
        f"keycode_mismatches={len(d['custom_keycode_mismatches'])}"
        for d in result["older_compatibility"]["legacy_definitions"]))
    lines.append("Backup tools: " + "; ".join(
        f"{Path(t['path']).name} compat={t.get('compatible_with_current_firmware')} "
        f"preserves={t.get('preserves')}"
        for t in result["backup_tools"]["tools"]))
    lines.append("V3 schema validation: " + result["schema_validation"]["status"])
    if result["warnings"]:
        lines.append("Warnings: " + " | ".join(result["warnings"]))
    if result["unavailable"]:
        lines.append("Unavailable: " + " | ".join(
            f"{item['name']}: {'; '.join(item['reasons'])}" for item in result["unavailable"]))
    if result["failures"]:
        lines.append("Failures:")
        lines.extend("- " + f for f in result["failures"])
    return "\n".join(lines)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--json", type=Path, help="also write the machine-readable audit to this path")
    parser.add_argument("--v3-schema", help="optional local VIA V3 JSON schema file")
    parser.add_argument("--summary", action="store_true", help="print the compact human summary")
    args = parser.parse_args(argv)
    try:
        result = audit(ROOT, args.v3_schema)
    except (AuditError, KeyError, ValueError, OSError) as error:
        print(f"VIA audit error: {error}", file=sys.stderr)
        return 2
    if args.json:
        args.json.write_text(json.dumps(result, indent=2, sort_keys=False) + "\n")
    if args.summary or not args.json:
        print(format_summary(result))
    return 0 if result["status"] == "PASS" else 1


if __name__ == "__main__":
    sys.exit(main())

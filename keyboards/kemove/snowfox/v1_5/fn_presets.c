// SPDX-License-Identifier: GPL-2.0-or-later
#include QMK_KEYBOARD_H
#include "dynamic_keymap.h"
#include "keymap_introspection.h"
#include "snowfox.h"
#include "fn_presets.h"

// Classic: the port's verified v0.3.5-lineage factory-style Fn map (the old_fn
// migration reference), adapted to the current layer indices and keycodes.
// Deliberate, documented deviations from that reference:
//   - Fn+V stays transparent (factory V was unused; the v0.4.0 BT_LINK addition
//     and the Enhanced screenshot are not factory-style).
//   - Fn+B keeps SNOWFOX_UPDATE, the current verified closed-case DFU recovery
//     shortcut, instead of the reference QK_BOOT (stock LPC Fn+B is unknown).
//   - Fn+Space uses SNOWFOX_F_ROW_LOCK, the current F-row lock keycode, so the
//     amber lock indicator works (factory used a plain toggle).
//   - Fn+Q/W select the Mac/Windows layouts and Fn+] is Caps Lock. The base
//     Caps key is Fn, so Classic would otherwise have no Caps Lock or switch.
// Unresolved factory cells stay disabled/transparent: E/R/T are XXXXXXX,
// Fn+Y/N are transparent. Reset keeps the shared guarded
// SNOWFOX_RESET handler (3 s hold, release with Fn still active).
const uint16_t snowfox_fn_classic[MATRIX_ROWS][MATRIX_COLS] = LAYOUT_60_ansi(
    KC_GRV,        KC_F1,        KC_F2,        KC_F3,        KC_F4,   KC_F5,   KC_F6,   KC_F7,   KC_F8,   KC_F9,   KC_F10,  KC_F11,  KC_F12,  RM_TOGG,
    SNOWFOX_RESET, SNOWFOX_PROFILE_MAC, SNOWFOX_PROFILE_WINDOWS, XXXXXXX, XXXXXXX, XXXXXXX, _______, KC_PSCR, KC_SCRL, KC_PAUS, RM_VALD, RM_VALU, KC_CAPS, RM_NEXT,
    RM_HUEU,       KC_MPLY,      KC_MPRV,      KC_MNXT,      KC_MUTE, KC_VOLD, KC_VOLU, KC_INS,  KC_HOME, KC_PGUP, RM_SPDD, RM_SPDU, _______,
    _______,       SNOWFOX_BT_1, SNOWFOX_BT_2, SNOWFOX_BT_3, _______, SNOWFOX_UPDATE, _______, KC_DEL, KC_END, KC_PGDN, KC_UP, SNOWFOX_BATTERY,
    _______,       GU_TOGG,      _______,                            SNOWFOX_F_ROW_LOCK,              KC_LEFT, KC_DOWN, KC_RGHT, _______
);

static uint16_t preset_cell(uint8_t preset, uint8_t row, uint8_t col) {
    if (preset == SNOWFOX_FN_CLASSIC) {
        return snowfox_fn_classic[row][col];
    }
    // Enhanced is the compiled Fn layer; no duplicate runtime table.
    return keycode_at_keymap_location_raw(SNOWFOX_FN, row, col);
}

bool snowfox_fn_preset_apply(uint8_t preset) {
    if (preset != SNOWFOX_FN_CLASSIC && preset != SNOWFOX_FN_ENHANCED) {
        return false;
    }
    for (uint8_t row = 0; row < MATRIX_ROWS; ++row) {
        for (uint8_t col = 0; col < MATRIX_COLS; ++col) {
            const uint16_t target = preset_cell(preset, row, col);
            if (dynamic_keymap_get_keycode(SNOWFOX_FN, row, col) != target) {
                dynamic_keymap_set_keycode(SNOWFOX_FN, row, col, target);
                if (dynamic_keymap_get_keycode(SNOWFOX_FN, row, col) != target) {
                    return false;
                }
            }
        }
    }
    return true;
}

uint8_t snowfox_fn_preset_current(void) {
    bool classic = true;
    bool enhanced = true;
    for (uint8_t row = 0; row < MATRIX_ROWS; ++row) {
        for (uint8_t col = 0; col < MATRIX_COLS; ++col) {
            const uint16_t live = dynamic_keymap_get_keycode(SNOWFOX_FN, row, col);
            if (live != snowfox_fn_classic[row][col]) {
                classic = false;
            }
            if (live != keycode_at_keymap_location_raw(SNOWFOX_FN, row, col)) {
                enhanced = false;
            }
        }
    }
    if (classic) {
        return SNOWFOX_FN_CLASSIC;
    }
    if (enhanced) {
        return SNOWFOX_FN_ENHANCED;
    }
    return SNOWFOX_FN_CUSTOM;
}

void snowfox_fn_preset_install_fresh(void) {
    snowfox_fn_preset_apply(SNOWFOX_FN_CLASSIC);
}

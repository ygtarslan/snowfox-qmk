// SPDX-License-Identifier: GPL-2.0-or-later
#include QMK_KEYBOARD_H
#include "snowfox.h"

const uint16_t PROGMEM keymaps[][MATRIX_ROWS][MATRIX_COLS] = {
    [SNOWFOX_WINDOWS] = LAYOUT_60_ansi(
        QK_GESC, KC_1,    KC_2,    KC_3,    KC_4,    KC_5,    KC_6,    KC_7,    KC_8,    KC_9,    KC_0,    KC_MINS, KC_EQL,  KC_BSPC,
        KC_TAB,  KC_Q,    KC_W,    KC_E,    KC_R,    KC_T,    KC_Y,    KC_U,    KC_I,    KC_O,    KC_P,    KC_LBRC, KC_RBRC, KC_BSLS,
        MO(SNOWFOX_FN), KC_A, KC_S, KC_D,   KC_F,    KC_G,    KC_H,    KC_J,    KC_K,    KC_L,    KC_SCLN, KC_QUOT, KC_ENT,
        KC_LSFT, KC_Z,    KC_X,    KC_C,    KC_V,    KC_B,    KC_N,    KC_M,    KC_COMM, KC_DOT,  KC_SLSH, KC_RSFT,
        KC_LCTL, KC_LGUI, KC_LALT,                            KC_SPC,                            KC_RALT, KC_APP,  KC_RCTL, MO(SNOWFOX_FN)
    ),
    [SNOWFOX_MAC] = LAYOUT_60_ansi(
        QK_GESC, KC_1,    KC_2,    KC_3,    KC_4,    KC_5,    KC_6,    KC_7,    KC_8,    KC_9,    KC_0,    KC_MINS, KC_EQL,  KC_BSPC,
        KC_TAB,  KC_Q,    KC_W,    KC_E,    KC_R,    KC_T,    KC_Y,    KC_U,    KC_I,    KC_O,    KC_P,    KC_LBRC, KC_RBRC, KC_BSLS,
        MO(SNOWFOX_FN), KC_A, KC_S, KC_D,   KC_F,    KC_G,    KC_H,    KC_J,    KC_K,    KC_L,    KC_SCLN, KC_QUOT, KC_ENT,
        KC_LSFT, KC_Z,    KC_X,    KC_C,    KC_V,    KC_B,    KC_N,    KC_M,    KC_COMM, KC_DOT,  KC_SLSH, KC_RSFT,
        KC_LCTL, KC_LALT, KC_LGUI,                            KC_SPC,                            KC_RGUI, KC_RALT, KC_RCTL, MO(SNOWFOX_FN)
    ),
    [SNOWFOX_FN] = LAYOUT_60_ansi(
        KC_GRV,  KC_F1,            KC_F2,                KC_F3,           KC_F4,              KC_F5,   KC_F6,   KC_F7,   KC_F8,   KC_F9,   KC_F10, KC_F11, KC_F12, KC_DEL,
        KC_CAPS, SNOWFOX_PROFILE_MAC, SNOWFOX_PROFILE_WINDOWS, SNOWFOX_BT_LINK, SNOWFOX_RESET, _______, KC_INS, KC_HOME, KC_UP, KC_END, KC_PGUP, RM_VALD, RM_VALU, RM_TOGG,
        _______, KC_MPRV,          KC_MPLY,              KC_MNXT,         KC_MUTE,            KC_VOLD, KC_VOLU, KC_LEFT, KC_DOWN, KC_RGHT, KC_PGDN, RM_HUEU, _______,
        _______, SNOWFOX_BT_1,     SNOWFOX_BT_2,         SNOWFOX_BT_3,    SNOWFOX_SCREENSHOT, SNOWFOX_UPDATE, RM_SPDD, RM_SPDU, RM_PREV, RM_NEXT, KC_UP, SNOWFOX_BATTERY,
        _______, _______,          _______,                                          SNOWFOX_F_ROW_LOCK,                 KC_LEFT, KC_DOWN, KC_RGHT, _______
    ),
    [SNOWFOX_F_ROW] = LAYOUT_60_ansi(
        _______, KC_F1,   KC_F2,   KC_F3,   KC_F4,   KC_F5,   KC_F6,   KC_F7,   KC_F8,   KC_F9,   KC_F10,  KC_F11,  KC_F12,  _______,
        _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______,
        _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______,
        _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______,
        _______, _______, _______,                            _______,                            _______, _______, _______, _______
    ),
};

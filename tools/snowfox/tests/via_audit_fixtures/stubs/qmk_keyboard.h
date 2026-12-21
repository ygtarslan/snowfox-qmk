// SPDX-License-Identifier: GPL-2.0-or-later
/* Fake QMK umbrella header for the Phase 15 VIA contract harness.
 * Compiles the real board via_board.c and profiles.c against minimised QMK
 * surfaces; fake perimeter functions live in via_harness.c. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifndef ARRAY_SIZE
#    define ARRAY_SIZE(array) (sizeof(array) / sizeof((array)[0]))
#endif
#ifndef MIN
#    define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif

#define MATRIX_ROWS 8
#define MATRIX_COLS 9

typedef uint16_t layer_state_t;

/* Keycode ranges used by via_board.c (matches quantum/keycodes.h). */
#define QK_LAYER_TAP 0x4000
#define QK_LAYER_TAP_MAX 0x4FFF
#define QK_LAYER_MOD 0x5000
#define QK_LAYER_MOD_MAX 0x51FF
#define QK_TO 0x5200
#define QK_TO_MAX 0x521F
#define QK_MOMENTARY 0x5220
#define QK_MOMENTARY_MAX 0x523F
#define QK_DEF_LAYER 0x5240
#define QK_DEF_LAYER_MAX 0x525F
#define QK_TOGGLE_LAYER 0x5260
#define QK_TOGGLE_LAYER_MAX 0x527F
#define QK_ONE_SHOT_LAYER 0x5280
#define QK_ONE_SHOT_LAYER_MAX 0x529F
#define QK_LAYER_TAP_TOGGLE 0x52C0
#define QK_LAYER_TAP_TOGGLE_MAX 0x52DF
#define QK_PERSISTENT_DEF_LAYER 0x52E0
#define QK_PERSISTENT_DEF_LAYER_MAX 0x52FF
#define QK_KB_0 0x7E00
#define QK_KB_1 0x7E01
#define QK_KB_2 0x7E02
#define QK_KB_3 0x7E03
#define QK_KB_4 0x7E04
#define QK_KB_5 0x7E05
#define QK_KB_6 0x7E06
#define QK_KB_7 0x7E07
#define QK_KB_8 0x7E08
#define QK_KB_9 0x7E09
#define QK_KB_10 0x7E0A

#define IS_QK_LAYER_TAP(code) ((code) >= QK_LAYER_TAP && (code) <= QK_LAYER_TAP_MAX)
#define IS_QK_LAYER_MOD(code) ((code) >= QK_LAYER_MOD && (code) <= QK_LAYER_MOD_MAX)
#define IS_QK_TO(code) ((code) >= QK_TO && (code) <= QK_TO_MAX)
#define IS_QK_MOMENTARY(code) ((code) >= QK_MOMENTARY && (code) <= QK_MOMENTARY_MAX)
#define IS_QK_DEF_LAYER(code) ((code) >= QK_DEF_LAYER && (code) <= QK_DEF_LAYER_MAX)
#define IS_QK_PERSISTENT_DEF_LAYER(code) ((code) >= QK_PERSISTENT_DEF_LAYER && (code) <= QK_PERSISTENT_DEF_LAYER_MAX)
#define IS_QK_TOGGLE_LAYER(code) ((code) >= QK_TOGGLE_LAYER && (code) <= QK_TOGGLE_LAYER_MAX)
#define IS_QK_ONE_SHOT_LAYER(code) ((code) >= QK_ONE_SHOT_LAYER && (code) <= QK_ONE_SHOT_LAYER_MAX)
#define IS_QK_LAYER_TAP_TOGGLE(code) ((code) >= QK_LAYER_TAP_TOGGLE && (code) <= QK_LAYER_TAP_TOGGLE_MAX)

#define MO(layer) (QK_MOMENTARY | ((layer) & 0x1F))
#define TG(layer) (QK_TOGGLE_LAYER | ((layer) & 0x1F))
#define DF(layer) (QK_DEF_LAYER | ((layer) & 0x1F))
#define PDF(layer) (QK_PERSISTENT_DEF_LAYER | ((layer) & 0x1F))
#define TO(layer) (QK_TO | ((layer) & 0x1F))
#define OSL(layer) (QK_ONE_SHOT_LAYER | ((layer) & 0x1F))
#define TT(layer) (QK_LAYER_TAP_TOGGLE | ((layer) & 0x1F))

#define KC_NO 0x0000
#define KC_TRNS 0x0001
#define KC_A 0x04
#define KC_B 0x05
#define KC_C 0x06
#define KC_D 0x07
#define KC_E 0x08
#define KC_F 0x09
#define KC_G 0x0A
#define KC_H 0x0B
#define KC_I 0x0C
#define KC_J 0x0D
#define KC_K 0x0E
#define KC_L 0x0F
#define KC_M 0x10
#define KC_N 0x11
#define KC_O 0x12
#define KC_P 0x13
#define KC_Q 0x14
#define KC_R 0x15
#define KC_S 0x16
#define KC_T 0x17
#define KC_U 0x18
#define KC_V 0x19
#define KC_W 0x1A
#define KC_X 0x1B
#define KC_Y 0x1C
#define KC_Z 0x1D
#define KC_1 0x1E
#define KC_2 0x1F
#define KC_3 0x20
#define KC_4 0x21
#define KC_5 0x22
#define KC_6 0x23
#define KC_7 0x24
#define KC_8 0x25
#define KC_9 0x26
#define KC_0 0x27
#define KC_ENT 0x28
#define KC_ESC 0x29
#define KC_BSPC 0x2A
#define KC_TAB 0x2B
#define KC_SPC 0x2C
#define KC_MINS 0x2D
#define KC_EQL 0x2E
#define KC_LBRC 0x2F
#define KC_RBRC 0x30
#define KC_BSLS 0x31
#define KC_SCLN 0x33
#define KC_QUOT 0x34
#define KC_GRV 0x35
#define KC_COMM 0x36
#define KC_DOT 0x37
#define KC_SLSH 0x38
#define KC_CAPS 0x39
#define KC_F1 0x3A
#define KC_F2 0x3B
#define KC_F3 0x3C
#define KC_F4 0x3D
#define KC_F5 0x3E
#define KC_F6 0x3F
#define KC_F7 0x40
#define KC_F8 0x41
#define KC_F9 0x42
#define KC_F10 0x43
#define KC_F11 0x44
#define KC_F12 0x45
#define KC_PSCR 0x46
#define KC_SCRL 0x47
#define KC_PAUS 0x48
#define KC_INS 0x49
#define KC_HOME 0x4A
#define KC_PGUP 0x4B
#define KC_DEL 0x4C
#define KC_END 0x4D
#define KC_PGDN 0x4E
#define KC_RGHT 0x4F
#define KC_LEFT 0x50
#define KC_DOWN 0x51
#define KC_UP 0x52
#define KC_APP 0x65
#define KC_MPLY 0x00A9
#define KC_MPRV 0x00AC
#define KC_MNXT 0x00B5
#define KC_MUTE 0x00A8
#define KC_VOLD 0x00AE
#define KC_VOLU 0x00AF
#define KC_LCTL 0x00E0
#define KC_LSFT 0x00E1
#define KC_LALT 0x00E2
#define KC_LGUI 0x00E3
#define KC_RCTL 0x00E4
#define KC_RSFT 0x00E5
#define KC_RALT 0x00E6
#define KC_RGUI 0x00E7
#define QK_GESC 0x005C
#define QK_BOOT 0x7C00
#define GU_TOGG 0x7C16
#define RM_TOGG 0x7822
#define RM_NEXT 0x7823
#define RM_PREV 0x7824
#define RM_HUEU 0x7825
#define RM_SPDD 0x7826
#define RM_SPDU 0x7827
#define RM_VALD 0x7828
#define RM_VALU 0x7829
#define XXXXXXX KC_NO
#define _______ KC_TRNS
#define EECONFIG_KEYMAP_NO_GUI (1u << 4)
#define NK_ON 0x7011
#define NK_OFF 0x7012
#define QK_MAGIC_NKRO_ON 0x7011
#define QK_MAGIC_NKRO_OFF 0x7012

#define LAYOUT_60_ansi(k0,k1,k2,k3,k4,k5,k6,k7,k8,k9,k10,k11,k12,k13,k14,k15,k16,k17,k18,k19,k20,k21,k22,k23,k24,k25,k26,k27,k28,k29,k30,k31,k32,k33,k34,k35,k36,k37,k38,k39,k40,k41,k42,k43,k44,k45,k46,k47,k48,k49,k50,k51,k52,k53,k54,k55,k56,k57,k58,k59,k60) { \
    { k0, k1, k2, k3, k4, k5, k6, k7, k8 }, \
    { k14, k15, k16, k17, k18, k19, k20, k21, k22 }, \
    { k28, k29, k30, k31, k32, k33, k34, k35, k36 }, \
    { k41, KC_NO, k42, k43, k44, k45, k46, k47, k48 }, \
    { k53, KC_NO, k54, k50, k51, k55, KC_NO, k59, KC_NO }, \
    { k9, k10, k11, k12, k13, KC_NO, k56, k58, k57 }, \
    { k23, k24, k25, k27, k38, KC_NO, KC_NO, k60, KC_NO }, \
    { k39, k37, k26, k49, k52, KC_NO, KC_NO, k40, KC_NO } \
}

typedef struct {
    uint8_t row;
    uint8_t col;
} keypos_t;

typedef struct {
    keypos_t key;
    bool     pressed;
} keyevent_t;

typedef struct {
    keyevent_t event;
} keyrecord_t;

typedef union keymap_config_t {
    uint16_t raw;
    struct {
        bool swap_control_capslock : 1;
        bool capslock_to_control : 1;
        bool swap_lalt_lgui : 1;
        bool swap_ralt_rgui : 1;
        bool no_gui : 1;
        bool swap_grave_esc : 1;
        bool swap_backslash_backspace : 1;
        bool nkro : 1;
        bool swap_lctl_lgui : 1;
        bool swap_rctl_lgui : 1;
        bool oneshot_enable : 1;
        bool swap_escape_capslock : 1;
        bool autocorrect_enable : 1;
    };
} keymap_config_t;

extern keymap_config_t keymap_config;

uint16_t dynamic_keymap_get_keycode(uint8_t layer, uint8_t row, uint8_t column);
void     dynamic_keymap_set_keycode(uint8_t layer, uint8_t row, uint8_t column, uint16_t keycode);
uint16_t keycode_at_keymap_location_raw(uint8_t layer, uint8_t row, uint8_t column);
bool     process_magic(uint16_t keycode, keyrecord_t *record);
uint32_t eeconfig_read_kb(void);
void     eeconfig_update_kb(uint32_t value);
uint32_t eeconfig_read_user(void);
void     eeconfig_update_user(uint32_t value);
void     eeconfig_read_keymap(keymap_config_t *config);
void     eeconfig_update_keymap(const keymap_config_t *config);
layer_state_t eeconfig_read_default_layer(void);
void     eeconfig_update_default_layer(layer_state_t state);

/* S08 preset-apply input guard perimeter (real action/matrix state is exercised
 * by the production guard harness; here the contract harness controls it). */
bool     matrix_is_on(uint8_t row, uint8_t col);
bool     action_tapping_is_pending(void);
uint8_t  get_mods(void);
uint8_t  get_weak_mods(void);
uint8_t  get_oneshot_mods(void);
uint8_t  get_oneshot_locked_mods(void);

// SPDX-License-Identifier: GPL-2.0-or-later
// Fake QMK perimeter for the Snowfox board key handling test.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MATRIX_ROWS 8
#define MATRIX_COLS 9
#define MATRIX_ROW_SHIFTER ((matrix_row_t)1)
typedef uint16_t matrix_row_t;
typedef uint32_t layer_state_t;
typedef struct {
    bool no_gui;
} keymap_config_t;
extern keymap_config_t keymap_config;

typedef struct {
    uint8_t col, row;
} keypos_t;
typedef struct {
    keypos_t key;
    bool     pressed;
    uint8_t  type;
} keyevent_t;
typedef struct {
    keyevent_t event;
} keyrecord_t;
#define IS_KEYEVENT(event) ((event).type == 0)

#define QK_KB_0 0x7E00
#define QK_GRAVE_ESCAPE 0x7C16
#define MO(layer) (0x5220 | (layer))
#define LGUI(kc) (0x0800 | (kc))
#define LSFT(kc) (0x0200 | (kc))
#define KC_ESCAPE 0x29
#define KC_GRAVE 0x35
#define KC_4 0x21
#define KC_S 0x16
#define KC_A 0x04

#define MOD_MASK_CTRL 0x11
#define MOD_MASK_SHIFT 0x22
#define MOD_MASK_ALT 0x44
#define MOD_MASK_GUI 0x88
#define MOD_MASK_SG (MOD_MASK_SHIFT | MOD_MASK_GUI)

#define A23 1
#define LINE_USBVBUS 2
#define PAL_MODE_OUTPUT_PUSHPULL 1
#define MODE_FUNC_ALT1 1
#define MODE_MODE_PULL_DOWN 2
#define MODE_AD_DIGITAL 4
void palClearLine(int line);
void palSetLineMode(int line, int mode);
typedef struct {
    uint32_t DEVCMDSTAT;
    uint32_t INFO;
} fake_usb_t;
extern fake_usb_t fake_usb;
#define LPC_USB (&fake_usb)
void NVIC_SystemReset(void);

uint32_t timer_read32(void);
uint32_t timer_elapsed32(uint32_t timestamp);
void     layer_on(uint8_t layer);
void     layer_off(uint8_t layer);
void     layer_invert(uint8_t layer);
bool     layer_state_is(uint8_t layer);
uint8_t  layer_switch_get_layer(keypos_t key);
uint8_t  get_highest_layer(layer_state_t state);
extern layer_state_t default_layer_state;
void     tap_code16(uint16_t code);
void     eeconfig_disable(void);
void     soft_reset_keyboard(void);
void     reset_keyboard(void);
uint8_t  get_mods(void);
void     add_key(uint8_t code);
void     del_key(uint8_t code);
void     send_keyboard_report(void);

bool process_record_user(uint16_t keycode, keyrecord_t *record);
bool shutdown_user(bool jump_to_bootloader);
void keyboard_pre_init_user(void);
void keyboard_post_init_user(void);
void housekeeping_task_user(void);
#define RGB_MATRIX_EFFECT_MAX 17
uint8_t rgb_matrix_get_mode(void);
void    eeconfig_update_rgb_matrix_default(void);
uint32_t last_input_activity_elapsed(void);
void     wait_ms(uint32_t ms);
#define USB_DRIVER fake_usb_driver
#define USB_ACTIVE 4
#define USB_SUSPENDED 5
typedef struct {
    int state;
} fake_usb_driver_t;
extern fake_usb_driver_t fake_usb_driver;
#define usbGetDriverStateI(driver) ((driver)->state)
bool usb_connected_state(void);

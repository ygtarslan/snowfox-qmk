// SPDX-License-Identifier: GPL-2.0-or-later
#include "quantum.h"
#include "snowfox.h"
#include "battery.h"
#include "usb_device_state.h"
#include "usb_main.h"
#include "usb_util.h"
#include "watchdog.h"
#if defined(VIA_ENABLE) && defined(RGB_MATRIX_ENABLE)
#    include "sled1734x.h"
#endif
#ifdef BLUETOOTH_ENABLE
#    include "radio.h"
#endif

#define DFU_REQUEST (*(volatile uint32_t *)0x100001F0u)
#define DFU_REQUEST_VALUE 0xDEADBEEFu
#define USB_VBUS_PRESENT (1u << 28)
// On battery, the core naps between scans after this long without a key change.
#define NAP_AFTER_IDLE_MS 1000

void early_hardware_init_post(void) {
    // On battery power, an unplugged VBUS sense input must read low.
    palSetLineMode(LINE_USBVBUS, MODE_FUNC_ALT1 | MODE_MODE_PULL_DOWN | MODE_AD_DIGITAL);
}

bool snowfox_usb_power_present(void) {
    return (LPC_USB->DEVCMDSTAT & USB_VBUS_PRESENT) != 0;
}

void keyboard_pre_init_kb(void) {
    // Keep the factory radio in reset until its UART is initialized.
    palClearLine(A23);
    palSetLineMode(A23, PAL_MODE_OUTPUT_PUSHPULL);
    keyboard_pre_init_user();
}

#ifdef RGB_MATRIX_ENABLE
void snowfox_lighting_task(void);
#endif

void housekeeping_task_kb(void) {
    snowfox_watchdog_feed();
    snowfox_battery_task();
#ifdef RGB_MATRIX_ENABLE
    snowfox_lighting_gui_lock(keymap_config.no_gui);
    snowfox_lighting_task();
#endif
    housekeeping_task_user();
    // The main loop never blocks, so the core only sleeps while this waits. It
    // costs a first key press at most one extra millisecond.
    if (!usb_connected_state() && last_input_activity_elapsed() >= NAP_AFTER_IDLE_MS) {
        wait_ms(1);
    }
}

// Macro delays may outlast the watchdog, so wait in short steps.
void send_string_wait_ms(uint32_t ms) {
#ifdef BLUETOOTH_ENABLE
    if (ms) {
        snowfox_radio_flush();
    }
#endif
    for (; ms > 1000; ms -= 1000) {
        snowfox_watchdog_feed();
        wait_ms(1000);
    }
    snowfox_watchdog_feed();
    wait_ms(ms);
}

// Raw HID requests are drained back to back, and reads write no settings.
bool via_command_kb(uint8_t *data, uint8_t length);
bool via_command_kb(uint8_t *data, uint8_t length) {
    (void)data;
    (void)length;
    snowfox_watchdog_feed();
    return false;
}

static void hold_cue_begin(keyrecord_t *record, snowfox_hold_t kind) {
#ifdef RGB_MATRIX_ENABLE
    if (IS_KEYEVENT(record->event)) {
        snowfox_lighting_hold_begin(record->event.key.row, record->event.key.col, kind);
    }
#endif
}

static void hold_cue_end(void) {
#ifdef RGB_MATRIX_ENABLE
    snowfox_lighting_hold_end();
#endif
}

static void show_status(void) {
#ifdef RGB_MATRIX_ENABLE
    snowfox_lighting_show_status();
#endif
}

// A held reset or update waiting for its release.
static uint16_t confirm_held;
static bool     confirm_from_fn;

// Both Fn keys turn on the Fn layer. Their releases are matched by position, so
// remapping a held Fn key in VIA cannot leave the layer latched.
static bool process_fn_key(uint16_t keycode, keyrecord_t *record) {
    static matrix_row_t holders[MATRIX_ROWS];
    if (!IS_KEYEVENT(record->event)) {
        return false;
    }
    const matrix_row_t bit = MATRIX_ROW_SHIFTER << record->event.key.col;
    const uint8_t      row = record->event.key.row;
    if (record->event.pressed) {
        if (keycode != MO(SNOWFOX_FN)) {
            return false;
        }
        holders[row] |= bit;
        layer_on(SNOWFOX_FN);
        return true;
    }
    if (!(holders[row] & bit)) {
        return false;
    }
    holders[row] &= ~bit;
    for (uint8_t i = 0; i < MATRIX_ROWS; ++i) {
        if (holders[i]) {
            return true;
        }
    }
    layer_off(SNOWFOX_FN);
    // Letting Fn go cancels for good; pressing it again does not revive it.
    if (confirm_held == SNOWFOX_RESET || confirm_from_fn) {
        confirm_held = 0;
    }
    return true;
}

// Factory reset and update mode act on release, after a full hold.
static void process_confirmed_hold(uint16_t keycode, keyrecord_t *record) {
    static uint32_t pressed_at;
    const bool      reset = keycode == SNOWFOX_RESET;

    if (record->event.pressed) {
        confirm_held    = keycode;
        pressed_at      = timer_read32();
        confirm_from_fn = layer_state_is(SNOWFOX_FN);
        // Reset without Fn can never fire, so it shows no progress.
        if (!reset || confirm_from_fn) {
            hold_cue_begin(record, reset ? SNOWFOX_HOLD_RESET : SNOWFOX_HOLD_UPDATE);
        }
        return;
    }
    hold_cue_end();
    if (confirm_held != keycode) {
        return;
    }
    confirm_held = 0;
    // Releasing Fn first cancels. Reset is only accepted as an Fn chord.
    if ((reset || confirm_from_fn) && !layer_state_is(SNOWFOX_FN)) {
        return;
    }
    if (timer_elapsed32(pressed_at) < (reset ? SNOWFOX_FACTORY_RESET_HOLD_MS : SNOWFOX_UPDATE_HOLD_MS)) {
        return;
    }
    if (reset) {
        eeconfig_disable();
        soft_reset_keyboard();
    } else {
        reset_keyboard();
    }
}

bool process_record_kb(uint16_t keycode, keyrecord_t *record) {
    if (!process_record_user(keycode, record)) {
        return false;
    }
    if (process_fn_key(keycode, record)) {
        return false;
    }
#ifdef BLUETOOTH_ENABLE
    if (keycode >= SNOWFOX_BT_1 && keycode <= SNOWFOX_BT_3) {
        if (record->event.pressed) {
            show_status();
            hold_cue_begin(record, SNOWFOX_HOLD_PAIR);
        } else {
            hold_cue_end();
        }
        snowfox_radio_slot_key(keycode - SNOWFOX_BT_1 + 1, record->event.pressed);
        return false;
    }
    if (keycode == SNOWFOX_BT_LINK) {
        if (record->event.pressed) {
            show_status();
            snowfox_radio_toggle_link();
        }
        return false;
    }
    // Fn and the slot keys returned above, so only keys that type wake a
    // sleeping computer. Fn plus a slot key stays usable while it sleeps.
    if (record->event.pressed) {
        snowfox_radio_keypress();
    }
#endif
    if (keycode == SNOWFOX_BATTERY) {
        const bool from_fn_layer = record->event.pressed && IS_KEYEVENT(record->event) && layer_switch_get_layer(record->event.key) == SNOWFOX_FN;
        snowfox_battery_hold(record->event.pressed, from_fn_layer);
        return false;
    }
    if (keycode == SNOWFOX_SCREENSHOT) {
        if (record->event.pressed) {
            tap_code16(get_highest_layer(default_layer_state) == SNOWFOX_MAC ? LGUI(LSFT(KC_4)) : LGUI(LSFT(KC_S)));
        }
        return false;
    }
    if (keycode == SNOWFOX_PROFILE_MAC || keycode == SNOWFOX_PROFILE_WINDOWS) {
        if (record->event.pressed) {
            show_status();
        } else {
            snowfox_profile_select(keycode == SNOWFOX_PROFILE_MAC ? SNOWFOX_MAC : SNOWFOX_WINDOWS);
        }
        return false;
    }
    if (keycode == SNOWFOX_F_ROW_LOCK) {
        if (!record->event.pressed) {
            layer_invert(SNOWFOX_F_ROW);
        }
        return false;
    }
    if (keycode == SNOWFOX_UPDATE || keycode == SNOWFOX_RESET) {
        process_confirmed_hold(keycode, record);
        return false;
    }
    return true;
}

void keyboard_post_init_kb(void) {
    snowfox_profiles_init();
#if defined(VIA_ENABLE) && defined(RGB_MATRIX_ENABLE)
    snowfox_rgb_idle_load();
    snowfox_cue_match_load();
#endif
#ifdef RGB_MATRIX_ENABLE
    // Older builds reserved the QMK lighting settings without initializing them.
    // Repair an invalid mode in place so the existing VIA layers stay intact.
    if (rgb_matrix_get_mode() >= RGB_MATRIX_EFFECT_MAX) {
        eeconfig_update_rgb_matrix_default();
    }
#endif
    keyboard_post_init_user();
#ifdef RGB_MATRIX_ENABLE
    snowfox_profile_lighting_enable();
#endif
    snowfox_watchdog_start();
}

void mcu_reset(void) {
    NVIC_SystemReset();
}

void bootloader_jump(void) {
    // The installed OpenKemove loader checks this reserved RAM word at reset.
    DFU_REQUEST = DFU_REQUEST_VALUE;
    NVIC_SystemReset();
}

#ifdef RGB_MATRIX_ENABLE
void notify_usb_device_state_change_kb(struct usb_device_state usb_device_state) {
    // A reset or a fresh configuration starts a new connection. Resume does not.
    if (usb_device_state.configure_state == USB_DEVICE_STATE_INIT) {
        snowfox_lighting_usb_reset();
    }
    notify_usb_device_state_change_user(usb_device_state);
}
#endif

bool shutdown_kb(bool jump_to_bootloader) {
    if (!shutdown_user(jump_to_bootloader)) {
        return false;
    }
#ifdef RGB_MATRIX_ENABLE
    if (jump_to_bootloader) {
        snowfox_lighting_update_mode();
    }
#endif
    return true;
}

// A fault restarts the board instead of hanging it. Every restart passes the
// loader, so holding Esc still reaches update mode.
void _unhandled_exception(void);
void _unhandled_exception(void) {
    NVIC_SystemReset();
}

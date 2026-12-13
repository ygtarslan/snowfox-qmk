// SPDX-License-Identifier: GPL-2.0-or-later
#include "quantum.h"
#include "snowfox.h"
#include "battery.h"
#if defined(VIA_ENABLE) && defined(RGB_MATRIX_ENABLE)
#    include "sled1734x.h"
#endif
#ifdef BLUETOOTH_ENABLE
#    include "radio.h"
#endif

#define DFU_REQUEST (*(volatile uint32_t *)0x100001F0u)
#define DFU_REQUEST_VALUE 0xDEADBEEFu
#define FACTORY_RESET_HOLD_MS 3000

void early_hardware_init_post(void) {
    // On battery power, an unplugged VBUS sense input must read low.
    palSetLineMode(LINE_USBVBUS, MODE_FUNC_ALT1 | MODE_MODE_PULL_DOWN | MODE_AD_DIGITAL);
}

void keyboard_pre_init_kb(void) {
    // Keep the factory radio in reset until its UART is initialized.
    palClearLine(A23);
    palSetLineMode(A23, PAL_MODE_OUTPUT_PUSHPULL);
    keyboard_pre_init_user();
}

#ifdef RGB_MATRIX_ENABLE
void snowfox_lighting_task(void);
void snowfox_profile_lighting_changed(uint8_t profile);
static bool profile_lighting_ready;

layer_state_t default_layer_state_set_kb(layer_state_t state) {
    state = default_layer_state_set_user(state);
    if (profile_lighting_ready && state != default_layer_state &&
        (state == ((layer_state_t)1 << SNOWFOX_MAC) || state == ((layer_state_t)1 << SNOWFOX_WINDOWS))) {
        snowfox_profile_lighting_changed(get_highest_layer(state));
    }
    return state;
}
#endif

void housekeeping_task_kb(void) {
    snowfox_battery_task();
#ifdef RGB_MATRIX_ENABLE
    snowfox_lighting_task();
#endif
    housekeeping_task_user();
}

bool process_record_kb(uint16_t keycode, keyrecord_t *record) {
    if (!process_record_user(keycode, record)) {
        return false;
    }
#ifdef BLUETOOTH_ENABLE
    if (keycode >= SNOWFOX_BT_1 && keycode <= SNOWFOX_BT_3) {
        snowfox_radio_slot_key(keycode - SNOWFOX_BT_1 + 1, record->event.pressed);
        return false;
    }
    if (keycode == SNOWFOX_BT_LINK) {
        if (record->event.pressed) {
            snowfox_radio_toggle_link();
        }
        return false;
    }
    if (record->event.pressed) {
        snowfox_radio_keypress();
    }
#endif
    if (keycode == MO(SNOWFOX_FN)) {
        static uint8_t held_fn_keys;
        if (record->event.pressed) {
            if (held_fn_keys++ == 0) {
                layer_on(SNOWFOX_FN);
            }
        } else if (held_fn_keys && --held_fn_keys == 0) {
            layer_off(SNOWFOX_FN);
        }
        return false;
    }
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
        if (!record->event.pressed) {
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
    if (keycode == SNOWFOX_UPDATE) {
        if (record->event.pressed) {
            reset_keyboard();
        }
        return false;
    }
    if (keycode == SNOWFOX_RESET) {
        static uint32_t pressed_at;
        static bool pressed;
        if (record->event.pressed) {
            pressed_at = timer_read32();
            pressed = true;
        } else {
            const bool confirmed = pressed && layer_state_is(SNOWFOX_FN) && timer_elapsed32(pressed_at) >= FACTORY_RESET_HOLD_MS;
            pressed = false;
            if (confirmed) {
                eeconfig_disable();
                soft_reset_keyboard();
            }
        }
        return false;
    }
    return true;
}

void keyboard_post_init_kb(void) {
    snowfox_profiles_init();
#if defined(VIA_ENABLE) && defined(RGB_MATRIX_ENABLE)
    snowfox_rgb_idle_load();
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
    profile_lighting_ready = true;
#endif
}

void mcu_reset(void) {
    NVIC_SystemReset();
}

void bootloader_jump(void) {
    // The installed OpenKemove loader checks this reserved RAM word at reset.
    DFU_REQUEST = DFU_REQUEST_VALUE;
    NVIC_SystemReset();
}

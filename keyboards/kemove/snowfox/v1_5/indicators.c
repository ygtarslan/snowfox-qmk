// SPDX-License-Identifier: GPL-2.0-or-later
#include "quantum.h"
#include "sled1734x.h"
#include "snowfox.h"
#include "usb_util.h"
#ifdef BLUETOOTH_ENABLE
#    include "radio.h"
#endif

static bool suspended;

// Zero is the EEPROM default. VIA shows these in the order Off, 1, 3, 5, 10.
static const uint32_t rgb_idle_ms[] = {180000, 0, 60000, 300000, 600000};
static uint8_t rgb_idle_choice;

#ifdef VIA_ENABLE
void snowfox_rgb_idle_load(void) {
    const uint32_t settings = eeconfig_read_kb();
    if (snowfox_settings_valid(settings)) {
        snowfox_rgb_idle_set((settings & SNOWFOX_RGB_IDLE_BITS) >> SNOWFOX_RGB_IDLE_SHIFT);
    }
}

uint8_t snowfox_rgb_idle_get(void) {
    return rgb_idle_choice;
}

bool snowfox_rgb_idle_set(uint8_t choice) {
    if (choice >= ARRAY_SIZE(rgb_idle_ms)) {
        return false;
    }
    rgb_idle_choice = choice;
    return true;
}

bool snowfox_rgb_idle_save(void) {
    const uint32_t previous = eeconfig_read_kb();
    if (!snowfox_settings_valid(previous)) {
        return false;
    }
    const uint32_t next = (previous & ~SNOWFOX_RGB_IDLE_BITS) | ((uint32_t)rgb_idle_choice << SNOWFOX_RGB_IDLE_SHIFT);
    if (next != previous) {
        eeconfig_update_kb(next);
    }
    return eeconfig_read_kb() == next;
}
#endif

static bool battery_backlight_idle(void) {
    const uint32_t timeout = rgb_idle_ms[rgb_idle_choice];
    if (!timeout || usb_connected_state() || last_matrix_activity_elapsed() < timeout) {
        return false;
    }
    for (uint8_t row = 0; row < MATRIX_ROWS; ++row) {
        if (matrix_get_row(row)) {
            return false;
        }
    }
    return true;
}

static const rgb_t profile_colors[] = {
    [SNOWFOX_WINDOWS] = {0, 255, 164},
    [SNOWFOX_MAC] = {156, 0, 255},
};
static bool profile_breathing;
static uint32_t profile_started;
static uint8_t profile_from_opacity, profile_opacity;
static rgb_t profile_from_color, profile_tint, profile_target;

void snowfox_profile_lighting_cancel(void) {
    profile_breathing = false;
    profile_opacity = 0;
    snowfox_lighting_set_tint(0, 0, 0, 0);
}

void snowfox_profile_lighting_changed(uint8_t profile) {
    profile_started = timer_read32();
    profile_breathing = true;
    profile_from_opacity = profile_opacity;
    profile_from_color = profile_opacity ? profile_tint : profile_colors[profile];
    profile_target = profile_colors[profile];
}

static uint8_t interpolate(uint8_t from, uint8_t to, uint8_t amount) {
    return (from * (UINT8_MAX - amount) + to * amount + UINT8_MAX / 2) / UINT8_MAX;
}

static bool show_profile(bool sleeping) {
    const uint8_t profile = get_highest_layer(default_layer_state);
    const bool visible = !sleeping && layer_state_is(SNOWFOX_FN) && profile < ARRAY_SIZE(profile_colors);
    const rgb_t color = visible ? profile_colors[profile] : (rgb_t){0};
    const uint8_t led = visible ? g_led_config.matrix_co[1][profile == SNOWFOX_MAC ? 1 : 2] : NO_LED;
    snowfox_lighting_set_indicator(SNOWFOX_INDICATOR_PROFILE, led, color.r, color.g, color.b);

    if (profile_breathing) {
        enum {
            RISE_MS = 330,
            PEAK_MS = 120,
            FADE_MS = 600,
            FADE_START_MS = RISE_MS + PEAK_MS,
            BREATH_MS = FADE_START_MS + FADE_MS,
            FRAME_MS = 16,
        };
        static uint16_t last_frame;
        const uint32_t elapsed = timer_elapsed32(profile_started);
        if (sleeping || elapsed >= BREATH_MS) {
            snowfox_profile_lighting_cancel();
        } else if (timer_elapsed(last_frame) >= FRAME_MS) {
            last_frame = timer_read();
            if (elapsed < RISE_MS) {
                const uint8_t progress = snowfox_lighting_ease(elapsed * UINT8_MAX / RISE_MS);
                profile_opacity = interpolate(profile_from_opacity, UINT8_MAX, progress);
                profile_tint = (rgb_t){
                    interpolate(profile_from_color.r, profile_target.r, progress),
                    interpolate(profile_from_color.g, profile_target.g, progress),
                    interpolate(profile_from_color.b, profile_target.b, progress),
                };
            } else if (elapsed < FADE_START_MS) {
                profile_opacity = UINT8_MAX;
                profile_tint = profile_target;
            } else {
                const uint8_t progress = snowfox_lighting_ease((elapsed - FADE_START_MS) * UINT8_MAX / FADE_MS);
                profile_opacity = UINT8_MAX - progress;
                profile_tint = profile_target;
            }
            snowfox_lighting_set_tint(profile_tint.r, profile_tint.g, profile_tint.b, profile_opacity);
        }
    }

    return visible || profile_breathing;
}

#ifdef BLUETOOTH_ENABLE
static void show_radio(snowfox_radio_light_t signal) {
    if (signal == RADIO_LIGHT_OFF) {
        snowfox_lighting_set_indicator(SNOWFOX_INDICATOR_RADIO, NO_LED, 0, 0, 0);
        return;
    }
    static const uint8_t slot_columns[] = {2, 3, 4}; // Physical Z, X and C.
    static const rgb_t colors[] = {
        [RADIO_LIGHT_SELECTED] = {0, 170, 255},
        [RADIO_LIGHT_CONNECTING] = {0, 63, 255},
        [RADIO_LIGHT_PAIRING] = {0, 127, 255},
        [RADIO_LIGHT_CONNECTED] = {0, 255, 51},
        [RADIO_LIGHT_DISCONNECTED] = {255, 85, 0},
        [RADIO_LIGHT_FAILED] = {255, 0, 0},
    };
    const uint8_t led = g_led_config.matrix_co[3][slot_columns[snowfox_radio_slot() - 1]];
    const rgb_t color = (unsigned)signal < ARRAY_SIZE(colors) ? colors[signal] : (rgb_t){0};
    snowfox_lighting_set_indicator(SNOWFOX_INDICATOR_RADIO, led, color.r, color.g, color.b);
}
#endif

static bool show_battery(void) {
    enum {
        PAUSE_MS = 140,
        FRAME_MS = 16,
        KEY_TRAVEL_MS = 112,
        KEY_WIDTH = 256,
        ENTRY_WIDTH = 3 * KEY_WIDTH / 2,
        EXIT_WIDTH = 5 * KEY_WIDTH / 2,
    };
    static uint8_t displayed_level;
    static bool was_gliding;
    static uint32_t started;
    static uint16_t last_frame;
    const uint8_t level = snowfox_battery_level();
    const bool gliding = snowfox_battery_gliding() && level != SNOWFOX_BATTERY_HIDDEN;

    const bool changed = level != displayed_level || gliding != was_gliding;
    if (changed || (gliding && timer_elapsed(last_frame) >= FRAME_MS)) {
        if (changed) {
            started = timer_read32();
        }
        last_frame = timer_read();
        const uint16_t sweep_ms = (level + 3) * KEY_TRAVEL_MS;
        const uint16_t phase = gliding ? timer_elapsed32(started) % (sweep_ms + PAUSE_MS) : 0;
        // Start and finish outside the filled range so the trail fades at both ends.
        const int16_t head = (int32_t)phase * KEY_WIDTH / KEY_TRAVEL_MS - ENTRY_WIDTH;
        // Physical 1 through 0 in layout order.
        const uint8_t first_digit_led = g_led_config.matrix_co[0][1];
        for (uint8_t i = 0; i < SNOWFOX_BATTERY_SEGMENTS; ++i) {
            uint8_t brightness = i < level && !gliding ? UINT8_MAX : 0;
            if (i < level && gliding && phase < sweep_ms) {
                const int16_t distance = head - (int16_t)i * KEY_WIDTH;
                // A plateau half a key wide on either side keeps the nearest key at full output.
                const int16_t falloff = distance < 0 ? -distance - KEY_WIDTH / 2 : (distance - KEY_WIDTH / 2) / 2;
                const uint32_t linear = UINT8_MAX - MIN(UINT8_MAX, MAX(0, falloff));
                brightness = snowfox_lighting_ease(linear);
            }
            const uint8_t red = level <= 6 ? brightness : 0;
            const uint8_t green = level >= 3 ? brightness : 0;
            const uint8_t led = level == SNOWFOX_BATTERY_HIDDEN ? NO_LED : first_digit_led + i;
            snowfox_lighting_set_indicator(SNOWFOX_INDICATOR_BATTERY + i, led, red, green, 0);
        }
        displayed_level = level;
        was_gliding = gliding;
    }
    return level != SNOWFOX_BATTERY_HIDDEN;
}

bool snowfox_usb_host_traffic(void) {
    enum { FRAME_TIMEOUT_MS = 16 };
    static uint16_t last_frame;
    static uint32_t last_activity;
    static bool saw_traffic;
    const uint16_t frame = LPC_USB->INFO & USB_INFO_FRAME_NR_MASK;

    if (frame != last_frame) {
        last_activity = timer_read32();
        saw_traffic = true;
    }
    last_frame = frame;
    return saw_traffic && timer_elapsed32(last_activity) < FRAME_TIMEOUT_MS;
}

static void update_usb_plug_sweep(bool sleeping) {
    enum { SETTLE_MS = 200, FRAME_MS = 12 };
    static bool was_wired;
    static bool pending;
    static bool active;
    static uint32_t wired_since;
    static uint32_t started;
    static uint16_t last_frame;
    // USB_ACTIVE can be restored by a bus wakeup. Require actual host traffic.
    const bool wired = snowfox_usb_host_traffic() && usb_connected_state() && !sleeping;
    if (wired && !was_wired) {
        pending = true;
        wired_since = timer_read32();
    }
    was_wired = wired;
    if (!wired) {
        pending = false;
    }
    if (pending && timer_elapsed32(wired_since) >= SETTLE_MS) {
        pending = false;
        active = true;
        started = timer_read32();
        last_frame = timer_read() - FRAME_MS;
    }
    if (!active) {
        return;
    }

    if (wired && timer_elapsed(last_frame) < FRAME_MS) {
        return;
    }
    last_frame = timer_read();
    active = snowfox_lighting_set_usb_sweep(wired, MIN(timer_elapsed32(started), UINT16_MAX));
    if (!sleeping) {
        rgb_matrix_update_pwm_buffers();
    }
}

void snowfox_lighting_task(void) {
    static uint16_t last_indicator;
    static bool drew_indicator;
    bool usb_sleep = false;
    bool radio_visible = false;
#ifdef BLUETOOTH_ENABLE
    static bool was_usb_sleeping;
    const snowfox_radio_light_t signal = snowfox_radio_light(layer_state_is(SNOWFOX_FN));
    radio_visible = signal != RADIO_LIGHT_OFF;
    show_radio(signal);
    usb_sleep = snowfox_radio_usb_suspended();
    if (usb_sleep != was_usb_sleeping) {
        was_usb_sleeping = usb_sleep;
        if (usb_sleep) {
            snowfox_lighting_suspend();
        }
    }
#endif

    const bool caps_visible = !usb_sleep && host_keyboard_led_state().caps_lock;
    snowfox_lighting_set_indicator(SNOWFOX_INDICATOR_CAPS, caps_visible ? g_led_config.matrix_co[2][0] : NO_LED, 255, 0, 0);
    const bool f_row_visible = !usb_sleep && layer_state_is(SNOWFOX_F_ROW);
    snowfox_lighting_set_indicator(SNOWFOX_INDICATOR_F_ROW, f_row_visible ? g_led_config.matrix_co[6][7] : NO_LED, 255, 85, 0);
    const bool battery_visible = show_battery();
    const bool profile_visible = show_profile(suspended || usb_sleep);
    const bool rgb_sleep = usb_sleep || battery_backlight_idle();
    if (!suspended && rgb_sleep != rgb_matrix_get_suspend_state()) {
        rgb_matrix_set_suspend_state(rgb_sleep);
    }

    snowfox_lighting_idle();
    if (!suspended && (rgb_sleep || !rgb_matrix_is_enabled()) && timer_elapsed(last_indicator) >= 16) {
        const bool showing = radio_visible || caps_visible || f_row_visible || battery_visible || profile_visible;
        last_indicator = timer_read();
        if (showing || drew_indicator) {
            rgb_matrix_set_color_all(0, 0, 0);
            rgb_matrix_update_pwm_buffers();
        }
        drew_indicator = showing;
    }
    update_usb_plug_sweep(suspended || usb_sleep);
}

void suspend_power_down_kb(void) {
    suspended = true;
    update_usb_plug_sweep(true);
    snowfox_lighting_suspend();
    suspend_power_down_user();
}

void suspend_wakeup_init_kb(void) {
    suspended = false;
    suspend_wakeup_init_user();
}

// SPDX-License-Identifier: GPL-2.0-or-later
#include "quantum.h"
#include "sled1734x.h"
#include "snowfox.h"
#include "usb_util.h"
#ifdef BLUETOOTH_ENABLE
#    include "radio.h"
#endif

/* Cue rules:
 *  - An answer to a key appears at once. A state that turns on blends from the
 *    live background; nothing cuts a lit key to black first.
 *  - Envelopes are eased in perceived lightness (CIE 1931).
 *  - Sleep fades slowly, waking is fast, and nothing moves for an unattended
 *    keyboard.
 * "background" is the weight of the live base under a cue: 255 shows only the
 * base, 0 only the cue.
 */

static bool suspended; // Unreachable while Bluetooth sets NO_USB_STARTUP_CHECK.
static bool usb_sweep_playing;
static bool usb_new_session = true; // a bus reset or boot, not a resume from sleep
static bool gui_locked;
static bool cue_match;
static bool status_requested;

void snowfox_lighting_usb_reset(void) {
    usb_new_session = true;
}

void snowfox_lighting_gui_lock(bool locked) {
    gui_locked = locked;
}

void snowfox_lighting_cue_match(bool match) {
    cue_match = match;
}

bool snowfox_lighting_cue_matches(void) {
    return cue_match;
}

void snowfox_lighting_show_status(void) {
    status_requested = true;
}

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
    // The full-board confirmation follows the chosen brightness, with a floor
    // so it stays visible with RGB off or very dim.
    enum { FLOOD_FLOOR = 96 };
    const uint8_t brightness = MAX(rgb_matrix_get_val(), FLOOD_FLOOR);
    const rgb_t color = profile_colors[profile];
    profile_started = timer_read32();
    profile_breathing = true;
    profile_from_opacity = profile_opacity;
    profile_target = (rgb_t){snowfox_lighting_scale(color.r, brightness), snowfox_lighting_scale(color.g, brightness),
                             snowfox_lighting_scale(color.b, brightness)};
    profile_from_color = profile_opacity ? profile_tint : profile_target;
}

static uint8_t interpolate(uint8_t from, uint8_t to, uint8_t amount) {
    return (from * (UINT8_MAX - amount) + to * amount + UINT8_MAX / 2) / UINT8_MAX;
}

enum { INDICATOR_FADE_MS = 320, BACKGROUND_FADE_MS = 220, RELEASE_MS = INDICATOR_FADE_MS + BACKGROUND_FADE_MS };

static uint8_t progress_of(uint32_t elapsed, uint16_t duration) {
    return elapsed >= duration ? UINT8_MAX : (uint32_t)elapsed * UINT8_MAX / duration;
}

// A cue fades to black, then the base eases back.
static uint8_t indicator_release_level(uint32_t elapsed, uint8_t *background) {
    *background = 0;
    if (elapsed < INDICATOR_FADE_MS) {
        return snowfox_cue_curve(UINT8_MAX - progress_of(elapsed, INDICATOR_FADE_MS));
    }
    *background = snowfox_cue_curve(progress_of(elapsed - INDICATOR_FADE_MS, BACKGROUND_FADE_MS));
    return 0;
}

// Released while still blending in: blend straight back to the base instead.
// Returns the remaining cue weight, zero once finished.
static uint8_t indicator_retreat_level(uint32_t elapsed, uint8_t from_background, uint8_t *background) {
    const uint8_t weight = snowfox_cue_curve(UINT8_MAX - progress_of(elapsed, INDICATOR_FADE_MS));
    *background = interpolate(UINT8_MAX, from_background, weight);
    return weight;
}

typedef struct {
    uint32_t started;
    uint16_t last_frame;
    uint8_t level, from_level, background, from_background;
    bool enabled, visible;
} lock_cue_t;

static bool show_lock(snowfox_indicator_t slot, uint8_t led, bool enabled) {
    enum { FRAME_MS = 16, PULSE_HALF_MS = 2000, PULSE_MIN = 20, PULSE_MAX = 160, GUI_WHITE = 64 };
    static lock_cue_t cues[3];
    lock_cue_t *cue = &cues[slot == SNOWFOX_INDICATOR_CAPS ? 0 : slot == SNOWFOX_INDICATOR_F_ROW ? 1 : 2];
    const bool pulse = slot == SNOWFOX_INDICATOR_F_ROW;

    if (cue->enabled != enabled) {
        cue->enabled = enabled;
        if (enabled && !cue->visible) {
            cue->level = 0;
            cue->background = UINT8_MAX;
            cue->visible = true;
        }
        cue->from_level = cue->level;
        cue->from_background = cue->background;
        cue->started = timer_read32();
        cue->last_frame = timer_read() - FRAME_MS;
    }
    const bool steady = enabled && !pulse && cue->level == UINT8_MAX && !cue->background;
    if (!cue->visible || steady || timer_elapsed(cue->last_frame) < FRAME_MS) {
        return cue->visible;
    }
    cue->last_frame = timer_read();
    const uint32_t elapsed = timer_elapsed32(cue->started);
    if (!enabled) {
        const bool blending = cue->from_background != 0;
        const uint8_t weight = blending ? indicator_retreat_level(elapsed, cue->from_background, &cue->background) :
                                          indicator_release_level(elapsed, &cue->background);
        cue->level = interpolate(0, cue->from_level, weight);
        if (elapsed >= (blending ? INDICATOR_FADE_MS : RELEASE_MS)) {
            cue->visible = false;
            cue->level = 0;
            snowfox_lighting_set_indicator_background(slot, 0);
            snowfox_lighting_set_indicator(slot, NO_LED, 0, 0, 0);
            return false;
        }
    } else if (elapsed < INDICATOR_FADE_MS) {
        const uint8_t weight = snowfox_cue_curve(progress_of(elapsed, INDICATOR_FADE_MS));
        // The F-row pulse starts at its peak so switching it on reads at once.
        cue->level = interpolate(cue->from_level, pulse ? PULSE_MAX : UINT8_MAX, weight);
        cue->background = interpolate(cue->from_background, 0, weight);
    } else if (pulse) {
        const uint16_t phase = (elapsed - INDICATOR_FADE_MS) % (2 * PULSE_HALF_MS);
        const uint16_t fall = phase <= PULSE_HALF_MS ? PULSE_HALF_MS - phase : phase - PULSE_HALF_MS;
        cue->level = interpolate(PULSE_MIN, PULSE_MAX, snowfox_cue_curve((uint32_t)fall * UINT8_MAX / PULSE_HALF_MS));
        cue->background = 0;
    } else {
        cue->level = UINT8_MAX;
        cue->background = 0;
    }
    snowfox_lighting_set_indicator_background(slot, cue->background);
    if (pulse) {
        snowfox_lighting_set_indicator(slot, led, cue->level, interpolate(0, 85, cue->level), 0);
    } else if (slot == SNOWFOX_INDICATOR_CAPS) {
        snowfox_lighting_set_indicator(slot, led, cue->level, 0, 0);
    } else {
        const uint8_t white = interpolate(0, GUI_WHITE, cue->level);
        snowfox_lighting_set_indicator(slot, led, white, white, white);
    }
    return true;
}

static bool show_profile_marker(uint8_t profile, bool visible, bool sleeping) {
    enum { FRAME_MS = 12 };
    static struct {
        bool visible, releasing;
        uint16_t released_at, last_frame;
    } marker[ARRAY_SIZE(profile_colors)];
    const bool mac = profile == SNOWFOX_MAC;
    const snowfox_indicator_t slot = mac ? SNOWFOX_INDICATOR_PROFILE_MAC : SNOWFOX_INDICATOR_PROFILE_WINDOWS;
    const uint8_t led = g_led_config.matrix_co[1][mac ? 1 : 2];
    if (visible != marker[profile].visible) {
        marker[profile].visible = visible;
        marker[profile].releasing = !visible;
        marker[profile].released_at = timer_read();
        marker[profile].last_frame = timer_read() - FRAME_MS;
    }

    const uint16_t elapsed = timer_elapsed(marker[profile].released_at);
    if (sleeping || (!visible && (!marker[profile].releasing || elapsed >= RELEASE_MS))) {
        marker[profile].releasing = false;
        snowfox_lighting_set_indicator(slot, NO_LED, 0, 0, 0);
        return false;
    }
    uint8_t level = UINT8_MAX;
    uint8_t background = 0;
    if (!visible) {
        if (timer_elapsed(marker[profile].last_frame) < FRAME_MS) {
            return true;
        }
        marker[profile].last_frame = timer_read();
        level = indicator_release_level(elapsed, &background);
    }
    const rgb_t color = profile_colors[profile];
    snowfox_lighting_set_indicator_background(slot, background);
    snowfox_lighting_set_indicator(slot, led, interpolate(0, color.r, level),
                                   interpolate(0, color.g, level), interpolate(0, color.b, level));
    return true;
}

static bool show_profile(bool usb_sleep, bool other_cue_visible, bool status_ready) {
    const uint8_t profile = get_highest_layer(default_layer_state);
    // VBUS can stay asserted after unplugging. Leave the Fn markers and their
    // release fades available even if the USB sleep check blanks the backlight.
    const bool fn = !suspended && status_ready;
    const bool mac_visible = show_profile_marker(SNOWFOX_MAC, fn && profile == SNOWFOX_MAC, suspended);
    const bool win_visible = show_profile_marker(SNOWFOX_WINDOWS, fn && profile == SNOWFOX_WINDOWS, suspended);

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
        if (suspended || usb_sleep || other_cue_visible || elapsed >= BREATH_MS) {
            snowfox_profile_lighting_cancel();
        } else if (timer_elapsed(last_frame) >= FRAME_MS) {
            last_frame = timer_read();
            if (elapsed < RISE_MS) {
                const uint8_t progress = snowfox_cue_curve(elapsed * UINT8_MAX / RISE_MS);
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
                profile_opacity = snowfox_cue_curve(UINT8_MAX - (elapsed - FADE_START_MS) * UINT8_MAX / FADE_MS);
                profile_tint = profile_target;
            }
            snowfox_lighting_set_tint(profile_tint.r, profile_tint.g, profile_tint.b, profile_opacity);
        }
    }

    return mac_visible || win_visible || profile_breathing;
}

#ifdef BLUETOOTH_ENABLE
enum { RADIO_ATTENTION_MS = 10000 };

// Someone is at the keyboard: Fn held or a key within the last 10 s.
static bool radio_attended(bool fn) {
    return fn || last_matrix_activity_elapsed() < RADIO_ATTENTION_MS;
}

static uint8_t radio_breath_level(uint32_t elapsed, uint16_t fade_ms) {
    enum { PEAK_MS = 48, DARK_MS = 32 };
    const uint16_t falling_at = fade_ms + PEAK_MS;
    const uint16_t dark_at = falling_at + fade_ms;
    const uint16_t phase = elapsed % (dark_at + DARK_MS);
    if (phase < fade_ms) {
        return snowfox_cue_curve((uint32_t)phase * UINT8_MAX / fade_ms);
    }
    if (phase < falling_at) {
        return UINT8_MAX;
    }
    if (phase < dark_at) {
        return snowfox_cue_curve((uint32_t)(dark_at - phase) * UINT8_MAX / fade_ms);
    }
    return 0;
}

static uint8_t radio_slot_led(uint8_t slot) {
    static const uint8_t slot_columns[] = {2, 3, 4}; // Physical Z, X and C.
    return g_led_config.matrix_co[3][slot_columns[slot - 1]];
}

static rgb_t mix_color(rgb_t from, rgb_t to, uint8_t amount) {
    return (rgb_t){interpolate(from.r, to.r, amount), interpolate(from.g, to.g, amount),
                   interpolate(from.b, to.b, amount)};
}

static bool any_color(rgb_t color) {
    return color.r || color.g || color.b;
}

// The key of the slot just left fades out instead of snapping back.
static struct {
    rgb_t color;
    uint32_t started;
    uint16_t last_frame;
    uint8_t led;
    bool active;
} radio_previous;

static bool show_radio_previous(bool sleep_edge) {
    enum { FRAME_MS = 12 };
    if (!radio_previous.active) {
        return false;
    }
    const uint32_t elapsed = timer_elapsed32(radio_previous.started);
    if (sleep_edge || elapsed >= RELEASE_MS) {
        radio_previous.active = false;
        snowfox_lighting_set_indicator_background(SNOWFOX_INDICATOR_RADIO_PREVIOUS, 0);
        snowfox_lighting_set_indicator(SNOWFOX_INDICATOR_RADIO_PREVIOUS, NO_LED, 0, 0, 0);
        return false;
    }
    if (timer_elapsed(radio_previous.last_frame) >= FRAME_MS) {
        radio_previous.last_frame = timer_read();
        uint8_t background;
        const uint8_t level = indicator_release_level(elapsed, &background);
        const rgb_t color = mix_color((rgb_t){0, 0, 0}, radio_previous.color, level);
        snowfox_lighting_set_indicator_background(SNOWFOX_INDICATOR_RADIO_PREVIOUS, background);
        snowfox_lighting_set_indicator(SNOWFOX_INDICATOR_RADIO_PREVIOUS, radio_previous.led, color.r, color.g, color.b);
    }
    return true;
}

// sleep_edge ends a release at once when the drivers are about to turn off.
static bool show_radio(snowfox_radio_light_t signal, bool sleep_edge) {
    enum { FRAME_MS = 12, GREEN_BLEND_MS = 220, ALERT_BLEND_MS = 80, BLEND_MS = 120 };
    static const rgb_t colors[] = {
        [RADIO_LIGHT_CONNECTING] = {0, 63, 255},
        [RADIO_LIGHT_PAIRING] = {0, 127, 255},
        [RADIO_LIGHT_CONNECTED] = {0, 255, 51},
        [RADIO_LIGHT_DISCONNECTED] = {255, 85, 0},
        [RADIO_LIGHT_FAILED] = {255, 0, 0},
    };
    static const uint16_t breath_fades[] = {
        [RADIO_LIGHT_CONNECTING] = 320,
        [RADIO_LIGHT_PAIRING] = 180,
        [RADIO_LIGHT_FAILED] = 0,
    };
    static snowfox_radio_light_t previous_signal;
    static uint8_t previous_slot;
    static bool releasing, entering;
    static rgb_t displayed, from_color;
    static uint8_t displayed_background = UINT8_MAX, from_background;
    static uint16_t blend_ms;
    static uint32_t started;
    static uint16_t last_frame;
    const uint8_t slot = snowfox_radio_slot();

    if (signal != previous_signal || slot != previous_slot) {
        const bool same_slot = slot == previous_slot;
        const bool shown = previous_slot && (previous_signal != RADIO_LIGHT_OFF || releasing);
        if (!same_slot && shown && !displayed_background && any_color(displayed)) {
            radio_previous.color = displayed;
            radio_previous.led = radio_slot_led(previous_slot);
            radio_previous.started = timer_read32();
            radio_previous.last_frame = timer_read() - FRAME_MS;
            radio_previous.active = true;
        }
        // Back on the key that is still fading: the new cue owns it now.
        if (radio_previous.active && radio_previous.led == radio_slot_led(slot)) {
            radio_previous.active = false;
            snowfox_lighting_set_indicator_background(SNOWFOX_INDICATOR_RADIO_PREVIOUS, 0);
            snowfox_lighting_set_indicator(SNOWFOX_INDICATOR_RADIO_PREVIOUS, NO_LED, 0, 0, 0);
        }
        const bool continuing = same_slot && shown;
        from_color = continuing ? displayed : (rgb_t){0, 0, 0};
        from_background = continuing ? displayed_background : UINT8_MAX;
        // Every cue on the same slot, including red and the breaths, fades from
        // its displayed colour. A cue that ends in a dark trough has nothing to
        // fade, so it starts the base return at once.
        releasing = signal == RADIO_LIGHT_OFF && continuing;
        const bool breath = breath_fades[signal] != 0;
        // A breath that starts over the base eases the base out under it. An
        // older cue colour is dropped at once, so hues never mix.
        entering = breath && from_background;
        blend_ms = 0;
        if (!breath && signal != RADIO_LIGHT_OFF && continuing) {
            blend_ms = signal == RADIO_LIGHT_CONNECTED ? GREEN_BLEND_MS :
                       signal == RADIO_LIGHT_FAILED ? ALERT_BLEND_MS : BLEND_MS;
        }
        previous_signal = signal;
        previous_slot = slot;
        started = timer_read32();
        if (releasing && !from_background && !any_color(from_color)) {
            started -= INDICATOR_FADE_MS;
        }
        last_frame = timer_read() - FRAME_MS;
    }
    const uint32_t elapsed = timer_elapsed32(started);
    if (signal == RADIO_LIGHT_OFF &&
        (!releasing || sleep_edge || elapsed >= (from_background ? INDICATOR_FADE_MS : RELEASE_MS))) {
        releasing = false;
        displayed_background = UINT8_MAX;
        snowfox_lighting_set_indicator_background(SNOWFOX_INDICATOR_RADIO, 0);
        snowfox_lighting_set_indicator(SNOWFOX_INDICATOR_RADIO, NO_LED, 0, 0, 0);
        return false;
    }

    const uint16_t breath_fade = breath_fades[signal];
    if (releasing || breath_fade || elapsed < blend_ms) {
        if (timer_elapsed(last_frame) < FRAME_MS) {
            return true;
        }
        last_frame = timer_read();
    }
    rgb_t color = colors[signal];
    uint8_t background = 0;
    if (releasing) {
        const uint8_t level = from_background ? indicator_retreat_level(elapsed, from_background, &background) :
                                                indicator_release_level(elapsed, &background);
        color = mix_color((rgb_t){0, 0, 0}, from_color, level);
    } else if (breath_fade) {
        color = mix_color((rgb_t){0, 0, 0}, color, radio_breath_level(elapsed, breath_fade));
        if (entering && elapsed < breath_fade) {
            background = interpolate(from_background, 0, snowfox_cue_curve(progress_of(elapsed, breath_fade)));
        } else {
            entering = false;
        }
    } else if (elapsed < blend_ms) {
        const uint8_t weight = snowfox_cue_curve(progress_of(elapsed, blend_ms));
        color = mix_color(from_color, color, weight);
        background = interpolate(from_background, 0, weight);
    }
    displayed = color;
    displayed_background = background;
    snowfox_lighting_set_indicator_background(SNOWFOX_INDICATOR_RADIO, background);
    snowfox_lighting_set_indicator(SNOWFOX_INDICATOR_RADIO, radio_slot_led(slot), color.r, color.g, color.b);
    return true;
}
#endif

// Returns whether any gauge cue owns the number row; *bars reports the estimate itself.
static bool show_battery(bool *bars) {
    enum {
        PAUSE_MS = 140,
        FRAME_MS = 16,
        KEY_TRAVEL_MS = 112,
        KEY_WIDTH = 256,
        ENTRY_WIDTH = 3 * KEY_WIDTH / 2,
        EXIT_WIDTH = 5 * KEY_WIDTH / 2,
        PLACEHOLDER_PEAK = 40,
        PLACEHOLDER_HALF_MS = 360,
        GLIDE_FLOOR = 48,
    };
    static uint8_t displayed_level;
    static snowfox_gauge_status_t displayed_status;
    static bool was_gliding;
    static uint32_t started;
    static uint16_t last_frame;
    const snowfox_gauge_status_t status = snowfox_battery_gauge_status();
    const uint8_t level = snowfox_battery_level();
    const bool gliding = snowfox_battery_gliding() && level != SNOWFOX_BATTERY_HIDDEN;

    const bool changed = status != displayed_status || level != displayed_level || gliding != was_gliding;
    displayed_status = status;
    *bars = level != SNOWFOX_BATTERY_HIDDEN;
    if (status == SNOWFOX_GAUGE_STATUS_PENDING || status == SNOWFOX_GAUGE_STATUS_NONE) {
        // A dim neutral white on physical 1 (and 0 when no reading exists), never a bar colour.
        // The pending breath starts at its peak so the first serviced frame is visible.
        if (changed) {
            started = timer_read32();
        } else if (status == SNOWFOX_GAUGE_STATUS_NONE || timer_elapsed(last_frame) < FRAME_MS) {
            return true;
        }
        last_frame = timer_read();
        uint8_t white = PLACEHOLDER_PEAK;
        if (status == SNOWFOX_GAUGE_STATUS_PENDING) {
            const uint16_t phase = timer_elapsed32(started) % (2 * PLACEHOLDER_HALF_MS);
            const uint16_t from_peak = phase <= PLACEHOLDER_HALF_MS ? PLACEHOLDER_HALF_MS - phase : phase - PLACEHOLDER_HALF_MS;
            white = interpolate(0, PLACEHOLDER_PEAK, snowfox_lighting_ease((uint32_t)from_peak * UINT8_MAX / PLACEHOLDER_HALF_MS));
        }
        const uint8_t first_digit_led = g_led_config.matrix_co[0][1];
        for (uint8_t i = 0; i < SNOWFOX_BATTERY_SEGMENTS; ++i) {
            const bool shown = i == 0 || (i == SNOWFOX_BATTERY_SEGMENTS - 1 && status == SNOWFOX_GAUGE_STATUS_NONE);
            const uint8_t value = shown ? white : 0;
            snowfox_lighting_set_indicator(SNOWFOX_INDICATOR_BATTERY + i, shown ? first_digit_led + i : NO_LED, value, value, value);
        }
        displayed_level = SNOWFOX_BATTERY_HIDDEN;
        was_gliding = false;
        return true;
    }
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
                brightness = snowfox_cue_curve(linear);
            }
            if (i < level && gliding) {
                brightness = MAX(brightness, GLIDE_FLOOR); // the bar never goes dark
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

// Low-battery advisory on physical 1. The base eases out over 120 ms under the
// rising red, the unchanged pulse follows, and after a pulse that ends dark the
// live base eases back over 220 ms. A priority cue, sleep or RGB off ends the
// return at once; an interruption mid-pulse clears at once as before.
enum { LOW_BATTERY_IDLE, LOW_BATTERY_SHOWN, LOW_BATTERY_RETURNING };
// Every span measured here is under 1.2 s, so a 16-bit stamp is wrap-safe.
static struct {
    uint16_t started;
    uint8_t red, phase;
} low_battery_cue;

static bool show_low_battery(int16_t warning, bool base_lit, bool return_allowed) {
    enum { LEAD_IN_MS = 120, RETURN_MS = 220 };
    const uint8_t led = g_led_config.matrix_co[0][1];
    if (warning >= 0) {
        if (low_battery_cue.phase != LOW_BATTERY_SHOWN) {
            low_battery_cue.phase = LOW_BATTERY_SHOWN;
            low_battery_cue.started = timer_read();
        }
        const uint16_t elapsed = timer_elapsed(low_battery_cue.started);
        low_battery_cue.red = snowfox_cue_curve((uint8_t)warning) / 2;
        snowfox_lighting_set_indicator_background(SNOWFOX_INDICATOR_LOW_BATTERY,
            base_lit && elapsed < LEAD_IN_MS ? UINT8_MAX - snowfox_lighting_ease(elapsed * UINT8_MAX / LEAD_IN_MS) : 0);
        snowfox_lighting_set_indicator(SNOWFOX_INDICATOR_LOW_BATTERY, led, low_battery_cue.red, 0, 0);
        return true;
    }
    if (low_battery_cue.phase == LOW_BATTERY_SHOWN) {
        low_battery_cue.phase = !low_battery_cue.red && return_allowed ? LOW_BATTERY_RETURNING : LOW_BATTERY_IDLE;
        low_battery_cue.started = timer_read();
    }
    if (low_battery_cue.phase == LOW_BATTERY_RETURNING) {
        const uint16_t elapsed = timer_elapsed(low_battery_cue.started);
        if (return_allowed && elapsed < RETURN_MS) {
            snowfox_lighting_set_indicator_background(SNOWFOX_INDICATOR_LOW_BATTERY,
                snowfox_lighting_ease(elapsed * UINT8_MAX / RETURN_MS));
            snowfox_lighting_set_indicator(SNOWFOX_INDICATOR_LOW_BATTERY, led, 0, 0, 0);
            return true;
        }
        low_battery_cue.phase = LOW_BATTERY_IDLE;
    }
    snowfox_lighting_set_indicator_background(SNOWFOX_INDICATOR_LOW_BATTERY, 0);
    snowfox_lighting_set_indicator(SNOWFOX_INDICATOR_LOW_BATTERY, NO_LED, 0, 0, 0);
    return false;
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

static bool update_usb_plug_sweep(bool sleeping) {
    enum { SETTLE_MS = 200, FRAME_MS = 12 };
    static bool was_wired;
    static bool pending;
    static uint32_t wired_since;
    static uint32_t started;
    static uint16_t last_frame;
    // USB_ACTIVE can be restored by a bus wakeup. Require actual host traffic.
    const bool wired = snowfox_usb_host_traffic() && usb_connected_state() && !sleeping;
    // Waking from sleep is not a new connection and stays quiet.
    if (wired && !was_wired && usb_new_session) {
        pending = true;
        wired_since = timer_read32();
    }
    was_wired = wired;
    if (!wired) {
        pending = false;
    }
    if (pending && timer_elapsed32(wired_since) >= SETTLE_MS) {
        pending = false;
        usb_new_session = false;
        usb_sweep_playing = true;
        started = timer_read32();
        last_frame = timer_read() - FRAME_MS;
    }
    if (!usb_sweep_playing || (wired && timer_elapsed(last_frame) < FRAME_MS)) {
        return false;
    }
    last_frame = timer_read();
    usb_sweep_playing = snowfox_lighting_set_usb_sweep(wired, MIN(timer_elapsed32(started), UINT16_MAX));
    return true;
}

// Progress of a held risky or slow action, on the key itself. Reset and update
// blink twice when armed, then release performs them; pairing hands over to the
// pairing cue.
static struct {
    uint32_t started, released_at;
    uint16_t last_frame;
    uint8_t led, level, background, from_level, from_background;
    snowfox_hold_t kind;
    bool active, visible, from_fn;
} hold_cue;
static uint8_t last_hold_led = NO_LED;

void snowfox_lighting_hold_begin(uint8_t row, uint8_t col, snowfox_hold_t kind) {
    const uint8_t led = g_led_config.matrix_co[row][col];
    if (led == NO_LED) {
        return;
    }
    hold_cue.led = led;
    last_hold_led = kind == SNOWFOX_HOLD_UPDATE ? led : NO_LED;
    hold_cue.kind = kind;
    hold_cue.started = timer_read32();
    hold_cue.last_frame = timer_read() - 16;
    hold_cue.level = 0;
    hold_cue.background = UINT8_MAX;
    hold_cue.from_fn = layer_state_is(SNOWFOX_FN);
    hold_cue.active = hold_cue.visible = true;
}

void snowfox_lighting_hold_end(void) {
    if (hold_cue.active) {
        hold_cue.active = false;
        hold_cue.released_at = timer_read32();
        hold_cue.from_level = hold_cue.level;
        hold_cue.from_background = hold_cue.background;
        hold_cue.last_frame = timer_read() - 16;
    }
}

static bool hide_hold(void) {
    hold_cue.active = hold_cue.visible = false;
    snowfox_lighting_set_indicator_background(SNOWFOX_INDICATOR_HOLD, 0);
    snowfox_lighting_set_indicator(SNOWFOX_INDICATOR_HOLD, NO_LED, 0, 0, 0);
    return false;
}

static bool show_hold(bool fn, bool sleeping) {
    enum { FRAME_MS = 16, BLINK_MS = 80 };
    static const rgb_t colors[] = {
        [SNOWFOX_HOLD_UPDATE] = {160, 160, 160},
        [SNOWFOX_HOLD_RESET] = {255, 0, 0},
        [SNOWFOX_HOLD_PAIR] = {0, 127, 255},
    };
    if (!hold_cue.visible) {
        return false;
    }
    // Releasing Fn cancels reset and update; show that at once.
    if (hold_cue.active && hold_cue.kind != SNOWFOX_HOLD_PAIR && hold_cue.from_fn && !fn) {
        snowfox_lighting_hold_end();
    }
    if (sleeping) {
        return hide_hold();
    }
    if (timer_elapsed(hold_cue.last_frame) < FRAME_MS) {
        return true;
    }
    hold_cue.last_frame = timer_read();
    if (hold_cue.active) {
        const uint16_t duration = hold_cue.kind == SNOWFOX_HOLD_UPDATE ? SNOWFOX_UPDATE_HOLD_MS :
                                  hold_cue.kind == SNOWFOX_HOLD_RESET  ? SNOWFOX_FACTORY_RESET_HOLD_MS :
                                                                         SNOWFOX_PAIR_HOLD_MS;
        const uint32_t elapsed = timer_elapsed32(hold_cue.started);
        if (elapsed < duration) {
            hold_cue.level = snowfox_cue_curve(progress_of(elapsed, duration));
            hold_cue.background = UINT8_MAX - hold_cue.level;
        } else if (hold_cue.kind == SNOWFOX_HOLD_PAIR) {
            return hide_hold();
        } else {
            const uint32_t armed = elapsed - duration;
            hold_cue.level = armed < 4 * BLINK_MS && !(armed / BLINK_MS & 1) ? 0 : UINT8_MAX;
            hold_cue.background = 0;
        }
    } else {
        const uint32_t elapsed = timer_elapsed32(hold_cue.released_at);
        const bool blending = hold_cue.from_background != 0;
        if (elapsed >= (blending ? INDICATOR_FADE_MS : RELEASE_MS)) {
            return hide_hold();
        }
        const uint8_t weight = blending ? indicator_retreat_level(elapsed, hold_cue.from_background, &hold_cue.background) :
                                          indicator_release_level(elapsed, &hold_cue.background);
        hold_cue.level = interpolate(0, hold_cue.from_level, weight);
    }
    const rgb_t color = colors[hold_cue.kind];
    snowfox_lighting_set_indicator_background(SNOWFOX_INDICATOR_HOLD, hold_cue.background);
    snowfox_lighting_set_indicator(SNOWFOX_INDICATOR_HOLD, hold_cue.led, interpolate(0, color.r, hold_cue.level),
                                   interpolate(0, color.g, hold_cue.level), interpolate(0, color.b, hold_cue.level));
    return true;
}

void snowfox_lighting_update_mode(void) {
    // The LED controllers keep this frame while the loader runs.
    const uint8_t led = last_hold_led != NO_LED ? last_hold_led : g_led_config.matrix_co[3][6]; // physical B
    for (uint8_t slot = 0; slot < SNOWFOX_INDICATOR_COUNT; ++slot) {
        snowfox_lighting_set_indicator_background(slot, 0);
        snowfox_lighting_set_indicator(slot, NO_LED, 0, 0, 0);
    }
    snowfox_profile_lighting_cancel();
    snowfox_lighting_set_usb_sweep(false, 0);
    snowfox_lighting_set_cue_scale(UINT8_MAX);
    snowfox_lighting_set_indicator(SNOWFOX_INDICATOR_HOLD, led, 160, 160, 160);
    rgb_matrix_set_color_all(0, 0, 0);
    rgb_matrix_update_pwm_buffers();
}

// Background level: a slow perceptual fade into sleep, a quick fade up on wake
// and at power-on.
static uint8_t base_fade(bool sleeping, bool usb_sleep) {
    // Waking starts from a visible floor so the first frame already answers.
    enum { BOOT_MS = 220, WAKE_MS = 120, IDLE_MS = 600, USB_SLEEP_MS = 300, WAKE_FLOOR = 64 };
    static uint8_t level, from;
    static bool target_asleep = true, booted;
    static uint16_t duration;
    static uint32_t started;
    if (sleeping != target_asleep) {
        target_asleep = sleeping;
        from = level;
        started = timer_read32();
        duration = sleeping ? (usb_sleep ? USB_SLEEP_MS : IDLE_MS) : booted ? WAKE_MS : BOOT_MS;
        booted = true;
    }
    const uint8_t progress = progress_of(timer_elapsed32(started), duration);
    if (progress == UINT8_MAX) {
        duration = 0; // finished; stays finished across timer wrap
    }
    if (target_asleep) {
        level = snowfox_lighting_scale(from, snowfox_cue_curve(UINT8_MAX - progress));
    } else {
        level = interpolate(MAX(from, WAKE_FLOOR), UINT8_MAX, snowfox_lighting_ease(progress));
    }
    return level;
}

void snowfox_lighting_task(void) {
    // Status markers wait briefly so Fn chords such as arrows stay calm.
    enum { STATUS_DELAY_MS = 250, CUE_FLOOR = 112 };
    static uint16_t last_indicator;
    static bool drew_indicator, powered_down;
    static uint32_t fn_since;
    bool usb_sleep = false;
    bool radio_visible = false;
    bool switching_host = false;

    const bool fn = layer_state_is(SNOWFOX_FN);
    if (!fn) {
        fn_since = timer_read32();
        status_requested = false;
    }
    const bool status_ready = fn && (status_requested || timer_elapsed32(fn_since) >= STATUS_DELAY_MS);
    snowfox_lighting_set_cue_scale(cue_match ? CIE1931_CURVE[MAX(rgb_matrix_get_val(), CUE_FLOOR)] : UINT8_MAX);
#ifdef BLUETOOTH_ENABLE
    static bool was_usb_sleeping;
    snowfox_radio_light_t signal = snowfox_radio_light(status_ready);
    // An automatic reconnect and its outcome stay dark unless someone is at the
    // keyboard: Fn held or a key within the last 10 s. User requests keep their
    // feedback through the full timeout. Radio behaviour itself is unchanged.
    if (!radio_attended(fn) && snowfox_radio_light_automatic()) {
        signal = RADIO_LIGHT_OFF;
    }
    switching_host = snowfox_radio_switching_host();
    // Keep the base effect running between Bluetooth links during a deliberate host switch.
    usb_sleep = !switching_host && snowfox_radio_usb_suspended();
    const bool sleep_edge = usb_sleep && !was_usb_sleeping;
    was_usb_sleeping = usb_sleep;
    radio_visible = show_radio(signal, sleep_edge || suspended);
    radio_visible |= show_radio_previous(sleep_edge || suspended);
#endif

    const bool rgb_sleep = usb_sleep || (!switching_host && battery_backlight_idle());
    // Lock lights rest while the keyboard sleeps and return with the next key.
    const bool locks_awake = !suspended && !rgb_sleep;
    const bool caps_visible = show_lock(SNOWFOX_INDICATOR_CAPS, g_led_config.matrix_co[2][0],
                                        locks_awake && host_keyboard_led_state().caps_lock);
    const bool f_row_visible = show_lock(SNOWFOX_INDICATOR_F_ROW, g_led_config.matrix_co[6][7],
                                         locks_awake && layer_state_is(SNOWFOX_F_ROW));
    const bool gui_visible = show_lock(SNOWFOX_INDICATOR_GUI_LOCK, g_led_config.matrix_co[4][2],
                                       locks_awake && gui_locked);
    bool battery_bars;
    const bool battery_visible = show_battery(&battery_bars);
    const bool sweep_frame = update_usb_plug_sweep(suspended || usb_sleep);
    // Only the estimate itself cancels the layout breath; a placeholder on physical 1 coexists.
    const bool profile_visible = show_profile(usb_sleep, battery_bars || usb_sweep_playing, status_ready);
    const bool hold_visible = show_hold(fn, suspended);
    // Recent physical activity only; do not wake the LEDs just to warn an
    // unattended keyboard. The gauge and existing connection cues have priority.
    const int16_t warning = snowfox_battery_warning(!suspended && !rgb_sleep && !switching_host &&
        !radio_visible && !battery_visible && !profile_visible && !usb_sweep_playing && !hold_visible &&
        !fn && last_matrix_activity_elapsed() < 10000);
    // The base return only exists over a lit, awake base and yields to every
    // cue that outranks the advisory.
    // With RGB off the frames, flushes and release stay exactly as before.
    const bool base_lit = rgb_matrix_is_enabled() && !rgb_sleep;
    const bool warning_visible = show_low_battery(warning, base_lit, base_lit && !suspended && !switching_host &&
        !radio_visible && !battery_visible && !profile_visible && !usb_sweep_playing && !hold_visible);

    // The background is blanked only once its fade has finished.
    const uint8_t level = base_fade(rgb_sleep, usb_sleep);
    const bool blanked = rgb_sleep && !level;
    snowfox_lighting_set_base_level(level);
    if (!suspended && blanked != rgb_matrix_get_suspend_state()) {
        rgb_matrix_set_suspend_state(blanked);
    }
    // For a sleeping computer, switch the drivers off once the lock lights have
    // faded too, so their tail cannot wake them again.
    const bool power_off = blanked && usb_sleep && !caps_visible && !f_row_visible && !gui_visible;
    if (power_off && !powered_down) {
        snowfox_lighting_suspend();
    }
    powered_down = power_off;

    snowfox_lighting_idle();
    if (suspended) {
        return;
    }
    if (blanked || !rgb_matrix_is_enabled()) {
        if (sweep_frame || timer_elapsed(last_indicator) >= 16) {
            const bool showing = radio_visible || caps_visible || f_row_visible || gui_visible || battery_visible ||
                                 profile_visible || warning_visible || hold_visible;
            last_indicator = timer_read();
            const bool pending = snowfox_lighting_flush_pending();
            if (sweep_frame || showing != drew_indicator || (showing && pending)) {
                rgb_matrix_set_color_all(0, 0, 0);
                rgb_matrix_update_pwm_buffers();
            }
            drew_indicator = showing;
        }
    } else if (sweep_frame) {
        rgb_matrix_update_pwm_buffers();
    }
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

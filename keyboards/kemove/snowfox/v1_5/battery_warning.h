// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <stdbool.h>
#include <stdint.h>

// A bar-based advisory, not a cell-voltage protection or cutoff mechanism.
// Keep state independent of EEPROM and USB/VIA protocol versions.
typedef struct {
    uint32_t started;
    uint8_t level, low_samples, warned_level;
    bool active;
} snowfox_battery_warning_t;

static inline void snowfox_battery_warning_reset(snowfox_battery_warning_t *w) {
    *w = (snowfox_battery_warning_t){0};
}

static inline void snowfox_battery_warning_observe(snowfox_battery_warning_t *w, uint8_t bars) {
    // Zero means no trustworthy reading, not an empty battery. Require two
    // consecutive low estimates (each already a median of three ADC batches).
    if (!bars || bars > 2) {
        w->level = w->low_samples = 0;
        w->active = false;
        return;
    }
    w->level = bars;
    if (w->low_samples < 2) {
        ++w->low_samples;
    }
}

// Return -1 to release the LED, or a linear intensity including a dark frame.
// The caller may ease the intensity. Unsigned subtraction tolerates timer wrap.
static inline int16_t snowfox_battery_warning_frame(snowfox_battery_warning_t *w, uint32_t now, bool allowed) {
    enum {
        LOW_REPEAT_MS = 300000,
        ONE_BAR_REPEAT_MS = 120000,
        LOW_PULSE_MS = 1024,
        ONE_BAR_PULSE_MS = 512,
        PULSE_GAP_MS = 128,
    };
    if (!allowed || w->low_samples < 2) {
        w->active = false;
        return -1;
    }
    if (!w->active) {
        const uint32_t repeat = w->level == 1 ? ONE_BAR_REPEAT_MS : LOW_REPEAT_MS;
        if (w->warned_level && w->level >= w->warned_level && now - w->started < repeat) {
            return -1;
        }
        w->active = true;
        w->started = now;
        w->warned_level = w->level;
    }
    const bool one_bar = w->warned_level == 1;
    const uint16_t pulse_ms = one_bar ? ONE_BAR_PULSE_MS : LOW_PULSE_MS;
    uint32_t elapsed = now - w->started;
    if (one_bar && elapsed >= pulse_ms) {
        if (elapsed < pulse_ms + PULSE_GAP_MS) {
            return 0;
        }
        elapsed -= pulse_ms + PULSE_GAP_MS;
    }
    if (elapsed >= pulse_ms) {
        w->active = false;
        return -1;
    }
    const uint16_t half = pulse_ms / 2;
    const uint16_t rise = elapsed < half ? elapsed : pulse_ms - elapsed;
    const uint16_t intensity = rise >> (one_bar ? 0 : 1);
    return intensity > UINT8_MAX ? UINT8_MAX : intensity;
}

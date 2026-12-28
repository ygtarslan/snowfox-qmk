// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "battery.h"

typedef enum {
    // A later slot draws over an earlier one on the same key.
    SNOWFOX_INDICATOR_CAPS,
    SNOWFOX_INDICATOR_RADIO_PREVIOUS, // the slot key just left, fading out
    SNOWFOX_INDICATOR_RADIO,
    SNOWFOX_INDICATOR_F_ROW,
    SNOWFOX_INDICATOR_GUI_LOCK,
    SNOWFOX_INDICATOR_PROFILE_MAC,
    SNOWFOX_INDICATOR_PROFILE_WINDOWS,
    SNOWFOX_INDICATOR_LOW_BATTERY,
    SNOWFOX_INDICATOR_BATTERY,
    SNOWFOX_INDICATOR_HOLD = SNOWFOX_INDICATOR_BATTERY + SNOWFOX_BATTERY_SEGMENTS,
    SNOWFOX_INDICATOR_COUNT,
} snowfox_indicator_t;

void snowfox_lighting_idle(void);
void snowfox_lighting_suspend(void);
uint32_t snowfox_lighting_load(void);
bool snowfox_lighting_flush_pending(void);
void snowfox_lighting_set_indicator(snowfox_indicator_t slot, uint8_t index, uint8_t red, uint8_t green, uint8_t blue);
void snowfox_lighting_set_indicator_background(snowfox_indicator_t slot, uint8_t level);
void snowfox_lighting_set_tint(uint8_t red, uint8_t green, uint8_t blue, uint8_t opacity);
// Master level of the background effect, for sleep and wake fades.
void snowfox_lighting_set_base_level(uint8_t level);
// Scale applied to every indicator and the USB sweep.
void snowfox_lighting_set_cue_scale(uint8_t scale);
bool snowfox_lighting_set_usb_sweep(bool wired, uint16_t elapsed);

static inline uint8_t snowfox_lighting_ease(uint8_t value) {
    const uint32_t scale = UINT8_MAX * UINT8_MAX;
    return ((uint32_t)value * value * (3 * UINT8_MAX - 2 * value) + scale / 2) / scale;
}

// floor(value * weight / 255) without a division.
static inline uint8_t snowfox_lighting_scale(uint8_t value, uint8_t weight) {
    const uint32_t product = (uint32_t)value * weight;
    return (product + 1 + (product >> 8)) >> 8;
}

// QMK's CIE 1931 table (USE_CIE1931_CURVE), already linked for the backlight.
extern const uint8_t CIE1931_CURVE[256];

// Eased progress in perceived lightness, as PWM duty.
static inline uint8_t snowfox_cue_curve(uint8_t progress) {
    return CIE1931_CURVE[snowfox_lighting_ease(progress)];
}

#ifdef VIA_ENABLE
void snowfox_rgb_idle_load(void);
uint8_t snowfox_rgb_idle_get(void);
bool snowfox_rgb_idle_set(uint8_t choice);
bool snowfox_rgb_idle_save(void);
#endif

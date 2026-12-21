// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <stdbool.h>
#include <stdint.h>

// Optional low-charge background brightness cap. Off by default via config.h;
// state is RAM-only and independent of persisted RGB/VIA settings.
#ifndef SNOWFOX_LOW_BATTERY_DIMMING
#    define SNOWFOX_LOW_BATTERY_DIMMING 0
#endif

// Tunable caps in requested-brightness units (0..255). A cap only lowers a
// brighter user setting; it never raises or enables a dimmer/disabled output.
#ifndef SNOWFOX_DIM_TWO_BAR_CAP
#    define SNOWFOX_DIM_TWO_BAR_CAP 160u
#endif
#ifndef SNOWFOX_DIM_ONE_BAR_CAP
#    define SNOWFOX_DIM_ONE_BAR_CAP 96u
#endif
// Entry needs two consecutive low medians like the advisory warning. On the
// documented linear sag model (20 counts at the reference load), maximum white
// load is 2.63x reference and entry at two bars bounds dimmed rebound at six
// bars; release therefore needs two consecutive medians at or above seven.
#ifndef SNOWFOX_DIM_RELEASE_BARS
#    define SNOWFOX_DIM_RELEASE_BARS 7u
#endif
// Matches the existing 220 ms background return fade.
#ifndef SNOWFOX_DIM_FADE_MS
#    define SNOWFOX_DIM_FADE_MS 220u
#endif

#if SNOWFOX_LOW_BATTERY_DIMMING
typedef struct {
    uint8_t level;           // 0 none, 1 one-bar cap, 2 two-bar cap
    uint8_t low_samples;     // consecutive qualified low medians while off
    uint8_t recover_samples; // consecutive qualified recovery medians while dimmed
} snowfox_battery_dimming_t;

static inline void snowfox_battery_dimming_reset(snowfox_battery_dimming_t *d) {
    *d = (snowfox_battery_dimming_t){0};
}

static inline uint8_t snowfox_battery_dimming_cap_for_level(uint8_t level) {
    if (level == 1) {
        return SNOWFOX_DIM_ONE_BAR_CAP;
    }
    if (level == 2) {
        return SNOWFOX_DIM_TWO_BAR_CAP;
    }
    return UINT8_MAX;
}

// Feed each qualified gauge estimate once (0 means unknown/failed ADC).
static inline void snowfox_battery_dimming_observe(snowfox_battery_dimming_t *d, uint8_t bars) {
    if (!bars) {
        // Unknown/failed estimates never enter or release; restart qualification.
        d->low_samples = 0;
        d->recover_samples = 0;
        return;
    }
    if (!d->level) {
        if (bars <= 2) {
            if (d->low_samples < 2) {
                ++d->low_samples;
            }
            if (d->low_samples == 2) {
                d->level = bars;
                d->recover_samples = 0;
            }
        } else {
            d->low_samples = 0;
        }
        return;
    }
    d->low_samples = 0;
    if (bars == 1) {
        // Immediate escalation mirrors the warning; two bars never brighten a
        // latched one-bar cap.
        d->level = 1;
        d->recover_samples = 0;
        return;
    }
    if (bars >= SNOWFOX_DIM_RELEASE_BARS) {
        if (d->recover_samples < 2) {
            ++d->recover_samples;
        }
        if (d->recover_samples == 2) {
            d->level = 0;
            d->recover_samples = 0;
        }
    } else {
        d->recover_samples = 0;
    }
}

uint8_t snowfox_battery_dimming_cap(void);
#endif

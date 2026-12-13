// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "battery.h"

typedef enum {
    SNOWFOX_INDICATOR_CAPS,
    SNOWFOX_INDICATOR_RADIO,
    SNOWFOX_INDICATOR_F_ROW,
    SNOWFOX_INDICATOR_PROFILE,
    SNOWFOX_INDICATOR_BATTERY,
    SNOWFOX_INDICATOR_COUNT = SNOWFOX_INDICATOR_BATTERY + SNOWFOX_BATTERY_SEGMENTS,
} snowfox_indicator_t;

void snowfox_lighting_idle(void);
void snowfox_lighting_suspend(void);
uint32_t snowfox_lighting_load(void);
void snowfox_lighting_set_indicator(snowfox_indicator_t slot, uint8_t index, uint8_t red, uint8_t green, uint8_t blue);
void snowfox_lighting_set_tint(uint8_t red, uint8_t green, uint8_t blue, uint8_t opacity);

#ifdef VIA_ENABLE
void snowfox_rgb_idle_load(void);
uint8_t snowfox_rgb_idle_get(void);
bool snowfox_rgb_idle_set(uint8_t choice);
bool snowfox_rgb_idle_save(void);
enum { SNOWFOX_LIGHTING_DIAGNOSTICS_SIZE = 15 };
bool snowfox_lighting_diagnostics(uint8_t *data);
#endif

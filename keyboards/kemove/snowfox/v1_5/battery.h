// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <stdbool.h>
#include <stdint.h>

enum {
    SNOWFOX_BATTERY_SEGMENTS = 10,
    SNOWFOX_BATTERY_HIDDEN = 0,
};

void snowfox_battery_hold(bool held, bool requires_fn);
uint8_t snowfox_battery_level(void);
bool snowfox_battery_gliding(void);
void snowfox_battery_task(void);

#ifdef RGB_MATRIX_ENABLE
int16_t snowfox_battery_warning(bool allowed);
#endif

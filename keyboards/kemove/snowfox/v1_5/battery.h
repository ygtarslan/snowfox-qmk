// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <stdbool.h>
#include <stdint.h>

enum {
    SNOWFOX_BATTERY_SEGMENTS = 10,
    SNOWFOX_BATTERY_HIDDEN = 0,
#ifdef VIA_ENABLE
    SNOWFOX_BATTERY_DIAGNOSTICS_SIZE = 15,
    SNOWFOX_BATTERY_CAPTURE_SIZE = 17,
#endif
};

void snowfox_battery_hold(bool held, bool requires_fn);
uint8_t snowfox_battery_level(void);
bool snowfox_battery_gliding(void);
void snowfox_battery_task(void);

#ifdef VIA_ENABLE
void snowfox_battery_via_read(uint8_t *data);
bool snowfox_battery_capture_arm(uint16_t interval_seconds);
bool snowfox_battery_capture_read(uint8_t *data);
#endif

// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <stdbool.h>
#include <stdint.h>

enum {
    SNOWFOX_BATTERY_SEGMENTS = 10,
    SNOWFOX_BATTERY_HIDDEN = 0,
};

// What a held manual gauge request can truthfully show. LEVEL means
// snowfox_battery_level() holds the estimate; PENDING means an estimate is
// still being settled or sampled; NONE means the batches on this transport
// failed and no estimate exists.
typedef enum {
    SNOWFOX_GAUGE_STATUS_OFF,
    SNOWFOX_GAUGE_STATUS_PENDING,
    SNOWFOX_GAUGE_STATUS_NONE,
    SNOWFOX_GAUGE_STATUS_LEVEL,
} snowfox_gauge_status_t;

void snowfox_battery_hold(bool held, bool requires_fn);
uint8_t snowfox_battery_level(void);
snowfox_gauge_status_t snowfox_battery_gauge_status(void);
bool snowfox_battery_gliding(void);
void snowfox_battery_task(void);

#ifdef RGB_MATRIX_ENABLE
int16_t snowfox_battery_warning(bool allowed);
#endif

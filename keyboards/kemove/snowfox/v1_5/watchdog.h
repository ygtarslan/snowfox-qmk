// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// Restarts the board when the firmware stops making progress. Start it once,
// then feed it from every path that may run for a while. Feeding before the
// start does nothing.
void snowfox_watchdog_start(void);
void snowfox_watchdog_feed(void);

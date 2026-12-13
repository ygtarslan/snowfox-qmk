// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// The LPC11Uxx ChibiOS driver implements periodic SysTick only. USB startup
// waits on this timer before enabling the device pull-up.
#define CH_CFG_ST_TIMEDELTA 0
#define CH_CFG_ST_FREQUENCY 1000

#include_next <chconf.h>

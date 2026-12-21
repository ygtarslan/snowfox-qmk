// SPDX-License-Identifier: GPL-2.0-or-later
// Minimal action_util.h for report.c: it only needs the report buffers.
#pragma once

#include <stdint.h>
#include "report.h"

#ifdef NKRO_ENABLE
extern report_nkro_t *nkro_report;
#endif
extern report_keyboard_t *keyboard_report;

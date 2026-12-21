// SPDX-License-Identifier: GPL-2.0-or-later
// Minimal host-side ChibiOS RT perimeter for the Phase 10.1 USB report
// metadata native harness. The harness implements the clock, lock and timer
// functions; production code is compiled unchanged.
#pragma once

#define MSG_OK 0

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifndef TRUE
#    define TRUE 1
#endif
#ifndef FALSE
#    define FALSE 0
#endif

#define TIME_IMMEDIATE ((sysinterval_t)0)
#define TIME_INFINITE ((sysinterval_t)-1)

typedef uint32_t systime_t;
typedef uint32_t time_msecs_t;
typedef int32_t  msg_t;
typedef uint32_t sysinterval_t;
typedef int32_t  thread_reference_t;
typedef struct {
    int unused;
} threads_queue_t;

void      osalSysLock(void);
void      osalSysUnlock(void);
void      osalSysLockFromISR(void);
void      osalSysUnlockFromISR(void);
void      osalOsRescheduleS(void);
void      osalDbgCheck(bool condition);
void      osalDbgAssert(bool condition, const char *message);
systime_t chVTGetSystemTimeX(void);
uint32_t  chTimeI2MS(systime_t ticks);
systime_t chVTTimeElapsedSinceX(systime_t start);

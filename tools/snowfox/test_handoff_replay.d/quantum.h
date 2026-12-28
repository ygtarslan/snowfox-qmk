// SPDX-License-Identifier: GPL-2.0-or-later
// Fake QMK umbrella header for the Phase 06 native handoff harness.
// Compiles the real board radio.c, profiles.c, matrix.c and the real QMK
// tmk_core/protocol/report.c against fake clock, UART, GPIO, EEPROM, USB and
// host-driver perimeter functions implemented in test_handoff_replay.c.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "compiler_support.h"
#include "util.h"
#include "led.h"
#include "report.h"
#include "host.h"
#include "connection.h"
#include "usb_util.h"
#include "usb_main.h"
#include "usb_device_state.h"
#include "keycode_config.h"

#define QK_KB_0 0x7E00

// ---------------------------------------------------------------------------
// Timer
// ---------------------------------------------------------------------------
uint32_t timer_read32(void);
uint16_t timer_read(void);
uint32_t timer_elapsed32(uint32_t timestamp);
uint16_t timer_elapsed(uint16_t timestamp);
void wait_ms(uint32_t ms);

// ---------------------------------------------------------------------------
// EEPROM and layers
// ---------------------------------------------------------------------------
typedef uint16_t layer_state_t;
extern layer_state_t default_layer_state;
layer_state_t        default_layer_state_set_user(layer_state_t state);
void                 set_single_default_layer(uint8_t layer);
void                 set_single_persistent_default_layer(uint8_t layer);
uint8_t              get_highest_layer(layer_state_t state);
void                 matrix_scan_user(void);
void                 host_disconnect_active_driver_kb(connection_host_t host);
void                 host_connect_active_driver_kb(connection_host_t host);

uint32_t     eeconfig_read_kb(void);
void         eeconfig_update_kb(uint32_t value);
uint32_t     eeconfig_read_user(void);
void         eeconfig_update_user(uint32_t value);
layer_state_t eeconfig_read_default_layer(void);
void         eeconfig_update_default_layer(layer_state_t state);

// ---------------------------------------------------------------------------
// GPIO / matrix perimeter (real matrix.c is compiled in this test)
// ---------------------------------------------------------------------------
typedef uint32_t pin_t;
typedef uint32_t ioline_t;
typedef uint32_t iomode_t;
typedef uint16_t matrix_row_t; // MATRIX_COLS=9 needs 9 bits, matches quantum/matrix.h

enum {
    A0 = 0,
    A5 = 5,
    A7 = 7,
    A11 = 11,
    A12 = 12,
    A13 = 13,
    A14 = 14,
    A22 = 22,
    A23 = 23,
    B13 = 32 + 13,
    B19 = 32 + 19,
    B20 = 32 + 20,
    B23 = 32 + 23,
    B24 = 32 + 24,
    B25 = 32 + 25,
    B26 = 32 + 26,
    B27 = 32 + 27,
    B28 = 32 + 28,
    B29 = 32 + 29,
    B31 = 32 + 31,
};

#define MODE_FUNC_ALT1 (1u << 0)
#define MODE_FUNC_ALT2 (1u << 1)
#define MODE_AD_DIGITAL (1u << 2)
#define PAL_MODE_INPUT_PULLUP (1u << 8)
#define PAL_MODE_OUTPUT_PUSHPULL (1u << 9)

#define MATRIX_ROWS 8
#define MATRIX_COLS 9
// Mirrors keyboards/kemove/snowfox/v1_5/keyboard.json matrix_pins.
// tools/snowfox/tests/test_handoff_replay.py checks this list against the JSON.
#define MATRIX_ROW_PINS { B25, A0, B20, A5, A7, B19, B23, B24 }
#define MATRIX_COL_PINS { B28, B31, A22, B29, A11, A12, A13, A14, B13 }

void     palSetLineMode(ioline_t line, uint32_t mode);
void     palSetLine(ioline_t line);
void     palClearLine(ioline_t line);
uint32_t palReadLine(ioline_t line);
void     wait_cpuclock(uint32_t cycles);

// ---------------------------------------------------------------------------
// ChibiOS serial perimeter (SD1) used by radio.c
// ---------------------------------------------------------------------------
typedef struct {
    int unused;
} output_queue_t;

typedef struct {
    output_queue_t oqueue;
} SerialDriver;

typedef struct {
    uint32_t speed;
} SerialConfig;

typedef int      msg_t;
typedef uint32_t sysinterval_t;
#define TIME_IMMEDIATE 0

extern SerialDriver SD1;

size_t oqGetEmptyI(const output_queue_t *queue);
void   sdWriteI(SerialDriver *driver, const uint8_t *data, size_t length);
msg_t  sdGetTimeout(SerialDriver *driver, sysinterval_t timeout);
void   sdStart(SerialDriver *driver, const SerialConfig *config);
void   sdStop(SerialDriver *driver);
void   chSysLock(void);
void   chSysUnlock(void);

typedef struct {
    uint32_t INFO; // USB frame number
} fake_lpc_usb_t;
#define LPC_USB (&h_lpc_usb)
#define usbGetDriverStateI(driver) ((driver)->state)

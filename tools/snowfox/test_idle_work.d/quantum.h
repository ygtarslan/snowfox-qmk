// SPDX-License-Identifier: GPL-2.0-or-later
// Minimal fake of QMK's quantum.h for the native idle-work lighting test.
// Compiles the real board indicators.c and sled1734x.c against a fake clock,
// SPI capture and QMK driver sinks supplied by test_idle_work.c. This
// directory is on the include path for that test only, after the board and
// repository includes, so it is never seen by a firmware build.
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#define RGB_MATRIX_ENABLE
#define BLUETOOTH_ENABLE

#ifndef SNOWFOX_LOW_BATTERY_DIMMING
#    define SNOWFOX_LOW_BATTERY_DIMMING 0
#endif

#define MATRIX_ROWS 8
#define MATRIX_COLS 9
#define RGB_MATRIX_LED_COUNT 61
#define QK_KB_0 0x7E00
#define NO_LED 255

#ifndef MIN
#    define MIN(a, b) (((a) < (b)) ? (a) : (b))
#endif
#ifndef MAX
#    define MAX(a, b) (((a) > (b)) ? (a) : (b))
#endif
#ifndef ARRAY_SIZE
#    define ARRAY_SIZE(array) (sizeof(array) / sizeof((array)[0]))
#endif

// Fake clock and matrix activity.
uint32_t timer_read32(void);
uint16_t timer_read(void);
uint32_t timer_elapsed32(uint32_t timestamp);
uint16_t timer_elapsed(uint16_t timestamp);
uint32_t last_matrix_activity_elapsed(void);
void     wait_ms(uint32_t ms);

// Layers, matrix and host LED state.
typedef uint32_t layer_state_t;
extern layer_state_t default_layer_state;
bool     layer_state_is(uint8_t layer);
uint8_t  get_highest_layer(layer_state_t state);
typedef uint8_t matrix_row_t;
matrix_row_t matrix_get_row(uint8_t row);
typedef union {
    uint8_t raw;
    struct {
        bool    num_lock : 1;
        bool    caps_lock : 1;
        bool    scroll_lock : 1;
        bool    compose : 1;
        bool    kana : 1;
        uint8_t reserved : 3;
    };
} led_t;
led_t host_keyboard_led_state(void);

// RGB matrix types and sinks.
typedef struct {
    uint8_t r, g, b;
} rgb_t;
typedef struct {
    uint8_t x, y;
} led_point_t;
typedef struct {
    uint8_t     matrix_co[MATRIX_ROWS][MATRIX_COLS];
    led_point_t point[RGB_MATRIX_LED_COUNT];
    uint8_t     flags[RGB_MATRIX_LED_COUNT];
} led_config_t;
extern const led_config_t g_led_config;

typedef struct {
    void (*init)(void);
    void (*set_color)(int index, uint8_t r, uint8_t g, uint8_t b);
    void (*set_color_all)(uint8_t r, uint8_t g, uint8_t b);
    void (*flush)(void);
} rgb_matrix_driver_t;
extern const rgb_matrix_driver_t rgb_matrix_driver;

uint8_t rgb_matrix_get_val(void);
void    rgb_matrix_set_color_all(uint8_t red, uint8_t green, uint8_t blue);
void    rgb_matrix_update_pwm_buffers(void);
void    rgb_matrix_set_suspend_state(bool suspend);
bool    rgb_matrix_get_suspend_state(void);
bool    rgb_matrix_is_enabled(void);

// Suspend hooks called by the board's *_kb handlers.
void suspend_power_down_user(void);
void suspend_wakeup_init_user(void);

// GPIO / SPI perimeter used by sled1734x.c.
typedef int ioline_t;
enum {
    A19 = 1019,
    B16 = 2016,
    A21 = 1021,
    B21 = 2021,
    B15 = 2015,
};
#define MODE_FUNC_ALT2 (1u << 0)
#define MODE_FUNC_ALT3 (1u << 5)
#define MODE_AD_DIGITAL (1u << 3)
#define PAL_MODE_OUTPUT_PUSHPULL (1u << 4)
void palSetLineMode(ioline_t line, uint32_t mode);
void palSetLine(ioline_t line);
void palClearLine(ioline_t line);

typedef struct {
    uint32_t clock_divider;
    uint32_t clock_prescaler;
    uint32_t clock_rate;
    uint32_t data_size;
} SPIConfig;
typedef struct {
    int unused;
} SPIDriver;
extern SPIDriver SPID1;
void spiStart(SPIDriver *spip, const SPIConfig *config);
void spiSend(SPIDriver *spip, size_t n, const void *txbuf);

// USB frame counter used by snowfox_usb_host_traffic().
typedef struct {
    volatile uint32_t INFO;
} snowfox_fake_usb_regs_t;
extern snowfox_fake_usb_regs_t snowfox_fake_usb_regs;
#define LPC_USB (&snowfox_fake_usb_regs)
#define USB_INFO_FRAME_NR_MASK 0x7FFu

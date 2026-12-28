// SPDX-License-Identifier: GPL-2.0-or-later
// Minimal fake of QMK's quantum.h so the board's battery.c and indicators.c
// compile natively against the harness in test_battery_warning_integration.c.
// Only the APIs those two translation units reference exist here; each maps to
// a fake clock, fake ADC/USB register or recording sink in the test. This
// directory is on the include path for that test only, after the board and
// repository includes, so it is never seen by a firmware build.
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

// Feature set of the compiled board translation units (default keymap build).
#define RGB_MATRIX_ENABLE
#define BLUETOOTH_ENABLE

#define CPU_CLOCK 48000000u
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
bool    layer_state_is(uint8_t layer);
uint8_t get_highest_layer(layer_state_t state);
typedef uint8_t matrix_row_t;
matrix_row_t matrix_get_row(uint8_t row);
typedef union {
    uint8_t raw;
    struct {
        bool     num_lock : 1;
        bool     caps_lock : 1;
        bool     scroll_lock : 1;
        bool     compose : 1;
        bool     kana : 1;
        uint8_t  reserved : 3;
    };
} led_t;
led_t host_keyboard_led_state(void);

// RGB matrix sinks.
typedef struct {
    uint8_t r, g, b;
} rgb_t;
typedef struct {
    uint8_t matrix_co[MATRIX_ROWS][MATRIX_COLS];
} led_config_t;
extern const led_config_t g_led_config;
void rgb_matrix_set_color_all(uint8_t red, uint8_t green, uint8_t blue);
void rgb_matrix_update_pwm_buffers(void);
void rgb_matrix_set_suspend_state(bool suspend);
bool rgb_matrix_get_suspend_state(void);
bool rgb_matrix_is_enabled(void);
uint8_t rgb_matrix_get_val(void);

// Suspend hooks called by the board's *_kb handlers.
void suspend_power_down_user(void);
void suspend_wakeup_init_user(void);

// Forbidden-write sinks: the warning must never reach these. Declared here so
// any accidental call from a compiled board translation unit links to a
// counting stub instead of failing silently.
void host_keyboard_send(void *report);
void eeconfig_update_kb(uint32_t value);
void eeconfig_update_user(uint32_t value);

// Fake LPC11Uxx peripherals.
typedef struct {
    volatile uint32_t CR;
    volatile uint32_t INTEN;
    volatile uint32_t DR[8];
} snowfox_fake_adc_regs_t;
typedef struct {
    volatile uint32_t SYSAHBCLKCTRL;
    volatile uint32_t PDRUNCFG;
} snowfox_fake_syscon_regs_t;
typedef struct {
    volatile uint32_t INFO;
} snowfox_fake_usb_regs_t;
extern snowfox_fake_adc_regs_t   snowfox_fake_adc_regs;
extern snowfox_fake_syscon_regs_t snowfox_fake_syscon_regs;
extern snowfox_fake_usb_regs_t   snowfox_fake_usb_regs;
// The battery ADC is scripted per conversion (warm-up plus eight samples) at
// the register-access perimeter so mixed batches, overrun and poll timeout can
// be exercised through the real read_adc/read_battery path.
snowfox_fake_adc_regs_t *snowfox_fake_adc_access(void);
#define LPC_ADC (snowfox_fake_adc_access())
#define LPC_SYSCON (&snowfox_fake_syscon_regs)
#define LPC_USB (&snowfox_fake_usb_regs)
#define SYSCON_SYSAHBCLKCTRL_ADC (1u << 13)
#define SYSCON_PDRUNCFG_ADC_PD (1u << 4)
#define USB_INFO_FRAME_NR_MASK 0x7FFu

typedef int ioline_t;
#define A15 15
#define MODE_FUNC_ALT2 (1u << 0)
#define MODE_DIR_IN (1u << 1)
#define MODE_MODE_INACTIVE (0u)
#define MODE_AD_ANALOG (1u << 2)
void palSetLineMode(ioline_t line, uint32_t mode);

// SPDX-License-Identifier: GPL-2.0-or-later
/* Native reference helper for tools/snowfox/battery_replay.py cross-checks.
 *
 * Compiles the production battery.c for the host with a fake clock, scripted
 * ADC conversions, wired/load inputs and the real battery_warning.h. Support
 * code only: it is not named test_*.c and is compiled by the Python test into
 * a temporary directory; it never touches the keyboard or build outputs.
 *
 * Commands (stdin):
 *   functions
 *     seg <raw> <wired0|1>              -> production battery_segments()
 *     hyst <raw> <wired0|1> <previous>  -> production hysteresis
 *     sag <load>                        -> production rgb_sag_correction()
 *   task <wired0|1> <initial_load>
 *     then one line per sampling batch:
 *       <load> ok <raw>
 *       <load> partial <raw>            (7 of 8 conversions valid)
 *       <load> zero                     (8 valid conversions of 0)
 *       <load> full                     (8 valid conversions of 1023)
 *       <load> fail                     (0 of 8 conversions valid)
 *     drives snowfox_battery_task() at its production cadence, inserting the
 *     discarded settling/refresh batch automatically, and prints one line per
 *     completed estimate: "estimate <time_ms> <bars> <warning_low_samples>".
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "quantum.h"
#include "usb_util.h"

snowfox_fake_adc_regs_t snowfox_fake_adc_regs;
snowfox_fake_syscon_regs_t snowfox_fake_syscon_regs;
snowfox_fake_usb_regs_t snowfox_fake_usb_regs;
layer_state_t default_layer_state;

static uint32_t now_ms;
static bool fake_wired;
static uint32_t fake_load;

uint32_t timer_read32(void) { return now_ms; }
uint16_t timer_read(void) { return (uint16_t)now_ms; }
uint32_t timer_elapsed32(uint32_t timestamp) { return now_ms - timestamp; }
uint16_t timer_elapsed(uint16_t timestamp) { return (uint16_t)(timer_read() - timestamp); }
uint32_t last_matrix_activity_elapsed(void) { return 1000000u; }
void wait_ms(uint32_t ms) { (void)ms; }
bool layer_state_is(uint8_t layer) { (void)layer; return false; }
uint8_t get_highest_layer(layer_state_t state) { (void)state; return 0; }
matrix_row_t matrix_get_row(uint8_t row) { (void)row; return 0; }
led_t host_keyboard_led_state(void) { return (led_t){.raw = 0}; }
bool usb_connected_state(void) { return fake_wired; }
uint32_t snowfox_lighting_load(void) { return fake_load; }
void palSetLineMode(ioline_t line, uint32_t mode) { (void)line; (void)mode; }

#include "battery.c"

typedef enum {
    CONV_VALID,
    CONV_FAIL,
} conv_kind_t;

typedef struct {
    conv_kind_t kind;
    uint16_t raw;
} conversion_t;

enum { FAKE_CONVERSIONS = 9 }; // one discarded read_adc plus BATTERY_SAMPLES
enum fake_phase { PHASE_BATCH_START, PHASE_CLEAR, PHASE_START, PHASE_POLL, PHASE_STOP };

static conversion_t batch_conversions[FAKE_CONVERSIONS];
static uint8_t conversion_index;
static uint16_t poll_count;
static enum fake_phase phase = PHASE_BATCH_START;

snowfox_fake_adc_regs_t *snowfox_fake_adc_access(void) {
    switch (phase) {
        case PHASE_BATCH_START:
            conversion_index = 0;
            poll_count = 0;
            phase = PHASE_CLEAR;
            break;
        case PHASE_CLEAR:
            snowfox_fake_adc_regs.DR[BATTERY_CHANNEL] = 0;
            phase = PHASE_START;
            break;
        case PHASE_START:
            poll_count = 0;
            phase = PHASE_POLL;
            break;
        case PHASE_POLL: {
            const conversion_t *conversion = &batch_conversions[conversion_index];
            if (conversion->kind == CONV_FAIL) {
                snowfox_fake_adc_regs.DR[BATTERY_CHANNEL] = 0;
                if (++poll_count == ADC_POLLS) {
                    phase = PHASE_STOP;
                }
            } else {
                snowfox_fake_adc_regs.DR[BATTERY_CHANNEL] =
                    ((uint32_t)conversion->raw << 6) | (1u << 31);
                phase = PHASE_STOP;
            }
            break;
        }
        case PHASE_STOP:
            if (++conversion_index == FAKE_CONVERSIONS) {
                conversion_index = 0;
                phase = PHASE_BATCH_START;
            } else {
                phase = PHASE_CLEAR;
            }
            break;
    }
    return &snowfox_fake_adc_regs;
}

static void fill_batch(conv_kind_t kind, uint16_t raw, bool partial) {
    if (phase != PHASE_BATCH_START) {
        fprintf(stderr, "ADC batch phase not idle\n");
        exit(2);
    }
    batch_conversions[0] = (conversion_t){CONV_VALID, 600}; // discarded first conversion
    for (uint8_t i = 1; i < FAKE_CONVERSIONS; ++i) {
        bool fail = kind == CONV_FAIL || (partial && i == FAKE_CONVERSIONS - 1);
        batch_conversions[i] = (conversion_t){fail ? CONV_FAIL : CONV_VALID, raw};
    }
}

static int command_functions(void) {
    char op[16];
    while (scanf("%15s", op) == 1) {
        if (strcmp(op, "seg") == 0) {
            unsigned raw, wired;
            if (scanf("%u %u", &raw, &wired) != 2 || raw > 1023 || wired > 1) return 2;
            printf("%u\n", (unsigned)battery_segments((uint16_t)raw, wired != 0));
        } else if (strcmp(op, "hyst") == 0) {
            unsigned raw, wired, previous;
            if (scanf("%u %u %u", &raw, &wired, &previous) != 3 || raw > 1023 || wired > 1 || previous > 10) return 2;
            printf("%u\n", (unsigned)battery_level_with_hysteresis((uint16_t)raw, wired != 0, (uint8_t)previous));
        } else if (strcmp(op, "sag") == 0) {
            unsigned long load;
            if (scanf("%lu", &load) != 1 || load > UINT32_MAX) return 2;
            fake_load = (uint32_t)load;
            printf("%u\n", (unsigned)rgb_sag_correction());
        } else {
            return 2;
        }
    }
    return 0;
}

static int command_task(bool wired, uint32_t initial_load) {
    fake_wired = wired;
    fake_load = initial_load;
    now_ms = 0;

    // First call initializes the gauge into GAUGE_SETTLING at t = 0.
    snowfox_battery_task();
    if (gauge_sampling != GAUGE_SETTLING) {
        fprintf(stderr, "unexpected initial gauge state\n");
        return 2;
    }

    unsigned long load;
    char kind[16];
    unsigned raw;
    while (scanf("%lu %15s", &load, kind) == 2) {
        if (load > UINT32_MAX) return 2;
        if (strcmp(kind, "zero") == 0 || strcmp(kind, "full") == 0 || strcmp(kind, "fail") == 0) {
            raw = 0;
        } else if (scanf("%u", &raw) != 1 || raw > 1023) {
            return 2;
        }
        bool is_fail = strcmp(kind, "fail") == 0;
        bool is_zero = strcmp(kind, "zero") == 0;
        bool is_full = strcmp(kind, "full") == 0;
        bool is_partial = strcmp(kind, "partial") == 0;
        if (!is_fail && !is_zero && !is_full && !is_partial && strcmp(kind, "ok") != 0) return 2;

        // Consume any discarded settling/refresh batch before the next sample.
        while (gauge_sampling == GAUGE_SETTLING || gauge_sampling == GAUGE_REFRESH_WAIT) {
            fill_batch(CONV_VALID, 600, false);
            const uint32_t interval = gauge_sampling == GAUGE_SETTLING ? BATTERY_SETTLE_MS : BATTERY_REFRESH_MS;
            now_ms = gauge_sampled_at + interval;
            snowfox_battery_task();
        }
        if (gauge_sampling != GAUGE_SAMPLING) return 2;

        fake_load = (uint32_t)load;
        if (is_fail) fill_batch(CONV_FAIL, 0, false);
        else if (is_zero) fill_batch(CONV_VALID, 0, false);
        else if (is_full) fill_batch(CONV_VALID, 1023, false);
        else if (is_partial) fill_batch(CONV_VALID, (uint16_t)raw, true);
        else fill_batch(CONV_VALID, (uint16_t)raw, false);

        now_ms = gauge_sampled_at + BATTERY_BATCH_INTERVAL_MS;
        snowfox_battery_task();
        if (gauge_sampling == GAUGE_REFRESH_WAIT) {
            printf("estimate %u %u %u\n", (unsigned)now_ms, (unsigned)gauge_cached_level,
                   (unsigned)(wired ? 0 : warning.low_samples));
        }
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "functions") == 0) {
        return command_functions();
    }
    if (argc == 4 && strcmp(argv[1], "task") == 0) {
        unsigned wired;
        unsigned long load;
        if (sscanf(argv[2], "%u", &wired) != 1 || wired > 1 || sscanf(argv[3], "%lu", &load) != 1 || load > UINT32_MAX) {
            return 2;
        }
        return command_task(wired != 0, (uint32_t)load);
    }
    fprintf(stderr, "usage: %s functions | task <wired0|1> <load>\n", argv[0]);
    return 2;
}

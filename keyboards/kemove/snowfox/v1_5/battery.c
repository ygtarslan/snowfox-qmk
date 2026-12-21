// SPDX-License-Identifier: GPL-2.0-or-later
#include "quantum.h"
#include "battery.h"
#include "battery_dimming.h"
#include "snowfox.h"
#include "usb_util.h"
#ifdef RGB_MATRIX_ENABLE
#    include "sled1734x.h"
#    include "battery_warning.h"
#endif

enum {
    BATTERY_CHANNEL = 4,
    ADC_CLOCK_HZ = 1500000,
    ADC_POLLS = 2048,
    BATTERY_SAMPLES = 8,
    // Board reference empty level and interpolation ceiling tuned to the measured near-full band.
    BATTERY_RAW_EMPTY = 546,
    BATTERY_RAW_FULL = 637,
    // Scale floor places the low-charge USB median (591) in the two-bar band.
    // The top band begins at the lower edge of the observed charging plateau.
    BATTERY_USB_SCALE_FLOOR = 578,
    BATTERY_USB_RAW_TOP = 649,
    BATTERY_LEVEL_HYSTERESIS = 3,
    BATTERY_SETTLE_MS = 1000,
    BATTERY_REFRESH_MS = 15000,
    BATTERY_BATCH_INTERVAL_MS = 250,
    BATTERY_MAX_BATCHES = 6,
    // At the normal refresh cadence, each window spans about 15 minutes.
    BATTERY_FULL_WINDOW_SAMPLES = 57,
    BATTERY_FULL_MAX_RISE = 2,
    // Paired unplugged capture: approximately 20 raw counts of sag with solid (0, 255, 36).
    BATTERY_RGB_REFERENCE_DROP = 20,
    BATTERY_RGB_REFERENCE_LOAD = 61u * (255u + 36u) * 41u,
};

#define ADC_START_NOW (1u << 24)
#define ADC_DONE (1u << 31)
#define ADC_OVERRUN (1u << 30)

_Static_assert(CPU_CLOCK % ADC_CLOCK_HZ == 0, "ADC divider must be integral");
_Static_assert(1023u * BATTERY_FULL_WINDOW_SAMPLES + BATTERY_FULL_WINDOW_SAMPLES / 2 <= UINT16_MAX,
               "Wired battery window must fit in a 16-bit sum");

typedef struct {
    uint16_t average;
    uint16_t minimum;
    uint16_t maximum;
    uint8_t count;
} battery_reading_t;

enum gauge_sampling_state {
    GAUGE_UNINITIALIZED,
    GAUGE_SETTLING,
    GAUGE_SAMPLING,
    GAUGE_REFRESH_WAIT,
};

static enum gauge_sampling_state gauge_sampling;
static uint32_t gauge_sampled_at;
static uint16_t gauge_samples[3];
static uint8_t gauge_sample_count;
static uint8_t gauge_attempts;
static uint8_t gauge_cached_level;
static uint8_t gauge_level;
static bool gauge_held;
static bool gauge_requires_fn;
static bool gauge_wired;
// Set when every batch of an attempt failed; cleared by a new estimate or transport.
static bool gauge_unavailable;
#ifdef RGB_MATRIX_ENABLE
static snowfox_battery_warning_t warning;
#    if SNOWFOX_LOW_BATTERY_DIMMING
static snowfox_battery_dimming_t dimming;

uint8_t snowfox_battery_dimming_cap(void) {
    return snowfox_battery_dimming_cap_for_level(dimming.level);
}
#    endif

int16_t snowfox_battery_warning(bool allowed) {
    return snowfox_battery_warning_frame(&warning, timer_read32(), allowed && !gauge_wired && !gauge_held && !usb_connected_state());
}
#endif

typedef struct {
    uint16_t sum;
    uint16_t previous_mean;
    uint8_t count;
    bool full;
} wired_plateau_t;

static wired_plateau_t wired_plateau;

static bool read_adc(uint16_t *value) {
    // Read the channel register once to clear any result from a prior attempt.
    (void)LPC_ADC->DR[BATTERY_CHANNEL];
    LPC_ADC->CR = (1u << BATTERY_CHANNEL) | ((CPU_CLOCK / ADC_CLOCK_HZ - 1u) << 8) | ADC_START_NOW;
    for (uint16_t i = 0; i < ADC_POLLS; ++i) {
        const uint32_t result = LPC_ADC->DR[BATTERY_CHANNEL];
        if (result & ADC_DONE) {
            LPC_ADC->CR = 0;
            *value = (result >> 6) & 0x3FF;
            return !(result & ADC_OVERRUN);
        }
    }
    LPC_ADC->CR = 0;
    return false;
}

static battery_reading_t read_battery(void) {
    battery_reading_t reading = {.minimum = UINT16_MAX, .average = UINT16_MAX, .maximum = UINT16_MAX};
    palSetLineMode(A15, MODE_FUNC_ALT2 | MODE_DIR_IN | MODE_MODE_INACTIVE | MODE_AD_ANALOG);
    LPC_SYSCON->SYSAHBCLKCTRL |= SYSCON_SYSAHBCLKCTRL_ADC;
    LPC_SYSCON->PDRUNCFG &= ~SYSCON_PDRUNCFG_ADC_PD;
    LPC_ADC->INTEN = 0;
    wait_ms(1);

    uint16_t sum = 0;
    uint16_t sample;
    (void)read_adc(&sample);
    for (uint8_t i = 0; i < BATTERY_SAMPLES; ++i) {
        if (read_adc(&sample)) {
            reading.maximum = reading.count ? MAX(reading.maximum, sample) : sample;
            reading.minimum = MIN(reading.minimum, sample);
            sum += sample;
            ++reading.count;
        }
    }

    LPC_SYSCON->PDRUNCFG |= SYSCON_PDRUNCFG_ADC_PD;
    LPC_SYSCON->SYSAHBCLKCTRL &= ~SYSCON_SYSAHBCLKCTRL_ADC;
    if (reading.count) {
        reading.average = (sum + reading.count / 2) / reading.count;
    }
    return reading;
}

static uint8_t battery_segments(uint16_t raw, bool wired) {
    const uint16_t floor = wired ? BATTERY_USB_SCALE_FLOOR : BATTERY_RAW_EMPTY;
    const uint16_t ceiling = wired ? BATTERY_USB_RAW_TOP : BATTERY_RAW_FULL;
    if (raw <= floor) {
        return 1;
    }
    if (raw >= ceiling) {
        return SNOWFOX_BATTERY_SEGMENTS;
    }
    const uint16_t span = ceiling - floor;
    const uint8_t steps = wired ? SNOWFOX_BATTERY_SEGMENTS - 1 : SNOWFOX_BATTERY_SEGMENTS;
    return ((raw - floor) * steps + span - 1) / span;
}

static uint8_t battery_level_with_hysteresis(uint16_t raw, bool wired, uint8_t previous_level) {
    const uint8_t level = battery_segments(raw, wired);
    if (level < previous_level) {
        return MIN(previous_level, battery_segments(raw + BATTERY_LEVEL_HYSTERESIS, wired));
    }
    return level;
}

static void update_wired_plateau(uint16_t raw, uint8_t level) {
    if (level != SNOWFOX_BATTERY_SEGMENTS) {
        wired_plateau = (wired_plateau_t){0};
        return;
    }
    if (wired_plateau.full) {
        return;
    }
    wired_plateau.sum += raw;
    if (++wired_plateau.count == BATTERY_FULL_WINDOW_SAMPLES) {
        const uint16_t mean = (wired_plateau.sum + BATTERY_FULL_WINDOW_SAMPLES / 2) / BATTERY_FULL_WINDOW_SAMPLES;
        wired_plateau.full = wired_plateau.previous_mean && mean <= wired_plateau.previous_mean + BATTERY_FULL_MAX_RISE;
        wired_plateau.previous_mean = mean;
        wired_plateau.sum = 0;
        wired_plateau.count = 0;
    }
}

static uint8_t rgb_sag_correction(void) {
#ifdef RGB_MATRIX_ENABLE
    const uint32_t load = MIN(snowfox_lighting_load(), BATTERY_RGB_REFERENCE_LOAD);
    return (load * BATTERY_RGB_REFERENCE_DROP + BATTERY_RGB_REFERENCE_LOAD / 2) / BATTERY_RGB_REFERENCE_LOAD;
#else
    return 0;
#endif
}

void snowfox_battery_hold(bool held, bool requires_fn) {
    gauge_held = held;
    gauge_requires_fn = requires_fn;
    gauge_level = SNOWFOX_BATTERY_HIDDEN;
}

uint8_t snowfox_battery_level(void) {
    return gauge_level;
}

snowfox_gauge_status_t snowfox_battery_gauge_status(void) {
    if (!gauge_held) {
        return SNOWFOX_GAUGE_STATUS_OFF;
    }
    if (gauge_level != SNOWFOX_BATTERY_HIDDEN) {
        return SNOWFOX_GAUGE_STATUS_LEVEL;
    }
    // Uninitialized, settling and sampling are all a measurement in progress.
    // A later retry after failed batches stays NONE until a median exists.
    return gauge_unavailable ? SNOWFOX_GAUGE_STATUS_NONE : SNOWFOX_GAUGE_STATUS_PENDING;
}

bool snowfox_battery_gliding(void) {
    return gauge_wired && !wired_plateau.full;
}

void snowfox_battery_task(void) {
    if (gauge_held && gauge_requires_fn && !layer_state_is(SNOWFOX_FN)) {
        snowfox_battery_hold(false, false);
    }
    const bool wired = usb_connected_state();
    if (gauge_sampling == GAUGE_UNINITIALIZED || wired != gauge_wired) {
        wired_plateau = (wired_plateau_t){0};
#ifdef RGB_MATRIX_ENABLE
        snowfox_battery_warning_reset(&warning);
#endif
#if defined(RGB_MATRIX_ENABLE) && SNOWFOX_LOW_BATTERY_DIMMING
        snowfox_battery_dimming_reset(&dimming);
#endif
        gauge_level = SNOWFOX_BATTERY_HIDDEN;
        gauge_cached_level = SNOWFOX_BATTERY_HIDDEN;
        gauge_unavailable = false;
        gauge_wired = wired;
        gauge_sampling = GAUGE_SETTLING;
        gauge_sampled_at = timer_read32();
    }

    if (gauge_held && gauge_level == SNOWFOX_BATTERY_HIDDEN) {
        gauge_level = gauge_cached_level;
    }
    // Keep the displayed estimate fixed and sample under the normal lighting load.
    if (gauge_level != SNOWFOX_BATTERY_HIDDEN) {
        return;
    }
    const uint32_t interval = gauge_sampling == GAUGE_SAMPLING ? BATTERY_BATCH_INTERVAL_MS :
                              gauge_sampling == GAUGE_SETTLING ? BATTERY_SETTLE_MS : BATTERY_REFRESH_MS;
    if (timer_elapsed32(gauge_sampled_at) < interval) {
        return;
    }

    const battery_reading_t reading = read_battery();
    gauge_sampled_at = timer_read32();
    if (gauge_sampling != GAUGE_SAMPLING) {
        // The first complete batch after idle can be an outlier.
        gauge_sampling = GAUGE_SAMPLING;
        gauge_sample_count = 0;
        gauge_attempts = 0;
        return;
    }
    if (reading.count == BATTERY_SAMPLES && reading.minimum > 0 && reading.maximum < 1023 &&
        (!wired || reading.minimum >= BATTERY_RAW_EMPTY / 2)) {
        const uint8_t correction = wired ? 0 : rgb_sag_correction();
        gauge_samples[gauge_sample_count++] = MIN(1023u, reading.average + correction);
    }
    if (gauge_sample_count == ARRAY_SIZE(gauge_samples)) {
        const uint16_t a = gauge_samples[0], b = gauge_samples[1], c = gauge_samples[2];
        const uint16_t median = a + b + c - MIN(a, MIN(b, c)) - MAX(a, MAX(b, c));
        gauge_cached_level = battery_level_with_hysteresis(median, wired, gauge_cached_level);
        gauge_unavailable = false;
        if (wired) {
            update_wired_plateau(median, gauge_cached_level);
        }
#ifdef RGB_MATRIX_ENABLE
        else {
            snowfox_battery_warning_observe(&warning, gauge_cached_level);
#    if SNOWFOX_LOW_BATTERY_DIMMING
            snowfox_battery_dimming_observe(&dimming, gauge_cached_level);
#    endif
        }
#endif
        gauge_sampling = GAUGE_REFRESH_WAIT;
        if (gauge_held) {
            // Hand the new estimate to a waiting request in the same pass, so
            // no stale placeholder frame separates it from the bars.
            gauge_level = gauge_cached_level;
        }
    } else if (++gauge_attempts == BATTERY_MAX_BATCHES) {
        wired_plateau = (wired_plateau_t){0};
        gauge_cached_level = SNOWFOX_BATTERY_HIDDEN;
        gauge_unavailable = true;
#ifdef RGB_MATRIX_ENABLE
        snowfox_battery_warning_observe(&warning, SNOWFOX_BATTERY_HIDDEN);
#    if SNOWFOX_LOW_BATTERY_DIMMING
        snowfox_battery_dimming_observe(&dimming, SNOWFOX_BATTERY_HIDDEN);
#    endif
#endif
        gauge_sampling = GAUGE_REFRESH_WAIT;
    }
}

// SPDX-License-Identifier: GPL-2.0-or-later
#include "quantum.h"
#include "battery.h"
#include "snowfox.h"
#include "usb_util.h"
#ifdef RGB_MATRIX_ENABLE
#    include "sled1734x.h"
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
#ifdef VIA_ENABLE
    BATTERY_DIAGNOSTICS_VERSION = 3,
    CAPTURE_VERSION = 2,
    CAPTURE_STATUS = UINT8_MAX,
    CAPTURE_CAPACITY = 16,
    CAPTURE_ARM_TIMEOUT_MS = 120000,
    CAPTURE_SETTLE_MS = 6000,
    CAPTURE_WARMUP_MS = 1000,
#endif
};

#define ADC_START_NOW (1u << 24)
#define ADC_DONE (1u << 31)
#define ADC_OVERRUN (1u << 30)
#define USB_VBUS_PRESENT (1u << 28)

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

typedef struct {
    uint16_t sum;
    uint16_t previous_mean;
    uint8_t count;
    bool full;
} wired_plateau_t;

static wired_plateau_t wired_plateau;

#ifdef VIA_ENABLE
enum capture_state { CAPTURE_EMPTY, CAPTURE_ARMED, CAPTURE_RECORDING, CAPTURE_COMPLETE };

typedef struct {
    uint32_t elapsed_seconds;
    battery_reading_t adc;
    uint8_t brightness;
    bool charge_input;
} capture_sample_t;

static capture_sample_t capture[CAPTURE_CAPACITY];
static enum capture_state capture_state;
static uint32_t capture_started;
static uint32_t capture_next_ms;
static uint16_t capture_interval_seconds;
static uint8_t capture_count;
static bool capture_adc_warmed;
#endif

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

bool snowfox_battery_gliding(void) {
    return gauge_wired && !wired_plateau.full;
}

static void battery_gauge_task(void) {
    if (gauge_held && gauge_requires_fn && !layer_state_is(SNOWFOX_FN)) {
        snowfox_battery_hold(false, false);
    }
    const bool wired = usb_connected_state();
    if (gauge_sampling == GAUGE_UNINITIALIZED || wired != gauge_wired) {
        wired_plateau = (wired_plateau_t){0};
        gauge_level = SNOWFOX_BATTERY_HIDDEN;
        gauge_cached_level = SNOWFOX_BATTERY_HIDDEN;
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
        if (wired) {
            update_wired_plateau(median, gauge_cached_level);
        }
        gauge_sampling = GAUGE_REFRESH_WAIT;
    } else if (++gauge_attempts == BATTERY_MAX_BATCHES) {
        wired_plateau = (wired_plateau_t){0};
        gauge_cached_level = SNOWFOX_BATTERY_HIDDEN;
        gauge_sampling = GAUGE_REFRESH_WAIT;
    }
}

#ifdef VIA_ENABLE
static bool read_charge_input(void) {
    // Stock firmware samples PIO0_17 alongside the ADC. Its electrical role is unverified.
    palSetLineMode(A17, MODE_DIR_IN | MODE_MODE_INACTIVE | MODE_AD_DIGITAL);
    return palReadLine(A17);
}

static void write_u16(uint8_t *output, uint16_t value) {
    output[0] = value >> 8;
    output[1] = value & 0xFF;
}

void snowfox_battery_via_read(uint8_t *data) {
    const battery_reading_t reading = read_battery();
    data[3] = BATTERY_DIAGNOSTICS_VERSION;
    data[4] = reading.count;
    data[5] = (LPC_USB->DEVCMDSTAT & USB_VBUS_PRESENT) != 0;
    write_u16(&data[6], reading.average);
    write_u16(&data[8], reading.minimum);
    write_u16(&data[10], reading.maximum);
    data[12] = read_charge_input();
    data[13] = gauge_cached_level;
    data[14] = rgb_sag_correction();
}

bool snowfox_battery_capture_arm(uint16_t interval_seconds) {
    if (interval_seconds < 5 || interval_seconds > 3600 || !usb_connected_state()) {
        return false;
    }
    capture_interval_seconds = interval_seconds;
    capture_count = 0;
    capture_started = timer_read32();
    capture_state = CAPTURE_ARMED;
    return true;
}

static void battery_capture_task(void) {
    if (capture_state != CAPTURE_ARMED && capture_state != CAPTURE_RECORDING) {
        return;
    }
    if (capture_state == CAPTURE_ARMED && timer_elapsed32(capture_started) >= CAPTURE_ARM_TIMEOUT_MS) {
        capture_state = CAPTURE_EMPTY;
        return;
    }

    if (usb_connected_state()) {
        if (capture_state == CAPTURE_RECORDING) {
            capture_state = CAPTURE_COMPLETE;
        }
        return;
    }

    if (capture_state == CAPTURE_ARMED) {
        capture_started = timer_read32();
        capture_next_ms = CAPTURE_SETTLE_MS;
        capture_adc_warmed = false;
        capture_state = CAPTURE_RECORDING;
    }

    const uint32_t elapsed = timer_elapsed32(capture_started);
    if (elapsed < capture_next_ms) {
        return;
    }

    const battery_reading_t reading = read_battery();
    if (!capture_adc_warmed) {
        // The first complete batch after idle can be an outlier even with a discarded conversion.
        capture_adc_warmed = true;
        capture_next_ms = elapsed + CAPTURE_WARMUP_MS;
        return;
    }

    uint8_t brightness = 0;
#ifdef RGB_MATRIX_ENABLE
    if (rgb_matrix_is_enabled()) {
        brightness = rgb_matrix_get_val();
    }
#endif
    capture[capture_count++] = (capture_sample_t){
        .elapsed_seconds = elapsed / 1000u,
        .adc = reading,
        .brightness = brightness,
        .charge_input = read_charge_input(),
    };
    capture_next_ms = elapsed + (uint32_t)capture_interval_seconds * 1000u;
    if (capture_count == CAPTURE_CAPACITY) {
        capture_state = CAPTURE_COMPLETE;
    }
}

bool snowfox_battery_capture_read(uint8_t *data) {
    const uint8_t index = data[3];
    if (index == CAPTURE_STATUS) {
        data[4] = CAPTURE_VERSION;
        data[5] = capture_state;
        data[6] = capture_count;
        data[7] = CAPTURE_CAPACITY;
        write_u16(&data[8], capture_interval_seconds);
        return true;
    }
    if (index >= capture_count) {
        return false;
    }

    const capture_sample_t *sample = &capture[index];
    write_u16(&data[4], sample->elapsed_seconds >> 16);
    write_u16(&data[6], sample->elapsed_seconds);
    write_u16(&data[8], sample->adc.average);
    write_u16(&data[10], sample->adc.minimum);
    write_u16(&data[12], sample->adc.maximum);
    data[14] = sample->adc.count;
    data[15] = sample->brightness;
    data[16] = sample->charge_input;
    return true;
}
#endif

void snowfox_battery_task(void) {
    battery_gauge_task();
#ifdef VIA_ENABLE
    battery_capture_task();
#endif
}

// SPDX-License-Identifier: GPL-2.0-or-later
#include "quantum.h"
#include "sled1734x.h"
#include "battery_dimming.h"

enum {
    CHIP_COUNT = 2,
    CHANNELS_PER_CHIP = 144,
    KEYS_PER_CHIP = CHANNELS_PER_CHIP / 3,
    FRAME_PAGE = 0x00,
    FUNCTION_PAGE = 0x0B,
    SPI_WRITE = 0x20,

    FRAME_ENABLE = 0x00,
    FRAME_BLINK = 0x12,
    FRAME_PWM = 0x24,

    REG_DISPLAY = 0x01,
    REG_POWER = 0x0A,
    REG_SLEW = 0x0E,
    REG_CURRENT = 0x0F,
    REG_VAF_A = 0x14,
    REG_VAF_B = 0x15,

    MIN_CURRENT = 16, // Units of 0.5 mA; hardware code zero is 8 mA.
    MAX_CURRENT = 41, // The factory register setting is 20.5 mA.
    DARK_SLEEP_MS = 1000,
};

static const ioline_t chip_select[CHIP_COUNT] = {A19, B16};
static const SPIConfig lighting_spi = {
    .clock_divider = 1,
    .clock_prescaler = 24,
    .clock_rate = 1,
    .data_size = 8,
};

// PCB routing in layout order. Absolute indices 144 and above select chip 2.
// On each chip the green and blue sinks follow red at offsets 12 and 24.
static const uint8_t red_channel[] = {
    2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 36, 37, 189, 190,
    46, 47, 72, 73, 74, 75, 76, 77, 80, 151, 152, 153, 185, 154,
    81, 82, 83, 108, 109, 110, 111, 112, 113, 182, 155, 181, 180,
    114, 116, 119, 146, 147, 148, 149, 150, 186, 191, 216, 187,
    38, 41, 42, 43, 45, 44, 115, 188,
};
_Static_assert(ARRAY_SIZE(red_channel) == RGB_MATRIX_LED_COUNT, "RGB routing must match the layout");

static uint8_t pixel[CHIP_COUNT][CHANNELS_PER_CHIP];
static uint8_t sent[CHIP_COUNT][CHANNELS_PER_CHIP];
static uint8_t enabled_channels[CHIP_COUNT][CHANNELS_PER_CHIP / 8];
static uint8_t current[CHIP_COUNT];
static uint8_t tint_color[3];
static uint8_t tint_opacity;
static uint8_t base_level = UINT8_MAX;
static uint8_t cue_scale = UINT8_MAX;
static bool usb_sweep_active;
static uint16_t usb_sweep_elapsed;
static struct {
    uint8_t chip;
    uint8_t channel;
    uint8_t background;
    rgb_t color;
} indicator[SNOWFOX_INDICATOR_COUNT];
static bool powered;
static bool lit;
static bool flush_pending = true;
static uint32_t lighting_load;
static uint16_t dark_since;
#if SNOWFOX_LOW_BATTERY_DIMMING
static uint8_t dim_from = UINT8_MAX;
static uint8_t dim_target = UINT8_MAX;
static uint32_t dim_started;
#endif

static void write_page(uint8_t chip, uint8_t page, uint8_t reg, const uint8_t *data, size_t count) {
    const uint8_t header[] = {SPI_WRITE | page, reg};
    palClearLine(chip_select[chip]);
    spiSend(&SPID1, sizeof(header), header);
    spiSend(&SPID1, count, data);
    palSetLine(chip_select[chip]);
}

static void write_function(uint8_t reg, uint8_t value) {
    for (uint8_t chip = 0; chip < CHIP_COUNT; ++chip) {
        write_page(chip, FUNCTION_PAGE, reg, &value, 1);
    }
}

static void set_power(bool on) {
    if (powered != on) {
        write_function(REG_POWER, on ? 1 : 0);
        powered = on;
        flush_pending = true;
    }
}

static void set_current(uint8_t chip, uint8_t units) {
    const uint8_t value = 0x80 | (units - MIN_CURRENT);
    write_page(chip, FUNCTION_PAGE, REG_CURRENT, &value, 1);
    current[chip] = units;
}

static void lighting_init(void) {
    flush_pending = true;
    for (uint8_t slot = 0; slot < SNOWFOX_INDICATOR_COUNT; ++slot) {
        indicator[slot].chip = CHIP_COUNT;
    }
    for (uint8_t chip = 0; chip < CHIP_COUNT; ++chip) {
        palSetLine(chip_select[chip]);
        palSetLineMode(chip_select[chip], PAL_MODE_OUTPUT_PUSHPULL);
    }
    palSetLineMode(A21, MODE_FUNC_ALT2 | MODE_AD_DIGITAL); // SSP1 MOSI
    palSetLineMode(B21, MODE_FUNC_ALT2 | MODE_AD_DIGITAL); // SSP1 MISO
    palSetLineMode(B15, MODE_FUNC_ALT3 | MODE_AD_DIGITAL); // SSP1 SCK
    spiStart(&SPID1, &lighting_spi);

    write_function(REG_POWER, 0);
    write_function(REG_DISPLAY, 0x08);
    write_function(REG_SLEW, 0x01);
    write_function(REG_VAF_A, 0x44);
    write_function(REG_VAF_B, 0x44);

    const uint8_t no_blink[CHANNELS_PER_CHIP / 8] = {0};
    for (uint8_t key = 0; key < RGB_MATRIX_LED_COUNT; ++key) {
        uint8_t chip = red_channel[key] / CHANNELS_PER_CHIP;
        uint8_t channel = red_channel[key] % CHANNELS_PER_CHIP;
        for (uint8_t color = 0; color < 3; ++color, channel += 12) {
            enabled_channels[chip][channel / 8] |= 1u << (channel % 8);
        }
    }
    for (uint8_t chip = 0; chip < CHIP_COUNT; ++chip) {
        set_current(chip, MIN_CURRENT);
        write_page(chip, FRAME_PAGE, FRAME_ENABLE, enabled_channels[chip], sizeof(enabled_channels[chip]));
        write_page(chip, FRAME_PAGE, FRAME_BLINK, no_blink, sizeof(no_blink));
        write_page(chip, FRAME_PAGE, FRAME_PWM, sent[chip], sizeof(sent[chip]));
    }
}

static void lighting_set_color(int index, uint8_t red, uint8_t green, uint8_t blue) {
    if (index < 0 || index >= RGB_MATRIX_LED_COUNT) {
        return;
    }
    const uint8_t chip = red_channel[index] / CHANNELS_PER_CHIP;
    const uint8_t channel = red_channel[index] % CHANNELS_PER_CHIP;
    if (pixel[chip][channel] != red || pixel[chip][channel + 12] != green ||
        pixel[chip][channel + 24] != blue) {
        pixel[chip][channel] = red;
        pixel[chip][channel + 12] = green;
        pixel[chip][channel + 24] = blue;
        flush_pending = true;
    }
}

static void lighting_set_all(uint8_t red, uint8_t green, uint8_t blue) {
    for (int key = 0; key < RGB_MATRIX_LED_COUNT; ++key) {
        lighting_set_color(key, red, green, blue);
    }
}

void snowfox_lighting_set_indicator(snowfox_indicator_t slot, uint8_t index, uint8_t red, uint8_t green, uint8_t blue) {
    if (index >= RGB_MATRIX_LED_COUNT) {
        if (indicator[slot].chip != CHIP_COUNT) {
            indicator[slot].chip = CHIP_COUNT;
            flush_pending = true;
        }
        return;
    }
    const uint8_t chip = red_channel[index] / CHANNELS_PER_CHIP;
    const uint8_t channel = red_channel[index] % CHANNELS_PER_CHIP;
    if (indicator[slot].chip != chip || indicator[slot].channel != channel ||
        indicator[slot].color.r != red || indicator[slot].color.g != green ||
        indicator[slot].color.b != blue) {
        indicator[slot].chip = chip;
        indicator[slot].channel = channel;
        indicator[slot].color = (rgb_t){red, green, blue};
        flush_pending = true;
    }
}

void snowfox_lighting_set_tint(uint8_t red, uint8_t green, uint8_t blue, uint8_t opacity) {
    if (tint_color[0] != red || tint_color[1] != green || tint_color[2] != blue ||
        tint_opacity != opacity) {
        tint_color[0] = red;
        tint_color[1] = green;
        tint_color[2] = blue;
        tint_opacity = opacity;
        flush_pending = true;
    }
}

void snowfox_lighting_set_base_level(uint8_t level) {
    if (base_level != level) {
        base_level = level;
        flush_pending = true;
    }
}

void snowfox_lighting_set_cue_scale(uint8_t scale) {
    if (cue_scale != scale) {
        cue_scale = scale;
        flush_pending = true;
    }
}

static rgb_t scaled_cue(rgb_t color) {
    return (rgb_t){snowfox_lighting_scale(color.r, cue_scale), snowfox_lighting_scale(color.g, cue_scale),
                   snowfox_lighting_scale(color.b, cue_scale)};
}

void snowfox_lighting_set_indicator_background(snowfox_indicator_t slot, uint8_t level) {
    if (indicator[slot].background != level) {
        indicator[slot].background = level;
        flush_pending = true;
    }
}

enum {
    SWEEP_ROW_Y = 16, // Tab through Backslash.
    SWEEP_LEFT_EDGE = 4,
    SWEEP_RIGHT_EDGE = 220,
    SWEEP_DARK_MS = 64,
    SWEEP_RISE_MS = 88,
    SWEEP_PEAK_HALF_MS = 32,
    SWEEP_PASS_MS = 760,
    SWEEP_TURN_MS = 32,
    SWEEP_TAIL_MS = 212,
    SWEEP_FIRST_PEAK = SWEEP_DARK_MS + SWEEP_RISE_MS + SWEEP_PEAK_HALF_MS,
    SWEEP_LAST_PEAK = SWEEP_FIRST_PEAK + 2 * SWEEP_PASS_MS + SWEEP_TURN_MS,
    SWEEP_END_MS = SWEEP_LAST_PEAK + SWEEP_PEAK_HALF_MS + SWEEP_TAIL_MS,
    SWEEP_BACKGROUND_RETURN_MS = 96,
    SWEEP_WHITE = 128, // per channel; white keeps the sweep apart from red alerts
};

bool snowfox_lighting_set_usb_sweep(bool wired, uint16_t elapsed) {
    const bool active = wired && elapsed < SWEEP_END_MS;
    if (active != usb_sweep_active || (active && elapsed != usb_sweep_elapsed)) {
        flush_pending = true;
    }
    usb_sweep_elapsed = elapsed;
    usb_sweep_active = active;
    return usb_sweep_active;
}

static uint8_t usb_sweep_pulse(uint16_t peak) {
    const int16_t since_peak = (int16_t)usb_sweep_elapsed - (int16_t)peak;
    if (since_peak < -SWEEP_PEAK_HALF_MS) {
        const uint16_t before = MIN(SWEEP_RISE_MS, -since_peak - SWEEP_PEAK_HALF_MS);
        return snowfox_cue_curve((SWEEP_RISE_MS - before) * UINT8_MAX / SWEEP_RISE_MS);
    }
    const uint16_t after = MIN(SWEEP_TAIL_MS, MAX(0, since_peak - SWEEP_PEAK_HALF_MS));
    return snowfox_cue_curve((SWEEP_TAIL_MS - after) * UINT8_MAX / SWEEP_TAIL_MS);
}

static uint8_t usb_sweep_background(void) {
    if (!usb_sweep_active) {
        return UINT8_MAX;
    }
    if (usb_sweep_elapsed < SWEEP_FIRST_PEAK) {
        const uint16_t elapsed = MAX(0, (int16_t)usb_sweep_elapsed - SWEEP_DARK_MS);
        return snowfox_cue_curve((SWEEP_FIRST_PEAK - SWEEP_DARK_MS - elapsed) * UINT8_MAX /
                                 (SWEEP_FIRST_PEAK - SWEEP_DARK_MS));
    }
    const uint16_t restore = MAX(0, (int16_t)usb_sweep_elapsed - (SWEEP_END_MS - SWEEP_BACKGROUND_RETURN_MS));
    return snowfox_cue_curve(restore * UINT8_MAX / SWEEP_BACKGROUND_RETURN_MS);
}

static void usb_sweep_pixels(uint8_t chip, uint8_t *white, uint8_t *mask) {
    for (uint8_t led = 0; led < RGB_MATRIX_LED_COUNT; ++led) {
        const led_point_t point = g_led_config.point[led];
        const uint8_t channel = red_channel[led];
        if (point.y != SWEEP_ROW_Y || channel / CHANNELS_PER_CHIP != chip) {
            continue;
        }
        const uint8_t sink = channel % CHANNELS_PER_CHIP;
        const uint8_t key = (sink / 36) * 12 + sink % 12;
        // Each pass leaves its own fading trail.
        const uint16_t travel = (uint32_t)(point.x - SWEEP_LEFT_EDGE) * SWEEP_PASS_MS /
                                (SWEEP_RIGHT_EDGE - SWEEP_LEFT_EDGE);
        const uint8_t outgoing = usb_sweep_pulse(SWEEP_FIRST_PEAK + travel);
        const uint8_t returning = usb_sweep_pulse(SWEEP_LAST_PEAK - travel);
        white[key] = snowfox_lighting_scale(snowfox_lighting_scale(MAX(outgoing, returning), SWEEP_WHITE), cue_scale);
        mask[key / 8] |= 1u << (key % 8);
    }
}

#if SNOWFOX_LOW_BATTERY_DIMMING
static uint8_t dim_interpolate(uint8_t from, uint8_t to, uint8_t amount) {
    return (from * (UINT8_MAX - amount) + to * amount + UINT8_MAX / 2) / UINT8_MAX;
}

static uint8_t lighting_dim_effective(uint32_t now) {
    if (dim_from == dim_target) {
        return dim_target;
    }
    const uint32_t elapsed = now - dim_started;
    if (elapsed >= SNOWFOX_DIM_FADE_MS) {
        return dim_target;
    }
    const uint8_t progress = snowfox_lighting_ease((uint32_t)elapsed * UINT8_MAX / SNOWFOX_DIM_FADE_MS);
    return dim_interpolate(dim_from, dim_target, progress);
}

static uint8_t lighting_dim_cap(void) {
    const uint32_t now = timer_read32();
    const uint8_t target = snowfox_battery_dimming_cap();
    if (target != dim_target) {
        dim_from = lighting_dim_effective(now);
        dim_target = target;
        dim_started = now;
    }
    const uint8_t cap = lighting_dim_effective(now);
    if (dim_from == dim_target || now - dim_started >= SNOWFOX_DIM_FADE_MS) {
        dim_from = dim_target;
    }
    return cap;
}
#endif

static void lighting_flush(void) {
    const uint8_t sweep_background = usb_sweep_background();
    const uint8_t base_weight = UINT8_MAX - tint_opacity;
#if SNOWFOX_LOW_BATTERY_DIMMING
    const uint8_t requested_val = rgb_matrix_get_val();
    const uint8_t dim_cap = lighting_dim_cap();
    const uint8_t capped_val = MIN(requested_val, dim_cap);
    const uint16_t ceiling = (capped_val * base_weight + 127) / UINT8_MAX + tint_opacity;
#else
    const uint16_t ceiling = (rgb_matrix_get_val() * base_weight + 127) / UINT8_MAX + tint_opacity;
#endif
    const uint8_t backlight_current = MAX(MIN_CURRENT, (ceiling * MAX_CURRENT + 254) / UINT8_MAX);

    bool any_lit = false;
    uint32_t load = 0;
    for (uint8_t chip = 0; chip < CHIP_COUNT; ++chip) {
        // The driver shares one current setting per chip. PWM compensates the other LEDs on that chip.
        uint8_t units = usb_sweep_active ? MAX_CURRENT : backlight_current;
        uint8_t untinted[CHANNELS_PER_CHIP / 8] = {0};
        uint8_t sweep_white[KEYS_PER_CHIP];
        uint8_t sweep_mask[KEYS_PER_CHIP / 8] = {0};
        if (usb_sweep_active) {
            usb_sweep_pixels(chip, sweep_white, sweep_mask);
        }
        uint8_t restoring[SNOWFOX_INDICATOR_COUNT];
        uint8_t restore_count = 0;
        rgb_t saved[SNOWFOX_INDICATOR_COUNT];
        for (uint8_t slot = 0; slot < SNOWFOX_INDICATOR_COUNT; ++slot) {
            if (indicator[slot].chip != chip) {
                continue;
            }
            if (indicator[slot].background) {
                // A partly restored key may also carry a cue colour added on top.
                // Every existing release passes black here, so its frames are unchanged.
                const rgb_t added = scaled_cue(indicator[slot].color);
                if (added.r || added.g || added.b) {
                    units = MAX_CURRENT;
                }
                restoring[restore_count++] = slot;
                continue;
            }
            uint8_t *key = &pixel[chip][indicator[slot].channel];
            const rgb_t color = scaled_cue(indicator[slot].color);
            saved[slot] = (rgb_t){key[0], key[12], key[24]};
            key[0] = color.r;
            key[12] = color.g;
            key[24] = color.b;
            for (uint8_t channel = indicator[slot].channel, component = 0; component < 3; ++component, channel += 12) {
                untinted[channel / 8] |= 1u << (channel % 8);
            }
            if (slot == SNOWFOX_INDICATOR_RADIO || slot == SNOWFOX_INDICATOR_PROFILE_MAC ||
                slot == SNOWFOX_INDICATOR_PROFILE_WINDOWS || color.r || color.g || color.b) {
                units = MAX_CURRENT;
            }
        }
        if (units < current[chip]) {
            set_current(chip, units);
        }

        uint8_t first = CHANNELS_PER_CHIP;
        uint8_t end = 0;
        uint16_t chip_pwm = 0;
        for (uint8_t channel = 0; channel < CHANNELS_PER_CHIP; ++channel) {
            uint8_t value = pixel[chip][channel];
            const uint8_t bit = 1u << (channel % 8);
            // Dedicated indicators take precedence over both animated overlays.
            const bool is_indicator = untinted[channel / 8] & bit;
            if (!is_indicator && base_level != UINT8_MAX) {
                value = snowfox_lighting_scale(value, base_level);
            }
#if SNOWFOX_LOW_BATTERY_DIMMING
            // Cap only the background effect pixels; cue overlays and
            // indicators below keep their full contribution.
            if (!is_indicator && capped_val < requested_val) {
                value = (uint16_t)value * capped_val / requested_val;
            }
#endif
            if (!is_indicator && tint_opacity && (enabled_channels[chip][channel / 8] & bit)) {
                const uint8_t hue = tint_color[(channel / 12) % 3];
                value = (value * base_weight + hue * tint_opacity + 127) / UINT8_MAX;
            }
            if (!is_indicator && usb_sweep_active) {
                const uint8_t key = (channel / 36) * 12 + channel % 12;
                if (sweep_mask[key / 8] & (1u << (key % 8))) {
                    value = MIN(UINT8_MAX, (value * sweep_background + 127) / UINT8_MAX + sweep_white[key]);
                }
            }
            for (uint8_t i = 0; i < restore_count; ++i) {
                const uint8_t slot = restoring[i];
                const uint8_t key = indicator[slot].channel;
                if (channel == key || channel == key + 12 || channel == key + 24) {
                    const rgb_t added = scaled_cue(indicator[slot].color);
                    const uint8_t extra = channel == key ? added.r : channel == key + 12 ? added.g : added.b;
                    value = MIN(UINT8_MAX, (value * indicator[slot].background + 127) / UINT8_MAX + extra);
                    break;
                }
            }
            const uint8_t duty = MIN(255u, (unsigned)value * MAX_CURRENT / units);
            any_lit |= duty != 0;
            chip_pwm += duty;
            if (sent[chip][channel] != duty) {
                sent[chip][channel] = duty;
                first = MIN(first, channel);
                end = channel + 1;
            }
        }
        load += (uint32_t)chip_pwm * units;
        if (first < end) {
            write_page(chip, FRAME_PAGE, FRAME_PWM + first, &sent[chip][first], end - first);
        }
        for (int slot = SNOWFOX_INDICATOR_COUNT - 1; slot >= 0; --slot) {
            if (indicator[slot].chip == chip && !indicator[slot].background) {
                uint8_t *key = &pixel[chip][indicator[slot].channel];
                key[0] = saved[slot].r;
                key[12] = saved[slot].g;
                key[24] = saved[slot].b;
            }
        }
        if (units > current[chip]) {
            set_current(chip, units);
        }
    }

    lighting_load = load;
    // Keep the drivers awake through the sweep's dark frames.
    if (any_lit || usb_sweep_active) {
        set_power(true);
    }
    if (!any_lit && lit) {
        dark_since = timer_read();
    }
    lit = any_lit;
    flush_pending = false;
}

bool snowfox_lighting_flush_pending(void) {
    return flush_pending;
}

uint32_t snowfox_lighting_load(void) {
    return powered ? lighting_load : 0;
}

void snowfox_lighting_idle(void) {
    if (powered && !lit && !usb_sweep_active && timer_elapsed(dark_since) >= DARK_SLEEP_MS) {
        set_power(false);
    }
}

void snowfox_lighting_suspend(void) {
    set_power(false);
}

const rgb_matrix_driver_t rgb_matrix_driver = {
    .init = lighting_init,
    .set_color = lighting_set_color,
    .set_color_all = lighting_set_all,
    .flush = lighting_flush,
};

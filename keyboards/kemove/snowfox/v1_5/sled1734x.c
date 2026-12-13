// SPDX-License-Identifier: GPL-2.0-or-later
#include "quantum.h"
#include "sled1734x.h"

enum {
    CHIP_COUNT = 2,
    CHANNELS_PER_CHIP = 144,
    FRAME_PAGE = 0x00,
    FUNCTION_PAGE = 0x0B,
    SPI_WRITE = 0x20,
    SPI_READ = 0xA0,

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
static struct {
    uint8_t chip;
    uint8_t channel;
    rgb_t color;
} indicator[SNOWFOX_INDICATOR_COUNT];
static bool powered;
static bool lit;
static uint32_t lighting_load;
static uint16_t dark_since;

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

#ifdef VIA_ENABLE
static uint8_t read_function(uint8_t chip, uint8_t reg) {
    const uint8_t header[] = {SPI_READ | FUNCTION_PAGE, reg};
    uint8_t value = 0;
    palClearLine(chip_select[chip]);
    spiSend(&SPID1, sizeof(header), header);
    spiReceive(&SPID1, 1, &value);
    palSetLine(chip_select[chip]);
    return value;
}

bool snowfox_lighting_diagnostics(uint8_t *data) {
    const uint8_t index = data[3];
    if (index >= RGB_MATRIX_LED_COUNT) {
        return false;
    }
    const uint8_t chip = red_channel[index] / CHANNELS_PER_CHIP;
    const uint8_t channel = red_channel[index] % CHANNELS_PER_CHIP;
    data[4] = 1; // Reply format version.
    data[5] = rgb_matrix_get_val();
    data[6] = powered;
    data[7] = 0x80 | (current[chip] - MIN_CURRENT);
    data[8] = read_function(0, REG_CURRENT);
    data[9] = read_function(1, REG_CURRENT);
    data[10] = read_function(0, REG_DISPLAY);
    data[11] = read_function(1, REG_DISPLAY);
    // The chip cannot read PWM registers while lit. Report the last transmitted frame.
    data[12] = sent[chip][channel];
    data[13] = sent[chip][channel + 12];
    data[14] = sent[chip][channel + 24];
    return true;
}
#endif

static void set_power(bool on) {
    if (powered != on) {
        write_function(REG_POWER, on ? 1 : 0);
        powered = on;
    }
}

static void set_current(uint8_t chip, uint8_t units) {
    const uint8_t value = 0x80 | (units - MIN_CURRENT);
    write_page(chip, FUNCTION_PAGE, REG_CURRENT, &value, 1);
    current[chip] = units;
}

static void lighting_init(void) {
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
    pixel[chip][channel] = red;
    pixel[chip][channel + 12] = green;
    pixel[chip][channel + 24] = blue;
}

static void lighting_set_all(uint8_t red, uint8_t green, uint8_t blue) {
    for (int key = 0; key < RGB_MATRIX_LED_COUNT; ++key) {
        lighting_set_color(key, red, green, blue);
    }
}

void snowfox_lighting_set_indicator(snowfox_indicator_t slot, uint8_t index, uint8_t red, uint8_t green, uint8_t blue) {
    if (index >= RGB_MATRIX_LED_COUNT) {
        indicator[slot].chip = CHIP_COUNT;
        return;
    }
    indicator[slot].chip = red_channel[index] / CHANNELS_PER_CHIP;
    indicator[slot].channel = red_channel[index] % CHANNELS_PER_CHIP;
    indicator[slot].color = (rgb_t){red, green, blue};
}

void snowfox_lighting_set_tint(uint8_t red, uint8_t green, uint8_t blue, uint8_t opacity) {
    tint_color[0] = red;
    tint_color[1] = green;
    tint_color[2] = blue;
    tint_opacity = opacity;
}

static void lighting_flush(void) {
    const uint8_t base_weight = UINT8_MAX - tint_opacity;
    const uint16_t ceiling = (rgb_matrix_get_val() * base_weight + 127) / UINT8_MAX + tint_opacity;
    const uint8_t backlight_current = MAX(MIN_CURRENT, (ceiling * MAX_CURRENT + 254) / UINT8_MAX);

    bool any_lit = false;
    uint32_t load = 0;
    for (uint8_t chip = 0; chip < CHIP_COUNT; ++chip) {
        // The driver shares one current setting per chip. PWM compensates the other LEDs on that chip.
        uint8_t units = backlight_current;
        uint8_t untinted[CHANNELS_PER_CHIP / 8] = {0};
        rgb_t saved[SNOWFOX_INDICATOR_COUNT];
        for (uint8_t slot = 0; slot < SNOWFOX_INDICATOR_COUNT; ++slot) {
            if (indicator[slot].chip != chip) {
                continue;
            }
            uint8_t *key = &pixel[chip][indicator[slot].channel];
            const rgb_t color = indicator[slot].color;
            saved[slot] = (rgb_t){key[0], key[12], key[24]};
            key[0] = color.r;
            key[12] = color.g;
            key[24] = color.b;
            for (uint8_t channel = indicator[slot].channel, component = 0; component < 3; ++component, channel += 12) {
                untinted[channel / 8] |= 1u << (channel % 8);
            }
            if (color.r || color.g || color.b) {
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
            if (tint_opacity && (enabled_channels[chip][channel / 8] & ~untinted[channel / 8] & bit)) {
                const uint8_t hue = tint_color[(channel / 12) % 3];
                value = (value * base_weight + hue * tint_opacity + 127) / UINT8_MAX;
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
            if (indicator[slot].chip == chip) {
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
    if (any_lit) {
        set_power(true);
    } else if (lit) {
        dark_since = timer_read();
    }
    lit = any_lit;
}

uint32_t snowfox_lighting_load(void) {
    return powered ? lighting_load : 0;
}

void snowfox_lighting_idle(void) {
    if (powered && !lit && timer_elapsed(dark_since) >= DARK_SLEEP_MS) {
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

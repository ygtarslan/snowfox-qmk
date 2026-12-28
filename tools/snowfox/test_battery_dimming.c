// SPDX-License-Identifier: GPL-2.0-or-later
/* Native integration test for the optional low-charge background RGB cap.
 *
 * Compiles the real board sources battery.c, indicators.c and sled1734x.c with
 * SNOWFOX_LOW_BATTERY_DIMMING=1 against fake clock, scripted ADC/USB registers,
 * a recording SPI perimeter and QMK sinks. It drives housekeeping order
 * (battery task before lighting task, per v1_5.c), renders the solid-color
 * background effect into the real driver, and inspects the actual SPI writes
 * (current/unused power registers and transmitted PWM duty) plus the driver's
 * effective load reading.
 *
 * Simulated at the perimeter: ADC conversion results, USB frame traffic,
 * physical battery sag (linear model from the documented 20-count reference at
 * load 61*(255+36)*41), SPI capture, radio UART/state, EEPROM/VIA. No device
 * I/O or physical observation is implied.
 */

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "quantum.h"
#include "usb_util.h"
#include "sled1734x.h"
#include "snowfox.h"
#include "radio.h"
#include "board_led_map.h"

// The real QMK lightness table the board build links.
#define USE_CIE1931_CURVE
#include "../../quantum/led_tables.c"
#include "../../keyboards/kemove/snowfox/v1_5/battery.c"
#include "../../keyboards/kemove/snowfox/v1_5/indicators.c"
#include "../../keyboards/kemove/snowfox/v1_5/sled1734x.c"

// Independent expected destinations from the v0.9.8 board map.
enum expected_led_indices {
    EXPECTED_LED_PHYSICAL_1 = 1,
    EXPECTED_LED_PHYSICAL_0 = 10,
    EXPECTED_LED_PROFILE_MAC = 15,
    EXPECTED_LED_PROFILE_WINDOWS = 16,
    EXPECTED_LED_ROW7_COL2 = 26,
    EXPECTED_LED_CAPS = 28,
    EXPECTED_LED_Z = 42,
    EXPECTED_LED_X = 43,
    EXPECTED_LED_C = 44,
    EXPECTED_LED_F_ROW = 60,
};

#define REF_LOAD (61u * (255u + 36u) * 41u)
#define FAKE_BATTERY_ADC_CHANNEL 4
#define RAW_TWO_BAR_FIXED 540u
#define RAW_ONE_BAR_FIXED 530u
#define RGB_IDLE_DEFAULT_MS 180000u
_Static_assert(BATTERY_RGB_REFERENCE_LOAD == REF_LOAD, "reference load drift");
_Static_assert(SNOWFOX_DIM_ONE_BAR_CAP < SNOWFOX_DIM_TWO_BAR_CAP &&
               SNOWFOX_DIM_TWO_BAR_CAP < UINT8_MAX, "invalid cap ordering");
_Static_assert(SNOWFOX_DIM_RELEASE_BARS > 6, "release margin must exceed rebound");
_Static_assert(SNOWFOX_DIM_FADE_MS > 0, "fade duration required");

// ---------------------------------------------------------------------------
// Fake perimeter state
// ---------------------------------------------------------------------------

static uint32_t now_ms;
static uint32_t last_activity_ms = (uint32_t)-100000;
static bool usb_connected;
static bool usb_traffic;
static bool fn_held;
static bool frow_held;
static bool caps_led;
static snowfox_radio_light_t radio_signal = RADIO_LIGHT_OFF;
static uint8_t radio_active_slot = 1;
static bool radio_switching_host;
static bool radio_usb_suspended;
static bool rgb_enabled = true;
static bool rgb_suspend_state;
static uint8_t requested_val = 255;
static uint8_t base_red = 255;
static uint8_t base_green = 255;
static uint8_t base_blue = 255;
static bool auto_render = true;
static matrix_row_t matrix_rows[MATRIX_ROWS];
static uint32_t hid_writes, eeconfig_writes, radio_writes, wait_ms_total;
layer_state_t default_layer_state;

snowfox_fake_adc_regs_t snowfox_fake_adc_regs;
snowfox_fake_syscon_regs_t snowfox_fake_syscon_regs;
snowfox_fake_usb_regs_t snowfox_fake_usb_regs;

// SPI capture: transactions are framed by the chip-select lines A19/B16.
enum { SPI_CAPTURE_MAX = 160 };
static bool spi_tx_active;
static uint8_t spi_tx_chip;
static uint8_t spi_tx_buf[SPI_CAPTURE_MAX];
static size_t spi_tx_len;
static uint8_t spi_power[2];
static uint8_t spi_current_units[2];
static uint8_t spi_pwm[2][144];
static uint32_t spi_writes;
static uint32_t spi_power_writes;
static uint32_t spi_current_writes;
static uint32_t spi_pwm_writes;

static void spi_capture_finish(void) {
    assert(spi_tx_len >= 2);
    const uint8_t page = spi_tx_buf[0] & 0x1F;
    const uint8_t reg = spi_tx_buf[1];
    const uint8_t *data = &spi_tx_buf[2];
    const size_t count = spi_tx_len - 2;
    ++spi_writes;
    if (page == 0x0B) {
        if (reg == 0x0A) {
            assert(count == 1);
            spi_power[spi_tx_chip] = data[0];
            ++spi_power_writes;
        } else if (reg == 0x0F) {
            assert(count == 1);
            assert(data[0] & 0x80);
            spi_current_units[spi_tx_chip] = (data[0] & 0x3F) + MIN_CURRENT;
            ++spi_current_writes;
        }
    } else if (page == 0x00) {
        if (reg >= 0x24 && reg <= 0x24 + 143) {
            const size_t start = reg - 0x24;
            assert(start + count <= 144);
            for (size_t i = 0; i < count; ++i) {
                spi_pwm[spi_tx_chip][start + i] = data[i];
            }
            ++spi_pwm_writes;
        }
    }
}

void palClearLine(ioline_t line) {
    if (line != A19 && line != B16) {
        return;
    }
    assert(!spi_tx_active);
    spi_tx_active = true;
    spi_tx_chip = line == A19 ? 0 : 1;
    spi_tx_len = 0;
}

void palSetLine(ioline_t line) {
    if (line != A19 && line != B16) {
        return;
    }
    if (spi_tx_active) {
        spi_capture_finish();
        spi_tx_active = false;
    }
}

void spiSend(SPIDriver *spip, size_t n, const void *txbuf) {
    (void)spip;
    assert(spi_tx_active);
    assert(spi_tx_len + n <= sizeof(spi_tx_buf));
    memcpy(&spi_tx_buf[spi_tx_len], txbuf, n);
    spi_tx_len += n;
}

SPIDriver SPID1;
void spiStart(SPIDriver *spip, const SPIConfig *config) {
    (void)spip;
    (void)config;
}

// Fake clock and system hooks.
uint32_t timer_read32(void) { return now_ms; }
uint16_t timer_read(void) { return (uint16_t)now_ms; }
uint32_t timer_elapsed32(uint32_t timestamp) { return now_ms - timestamp; }
uint16_t timer_elapsed(uint16_t timestamp) { return (uint16_t)(timer_read() - timestamp); }
uint32_t last_matrix_activity_elapsed(void) { return now_ms - last_activity_ms; }
void wait_ms(uint32_t ms) { wait_ms_total += ms; }
bool layer_state_is(uint8_t layer) {
    if (layer == SNOWFOX_FN) return fn_held;
    if (layer == SNOWFOX_F_ROW) return frow_held;
    return false;
}
uint8_t get_highest_layer(layer_state_t state) {
    for (int layer = 31; layer >= 0; --layer) {
        if (state & ((layer_state_t)1u << layer)) return (uint8_t)layer;
    }
    return 0;
}
matrix_row_t matrix_get_row(uint8_t row) {
    assert(row < MATRIX_ROWS);
    return matrix_rows[row];
}
led_t host_keyboard_led_state(void) { return (led_t){.raw = (uint8_t)(caps_led ? 2 : 0)}; }

// RGB matrix sinks wired to the real driver.
uint8_t rgb_matrix_get_val(void) { return requested_val; }
void rgb_matrix_set_color_all(uint8_t red, uint8_t green, uint8_t blue) {
    rgb_matrix_driver.set_color_all(red, green, blue);
}
void rgb_matrix_update_pwm_buffers(void) { rgb_matrix_driver.flush(); }
void rgb_matrix_set_suspend_state(bool suspend) {
    if (suspend && !rgb_suspend_state) {
        // QMK renders effect NONE and flushes black when entering RGB sleep.
        rgb_matrix_driver.set_color_all(0, 0, 0);
        rgb_matrix_driver.flush();
    }
    rgb_suspend_state = suspend;
}
bool rgb_matrix_get_suspend_state(void) { return rgb_suspend_state; }
bool rgb_matrix_is_enabled(void) { return rgb_enabled; }

// Radio perimeter: injected state; writes are forbidden and counted.
snowfox_radio_light_t snowfox_radio_light(bool show_selected) {
    (void)show_selected;
    return radio_signal;
}
bool snowfox_radio_light_automatic(void) { return false; }
uint8_t snowfox_radio_slot(void) { return radio_active_slot; }
uint8_t snowfox_radio_connected_slot(void) { return 0; }
bool snowfox_radio_switching_host(void) { return radio_switching_host; }
bool snowfox_radio_usb_suspended(void) { return radio_usb_suspended; }
const char *snowfox_radio_status(void) { return "test"; }
void snowfox_radio_select(uint8_t slot, bool pair) { (void)slot; (void)pair; ++radio_writes; }
void snowfox_radio_connect(void) { ++radio_writes; }
void snowfox_radio_disconnect(void) { ++radio_writes; }
void snowfox_radio_toggle_link(void) { ++radio_writes; }
void snowfox_radio_slot_key(uint8_t slot, bool pressed) { (void)slot; (void)pressed; ++radio_writes; }
void snowfox_radio_keypress(void) { ++radio_writes; }

// Suspend hooks and forbidden-write sinks.
bool usb_connected_state(void) { return usb_connected; }
void suspend_power_down_user(void) {}
void suspend_wakeup_init_user(void) {}
void host_keyboard_send(void *report) { (void)report; ++hid_writes; }
void eeconfig_update_kb(uint32_t value) { (void)value; ++eeconfig_writes; }
void eeconfig_update_user(uint32_t value) { (void)value; ++eeconfig_writes; }

// ---------------------------------------------------------------------------
// Scripted ADC perimeter
// ---------------------------------------------------------------------------

enum { FAKE_BATCH_CONVERSIONS = 9 };

enum adc_fake_phase {
    ADC_PHASE_BATCH_START,
    ADC_PHASE_CLEAR,
    ADC_PHASE_START,
    ADC_PHASE_POLL,
    ADC_PHASE_STOP,
};

static bool adc_fail;
static bool adc_use_load_model;
static uint16_t adc_fixed_raw = 600;
static uint16_t adc_open_raw = 600;
static uint16_t adc_batch_raw;
static enum adc_fake_phase adc_phase = ADC_PHASE_BATCH_START;
static uint16_t adc_poll_count;
static uint8_t adc_conversion_index;
static uint32_t adc_batches;

static void program_default_adc(void) {
    if (!adc_use_load_model) {
        adc_batch_raw = adc_fixed_raw;
        return;
    }
    const uint32_t load = snowfox_lighting_load();
    const uint32_t sag = (load * 20u + REF_LOAD / 2u) / REF_LOAD;
    const int32_t raw = (int32_t)adc_open_raw - (int32_t)sag;
    adc_batch_raw = (uint16_t)(raw < 0 ? 0 : raw > 1023 ? 1023 : raw);
}

snowfox_fake_adc_regs_t *snowfox_fake_adc_access(void) {
    switch (adc_phase) {
        case ADC_PHASE_BATCH_START:
            adc_conversion_index = 0;
            adc_poll_count = 0;
            adc_phase = ADC_PHASE_CLEAR;
            break;
        case ADC_PHASE_CLEAR:
            snowfox_fake_adc_regs.DR[FAKE_BATTERY_ADC_CHANNEL] = 0;
            adc_phase = ADC_PHASE_START;
            break;
        case ADC_PHASE_START:
            adc_poll_count = 0;
            adc_phase = ADC_PHASE_POLL;
            break;
        case ADC_PHASE_POLL:
            if (adc_fail) {
                snowfox_fake_adc_regs.DR[FAKE_BATTERY_ADC_CHANNEL] = 0;
                if (++adc_poll_count == ADC_POLLS) {
                    adc_phase = ADC_PHASE_STOP;
                }
            } else {
                snowfox_fake_adc_regs.DR[FAKE_BATTERY_ADC_CHANNEL] =
                    ((uint32_t)adc_batch_raw << 6) | (1u << 31);
                adc_phase = ADC_PHASE_STOP;
            }
            break;
        case ADC_PHASE_STOP:
            if (++adc_conversion_index == FAKE_BATCH_CONVERSIONS) {
                adc_conversion_index = 0;
                adc_phase = ADC_PHASE_BATCH_START;
            } else {
                adc_phase = ADC_PHASE_CLEAR;
            }
            break;
    }
    return &snowfox_fake_adc_regs;
}

void palSetLineMode(ioline_t line, uint32_t mode) {
    (void)mode;
    if (line == A15) {
        ++adc_batches;
    }
}

// ---------------------------------------------------------------------------
// Frame capture helpers (real SPI bytes and effective emitted load)
// ---------------------------------------------------------------------------

static uint32_t emitted_load(void) {
    uint32_t load = 0;
    for (uint8_t chip = 0; chip < CHIP_COUNT; ++chip) {
        uint16_t pwm_sum = 0;
        for (uint8_t channel = 0; channel < CHANNELS_PER_CHIP; ++channel) {
            pwm_sum += spi_pwm[chip][channel];
        }
        load += (uint32_t)pwm_sum * spi_current_units[chip];
    }
    return load;
}

static uint8_t led_chip(uint8_t led) { return red_channel[led] / CHANNELS_PER_CHIP; }
static uint8_t led_sink(uint8_t led) { return red_channel[led] % CHANNELS_PER_CHIP; }

static uint8_t led_duty(uint8_t led, uint8_t component) {
    return spi_pwm[led_chip(led)][led_sink(led) + 12 * component];
}
static uint8_t led_units(uint8_t led) { return spi_current_units[led_chip(led)]; }
static uint32_t led_light(uint8_t led, uint8_t component) {
    return (uint32_t)led_duty(led, component) * led_units(led);
}

static void check_spi_matches_driver(void) {
    for (uint8_t chip = 0; chip < CHIP_COUNT; ++chip) {
        assert(spi_current_units[chip] == current[chip]);
        for (uint8_t channel = 0; channel < CHANNELS_PER_CHIP; ++channel) {
            assert(spi_pwm[chip][channel] == sent[chip][channel]);
        }
    }
    if (powered) {
        assert(lighting_load == emitted_load());
        assert(snowfox_lighting_load() == emitted_load());
    } else {
        assert(snowfox_lighting_load() == 0);
    }
}

static uint8_t scale_effect_channel(uint8_t base, uint8_t val) {
    return (uint16_t)base * val / 255u;
}

static void render_effect_and_flush(void) {
    const bool active = rgb_enabled && !rgb_suspend_state;
    if (active) {
        const uint8_t red = scale_effect_channel(base_red, requested_val);
        const uint8_t green = scale_effect_channel(base_green, requested_val);
        const uint8_t blue = scale_effect_channel(base_blue, requested_val);
        rgb_matrix_driver.set_color_all(red, green, blue);
    } else {
        rgb_matrix_driver.set_color_all(0, 0, 0);
    }
    rgb_matrix_driver.flush();
}

static void flush_now(void) { render_effect_and_flush(); }

static void expect_rgb_led(uint8_t led, uint8_t red, uint8_t green, uint8_t blue, uint8_t units) {
    assert(led_units(led) == units);
    assert(led_duty(led, 0) == red);
    assert(led_duty(led, 1) == green);
    assert(led_duty(led, 2) == blue);
}

static void check_invariants(void) {
    assert(adc_phase == ADC_PHASE_BATCH_START);
    assert(!spi_tx_active);
    check_spi_matches_driver();
}

// ---------------------------------------------------------------------------
// Time and scenario helpers
// ---------------------------------------------------------------------------

static void tick(void) {
    ++now_ms;
    if (usb_traffic) {
        snowfox_fake_usb_regs.INFO = now_ms;
    }
    program_default_adc();
    snowfox_battery_task();
    assert(adc_phase == ADC_PHASE_BATCH_START);
    snowfox_lighting_task();
    if (auto_render && now_ms % 16 == 0 && !suspended) {
        render_effect_and_flush();
    }
    check_invariants();
}

static void advance_to(uint32_t target) {
    assert(target >= now_ms);
    while (now_ms < target) {
        tick();
    }
}

static void advance_ms(uint32_t ms) { advance_to(now_ms + ms); }

static void poke(void) { last_activity_ms = now_ms; }
static void suppress_warning_activity(void) { last_activity_ms = (uint32_t)(now_ms - 100000u); }

static void keep_backlight_awake(void) { matrix_rows[7] = (matrix_row_t)(1u << 2); }
static void release_matrix_rows(void) { memset(matrix_rows, 0, sizeof(matrix_rows)); }

static uint32_t fresh_unplugged_cycle(void) {
    usb_traffic = false;
    const uint32_t batches = adc_batches;
    usb_connected = true;
    tick();
    usb_connected = false;
    tick();
    assert(adc_batches == batches);
    return now_ms;
}

static void end_scenario(void) {
    caps_led = false;
    frow_held = false;
    fn_held = false;
    radio_signal = RADIO_LIGHT_OFF;
    radio_active_slot = 1;
    radio_switching_host = false;
    radio_usb_suspended = false;
    snowfox_battery_hold(false, false);
    release_matrix_rows();
    snowfox_lighting_set_usb_sweep(false, 0);
    snowfox_lighting_set_tint(0, 0, 0, 0);
    usb_traffic = false;
    rgb_enabled = true;
    if (suspended) {
        suspend_wakeup_init_kb();
    }
    requested_val = 255;
    base_red = base_green = base_blue = 255;
    adc_fail = false;
    adc_use_load_model = false;
    adc_fixed_raw = 600;
    default_layer_state = (layer_state_t)1u << SNOWFOX_WINDOWS;
    last_activity_ms = (uint32_t)(now_ms - 100000u); // awake, warning ineligible
    usb_connected = true;
    tick();
    usb_connected = false;
    tick();
    advance_ms(700); // cue release fades (540 ms) and dim fade (220 ms)
    suppress_warning_activity();
    flush_now();
    assert(snowfox_battery_dimming_cap() == UINT8_MAX);
    expect_rgb_led(0, 255, 255, 255, MAX_CURRENT);
    assert(emitted_load() == 1913265u);
    assert(spi_power[0] && spi_power[1]);
    assert(eeconfig_writes == 0);
    assert(hid_writes == 0);
    assert(radio_writes == 0);
}

// Qualify two low medians from a fresh unplugged cycle. Caller sets the ADC.
static uint32_t qualify_two_bar(void) {
    keep_backlight_awake();
    const uint32_t t0 = fresh_unplugged_cycle();
    advance_to(t0 + 17499);
    assert(snowfox_battery_dimming_cap() == UINT8_MAX);
    tick();
    assert(now_ms == t0 + 17500);
    assert(snowfox_battery_dimming_cap() == SNOWFOX_DIM_TWO_BAR_CAP);
    flush_now(); // start the fade at the qualification tick
    advance_ms(SNOWFOX_DIM_FADE_MS);
    flush_now();
    return t0;
}

static uint32_t next_median_time(uint32_t last_median) { return last_median + 15750u; }

// ---------------------------------------------------------------------------
// Scenarios
// ---------------------------------------------------------------------------

static void scenario_state_machine(void) {
    snowfox_battery_dimming_t d;
    assert(SNOWFOX_DIM_TWO_BAR_CAP == 160u);
    assert(SNOWFOX_DIM_ONE_BAR_CAP == 96u);
    assert(SNOWFOX_DIM_RELEASE_BARS == 7u);
    assert(SNOWFOX_DIM_FADE_MS == 220u);
    assert(snowfox_battery_dimming_cap_for_level(0) == UINT8_MAX);
    assert(snowfox_battery_dimming_cap_for_level(2) == 160);
    assert(snowfox_battery_dimming_cap_for_level(1) == 96);

    snowfox_battery_dimming_reset(&d);
    snowfox_battery_dimming_observe(&d, 2);
    assert(snowfox_battery_dimming_cap_for_level(d.level) == UINT8_MAX);
    snowfox_battery_dimming_observe(&d, 2);
    assert(d.level == 2);
    // Escalation to one bar is immediate; two bars never partially brighten.
    snowfox_battery_dimming_observe(&d, 1);
    assert(d.level == 1);
    snowfox_battery_dimming_observe(&d, 2);
    assert(d.level == 1);
    snowfox_battery_dimming_observe(&d, 3);
    snowfox_battery_dimming_observe(&d, 6);
    assert(d.level == 1);
    // A single recovery estimate, or an interrupted pair, never releases.
    snowfox_battery_dimming_observe(&d, 7);
    assert(d.level == 1);
    snowfox_battery_dimming_observe(&d, 6);
    snowfox_battery_dimming_observe(&d, 2);
    assert(d.level == 1);
    snowfox_battery_dimming_observe(&d, 7);
    snowfox_battery_dimming_observe(&d, 7);
    assert(d.level == 0);

    // Unknown resets pending qualification but holds an active cap.
    snowfox_battery_dimming_reset(&d);
    snowfox_battery_dimming_observe(&d, 2);
    snowfox_battery_dimming_observe(&d, 0);
    snowfox_battery_dimming_observe(&d, 2);
    assert(d.level == 0);
    snowfox_battery_dimming_observe(&d, 2);
    assert(d.level == 2);
    snowfox_battery_dimming_observe(&d, 7);
    snowfox_battery_dimming_observe(&d, 0);
    snowfox_battery_dimming_observe(&d, 7);
    assert(d.level == 2);
    snowfox_battery_dimming_observe(&d, 7);
    assert(d.level == 0);

    // Non-low estimates reset entry qualification.
    snowfox_battery_dimming_reset(&d);
    snowfox_battery_dimming_observe(&d, 2);
    snowfox_battery_dimming_observe(&d, 3);
    snowfox_battery_dimming_observe(&d, 2);
    assert(d.level == 0);
    snowfox_battery_dimming_observe(&d, 2);
    assert(d.level == 2);
    // Reset clears latched state and counters.
    snowfox_battery_dimming_reset(&d);
    assert(d.level == 0 && d.low_samples == 0 && d.recover_samples == 0);
}

static void scenario_deterministic_frames(void) {
    end_scenario();
    keep_backlight_awake();
    suppress_warning_activity();
    requested_val = 255;
    base_red = base_green = base_blue = 255;
    adc_fixed_raw = RAW_TWO_BAR_FIXED;
    const uint32_t t0 = qualify_two_bar();
    assert(now_ms == t0 + 17500 + SNOWFOX_DIM_FADE_MS);
    // Two-bar cap: 160/255 requested brightness -> 26 current units, PWM 252.
    expect_rgb_led(0, 252, 252, 252, 26);
    assert(led_light(0, 1) == 6552u);
    assert(emitted_load() == 1199016u);
    assert(led_light(0, 1) * 255u < 255u * 255u * MAX_CURRENT);
    check_spi_matches_driver();

    // One qualified one-bar median escalates the cap to 96/255.
    const uint32_t second = next_median_time(t0 + 17500);
    adc_fixed_raw = RAW_ONE_BAR_FIXED;
    advance_to(second);
    assert(snowfox_battery_dimming_cap() == SNOWFOX_DIM_ONE_BAR_CAP);
    flush_now();
    advance_ms(SNOWFOX_DIM_FADE_MS);
    flush_now();
    expect_rgb_led(0, 246, 246, 246, 16);
    assert(led_light(0, 1) == 3936u);
    assert(led_light(0, 1) * 255u == (uint32_t)SNOWFOX_DIM_ONE_BAR_CAP * 255u * MAX_CURRENT);
    assert(emitted_load() == 720288u);
    check_spi_matches_driver();
}

static void scenario_user_brightness(void) {
    end_scenario();
    keep_backlight_awake();
    suppress_warning_activity();
    requested_val = 255;
    base_red = base_green = base_blue = 255;
    adc_fixed_raw = RAW_TWO_BAR_FIXED;
    qualify_two_bar();

    // User brightness below the cap is unchanged by dimming.
    requested_val = 80;
    flush_now();
    expect_rgb_led(0, 205, 205, 205, 16);
    assert(led_light(0, 1) == 3280u);
    assert(emitted_load() == 600240u);

    // Brightness above the cap clamps to the cap without changing stored val.
    requested_val = 200;
    flush_now();
    expect_rgb_led(0, 252, 252, 252, 26);
    assert(led_light(0, 1) == 6552u);
    assert(requested_val == 200);

    requested_val = 60;
    flush_now();
    expect_rgb_led(0, 153, 153, 153, 16);
    assert(led_light(0, 1) == 2448u);

    requested_val = 0;
    flush_now();
    expect_rgb_led(0, 0, 0, 0, 16);
    assert(led_light(0, 1) == 0);
    assert(snowfox_lighting_load() == 0);

    // Latest user edit while dimmed (200) is restored when the cap releases.
    requested_val = 200;
    flush_now();
    expect_rgb_led(0, 252, 252, 252, 26);
    usb_connected = true;
    tick();
    assert(snowfox_battery_dimming_cap() == UINT8_MAX);
    flush_now();
    advance_ms(SNOWFOX_DIM_FADE_MS);
    flush_now();
    expect_rgb_led(0, 248, 248, 248, 33);
    assert(led_light(0, 1) == 8184u);
    assert(emitted_load() == 1497672u);
    assert(requested_val == 200);
    assert(eeconfig_writes == 0);
}

static void scenario_cues_and_precedence(void) {
    end_scenario();
    keep_backlight_awake();
    suppress_warning_activity();
    requested_val = 255;
    base_red = base_green = base_blue = 255;
    adc_fixed_raw = RAW_TWO_BAR_FIXED;
    qualify_two_bar();
    expect_rgb_led(0, 252, 252, 252, 26);

    // Caps Lock cue stays full brightness; background on its chip stays capped
    // in effective light (duty 160 at current 41 -> 6560 vs 6552 rounded).
    assert(g_led_config.matrix_co[2][0] == EXPECTED_LED_CAPS);
    caps_led = true;
    tick();
    advance_ms(400);
    flush_now();
    expect_rgb_led(EXPECTED_LED_CAPS, 255, 0, 0, MAX_CURRENT);
    assert(led_light(EXPECTED_LED_CAPS, 0) == 255u * MAX_CURRENT);
    // Caps is on chip 0; chip 0 background rises to MAX current with duty 160,
    // while chip 1 keeps the capped 26-current frame (duty 252).
    expect_rgb_led(0, 160, 160, 160, MAX_CURRENT);
    assert(led_light(0, 1) == 6560u);
    expect_rgb_led(44, 252, 252, 252, 26);
    assert(led_light(44, 1) == 6552u);
    caps_led = false;
    tick();
    advance_ms(600);
    flush_now();
    expect_rgb_led(EXPECTED_LED_CAPS, 252, 252, 252, 26);

    // Fn preview remains visible (dimmed background) while the Windows marker
    // is full brightness.
    assert(g_led_config.matrix_co[1][2] == EXPECTED_LED_PROFILE_WINDOWS);
    default_layer_state = (layer_state_t)1u << SNOWFOX_WINDOWS;
    fn_held = true;
    tick();
    advance_ms(248);
    flush_now();
    expect_rgb_led(EXPECTED_LED_PROFILE_WINDOWS, 252, 252, 252, 26); // quiet first 250 ms
    tick();
    flush_now();
    expect_rgb_led(EXPECTED_LED_PROFILE_WINDOWS, 0, 255, 164, MAX_CURRENT);
    expect_rgb_led(0, 160, 160, 160, MAX_CURRENT); // chip forced to MAX current
    assert(led_light(0, 1) == 6560u);
    fn_held = false;
    tick();
    advance_ms(600);
    flush_now();
    expect_rgb_led(EXPECTED_LED_PROFILE_WINDOWS, 252, 252, 252, 26);

    // Bluetooth connected cue on Z is full brightness under the cap.
    assert(g_led_config.matrix_co[3][2] == EXPECTED_LED_Z);
    radio_signal = RADIO_LIGHT_CONNECTED;
    radio_active_slot = 1;
    tick();
    flush_now();
    expect_rgb_led(EXPECTED_LED_Z, 0, 255, 51, MAX_CURRENT);
    expect_rgb_led(0, 160, 160, 160, MAX_CURRENT);
    radio_signal = RADIO_LIGHT_OFF;
    tick();
    advance_ms(600);
    flush_now();
    expect_rgb_led(EXPECTED_LED_Z, 252, 252, 252, 26);

    // Manual battery gauge: two filled red bars are full brightness and the
    // remaining digit slots clear their background while cap stays active.
    snowfox_battery_hold(true, false);
    tick();
    flush_now();
    expect_rgb_led(EXPECTED_LED_PHYSICAL_1, 255, 0, 0, MAX_CURRENT);
    expect_rgb_led(EXPECTED_LED_PHYSICAL_0, 0, 0, 0, MAX_CURRENT);
    expect_rgb_led(0, 160, 160, 160, MAX_CURRENT);
    snowfox_battery_hold(false, false);
    tick();
    flush_now();
    expect_rgb_led(EXPECTED_LED_PHYSICAL_1, 252, 252, 252, 26);

    // Low-battery alert (two-bar soft red peak 127) is not dimmed and does not
    // wake anything else; background stays capped behind it.
    poke();
    tick();
    advance_ms(512);
    assert(now_ms - last_activity_ms == 513);
    flush_now();
    expect_rgb_led(EXPECTED_LED_PHYSICAL_1, 127, 0, 0, MAX_CURRENT);
    expect_rgb_led(0, 160, 160, 160, MAX_CURRENT);
    // Finish the two-bar pulse (1024 ms total) and its 220 ms base return (C4).
    advance_ms(600 + 220);
    flush_now();
    expect_rgb_led(EXPECTED_LED_PHYSICAL_1, 252, 252, 252, 26);
    suppress_warning_activity();

    // Disabling RGB never turns background on; dedicated cues still show.
    rgb_enabled = false;
    flush_now();
    expect_rgb_led(0, 0, 0, 0, 26);
    caps_led = true;
    tick();
    advance_ms(400);
    flush_now();
    expect_rgb_led(EXPECTED_LED_CAPS, 255, 0, 0, MAX_CURRENT);
    expect_rgb_led(0, 0, 0, 0, MAX_CURRENT);
    caps_led = false;
    tick();
    advance_ms(600);
    rgb_enabled = true;
    flush_now();
    expect_rgb_led(0, 252, 252, 252, 26);

    // Driver compositor: the white sweep keeps its peak at MAX_CURRENT
    // while background pixels stay capped; tint peak stays full too.
    const uint16_t sweep_first_peak = 184; // SWEEP_DARK + SWEEP_RISE + SWEEP_PEAK_HALF
    assert(g_led_config.point[14].y == 16);
    snowfox_lighting_set_usb_sweep(true, sweep_first_peak);
    flush_now();
    expect_rgb_led(14, 128, 128, 128, MAX_CURRENT); // SWEEP_WHITE
    expect_rgb_led(0, 160, 160, 160, MAX_CURRENT);
    assert(led_light(0, 1) == 6560u); // capped background at MAX current
    snowfox_lighting_set_usb_sweep(false, 0);
    flush_now();
    expect_rgb_led(0, 252, 252, 252, 26);

    snowfox_lighting_set_tint(255, 0, 0, 255);
    flush_now();
    expect_rgb_led(0, 255, 0, 0, MAX_CURRENT);
    expect_rgb_led(14, 255, 0, 0, MAX_CURRENT);
    snowfox_lighting_set_tint(0, 0, 0, 0);
    flush_now();
    expect_rgb_led(0, 252, 252, 252, 26);
    check_spi_matches_driver();
}

static void scenario_load_compensation_below_reference(void) {
    end_scenario();
    keep_backlight_awake();
    suppress_warning_activity();
    requested_val = 255;
    base_red = 0;
    base_green = 255;
    base_blue = 36;
    adc_use_load_model = true;
    adc_open_raw = 560;
    const uint32_t t0 = qualify_two_bar();
    uint32_t last_median = t0 + 17500;
    // Dimmed reference color: G=160 B=22 at 26 units -> duty 252/34.
    expect_rgb_led(0, 0, 252, 34, 26);
    assert(emitted_load() == 453596u);
    assert(snowfox_lighting_load() == 453596u);
    // The next compensated median remains two bars only because load
    // compensation now uses the effective (dimmed) emitted load.
    advance_to(next_median_time(last_median));
    last_median += 15750;
    assert(gauge_cached_level == 2);
    assert(snowfox_battery_dimming_cap() == SNOWFOX_DIM_TWO_BAR_CAP);
    expect_rgb_led(0, 0, 252, 34, 26);
    assert(emitted_load() == 453596u);
    advance_to(next_median_time(last_median));
    last_median += 15750;
    assert(gauge_cached_level == 2);
    assert(snowfox_battery_dimming_cap() == SNOWFOX_DIM_TWO_BAR_CAP);

    // Genuine recovery to 7 bars requires two consecutive medians, then
    // restores the latest requested output and stays released.
    adc_open_raw = 605; // dimmed corrected estimate = 7 bars
    advance_to(next_median_time(last_median));
    last_median += 15750;
    assert(gauge_cached_level == 7);
    assert(snowfox_battery_dimming_cap() == SNOWFOX_DIM_TWO_BAR_CAP);
    advance_to(next_median_time(last_median));
    last_median += 15750;
    assert(gauge_cached_level == 7);
    assert(snowfox_battery_dimming_cap() == UINT8_MAX);
    flush_now();
    advance_ms(SNOWFOX_DIM_FADE_MS);
    flush_now();
    expect_rgb_led(0, 0, 255, 36, MAX_CURRENT);
    assert(emitted_load() == REF_LOAD);
    advance_to(next_median_time(last_median));
    assert(gauge_cached_level == 7);
    assert(snowfox_battery_dimming_cap() == UINT8_MAX);
    expect_rgb_led(0, 0, 255, 36, MAX_CURRENT);
    check_spi_matches_driver();
}

static void scenario_feedback_loop_high_load(void) {
    end_scenario();
    keep_backlight_awake();
    suppress_warning_activity();
    requested_val = 255;
    base_red = base_green = base_blue = 255;
    adc_use_load_model = true;
    adc_open_raw = 590; // 6-bar open circuit, sags to 2 bars at max white load
    const uint32_t t0 = qualify_two_bar();
    uint32_t last_median = t0 + 17500;
    assert(gauge_cached_level == 2);
    expect_rgb_led(0, 252, 252, 252, 26);
    assert(emitted_load() == 1199016u);
    assert(snowfox_lighting_load() == 1199016u);

    // Rebound: dimming lowers effective load, raising the compensated gauge
    // estimate from two to four bars. Qualification keeps the cap latched.
    const uint32_t first_dim_median = next_median_time(last_median);
    advance_to(first_dim_median);
    last_median += 15750;
    assert(gauge_cached_level == 4);
    assert(snowfox_battery_dimming_cap() == SNOWFOX_DIM_TWO_BAR_CAP);
    expect_rgb_led(0, 252, 252, 252, 26);
    for (uint8_t i = 0; i < 2; ++i) {
        advance_to(next_median_time(last_median));
        last_median += 15750;
        assert(gauge_cached_level == 4);
        assert(snowfox_battery_dimming_cap() == SNOWFOX_DIM_TWO_BAR_CAP);
        assert(emitted_load() == 1199016u);
    }

    // Genuine recovery to 7 bars requires two medians; release restores full
    // output and the next full-load estimate (4 bars) does not re-enter dim.
    adc_open_raw = 615;
    advance_to(next_median_time(last_median));
    last_median += 15750;
    assert(gauge_cached_level == 7);
    assert(snowfox_battery_dimming_cap() == SNOWFOX_DIM_TWO_BAR_CAP);
    advance_to(next_median_time(last_median));
    last_median += 15750;
    assert(gauge_cached_level == 7);
    assert(snowfox_battery_dimming_cap() == UINT8_MAX);
    flush_now();
    advance_ms(SNOWFOX_DIM_FADE_MS);
    flush_now();
    expect_rgb_led(0, 255, 255, 255, MAX_CURRENT);
    assert(emitted_load() == 1913265u);
    advance_to(next_median_time(last_median));
    assert(gauge_cached_level == 5); // down-hysteresis from 7 bars under full load
    assert(snowfox_battery_dimming_cap() == UINT8_MAX);
    expect_rgb_led(0, 255, 255, 255, MAX_CURRENT);
    assert(emitted_load() == 1913265u);
    check_spi_matches_driver();
}

static void scenario_failed_adc_and_unknown(void) {
    // Unknown/failed ADC never enters dimming and requires two fresh valid
    // low medians afterwards.
    end_scenario();
    keep_backlight_awake();
    suppress_warning_activity();
    requested_val = 255;
    base_red = base_green = base_blue = 255;
    adc_fail = true;
    const uint32_t t0 = fresh_unplugged_cycle();
    advance_to(t0 + 3000); // warm-up + six failed batches -> gauge unknown
    assert(gauge_cached_level == 0);
    assert(snowfox_battery_dimming_cap() == UINT8_MAX);
    flush_now();
    expect_rgb_led(0, 255, 255, 255, MAX_CURRENT);
    adc_fail = false;
    adc_fixed_raw = RAW_TWO_BAR_FIXED;
    const uint32_t first_valid = t0 + 2500 + 15000 + 750; // refresh + 3 batches
    advance_to(first_valid);
    assert(gauge_cached_level == 2);
    assert(snowfox_battery_dimming_cap() == UINT8_MAX); // one median only
    advance_to(first_valid + 15750);
    assert(snowfox_battery_dimming_cap() == SNOWFOX_DIM_TWO_BAR_CAP);
    flush_now();
    advance_ms(SNOWFOX_DIM_FADE_MS);
    flush_now();
    expect_rgb_led(0, 252, 252, 252, 26);

    // Active dim holds through failed ADC batches; unknown neither brightens
    // nor resets an already latched cap.
    adc_fail = true;
    const uint32_t fail_start = now_ms;
    while (gauge_cached_level != 0 && now_ms < fail_start + 17000u) {
        tick();
    }
    assert(gauge_cached_level == 0);
    const uint32_t hidden_at = now_ms;
    assert(snowfox_battery_dimming_cap() == SNOWFOX_DIM_TWO_BAR_CAP);
    flush_now();
    expect_rgb_led(0, 252, 252, 252, 26);
    adc_fail = false;
    adc_fixed_raw = 600; // healthy
    advance_to(hidden_at + 15750u); // warm-up + 3 samples after failure state
    assert(gauge_cached_level >= 3);
    assert(snowfox_battery_dimming_cap() == SNOWFOX_DIM_TWO_BAR_CAP); // one high median
    advance_to(hidden_at + 31500u);
    assert(snowfox_battery_dimming_cap() == UINT8_MAX);
    flush_now();
    advance_ms(SNOWFOX_DIM_FADE_MS);
    flush_now();
    expect_rgb_led(0, 255, 255, 255, MAX_CURRENT);
}

static void scenario_usb_data_attach_detach(void) {
    end_scenario();
    keep_backlight_awake();
    suppress_warning_activity();
    requested_val = 255;
    base_red = base_green = base_blue = 255;
    adc_fixed_raw = RAW_TWO_BAR_FIXED;
    qualify_two_bar();
    expect_rgb_led(0, 252, 252, 252, 26);

    // USB data attach resets qualification and releases the cap immediately
    // as a target; wired low estimates never dim.
    usb_connected = true;
    tick();
    assert(snowfox_battery_dimming_cap() == UINT8_MAX);
    flush_now();
    advance_ms(SNOWFOX_DIM_FADE_MS);
    flush_now();
    expect_rgb_led(0, 255, 255, 255, MAX_CURRENT);
    adc_fixed_raw = RAW_ONE_BAR_FIXED;
    advance_ms(20000);
    assert(snowfox_battery_dimming_cap() == UINT8_MAX);
    expect_rgb_led(0, 255, 255, 255, MAX_CURRENT);

    // USB detach resets again; two fresh low medians are required.
    usb_connected = false;
    tick();
    const uint32_t detached = now_ms;
    assert(snowfox_battery_dimming_cap() == UINT8_MAX);
    adc_fixed_raw = RAW_TWO_BAR_FIXED;
    advance_to(detached + 2000); // first low median at +1750
    assert(gauge_cached_level == 2);
    assert(snowfox_battery_dimming_cap() == UINT8_MAX);
    advance_to(detached + 17500);
    assert(snowfox_battery_dimming_cap() == SNOWFOX_DIM_TWO_BAR_CAP);

    // Attach/detach clears a pending first low median (no stale qualification).
    flush_now();
    advance_ms(SNOWFOX_DIM_FADE_MS);
    flush_now();
    usb_connected = true;
    tick();
    assert(snowfox_battery_dimming_cap() == UINT8_MAX);
    usb_connected = false;
    tick();
    const uint32_t redetached = now_ms;
    advance_to(redetached + 2000);
    assert(gauge_cached_level == 2);
    assert(snowfox_battery_dimming_cap() == UINT8_MAX);
    usb_connected = true;
    tick();
    usb_connected = false;
    tick();
    const uint32_t third = now_ms;
    advance_to(third + 2000);
    assert(snowfox_battery_dimming_cap() == UINT8_MAX);
    advance_to(third + 17500);
    assert(snowfox_battery_dimming_cap() == SNOWFOX_DIM_TWO_BAR_CAP);
    flush_now();
    advance_ms(SNOWFOX_DIM_FADE_MS);
    flush_now();
    expect_rgb_led(0, 252, 252, 252, 26);
}

static void scenario_idle_timeout_and_suspend(void) {
    end_scenario();
    keep_backlight_awake();
    suppress_warning_activity();
    requested_val = 255;
    base_red = base_green = base_blue = 255;
    adc_fixed_raw = RAW_TWO_BAR_FIXED;
    qualify_two_bar();
    expect_rgb_led(0, 252, 252, 252, 26);

    // Schedule the default 180 s idle deadline 1 s ahead with no recent
    // activity (warning stays ineligible; matrix rows released).
    release_matrix_rows();
    last_activity_ms = (uint32_t)(now_ms + 1000u - RGB_IDLE_DEFAULT_MS);
    advance_ms(999);
    assert(!rgb_suspend_state);
    expect_rgb_led(0, 252, 252, 252, 26);
    tick();
    assert(!rgb_suspend_state); // the background fades out for 600 ms first
    advance_ms(450);
    assert(!rgb_suspend_state);
    advance_ms(150);
    assert(rgb_suspend_state);
    flush_now();
    expect_rgb_led(0, 0, 0, 0, 26);
    // After one second of darkness the driver powers down both chips.
    advance_ms(1000);
    flush_now();
    assert(spi_power[0] == 0 && spi_power[1] == 0);
    const uint32_t writes_sleeping = spi_writes;
    advance_ms(2000);
    assert(spi_writes == writes_sleeping);
    assert(snowfox_battery_dimming_cap() == SNOWFOX_DIM_TWO_BAR_CAP);

    // Matrix activity wakes the background at the capped level, not full.
    poke();
    tick();
    assert(!rgb_suspend_state);
    suppress_warning_activity(); // keep the advisory out of this frame check
    advance_ms(120); // wake fade
    flush_now();
    expect_rgb_led(0, 252, 252, 252, 26);
    suppress_warning_activity();

    // Firmware suspend also turns the drivers off and never lights LEDs.
    suspend_power_down_kb();
    assert(spi_power[0] == 0 && spi_power[1] == 0);
    suspend_wakeup_init_kb();
    tick();
    flush_now();
    expect_rgb_led(0, 252, 252, 252, 26);
    check_spi_matches_driver();
}

static void scenario_idle_blanking_qualification_and_wake(void) {
    // Phase 13 recheck: while the background is idle-blanked and a static
    // indicator suppresses flushes, the dimming state machine can still
    // qualify. The driver fade target is only evaluated on a flush, so the
    // first visible frame after wake starts the fade from the current
    // effective value. No SPI writes may occur while the blanked cue is
    // static, and the first frame after wake must not be lost or stuck full.
    end_scenario();
    keep_backlight_awake();
    suppress_warning_activity();
    requested_val = 255;
    base_red = base_green = base_blue = 255;
    adc_fixed_raw = 600; // healthy while awake

    // Static disconnected cue on Z: the only visible output after blanking.
    // (Lock lights rest while the background sleeps.)
    radio_active_slot = 1;
    radio_signal = RADIO_LIGHT_DISCONNECTED;
    tick();
    advance_ms(400);
    flush_now();
    expect_rgb_led(EXPECTED_LED_Z, 255, 85, 0, MAX_CURRENT);

    // Fresh gauge cadence while the background is still awake, then schedule
    // the default 180 s idle deadline 1 s ahead with no recent activity.
    const uint32_t t0 = fresh_unplugged_cycle();
    release_matrix_rows();
    // The deadline is 400 ms ahead, so the 600 ms fade ends one second in.
    last_activity_ms = (uint32_t)(now_ms + 400u - RGB_IDLE_DEFAULT_MS);
    advance_ms(399);
    assert(!rgb_suspend_state);
    tick(); // idle deadline starts the fade
    advance_ms(600);
    assert(rgb_suspend_state); // blanked; the slot cue stays lit

    // Production model: while blanked, QMK's effect task does not render;
    // only indicators.c may flush (Phase 13 dirty suppression). At the
    // near-zero blanked load the sag correction is 0, so raw 560 is two bars.
    auto_render = false;
    adc_fixed_raw = 560;
    advance_ms(199); // blank flush settles; the cue goes static

    const uint32_t writes_blanking = spi_writes;
    advance_to(t0 + 17500); // two qualified low medians while blanked
    assert(gauge_cached_level == 2);
    assert(snowfox_battery_dimming_cap() == SNOWFOX_DIM_TWO_BAR_CAP);
    // Still blanked a further second: no flush may evaluate the new target,
    // so the driver fade stays untouched and the static cue stays SPI-silent.
    advance_ms(1000);
    assert(dim_target == UINT8_MAX);
    assert(spi_writes == writes_blanking);
    assert(spi_power[0] == 1 && spi_power[1] == 1);

    // First frame after wake: the effect task renders again. The fade starts
    // from the current effective cap, so the first visible frame is the full
    // requested output, easing down to the cap over SNOWFOX_DIM_FADE_MS.
    poke();
    tick();
    assert(!rgb_suspend_state);
    suppress_warning_activity(); // keep the advisory out of this frame check
    flush_now();
    assert(dim_target == SNOWFOX_DIM_TWO_BAR_CAP);
    const uint32_t wake = now_ms;
    advance_to(wake + 128); // the 120 ms wake fade is complete
    flush_now();
    uint32_t prev_light = led_light(0, 1);
    for (uint32_t dt = 144; dt < SNOWFOX_DIM_FADE_MS; dt += 16) {
        advance_to(wake + dt);
        flush_now();
        const uint32_t light = led_light(0, 1);
        assert(light <= prev_light);
        assert(light >= 6560u); // the slot cue forces chip 0 to MAX current
        prev_light = light;
    }
    advance_to(wake + SNOWFOX_DIM_FADE_MS);
    flush_now();
    expect_rgb_led(0, 160, 160, 160, MAX_CURRENT);
    assert(led_light(0, 1) == 6560u);
    expect_rgb_led(44, 252, 252, 252, 26); // chip 1 keeps the capped frame
    assert(led_light(44, 1) == 6552u);

    // Firmware suspend powers the drivers off; wake restores the capped
    // frame immediately because the fade already completed.
    suspend_power_down_kb();
    assert(spi_power[0] == 0 && spi_power[1] == 0);
    suspend_wakeup_init_kb();
    tick();
    flush_now();
    expect_rgb_led(0, 160, 160, 160, MAX_CURRENT);
    expect_rgb_led(44, 252, 252, 252, 26);
    check_spi_matches_driver();

    auto_render = true;
    end_scenario();
}

static void scenario_fade_and_rapid_toggles(void) {
    end_scenario();
    keep_backlight_awake();
    suppress_warning_activity();
    requested_val = 255;
    base_red = base_green = base_blue = 255;
    adc_fixed_raw = RAW_TWO_BAR_FIXED;
    qualify_two_bar();
    expect_rgb_led(0, 252, 252, 252, 26);

    // Escalate 160 -> 96 and sample deterministic frames across the 220 ms
    // ease. Effective background light falls monotonically to the one-bar cap.
    snowfox_battery_dimming_observe(&dimming, 1);
    const uint32_t escalation = now_ms;
    flush_now();
    expect_rgb_led(0, 252, 252, 252, 26); // fade starts from current cap
    uint32_t prev_light = led_light(0, 1);
    for (uint32_t dt = 16; dt < SNOWFOX_DIM_FADE_MS; dt += 32) {
        advance_to(escalation + dt);
        flush_now();
        const uint32_t light = led_light(0, 1);
        assert(light <= prev_light);
        assert(light >= 3936u);
        prev_light = light;
    }
    advance_to(escalation + SNOWFOX_DIM_FADE_MS);
    flush_now();
    expect_rgb_led(0, 246, 246, 246, 16);
    assert(led_light(0, 1) == 3936u);

    // Release 96 -> 255, interrupt with a qualified two-bar target 80 ms in,
    // then settle. The retarget starts from the in-flight cap (no jump) and
    // finishes at the latest target without exceeding the requested output.
    snowfox_battery_dimming_reset(&dimming);
    const uint32_t release = now_ms;
    flush_now(); // detect target UINT8_MAX at release
    advance_to(release + 80);
    flush_now();
    const uint32_t mid_release = led_light(0, 1);
    assert(mid_release > 3936u && mid_release <= 255u * MAX_CURRENT);
    snowfox_battery_dimming_observe(&dimming, 2);
    snowfox_battery_dimming_observe(&dimming, 2);
    assert(snowfox_battery_dimming_cap() == SNOWFOX_DIM_TWO_BAR_CAP);
    const uint32_t retarget = now_ms;
    flush_now();
    const uint32_t interrupted = led_light(0, 1);
    assert(interrupted <= mid_release); // immediately turns back downward
    assert(interrupted <= 255u * MAX_CURRENT);
    advance_to(retarget + SNOWFOX_DIM_FADE_MS);
    flush_now();
    expect_rgb_led(0, 252, 252, 252, 26);
    assert(led_light(0, 1) == 6552u);

    // Brightness edits during an active fade: values stay bounded by both the
    // user request and the current cap, and settle at min(requested, cap).
    snowfox_battery_dimming_observe(&dimming, 1);
    const uint32_t rapid = now_ms;
    flush_now(); // fade 160 -> 96 begins
    requested_val = 30;
    flush_now();
    expect_rgb_led(0, 76, 76, 76, 16); // below cap: floor(30*41/16)
    assert(led_light(0, 1) <= 30u * MAX_CURRENT);
    requested_val = 255;
    flush_now();
    expect_rgb_led(0, 252, 252, 252, 26); // fade still at 160 at t=0
    advance_to(rapid + 110);
    requested_val = 120;
    flush_now();
    assert(led_light(0, 1) <= 120u * MAX_CURRENT);
    advance_to(rapid + SNOWFOX_DIM_FADE_MS);
    flush_now();
    expect_rgb_led(0, 246, 246, 246, 16); // 120 clamps to one-bar cap 96
    assert(led_light(0, 1) == 3936u);
    requested_val = 90;
    flush_now();
    expect_rgb_led(0, 230, 230, 230, 16); // below cap: floor(90*41/16)
    assert(led_light(0, 1) <= 90u * MAX_CURRENT);
    check_spi_matches_driver();
}

int main(void) {
    memset(&snowfox_fake_adc_regs, 0, sizeof(snowfox_fake_adc_regs));
    memset(&snowfox_fake_syscon_regs, 0, sizeof(snowfox_fake_syscon_regs));
    memset(&snowfox_fake_usb_regs, 0, sizeof(snowfox_fake_usb_regs));
    default_layer_state = (layer_state_t)1u << SNOWFOX_WINDOWS;
    rgb_matrix_driver.init();
    assert(spi_current_units[0] == MIN_CURRENT && spi_current_units[1] == MIN_CURRENT);
    assert(spi_power[0] == 0 && spi_power[1] == 0);
    assert(spi_current_writes == 2);

    scenario_state_machine();
    scenario_deterministic_frames();
    scenario_user_brightness();
    scenario_cues_and_precedence();
    scenario_load_compensation_below_reference();
    scenario_feedback_loop_high_load();
    scenario_failed_adc_and_unknown();
    scenario_usb_data_attach_detach();
    scenario_idle_timeout_and_suspend();
    scenario_idle_blanking_qualification_and_wake();
    scenario_fade_and_rapid_toggles();
    end_scenario();

    assert(adc_batches > 100 && wait_ms_total > 0);
    assert(eeconfig_writes == 0);
    assert(hid_writes == 0);
    assert(radio_writes == 0);
    puts("Snowfox low-charge dimming checks passed.");
    return 0;
}

// SPDX-License-Identifier: GPL-2.0-or-later
/* Native integration test for the advisory low-battery warning.
 *
 * Compiles the real board sources battery.c and indicators.c against a fake
 * clock, scripted ADC/USB registers and recording sinks at the perimeter, then
 * drives them in housekeeping order (battery task before lighting task, per
 * v1_5.c) at one-millisecond ticks. Observed v0.9.8 behavior is the
 * reference; the warning is a one/two-bar advisory only.
 *
 * Real code under test: gauge sampling pipeline (settling, discarded warm-up
 * batch, median of three, hysteresis, ADC acceptance/averaging, load
 * compensation, failure handling), warning qualification/pattern/rate state
 * (battery_warning.h), the eligibility expression and indicator rendering in
 * snowfox_lighting_task, and the real snowfox_lighting_ease from sled1734x.h.
 * Real battery_warning.h and real board map fixture board_led_map.h are used.
 *
 * The LED map comes from the checked board-derived fixture board_led_map.h
 * (8 x 9 matrix, 61 LEDs, 11 NO_LED holes); tests/test_battery_warning_fixture.py
 * detects drift from keyboard.json, and this test checks holes, uniqueness,
 * bounds and named v0.9.8 destinations against independent literals.
 *
 * Simulated at the perimeter (not real driver code): SPI pixel compositing in
 * sled1734x.c (indicator writes are recorded per slot instead), radio UART
 * (light state and active slot are injected), USB frame counter, EEPROM/VIA
 * (excluded: no VIA_ENABLE), ADC voltage/register conversion timing (each
 * conversion result is scripted through the LPC_ADC accessor, including
 * overrun and poll timeout), and RGB load sensing (snowfox_lighting_load
 * returns an injected programmable load; compensation is the real code).
 *
 * Raw ADC values map through the unplugged scale (546..637, ten segments):
 * 550 -> one bar, 560 -> two bars, 600 -> six bars (healthy).
 */

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "quantum.h"
#include "usb_util.h"
#include "sled1734x.h" // real board header: slots and the real ease curve
#include "snowfox.h"   // real board header: layers
#include "radio.h"     // real board header: radio light enum
#include "board_led_map.h" // checked board-derived g_led_config fixture

// ---------------------------------------------------------------------------
// Harness state and independent expectations
// ---------------------------------------------------------------------------

#define FAKE_BATTERY_ADC_CHANNEL 4 // battery.c samples ADC channel 4 (A15)
#define RAW_ONE_BAR 550
#define RAW_TWO_BAR 560
#define RAW_HEALTHY 600

// Independent expected destinations from the v0.9.8 board map (not derived
// from the fixture at assertion time).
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

enum {
    LOW_REPEAT_MS = 120000,
    LOW_PULSE_TOTAL_MS = 1152, // 512 ms pulse + 128 ms gap + 512 ms pulse
    RGB_IDLE_DEFAULT_MS = 180000,
    RGB_REFERENCE_LOAD = 61 * (255 + 36) * 41, // 727,791
};

_Static_assert(SNOWFOX_BOARD_MATRIX_ROWS == 8, "board rows must be 8");
_Static_assert(SNOWFOX_BOARD_MATRIX_COLS == 9, "board columns must be 9");
_Static_assert(SNOWFOX_BOARD_LED_COUNT == 61, "board LED count must be 61");

static uint32_t now_ms;
static uint32_t last_activity_ms = (uint32_t)-100000; // stale at boot, like QMK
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
static matrix_row_t matrix_rows[MATRIX_ROWS];
static uint16_t adc_raw = RAW_TWO_BAR;
static bool adc_fail;
static uint32_t lighting_load;

snowfox_fake_adc_regs_t snowfox_fake_adc_regs;
snowfox_fake_syscon_regs_t snowfox_fake_syscon_regs;
snowfox_fake_usb_regs_t snowfox_fake_usb_regs;
layer_state_t default_layer_state;

// ---------------------------------------------------------------------------
// Recording sinks, validation and forbidden-write counters
// ---------------------------------------------------------------------------

typedef struct {
    uint8_t index, red, green, blue, background;
    uint32_t writes;
} slot_sink_t;
static slot_sink_t slots[SNOWFOX_INDICATOR_COUNT];

static uint32_t tint_writes, sweep_writes, lighting_idle_calls, lighting_suspend_calls;
static uint8_t tint_red, tint_green, tint_blue, tint_opacity;
static uint32_t color_all_calls, pwm_calls, adc_batches, wait_ms_total;
static uint32_t invalid_indicator_writes;
static bool rgb_suspend_state;
static uint32_t hid_writes, eeconfig_writes, radio_writes;

static bool indicator_slot_allowed(unsigned slot) {
    return slot < (unsigned)SNOWFOX_INDICATOR_COUNT;
}

static bool indicator_index_allowed(unsigned index) {
    return index == NO_LED || index < (unsigned)RGB_MATRIX_LED_COUNT;
}

// Fake clock and system hooks.
uint32_t timer_read32(void) { return now_ms; }
uint16_t timer_read(void) { return (uint16_t)now_ms; }
uint32_t timer_elapsed32(uint32_t timestamp) { return now_ms - timestamp; }
uint16_t timer_elapsed(uint16_t timestamp) { return (uint16_t)(timer_read() - timestamp); }
uint32_t last_matrix_activity_elapsed(void) { return now_ms - last_activity_ms; }
void wait_ms(uint32_t ms) { wait_ms_total += ms; }
bool layer_state_is(uint8_t layer) {
    if (layer == SNOWFOX_FN) {
        return fn_held;
    }
    if (layer == SNOWFOX_F_ROW) return frow_held;
    return false;
}
uint8_t get_highest_layer(layer_state_t state) {
    for (int layer = 31; layer >= 0; --layer) {
        if (state & ((layer_state_t)1u << layer)) {
            return (uint8_t)layer;
        }
    }
    return 0;
}
matrix_row_t matrix_get_row(uint8_t row) {
    assert(row < MATRIX_ROWS);
    return matrix_rows[row];
}
led_t host_keyboard_led_state(void) { return (led_t){.raw = (uint8_t)(caps_led ? 2 : 0)}; }

// RGB matrix sinks.
void rgb_matrix_set_color_all(uint8_t red, uint8_t green, uint8_t blue) {
    (void)red; (void)green; (void)blue;
    ++color_all_calls;
}
void rgb_matrix_update_pwm_buffers(void) { ++pwm_calls; }
void rgb_matrix_set_suspend_state(bool suspend) { rgb_suspend_state = suspend; }
bool rgb_matrix_get_suspend_state(void) { return rgb_suspend_state; }
bool rgb_matrix_is_enabled(void) { return rgb_enabled; }
uint8_t rgb_matrix_get_val(void) { return 255; }

// Lighting driver sinks (sled1734x.c is SPI hardware code, not compiled).
void snowfox_lighting_idle(void) { ++lighting_idle_calls; }
void snowfox_lighting_suspend(void) { ++lighting_suspend_calls; }
uint32_t snowfox_lighting_load(void) { return lighting_load; }
// This suite stubs the SPI driver; keep its indicator flush expectations
// identical to the unconditional pre-cache requests.
bool snowfox_lighting_flush_pending(void) { return true; }
void snowfox_lighting_set_base_level(uint8_t level) { (void)level; }
void snowfox_lighting_set_cue_scale(uint8_t scale) { (void)scale; }
void snowfox_lighting_set_indicator(snowfox_indicator_t slot, uint8_t index, uint8_t red, uint8_t green, uint8_t blue) {
    if (!indicator_slot_allowed((unsigned)slot) || !indicator_index_allowed(index)) {
        ++invalid_indicator_writes;
        return;
    }
    slots[slot].index = index;
    slots[slot].red = red;
    slots[slot].green = green;
    slots[slot].blue = blue;
    ++slots[slot].writes;
}
void snowfox_lighting_set_indicator_background(snowfox_indicator_t slot, uint8_t level) {
    if (!indicator_slot_allowed((unsigned)slot)) {
        ++invalid_indicator_writes;
        return;
    }
    slots[slot].background = level;
}
void snowfox_lighting_set_tint(uint8_t red, uint8_t green, uint8_t blue, uint8_t opacity) {
    tint_red = red;
    tint_green = green;
    tint_blue = blue;
    tint_opacity = opacity;
    ++tint_writes;
}
bool snowfox_lighting_set_usb_sweep(bool wired, uint16_t elapsed) {
    ++sweep_writes;
    return wired && elapsed < 1980; // real driver constant SWEEP_END_MS
}

// Radio perimeter: light state and active slot are injected; write calls are forbidden.
snowfox_radio_light_t snowfox_radio_light(bool show_selected) {
    (void)show_selected;
    return radio_signal;
}
bool snowfox_radio_light_automatic(void) { return false; }
uint8_t snowfox_radio_slot(void) {
    assert(radio_active_slot >= 1 && radio_active_slot <= 3);
    return radio_active_slot;
}
bool snowfox_radio_switching_host(void) { return radio_switching_host; }
bool snowfox_radio_usb_suspended(void) { return radio_usb_suspended; }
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

static void palSetLineModeImpl(ioline_t line, uint32_t mode) { (void)line; (void)mode; }
void palSetLineMode(ioline_t line, uint32_t mode) {
    palSetLineModeImpl(line, mode);
    ++adc_batches; // read_battery is the only caller in the compiled sources
}

// ---------------------------------------------------------------------------
// Board sources under test
// ---------------------------------------------------------------------------

// The real QMK lightness table the board build links.
#define USE_CIE1931_CURVE
#include "../../quantum/led_tables.c"
#include "../../keyboards/kemove/snowfox/v1_5/battery.c"
#include "../../keyboards/kemove/snowfox/v1_5/indicators.c"

_Static_assert(BATTERY_SAMPLES == 8, "ADC batch script assumes one discarded warm-up plus eight samples");

// ---------------------------------------------------------------------------
// Scripted ADC at the LPC_ADC register perimeter
// ---------------------------------------------------------------------------

typedef enum {
    ADC_CONV_VALID,
    ADC_CONV_OVERRUN,
    ADC_CONV_FAIL, // poll budget expires without DONE (timeout)
} adc_conv_kind_t;

typedef struct {
    adc_conv_kind_t kind;
    uint16_t raw;
} adc_conversion_t;

enum { FAKE_BATCH_CONVERSIONS = 9 }; // one discarded read_adc plus BATTERY_SAMPLES

enum adc_fake_phase {
    ADC_PHASE_BATCH_START, // caller writes INTEN=0 before the first conversion
    ADC_PHASE_CLEAR,       // caller reads DR once to clear the prior attempt
    ADC_PHASE_START,       // caller writes CR to start the conversion
    ADC_PHASE_POLL,        // caller polls DR for DONE / OVERRUN
    ADC_PHASE_STOP,        // caller writes CR=0 to stop the conversion
};

static adc_conversion_t adc_default_conversion = {.kind = ADC_CONV_VALID, .raw = RAW_TWO_BAR};
static adc_conversion_t adc_scripted_batch[FAKE_BATCH_CONVERSIONS];
static bool adc_batch_script_armed;
static bool adc_batch_using_script;
static bool adc_batch_was_scripted;
static uint8_t adc_conversion_index;
static uint32_t adc_scripted_batches_completed;
static enum adc_fake_phase adc_phase = ADC_PHASE_BATCH_START;
static uint16_t adc_poll_count;

snowfox_fake_adc_regs_t *snowfox_fake_adc_access(void) {
    switch (adc_phase) {
        case ADC_PHASE_BATCH_START:
            adc_batch_using_script = adc_batch_script_armed;
            adc_batch_was_scripted = adc_batch_using_script;
            adc_batch_script_armed = false;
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
        case ADC_PHASE_POLL: {
            const adc_conversion_t *conversion = adc_batch_using_script
                ? &adc_scripted_batch[adc_conversion_index]
                : &adc_default_conversion;
            if (conversion->kind == ADC_CONV_FAIL) {
                snowfox_fake_adc_regs.DR[FAKE_BATTERY_ADC_CHANNEL] = 0; // no DONE
                if (++adc_poll_count == ADC_POLLS) {
                    adc_phase = ADC_PHASE_STOP;
                }
            } else {
                uint32_t result = ((uint32_t)conversion->raw << 6) | (1u << 31);
                if (conversion->kind == ADC_CONV_OVERRUN) {
                    result |= (1u << 30);
                }
                snowfox_fake_adc_regs.DR[FAKE_BATTERY_ADC_CHANNEL] = result;
                adc_phase = ADC_PHASE_STOP;
            }
            break;
        }
        case ADC_PHASE_STOP:
            if (++adc_conversion_index == FAKE_BATCH_CONVERSIONS) {
                if (adc_batch_was_scripted) {
                    ++adc_scripted_batches_completed;
                }
                adc_batch_using_script = false;
                adc_batch_was_scripted = false;
                adc_conversion_index = 0;
                adc_phase = ADC_PHASE_BATCH_START;
            } else {
                adc_phase = ADC_PHASE_CLEAR;
            }
            break;
    }
    return &snowfox_fake_adc_regs;
}

static adc_conversion_t conv_valid(uint16_t raw) { return (adc_conversion_t){ADC_CONV_VALID, raw}; }
static adc_conversion_t conv_overrun(uint16_t raw) { return (adc_conversion_t){ADC_CONV_OVERRUN, raw}; }
static adc_conversion_t conv_fail(void) { return (adc_conversion_t){ADC_CONV_FAIL, 0}; }

static void arm_adc_batch(const adc_conversion_t samples[BATTERY_SAMPLES]) {
    assert(!adc_batch_script_armed);
    assert(adc_phase == ADC_PHASE_BATCH_START);
    adc_scripted_batch[0] = conv_valid(RAW_HEALTHY); // discarded warm-up conversion
    for (uint8_t i = 0; i < BATTERY_SAMPLES; ++i) {
        adc_scripted_batch[i + 1] = samples[i];
    }
    adc_batch_script_armed = true;
}

static void program_default_adc(void) {
    adc_default_conversion.kind = adc_fail ? ADC_CONV_FAIL : ADC_CONV_VALID;
    adc_default_conversion.raw = adc_raw;
}

// ---------------------------------------------------------------------------
// Scenario helpers
// ---------------------------------------------------------------------------

static const slot_sink_t *low_battery(void) { return &slots[SNOWFOX_INDICATOR_LOW_BATTERY]; }
// The 220 ms base return after a completed pulse (C4) owns physical 1 with no
// red and a rising background; it is not the advisory being lit.
static bool low_battery_returning(void) { return low_battery_cue.phase == LOW_BATTERY_RETURNING; }
static bool warning_lit(void) { return low_battery()->index != NO_LED && !low_battery_returning(); }
static bool warning_returning(void) {
    return low_battery_returning() && low_battery()->index == EXPECTED_LED_PHYSICAL_1 && !low_battery()->red &&
           !low_battery()->green && !low_battery()->blue;
}

static void check_board_map(void) {
    bool seen[RGB_MATRIX_LED_COUNT] = {false};
    uint8_t lit = 0;
    for (uint8_t row = 0; row < MATRIX_ROWS; ++row) {
        for (uint8_t col = 0; col < MATRIX_COLS; ++col) {
            const uint8_t led = g_led_config.matrix_co[row][col];
            if (led == NO_LED) {
                continue;
            }
            assert(led < RGB_MATRIX_LED_COUNT); // rejects 61 and 67
            assert(!seen[led]);                 // unique
            seen[led] = true;
            ++lit;
        }
    }
    assert(lit == SNOWFOX_BOARD_LED_COUNT);
    for (uint8_t led = 0; led < RGB_MATRIX_LED_COUNT; ++led) {
        assert(seen[led]); // all 0..60 present
    }
    static const uint8_t holes[][2] = {
        {3, 1}, {4, 1}, {4, 6}, {4, 8}, {5, 5},
        {6, 5}, {6, 6}, {6, 8}, {7, 5}, {7, 6}, {7, 8},
    };
    for (uint8_t i = 0; i < (uint8_t)(sizeof(holes) / sizeof(holes[0])); ++i) {
        assert(g_led_config.matrix_co[holes[i][0]][holes[i][1]] == NO_LED);
    }
    assert(g_led_config.matrix_co[0][1] == EXPECTED_LED_PHYSICAL_1); // physical 1
    assert(g_led_config.matrix_co[0][1] + 9 == EXPECTED_LED_PHYSICAL_0); // physical 1..0 digits
    assert(g_led_config.matrix_co[2][0] == EXPECTED_LED_CAPS);
    assert(g_led_config.matrix_co[1][2] == EXPECTED_LED_PROFILE_WINDOWS);
    assert(g_led_config.matrix_co[1][1] == EXPECTED_LED_PROFILE_MAC);
    assert(g_led_config.matrix_co[3][2] == EXPECTED_LED_Z);
    assert(g_led_config.matrix_co[3][3] == EXPECTED_LED_X);
    assert(g_led_config.matrix_co[3][4] == EXPECTED_LED_C);
    assert(g_led_config.matrix_co[6][7] == EXPECTED_LED_F_ROW);
    assert(g_led_config.matrix_co[7][2] == EXPECTED_LED_ROW7_COL2);
}

static void check_sink_validation(void) {
    assert(indicator_slot_allowed(0));
    assert(indicator_slot_allowed(SNOWFOX_INDICATOR_COUNT - 1));
    assert(!indicator_slot_allowed(SNOWFOX_INDICATOR_COUNT));
    assert(indicator_index_allowed(0));
    assert(indicator_index_allowed(RGB_MATRIX_LED_COUNT - 1)); // 60
    assert(indicator_index_allowed(NO_LED));                   // legitimate clear
    assert(!indicator_index_allowed(RGB_MATRIX_LED_COUNT));    // 61
    assert(!indicator_index_allowed(67));
    assert(!indicator_index_allowed(254)); // only NO_LED is the clear sentinel

    const slot_sink_t before = slots[SNOWFOX_INDICATOR_LOW_BATTERY];
    assert(invalid_indicator_writes == 0);
    // Synthetic probe: the recording sink must reject invalid targets without
    // overwriting or counting a write.
    snowfox_lighting_set_indicator(SNOWFOX_INDICATOR_LOW_BATTERY, 61, 9, 8, 7);
    snowfox_lighting_set_indicator(SNOWFOX_INDICATOR_LOW_BATTERY, 67, 9, 8, 7);
    snowfox_lighting_set_indicator((snowfox_indicator_t)SNOWFOX_INDICATOR_COUNT, 1, 9, 8, 7);
    snowfox_lighting_set_indicator_background((snowfox_indicator_t)SNOWFOX_INDICATOR_COUNT, 9);
    assert(invalid_indicator_writes == 4);
    const slot_sink_t *after = &slots[SNOWFOX_INDICATOR_LOW_BATTERY];
    assert(after->index == before.index && after->red == before.red &&
           after->green == before.green && after->blue == before.blue &&
           after->background == before.background && after->writes == before.writes);
    invalid_indicator_writes = 0; // reset the synthetic probe count
}

// The warning pixel is physical `1`, soft red only, at every tick of the run.
static void check_invariants(void) {
    if (warning_lit()) {
        assert(low_battery()->index == EXPECTED_LED_PHYSICAL_1);
        assert(low_battery()->green == 0 && low_battery()->blue == 0);
        assert(low_battery()->red <= 127); // half of the eased full-red peak
    }
    assert(adc_phase == ADC_PHASE_BATCH_START);
}

static void tick(void) {
    ++now_ms;
    if (usb_traffic) {
        snowfox_fake_usb_regs.INFO = now_ms; // frame number advances every ms
    }
    program_default_adc();
    snowfox_battery_task(); // housekeeping order per v1_5.c
    assert(adc_phase == ADC_PHASE_BATCH_START);
    snowfox_lighting_task();
    check_invariants();
}

static void poke(void) { last_activity_ms = now_ms; }

static void advance_to_impl(uint32_t target, bool keep_active, bool expect_dark) {
    while (now_ms < target) {
        if (keep_active && now_ms % 4000 == 0) poke();
        tick();
        if (expect_dark) assert(!warning_lit());
    }
}
static void advance_to(uint32_t target) { advance_to_impl(target, false, false); }
static void advance_dark_to(uint32_t target) { advance_to_impl(target, true, true); }
static void advance_quiet_to(uint32_t target) { advance_to_impl(target, false, true); }

static uint32_t advance_until_lit(uint32_t limit) {
    while (now_ms < limit) {
        if (now_ms % 4000 == 0) poke();
        tick();
        if (warning_lit()) return now_ms;
    }
    return 0;
}

// Relative-time helpers used by the added fixture scenarios.
static void advance_ms(uint32_t ms) {
    const uint32_t target = now_ms + ms;
    while (now_ms != target) tick();
}

static void advance_dark_active_ms(uint32_t ms) {
    const uint32_t target = now_ms + ms;
    uint32_t since_poke = 0;
    poke();
    while (now_ms != target) {
        if (since_poke >= 4000) {
            poke();
            since_poke = 0;
        }
        tick();
        ++since_poke;
        assert(!warning_lit());
    }
}

static void advance_dark_active_to(uint32_t target) {
    uint32_t since_poke = 0;
    poke();
    while (now_ms != target) {
        assert(now_ms < target);
        if (since_poke >= 4000) {
            poke();
            since_poke = 0;
        }
        tick();
        ++since_poke;
        assert(!warning_lit());
    }
}

static uint32_t fresh_unplugged_cycle(void) {
    assert(adc_phase == ADC_PHASE_BATCH_START && !adc_batch_script_armed);
    usb_traffic = false;
    rgb_enabled = true;
    lighting_load = 0;
    const uint32_t batches = adc_batches;
    usb_connected = true;
    tick();
    usb_connected = false;
    tick();
    assert(adc_batches == batches); // transitions reset sampling before any batch
    return now_ms;
}

static uint32_t fresh_wired_cycle(void) {
    const uint32_t batches = adc_batches;
    fresh_unplugged_cycle();
    usb_connected = true;
    tick();
    assert(adc_batches == batches);
    return now_ms;
}

// Read the cached gauge estimate through the real hold API without advancing time.
static uint8_t probe_cached_level(void) {
    snowfox_battery_hold(true, false);
    snowfox_battery_task();
    const uint8_t level = snowfox_battery_level();
    snowfox_battery_hold(false, false);
    return level;
}

// Qualify the one-bar warning from a fresh unplugged cycle and return the tick
// at which it starts (0 -> lit physical 1).
static uint32_t start_qualified_one_bar_warning(void) {
    const uint32_t t0 = fresh_unplugged_cycle();
    adc_raw = RAW_ONE_BAR;
    adc_fail = false;
    lighting_load = 0;
    const uint32_t batches = adc_batches;
    advance_dark_active_ms(17499);
    assert(now_ms == t0 + 17499);
    assert(adc_batches == batches + 7); // warm-up + 3 samples, refresh warm-up + 2 samples
    poke();
    advance_ms(1);
    assert(now_ms == t0 + 17500);
    assert(adc_batches == batches + 8); // third sample completes the second low median
    assert(warning_lit());
    assert(low_battery()->index == EXPECTED_LED_PHYSICAL_1);
    return now_ms;
}

static void finish_one_bar_pulse(void) {
    assert(warning_lit());
    advance_ms(LOW_PULSE_TOTAL_MS);
    assert(!warning_lit());
    // C4: a completed pulse hands physical 1 back over 220 ms unless a
    // priority cue already took it.
    assert(low_battery()->index == NO_LED || warning_returning());
    advance_ms(220);
    assert(low_battery()->index == NO_LED);
    assert(low_battery()->red == 0 && low_battery()->green == 0 && low_battery()->blue == 0);
}

// ---------------------------------------------------------------------------
// Added ADC acceptance, averaging, compensation and failure scenarios
// ---------------------------------------------------------------------------

static void scenario_adc_acceptance(void) {
    // Mixed batches with k = 1..7 valid conversions must be rejected as a
    // whole. Actual path: read_adc returns false for failed conversions, so
    // reading.count < BATTERY_SAMPLES and the batch is not appended.
    for (uint8_t k = 1; k <= 7; ++k) {
        fresh_unplugged_cycle();
        adc_raw = RAW_HEALTHY;
        adc_fail = false;
        const uint32_t base = adc_batches;
        advance_ms(1000);
        assert(adc_batches == base + 1); // warm-up batch discarded
        assert(probe_cached_level() == 0);
        advance_ms(250);
        assert(adc_batches == base + 2); // sample 1 accepted
        advance_ms(250);
        assert(adc_batches == base + 3); // sample 2 accepted
        assert(probe_cached_level() == 0); // median needs three batches

        adc_conversion_t samples[BATTERY_SAMPLES];
        for (uint8_t i = 0; i < BATTERY_SAMPLES; ++i) {
            samples[i] = i < k ? conv_valid(RAW_HEALTHY) : conv_fail();
        }
        arm_adc_batch(samples);
        const uint32_t scripted = adc_scripted_batches_completed;
        advance_ms(250);
        assert(adc_batches == base + 4);
        assert(adc_scripted_batches_completed == scripted + 1);
        assert(probe_cached_level() == 0); // mixed batch rejected

        advance_ms(250); // sampling continued; third accepted sample completes median
        assert(adc_batches == base + 5);
        assert(probe_cached_level() == 6); // 600 raw -> six bars
    }

    // Overrun on one otherwise valid conversion: read_adc reports failure.
    {
        fresh_unplugged_cycle();
        adc_raw = RAW_HEALTHY;
        adc_fail = false;
        const uint32_t base = adc_batches;
        advance_ms(1000);
        advance_ms(250);
        advance_ms(250);
        adc_conversion_t samples[BATTERY_SAMPLES];
        for (uint8_t i = 0; i < BATTERY_SAMPLES; ++i) {
            samples[i] = conv_valid(RAW_HEALTHY);
        }
        samples[3] = conv_overrun(RAW_HEALTHY);
        arm_adc_batch(samples);
        const uint32_t scripted = adc_scripted_batches_completed;
        advance_ms(250);
        assert(adc_batches == base + 4);
        assert(adc_scripted_batches_completed == scripted + 1);
        assert(probe_cached_level() == 0); // rejected
        advance_ms(250);
        assert(adc_batches == base + 5);
        assert(probe_cached_level() == 6);
    }

    // A valid conversion of zero is still a valid sample, but minimum > 0
    // rejects all-zero and one-zero batches as untrustworthy.
    {
        fresh_unplugged_cycle();
        adc_raw = RAW_HEALTHY;
        adc_fail = false;
        const uint32_t base = adc_batches;
        advance_ms(1000);
        advance_ms(250);
        advance_ms(250);
        adc_conversion_t zero_batch[BATTERY_SAMPLES];
        adc_conversion_t one_zero_batch[BATTERY_SAMPLES];
        for (uint8_t i = 0; i < BATTERY_SAMPLES; ++i) {
            zero_batch[i] = conv_valid(0);
            one_zero_batch[i] = conv_valid(RAW_HEALTHY);
        }
        one_zero_batch[0] = conv_valid(0);
        arm_adc_batch(zero_batch);
        advance_ms(250);
        assert(adc_batches == base + 4);
        assert(probe_cached_level() == 0); // all-zero rejected
        arm_adc_batch(one_zero_batch);
        advance_ms(250);
        assert(adc_batches == base + 5);
        assert(probe_cached_level() == 0); // single zero rejected
        advance_ms(250);
        assert(adc_batches == base + 6);
        assert(probe_cached_level() == 6);
    }

    // Full-scale 1023 is rejected because maximum < 1023 is required.
    {
        fresh_unplugged_cycle();
        adc_raw = RAW_HEALTHY;
        adc_fail = false;
        const uint32_t base = adc_batches;
        advance_ms(1000);
        advance_ms(250);
        advance_ms(250);
        adc_conversion_t full_batch[BATTERY_SAMPLES];
        adc_conversion_t one_full_batch[BATTERY_SAMPLES];
        for (uint8_t i = 0; i < BATTERY_SAMPLES; ++i) {
            full_batch[i] = conv_valid(1023);
            one_full_batch[i] = conv_valid(RAW_HEALTHY);
        }
        one_full_batch[7] = conv_valid(1023);
        arm_adc_batch(full_batch);
        advance_ms(250);
        assert(adc_batches == base + 4);
        assert(probe_cached_level() == 0);
        arm_adc_batch(one_full_batch);
        advance_ms(250);
        assert(adc_batches == base + 5);
        assert(probe_cached_level() == 0);
        advance_ms(250);
        assert(adc_batches == base + 6);
        assert(probe_cached_level() == 6);
    }

    // Changing readings within a batch are averaged with real rounding:
    // four 555 + four 556 sum to 4444; (4444 + 8/2) / 8 = 556 (not truncated
    // to 555). Raw 556 is the first two-bar count on the unplugged scale.
    {
        fresh_unplugged_cycle();
        adc_raw = RAW_HEALTHY;
        adc_fail = false;
        const uint32_t base = adc_batches;
        advance_ms(1000); // warm-up discarded
        const adc_conversion_t changing_556[BATTERY_SAMPLES] = {
            conv_valid(555), conv_valid(555), conv_valid(555), conv_valid(555),
            conv_valid(556), conv_valid(556), conv_valid(556), conv_valid(556),
        };
        for (uint8_t batch = 0; batch < 3; ++batch) {
            arm_adc_batch(changing_556);
            advance_ms(250);
            assert(adc_batches == base + 2 + batch);
            if (batch < 2) assert(probe_cached_level() == 0);
        }
        assert(probe_cached_level() == 2); // rounded average 556 -> two bars
    }

    // Median of three batch averages, not their mean:
    //   A: sum 4400 -> 550 (one bar)
    //   B: sum 4444 -> 556 (two bars, rounded half up)
    //   C: sum 4800 -> 600 (six bars)
    // median(550, 556, 600) = 556 -> two bars; mean 568 -> three bars.
    {
        fresh_unplugged_cycle();
        adc_raw = RAW_HEALTHY;
        adc_fail = false;
        const uint32_t base = adc_batches;
        advance_ms(1000);
        const adc_conversion_t batch_a[BATTERY_SAMPLES] = {
            conv_valid(548), conv_valid(549), conv_valid(550), conv_valid(550),
            conv_valid(550), conv_valid(550), conv_valid(551), conv_valid(552),
        };
        const adc_conversion_t batch_b[BATTERY_SAMPLES] = {
            conv_valid(555), conv_valid(555), conv_valid(555), conv_valid(555),
            conv_valid(556), conv_valid(556), conv_valid(556), conv_valid(556),
        };
        const adc_conversion_t batch_c[BATTERY_SAMPLES] = {
            conv_valid(599), conv_valid(600), conv_valid(600), conv_valid(600),
            conv_valid(600), conv_valid(600), conv_valid(600), conv_valid(601),
        };
        arm_adc_batch(batch_a);
        advance_ms(250);
        assert(adc_batches == base + 2);
        arm_adc_batch(batch_b);
        advance_ms(250);
        assert(adc_batches == base + 3);
        arm_adc_batch(batch_c);
        advance_ms(250);
        assert(adc_batches == base + 4);
        assert(probe_cached_level() == 2);
    }
}

static void scenario_adc_total_failure(void) {
    fresh_unplugged_cycle();
    adc_raw = RAW_HEALTHY;
    adc_fail = false;
    const uint32_t base = adc_batches;
    advance_ms(1000); // warm-up discarded, sampling starts
    assert(adc_batches == base + 1);

    // Six consecutive invalid batches of different kinds hit
    // BATTERY_MAX_BATCHES: mixed partial, overrun, valid zero, full-scale and
    // total timeout failure all count as failed attempts.
    for (uint8_t batch = 0; batch < 6; ++batch) {
        adc_conversion_t samples[BATTERY_SAMPLES];
        for (uint8_t i = 0; i < BATTERY_SAMPLES; ++i) {
            samples[i] = conv_valid(RAW_HEALTHY);
        }
        switch (batch) {
            case 0:
                samples[7] = conv_fail(); // 7 valid + 1 timeout
                break;
            case 1:
                samples[0] = conv_overrun(RAW_HEALTHY);
                break;
            case 2:
                for (uint8_t i = 0; i < BATTERY_SAMPLES; ++i) samples[i] = conv_valid(0);
                break;
            case 3:
                for (uint8_t i = 0; i < BATTERY_SAMPLES; ++i) samples[i] = conv_valid(1023);
                break;
            case 4:
                for (uint8_t i = 0; i < BATTERY_SAMPLES; ++i) samples[i] = conv_fail();
                break;
            default:
                for (uint8_t i = 1; i < BATTERY_SAMPLES; ++i) samples[i] = conv_fail();
                break;
        }
        arm_adc_batch(samples);
        advance_ms(250);
        assert(adc_batches == base + 2 + batch);
        assert(probe_cached_level() == 0);
    }

    // Total failure transitions to REFRESH_WAIT: no sample batch 250 ms later;
    // the next batch after 15 s is a discarded warm-up, then three fresh valid
    // samples rebuild the estimate.
    advance_ms(250);
    assert(adc_batches == base + 7);
    assert(probe_cached_level() == 0);
    advance_ms(15000 - 250);
    assert(adc_batches == base + 8); // refresh warm-up discarded
    assert(probe_cached_level() == 0);
    advance_ms(250);
    assert(adc_batches == base + 9);
    assert(probe_cached_level() == 0);
    advance_ms(250);
    assert(adc_batches == base + 10);
    assert(probe_cached_level() == 0);
    advance_ms(250);
    assert(adc_batches == base + 11);
    assert(probe_cached_level() == 6);
}

static void scenario_lighting_load_compensation(void) {
    // Real formula: correction = (min(load, REF) * 20 + REF/2) / REF with
    // REF = 61 * (255 + 36) * 41 = 727791.
    // Full reference load -> correction 20; raw 560 + 20 = 580 -> four bars
    // (574..582), instead of two bars at raw 560 with no compensation.
    {
        fresh_unplugged_cycle();
        adc_raw = RAW_TWO_BAR;
        adc_fail = false;
        lighting_load = RGB_REFERENCE_LOAD;
        const uint32_t base = adc_batches;
        advance_ms(1000);
        for (uint8_t i = 0; i < 3; ++i) advance_ms(250);
        assert(adc_batches == base + 4);
        assert(probe_cached_level() == 4);
    }

    // Half the reference load -> correction (363895*20 + 363895) / 727791
    // = 10; 560 + 10 = 570 -> three bars (565..573).
    {
        fresh_unplugged_cycle();
        adc_raw = RAW_TWO_BAR;
        adc_fail = false;
        lighting_load = RGB_REFERENCE_LOAD / 2; // 363895
        const uint32_t base = adc_batches;
        advance_ms(1000);
        for (uint8_t i = 0; i < 3; ++i) advance_ms(250);
        assert(adc_batches == base + 4);
        assert(probe_cached_level() == 3);
    }

    // Load above the reference is capped at the 20-count reference drop.
    {
        fresh_unplugged_cycle();
        adc_raw = RAW_TWO_BAR;
        adc_fail = false;
        lighting_load = RGB_REFERENCE_LOAD * 4u;
        const uint32_t base = adc_batches;
        advance_ms(1000);
        for (uint8_t i = 0; i < 3; ++i) advance_ms(250);
        assert(adc_batches == base + 4);
        assert(probe_cached_level() == 4);
    }

    // Compensation is applied to each batch before the median of three:
    // batch 1 load 0 -> 560; batch 2 full load -> 580; batch 3 load 0 -> 560.
    // median(560, 580, 560) = 560 -> two bars.
    {
        fresh_unplugged_cycle();
        adc_raw = RAW_TWO_BAR;
        adc_fail = false;
        lighting_load = 0;
        const uint32_t base = adc_batches;
        advance_ms(1000); // warm-up discarded
        lighting_load = 0;
        advance_ms(250);
        assert(adc_batches == base + 2);
        lighting_load = RGB_REFERENCE_LOAD;
        advance_ms(250);
        assert(adc_batches == base + 3);
        lighting_load = 0;
        advance_ms(250);
        assert(adc_batches == base + 4);
        assert(probe_cached_level() == 2);
    }

    // Wired readings never receive RGB sag compensation. Wired scale
    // 578..649 over nine steps maps raw 600 to three bars; adding 20 counts
    // would instead produce six bars.
    {
        fresh_wired_cycle();
        adc_raw = RAW_HEALTHY;
        adc_fail = false;
        lighting_load = RGB_REFERENCE_LOAD;
        const uint32_t base = adc_batches;
        advance_ms(1000);
        for (uint8_t i = 0; i < 3; ++i) advance_ms(250);
        assert(adc_batches == base + 4);
        assert(probe_cached_level() == 3);
        lighting_load = 0;
    }
}

// ---------------------------------------------------------------------------
// Added destination, release, host-switch, profile and idle scenarios
// ---------------------------------------------------------------------------

static void scenario_profile_markers_and_locks(void) {
    fresh_unplugged_cycle();
    adc_raw = RAW_HEALTHY;
    adc_fail = false;
    lighting_load = 0;

    // Windows profile marker (Fn held, Windows default layer): W key = LED 16.
    default_layer_state = (layer_state_t)1u << SNOWFOX_WINDOWS;
    fn_held = true;
    snowfox_lighting_show_status(); // as pressing Q or W does, without the 250 ms wait
    tick();
    assert(slots[SNOWFOX_INDICATOR_PROFILE_WINDOWS].index == EXPECTED_LED_PROFILE_WINDOWS);
    assert(slots[SNOWFOX_INDICATOR_PROFILE_WINDOWS].red == 0);
    assert(slots[SNOWFOX_INDICATOR_PROFILE_WINDOWS].green == 255);
    assert(slots[SNOWFOX_INDICATOR_PROFILE_WINDOWS].blue == 164);
    assert(slots[SNOWFOX_INDICATOR_PROFILE_MAC].index == NO_LED);
    fn_held = false;
    tick();
    advance_ms(539);
    assert(slots[SNOWFOX_INDICATOR_PROFILE_WINDOWS].index == EXPECTED_LED_PROFILE_WINDOWS);
    advance_ms(1);
    assert(slots[SNOWFOX_INDICATOR_PROFILE_WINDOWS].index == NO_LED);
    assert(slots[SNOWFOX_INDICATOR_PROFILE_WINDOWS].red == 0 &&
           slots[SNOWFOX_INDICATOR_PROFILE_WINDOWS].green == 0 &&
           slots[SNOWFOX_INDICATOR_PROFILE_WINDOWS].blue == 0);

    // Mac profile marker: Q key = LED 15.
    default_layer_state = (layer_state_t)1u << SNOWFOX_MAC;
    fn_held = true;
    snowfox_lighting_show_status();
    tick();
    assert(slots[SNOWFOX_INDICATOR_PROFILE_MAC].index == EXPECTED_LED_PROFILE_MAC);
    assert(slots[SNOWFOX_INDICATOR_PROFILE_MAC].red == 156);
    assert(slots[SNOWFOX_INDICATOR_PROFILE_MAC].green == 0);
    assert(slots[SNOWFOX_INDICATOR_PROFILE_MAC].blue == 255);
    assert(slots[SNOWFOX_INDICATOR_PROFILE_WINDOWS].index == NO_LED);
    fn_held = false;
    tick();
    advance_ms(539);
    assert(slots[SNOWFOX_INDICATOR_PROFILE_MAC].index == EXPECTED_LED_PROFILE_MAC);
    advance_ms(1);
    assert(slots[SNOWFOX_INDICATOR_PROFILE_MAC].index == NO_LED);
    assert(slots[SNOWFOX_INDICATOR_PROFILE_MAC].red == 0 &&
           slots[SNOWFOX_INDICATOR_PROFILE_MAC].green == 0 &&
           slots[SNOWFOX_INDICATOR_PROFILE_MAC].blue == 0);
    default_layer_state = (layer_state_t)1u << SNOWFOX_WINDOWS;

    // Caps Lock destination: Caps key = LED 28, eases in over 320 ms.
    caps_led = true;
    tick();
    advance_ms(400);
    assert(slots[SNOWFOX_INDICATOR_CAPS].index == EXPECTED_LED_CAPS);
    assert(slots[SNOWFOX_INDICATOR_CAPS].red == 255);
    assert(slots[SNOWFOX_INDICATOR_CAPS].green == 0 && slots[SNOWFOX_INDICATOR_CAPS].blue == 0);
    caps_led = false;
    tick();
    advance_ms(539);
    assert(slots[SNOWFOX_INDICATOR_CAPS].index == EXPECTED_LED_CAPS);
    // Lock cues clear on the first 16 ms frame at/after the 540 ms fade.
    advance_ms(16);
    assert(slots[SNOWFOX_INDICATOR_CAPS].index == NO_LED);
    assert(slots[SNOWFOX_INDICATOR_CAPS].red == 0 &&
           slots[SNOWFOX_INDICATOR_CAPS].green == 0 &&
           slots[SNOWFOX_INDICATOR_CAPS].blue == 0);

    // F-row lock destination: right Fn = LED 60, amber pulse; release clears.
    frow_held = true;
    tick();
    advance_ms(400);
    assert(slots[SNOWFOX_INDICATOR_F_ROW].index == EXPECTED_LED_F_ROW);
    assert(slots[SNOWFOX_INDICATOR_F_ROW].red > 0);
    assert(slots[SNOWFOX_INDICATOR_F_ROW].green > 0);
    assert(slots[SNOWFOX_INDICATOR_F_ROW].blue == 0);
    frow_held = false;
    tick();
    advance_ms(539);
    assert(slots[SNOWFOX_INDICATOR_F_ROW].index == EXPECTED_LED_F_ROW);
    advance_ms(16);
    assert(slots[SNOWFOX_INDICATOR_F_ROW].index == NO_LED);
    assert(slots[SNOWFOX_INDICATOR_F_ROW].red == 0 &&
           slots[SNOWFOX_INDICATOR_F_ROW].green == 0 &&
           slots[SNOWFOX_INDICATOR_F_ROW].blue == 0);
}

static void scenario_radio_destinations(void) {
    fresh_unplugged_cycle();
    adc_raw = RAW_HEALTHY;
    adc_fail = false;
    lighting_load = 0;
    const uint8_t expected[3] = {EXPECTED_LED_Z, EXPECTED_LED_X, EXPECTED_LED_C};
    for (uint8_t slot = 1; slot <= 3; ++slot) {
        radio_active_slot = slot;
        radio_signal = RADIO_LIGHT_CONNECTED;
        tick();
        assert(slots[SNOWFOX_INDICATOR_RADIO].index == expected[slot - 1]);
        assert(slots[SNOWFOX_INDICATOR_RADIO].red == 0);
        assert(slots[SNOWFOX_INDICATOR_RADIO].green == 255);
        assert(slots[SNOWFOX_INDICATOR_RADIO].blue == 51);
        radio_signal = RADIO_LIGHT_OFF;
        tick();
        assert(slots[SNOWFOX_INDICATOR_RADIO].index == expected[slot - 1]);
        advance_ms(539);
        assert(slots[SNOWFOX_INDICATOR_RADIO].index == expected[slot - 1]);
        advance_ms(1);
        assert(slots[SNOWFOX_INDICATOR_RADIO].index == NO_LED);
        assert(slots[SNOWFOX_INDICATOR_RADIO].red == 0 &&
               slots[SNOWFOX_INDICATOR_RADIO].green == 0 &&
               slots[SNOWFOX_INDICATOR_RADIO].blue == 0);
    }
    radio_signal = RADIO_LIGHT_OFF;
    radio_active_slot = 1;
}

static void scenario_host_switch_and_profile_feedback(void) {
    const uint32_t start = start_qualified_one_bar_warning();
    finish_one_bar_pulse();
    uint32_t due = start + LOW_REPEAT_MS;

    // Deliberate host switch: radio reports USB suspended, but the switch
    // keeps the base effect awake and defers the warning across its due time.
    advance_dark_active_to(due - 500);
    assert(now_ms == due - 500);
    const uint32_t suspends_before = lighting_suspend_calls;
    radio_signal = RADIO_LIGHT_OFF;
    radio_usb_suspended = true;
    radio_switching_host = true;
    poke();
    tick();
    assert(now_ms == due - 499);
    assert(!warning_lit());
    assert(!rgb_suspend_state);
    assert(lighting_suspend_calls == suspends_before);

    uint32_t since_poke = 0;
    poke();
    const uint32_t switch_end = due + 500;
    while (now_ms != switch_end) {
        if (since_poke >= 4000) {
            poke();
            since_poke = 0;
        }
        tick();
        ++since_poke;
        assert(!warning_lit());
        assert(!rgb_suspend_state);
        assert(lighting_suspend_calls == suspends_before);
    }
    assert(now_ms == due + 500);

    // Switch completes: radio-side USB suspend now defers the warning.
    radio_switching_host = false;
    poke();
    tick();
    assert(now_ms == due + 501);
    assert(!rgb_suspend_state); // fading out
    advance_dark_active_ms(300);
    assert(rgb_suspend_state);
    assert(lighting_suspend_calls == suspends_before + 1);
    assert(!warning_lit());
    advance_dark_active_ms(1000);
    assert(rgb_suspend_state);
    assert(lighting_suspend_calls == suspends_before + 1);
    assert(!warning_lit());

    // Release radio USB suspend: warning restores on physical 1.
    radio_usb_suspended = false;
    poke();
    tick();
    assert(!rgb_suspend_state);
    assert(lighting_suspend_calls == suspends_before + 1);
    assert(warning_lit());
    assert(low_battery()->index == EXPECTED_LED_PHYSICAL_1);
    const uint32_t start_after_switch = now_ms;
    finish_one_bar_pulse();

    // Transient profile breathing naturally expires: it defers the warning
    // across the due boundary, then cancels and clears its tint at 1050 ms,
    // restoring the warning immediately.
    due = start_after_switch + LOW_REPEAT_MS;
    advance_dark_active_to(due - 300);
    assert(now_ms == due - 300);
    const uint32_t tint_before = tint_writes;
    snowfox_profile_lighting_changed(SNOWFOX_WINDOWS);
    advance_dark_active_to(due + 749); // elapsed 1049 ms: breath still active
    assert(now_ms == due + 749);
    assert(tint_writes > tint_before);
    assert(tint_green == 255 && tint_blue == 164); // Windows profile target tint
    assert(!warning_lit());
    poke();
    advance_ms(1);
    assert(now_ms == due + 750); // elapsed 1050 ms: breath cancels
    assert(tint_red == 0 && tint_green == 0 && tint_blue == 0 && tint_opacity == 0);
    assert(warning_lit());
    assert(low_battery()->index == EXPECTED_LED_PHYSICAL_1);
    const uint32_t start_after_breath = now_ms;
    finish_one_bar_pulse();

    // Transient profile feedback interrupted by the manual gauge: cancellation
    // is immediate, the gauge defers the warning across the due boundary, and
    // release restores the warning on physical 1 with no stale gauge pixel.
    due = start_after_breath + LOW_REPEAT_MS;
    advance_dark_active_to(due - 300);
    const uint32_t tint_before_interrupt = tint_writes;
    snowfox_profile_lighting_changed(SNOWFOX_WINDOWS);
    advance_dark_active_ms(100);
    assert(!warning_lit());
    assert(tint_writes > tint_before_interrupt);
    snowfox_battery_hold(true, false);
    poke();
    tick();
    assert(tint_red == 0 && tint_green == 0 && tint_blue == 0 && tint_opacity == 0);
    assert(!warning_lit());
    assert(slots[SNOWFOX_INDICATOR_BATTERY].index == EXPECTED_LED_PHYSICAL_1);
    assert(slots[SNOWFOX_INDICATOR_BATTERY].red == 255);
    assert(slots[SNOWFOX_INDICATOR_BATTERY].green == 0);
    advance_dark_active_ms(400); // crosses the due boundary while held
    assert(!warning_lit());
    assert(slots[SNOWFOX_INDICATOR_BATTERY].index == EXPECTED_LED_PHYSICAL_1);
    snowfox_battery_hold(false, false);
    poke();
    tick();
    assert(slots[SNOWFOX_INDICATOR_BATTERY].index == NO_LED);
    assert(slots[SNOWFOX_INDICATOR_BATTERY].red == 0 &&
           slots[SNOWFOX_INDICATOR_BATTERY].green == 0 &&
           slots[SNOWFOX_INDICATOR_BATTERY].blue == 0);
    assert(warning_lit());
    assert(low_battery()->index == EXPECTED_LED_PHYSICAL_1);
    const uint32_t start_after_interrupt = now_ms;
    finish_one_bar_pulse();

    // Fn profile marker: visible on the Mac marker (LED 15), defers the due
    // warning, and its release fade keeps deferring until 540 ms, when the
    // marker clears at the recording sink and the warning restores.
    due = start_after_interrupt + LOW_REPEAT_MS;
    advance_dark_active_to(due - 200);
    default_layer_state = (layer_state_t)1u << SNOWFOX_MAC;
    fn_held = true;
    snowfox_lighting_show_status(); // as pressing Q or W does, without the 250 ms wait
    poke();
    tick();
    assert(now_ms == due - 199);
    assert(!warning_lit());
    assert(slots[SNOWFOX_INDICATOR_PROFILE_MAC].index == EXPECTED_LED_PROFILE_MAC);
    assert(slots[SNOWFOX_INDICATOR_PROFILE_MAC].red == 156);
    assert(slots[SNOWFOX_INDICATOR_PROFILE_MAC].green == 0);
    assert(slots[SNOWFOX_INDICATOR_PROFILE_MAC].blue == 255);
    assert(slots[SNOWFOX_INDICATOR_PROFILE_WINDOWS].index == NO_LED);
    advance_dark_active_ms(300); // crosses due while Fn is held
    assert(now_ms == due + 101);
    assert(!warning_lit());
    assert(slots[SNOWFOX_INDICATOR_PROFILE_MAC].index == EXPECTED_LED_PROFILE_MAC);
    fn_held = false;
    poke();
    tick();
    const uint32_t released_at = now_ms;
    assert(!warning_lit());
    advance_dark_active_to(released_at + 539);
    assert(now_ms == released_at + 539);
    assert(!warning_lit());
    assert(slots[SNOWFOX_INDICATOR_PROFILE_MAC].index == EXPECTED_LED_PROFILE_MAC);
    poke();
    advance_ms(1);
    assert(now_ms == released_at + 540);
    assert(slots[SNOWFOX_INDICATOR_PROFILE_MAC].index == NO_LED);
    assert(slots[SNOWFOX_INDICATOR_PROFILE_MAC].red == 0 &&
           slots[SNOWFOX_INDICATOR_PROFILE_MAC].green == 0 &&
           slots[SNOWFOX_INDICATOR_PROFILE_MAC].blue == 0);
    assert(warning_lit());
    assert(low_battery()->index == EXPECTED_LED_PHYSICAL_1);
    finish_one_bar_pulse();
    default_layer_state = (layer_state_t)1u << SNOWFOX_WINDOWS;
}

static void scenario_row7_held_across_idle_deadline(void) {
    start_qualified_one_bar_warning();
    finish_one_bar_pulse();
    assert(!rgb_suspend_state);

    // Hold the real row 7 column 2 key across the default 180 s RGB idle
    // deadline. The held key must keep battery_backlight_idle false; activity
    // is stale after 10 s, so the warning stays dark but must not suspend.
    assert(g_led_config.matrix_co[7][2] == EXPECTED_LED_ROW7_COL2);
    matrix_rows[7] = (matrix_row_t)(1u << 2);
    assert(matrix_get_row(7) == (matrix_row_t)(1u << 2));
    poke();
    const uint32_t pressed_at = now_ms;
    const uint32_t idle_deadline = pressed_at + RGB_IDLE_DEFAULT_MS;
    while (now_ms != idle_deadline) {
        tick();
        assert(!warning_lit());
        assert(!rgb_suspend_state);
    }
    assert(now_ms == idle_deadline);
    assert(!rgb_suspend_state);
    assert(!warning_lit());

    // Release row 7 column 2: the release is matrix activity and the repeat
    // interval has long expired, so the warning restores on physical 1 only.
    matrix_rows[7] = 0;
    assert(matrix_get_row(7) == 0);
    poke();
    tick();
    assert(!rgb_suspend_state);
    assert(warning_lit());
    assert(low_battery()->index == EXPECTED_LED_PHYSICAL_1);
    const uint32_t restored_at = now_ms;
    advance_ms(LOW_PULSE_TOTAL_MS);
    assert(now_ms == restored_at + LOW_PULSE_TOTAL_MS);
    assert(!warning_lit());
    assert(warning_returning()); // C4 base return after the completed pulse
    advance_ms(220);
    assert(low_battery()->index == NO_LED);
    assert(low_battery()->red == 0 && low_battery()->green == 0 && low_battery()->blue == 0);

    // With the key released and activity allowed to age, the RGB idle deadline
    // still suspends the base effect; activity wakes it and restores the
    // warning on physical 1.
    const uint32_t idle_after_release = (restored_at - 1) + RGB_IDLE_DEFAULT_MS;
    while (now_ms != idle_after_release) {
        tick();
        if (now_ms < idle_after_release) {
            assert(!rgb_suspend_state);
        }
        assert(!warning_lit());
    }
    assert(now_ms == idle_after_release);
    assert(!rgb_suspend_state); // the 600 ms idle fade starts here
    advance_dark_to(idle_after_release + 600);
    assert(rgb_suspend_state);
    assert(!warning_lit());
    poke();
    tick();
    assert(!rgb_suspend_state);
    assert(warning_lit());
    assert(low_battery()->index == EXPECTED_LED_PHYSICAL_1);
    const uint32_t wake_start = now_ms;
    advance_ms(LOW_PULSE_TOTAL_MS);
    assert(now_ms == wake_start + LOW_PULSE_TOTAL_MS);
    assert(!warning_lit());
    assert(warning_returning()); // C4 base return after the completed pulse
    advance_ms(220);
    assert(low_battery()->index == NO_LED);
}

static void scenario_fn_term_isolation(void) {
    const uint32_t start = start_qualified_one_bar_warning();
    finish_one_bar_pulse();
    const uint32_t due = start + LOW_REPEAT_MS;
    advance_dark_active_to(due - 1);
    assert(now_ms == due - 1);
    assert(!warning_lit());

    // Fn has just been pressed: the status marker is still quiet, so only the
    // warning's own Fn term can keep it dark.
    fn_held = true;
    poke();
    tick(); // now == due; without the Fn term the warning would start here
    assert(!warning_lit());
    assert(slots[SNOWFOX_INDICATOR_PROFILE_WINDOWS].index == NO_LED);
    assert(slots[SNOWFOX_INDICATOR_PROFILE_MAC].index == NO_LED);
    fn_held = false;

    // Normal behavior without Fn restores the warning on physical 1.
    poke();
    tick();
    assert(warning_lit());
    assert(low_battery()->index == EXPECTED_LED_PHYSICAL_1);
    finish_one_bar_pulse();
}

// ---------------------------------------------------------------------------
// C1: a held gauge request is visible before the bars are ready
// ---------------------------------------------------------------------------

enum {
    GAUGE_PLACEHOLDER_PEAK = 40,     // review target: dim neutral white
    GAUGE_PLACEHOLDER_PERIOD_MS = 720,
};

typedef enum { GAUGE_SEEN_OFF, GAUGE_SEEN_PENDING, GAUGE_SEEN_NONE, GAUGE_SEEN_BARS } gauge_seen_t;

static const slot_sink_t *gauge_slot(uint8_t i) { return &slots[SNOWFOX_INDICATOR_BATTERY + i]; }

// Classify what the ten gauge slots show and check the invariants of each
// state: placeholders are neutral white no brighter than the peak, never red,
// green or yellow, never more than physical 1 and 0, and never mixed with bars.
static gauge_seen_t gauge_seen(uint8_t *white, uint8_t *bars) {
    uint8_t lit = 0, placeholder = 0, coloured = 0;
    *white = 0;
    *bars = 0;
    for (uint8_t i = 0; i < SNOWFOX_BATTERY_SEGMENTS; ++i) {
        const slot_sink_t *s = gauge_slot(i);
        if (s->index == NO_LED) {
            assert(s->red == 0 && s->green == 0 && s->blue == 0);
            continue;
        }
        assert(s->index == EXPECTED_LED_PHYSICAL_1 + i);
        ++lit;
        if (s->red == s->green && s->green == s->blue && s->blue != 0 && s->red <= GAUGE_PLACEHOLDER_PEAK) {
            ++placeholder;
            *white = MAX(*white, s->red);
        } else if (s->blue == 0 && (s->red || s->green)) {
            ++coloured;
        }
    }
    if (!lit) return GAUGE_SEEN_OFF;
    if (coloured || lit == SNOWFOX_BATTERY_SEGMENTS) {
        assert(placeholder == 0);
        for (uint8_t i = 0; i < SNOWFOX_BATTERY_SEGMENTS; ++i) {
            if (gauge_slot(i)->red || gauge_slot(i)->green) *bars = i + 1;
        }
        return GAUGE_SEEN_BARS;
    }
    // A pending trough frame is black on physical 1 but still owned by slot 0.
    if (lit == 1 && gauge_slot(0)->index == EXPECTED_LED_PHYSICAL_1) return GAUGE_SEEN_PENDING;
    assert(lit == 2 && placeholder == 2);
    assert(gauge_slot(0)->index == EXPECTED_LED_PHYSICAL_1);
    assert(gauge_slot(9)->index == EXPECTED_LED_PHYSICAL_0);
    assert(gauge_slot(0)->red == GAUGE_PLACEHOLDER_PEAK && gauge_slot(9)->red == GAUGE_PLACEHOLDER_PEAK);
    return GAUGE_SEEN_NONE;
}

static gauge_seen_t gauge_now(void) {
    uint8_t white, bars;
    return gauge_seen(&white, &bars);
}

// Advance until the gauge leaves `state`; return the tick it changed.
static uint32_t advance_while_gauge(gauge_seen_t state, uint32_t limit_ms) {
    const uint32_t limit = now_ms + limit_ms;
    while (now_ms < limit) {
        tick();
        if (gauge_now() != state) return now_ms;
    }
    return 0;
}

static void scenario_gauge_pending_and_unavailable(void) {
    const uint32_t hid0 = hid_writes, ee0 = eeconfig_writes, radio0 = radio_writes;
    uint8_t white, bars;

    // --- Cold request 120 ms after a transport change, RGB enabled. The
    // request is visible on the first serviced frame: physical 1 starts the
    // dim breath at its peak (onset adjustment, see indicators.c).
    adc_raw = RAW_HEALTHY;
    adc_fail = false;
    const uint32_t t0 = fresh_unplugged_cycle();
    advance_ms(120);
    assert(gauge_now() == GAUGE_SEEN_OFF);
    snowfox_battery_hold(true, true);
    fn_held = true;
    tick();
    assert(gauge_seen(&white, &bars) == GAUGE_SEEN_PENDING);
    assert(white == GAUGE_PLACEHOLDER_PEAK);
    assert(!warning_lit());

    // Breath: neutral white only, peak 40, trough 0 at half a period, back to
    // the peak each 720 ms. Frames refresh at the 16 ms indicator cadence.
    uint8_t lowest = UINT8_MAX, highest = 0;
    const uint32_t writes0 = gauge_slot(0)->writes;
    for (uint32_t ms = 0; ms < GAUGE_PLACEHOLDER_PERIOD_MS; ++ms) {
        tick();
        assert(gauge_now() == GAUGE_SEEN_PENDING);
        lowest = MIN(lowest, gauge_slot(0)->red);
        highest = MAX(highest, gauge_slot(0)->red);
        assert(gauge_slot(0)->red == gauge_slot(0)->green && gauge_slot(0)->green == gauge_slot(0)->blue);
    }
    assert(lowest == 0 && highest == GAUGE_PLACEHOLDER_PEAK);
    assert(gauge_slot(0)->writes - writes0 >= GAUGE_PLACEHOLDER_PERIOD_MS / 16 - 1);

    // The estimate lands 1,751 ms after the transition (production cadence):
    // the placeholder hands over directly to the bars in the same pass.
    const uint32_t bars_at = advance_while_gauge(GAUGE_SEEN_PENDING, 2000);
    assert(bars_at >= t0 + 1749 && bars_at <= t0 + 1752);
    assert(gauge_seen(&white, &bars) == GAUGE_SEEN_BARS && bars == 6);
    for (uint8_t i = 6; i < SNOWFOX_BATTERY_SEGMENTS; ++i) {
        assert(gauge_slot(i)->index == EXPECTED_LED_PHYSICAL_1 + i && !gauge_slot(i)->red && !gauge_slot(i)->green);
    }

    // Release order 1: Fn first dismisses the gauge in the same pass.
    fn_held = false;
    tick();
    assert(gauge_now() == GAUGE_SEEN_OFF);
    snowfox_battery_hold(false, false);
    tick();
    assert(gauge_now() == GAUGE_SEEN_OFF);

    // Usable cached result: instant bars, no placeholder frame.
    fn_held = true;
    snowfox_battery_hold(true, true);
    tick();
    assert(gauge_seen(&white, &bars) == GAUGE_SEEN_BARS && bars == 6);

    // Re-entry before the next frame keeps the bars (no OFF or pending frame).
    snowfox_battery_hold(false, false);
    snowfox_battery_hold(true, true);
    tick();
    assert(gauge_seen(&white, &bars) == GAUGE_SEEN_BARS && bars == 6);

    // --- Transport change while held: the old estimate is withdrawn and the
    // request shows pending until the wired estimate starts its glide.
    usb_connected = true;
    tick();
    assert(gauge_seen(&white, &bars) == GAUGE_SEEN_PENDING && white == GAUGE_PLACEHOLDER_PEAK);
    for (uint8_t i = 1; i < SNOWFOX_BATTERY_SEGMENTS; ++i) assert(gauge_slot(i)->index == NO_LED);
    const uint32_t plugged_at = now_ms;
    const uint32_t wired_at = advance_while_gauge(GAUGE_SEEN_PENDING, 2000);
    assert(wired_at >= plugged_at + 1749 && wired_at <= plugged_at + 1752);
    assert(snowfox_battery_gliding());

    // Release order 2: gauge key first, Fn still held.
    snowfox_battery_hold(false, false);
    tick();
    assert(gauge_now() == GAUGE_SEEN_OFF);
    fn_held = false;
    tick();

    // --- Wired invalid near-zero (power switch off on USB): pending while the
    // batches run, then "no reading" on 1 and 0, never a bar.
    usb_connected = false;
    tick();
    adc_raw = 200;
    usb_connected = true;
    tick();
    const uint32_t wired_invalid_at = now_ms;
    snowfox_battery_hold(true, false);
    tick();
    assert(gauge_now() == GAUGE_SEEN_PENDING);
    const uint32_t none_at = advance_while_gauge(GAUGE_SEEN_PENDING, 4000);
    // settle 1,000 (discarded warm-up batch) + six invalid 250 ms batches
    assert(none_at >= wired_invalid_at + 2499 && none_at <= wired_invalid_at + 2502);
    assert(gauge_now() == GAUGE_SEEN_NONE);
    // The refresh retry at +15 s keeps failing: steady, no flicker to pending.
    for (uint32_t ms = 0; ms < 20000; ++ms) {
        tick();
        assert(gauge_now() == GAUGE_SEEN_NONE);
    }
    // A transport change while "no reading" is held starts a new measurement:
    // physical 0 clears and physical 1 breathes again.
    usb_connected = false;
    tick();
    assert(gauge_seen(&white, &bars) == GAUGE_SEEN_PENDING && white == GAUGE_PLACEHOLDER_PEAK);
    snowfox_battery_hold(false, false);
    tick();
    assert(gauge_now() == GAUGE_SEEN_OFF);

    // --- Six invalid battery batches with RGB off, then recovery while held.
    adc_raw = RAW_HEALTHY;
    adc_fail = true;
    rgb_enabled = false;
    usb_connected = true;
    tick();
    usb_connected = false;
    tick();
    const uint32_t failing_at = now_ms;
    const uint32_t pwm0 = pwm_calls;
    snowfox_battery_hold(true, false);
    tick();
    assert(gauge_now() == GAUGE_SEEN_PENDING);
    const uint32_t failed_at = advance_while_gauge(GAUGE_SEEN_PENDING, 4000);
    assert(failed_at >= failing_at + 2499 && failed_at <= failing_at + 2502);
    assert(gauge_now() == GAUGE_SEEN_NONE);
    assert(pwm_calls > pwm0); // the board flushes the placeholder with RGB off
    // Recovery: the next refresh after 15 s rebuilds the estimate (warm-up +
    // three batches) and the bars replace the placeholder.
    adc_fail = false;
    const uint32_t recovered_at = advance_while_gauge(GAUGE_SEEN_NONE, 17000);
    assert(recovered_at >= failed_at + 15000 && recovered_at <= failed_at + 15000 + 1000);
    assert(gauge_seen(&white, &bars) == GAUGE_SEEN_BARS && bars == 6);
    snowfox_battery_hold(false, false);
    tick();
    assert(gauge_now() == GAUGE_SEEN_OFF);

    // --- RGB idle (blanked base) on battery: the request still shows. A
    // pending or unavailable state cannot coexist with a qualified advisory
    // (both a transport change and a failed estimate reset qualification);
    // gauge-over-advisory suppression with bars is covered above.
    rgb_enabled = true;
    usb_connected = true;
    tick();
    usb_connected = false;
    tick();
    const uint32_t idle_cycle_at = now_ms;
    last_activity_ms = now_ms - RGB_IDLE_DEFAULT_MS - 1;
    advance_ms(601);
    assert(rgb_suspend_state);
    const uint32_t pwm_idle = pwm_calls;
    snowfox_battery_hold(true, false);
    tick();
    assert(gauge_now() == GAUGE_SEEN_PENDING);
    const uint32_t idle_bars_at = advance_while_gauge(GAUGE_SEEN_PENDING, 2000);
    assert(idle_bars_at >= idle_cycle_at + 1749 && idle_bars_at <= idle_cycle_at + 1752);
    assert(pwm_calls > pwm_idle);
    assert(!warning_lit());
    snowfox_battery_hold(false, false);
    poke();
    tick();
    assert(gauge_now() == GAUGE_SEEN_OFF);
    advance_ms(2000);

    // No HID report, settings write or radio action was introduced.
    assert(hid_writes == hid0 && eeconfig_writes == ee0 && radio_writes == radio0);
    assert(!warning_lit());
}

int main(void) {
    check_board_map();
    for (uint8_t slot = 0; slot < SNOWFOX_INDICATOR_COUNT; ++slot) {
        slots[slot].index = NO_LED;
    }
    check_sink_validation();

    // --- E1: qualification needs two full medians; activity exactly 10 s old
    // does not start the warning (the 10,000 ms side of the boundary).
    // observe#1 lands at 1,751 ms and observe#2 at 17,501 ms; activity at
    // 7,501 ms is exactly 10,000 ms stale at 17,501 ms. A single cached
    // estimate never counts twice: the 9,999 ms window while only one
    // observation exists stays dark.
    advance_quiet_to(7501);
    poke();
    advance_quiet_to(25000);

    // --- E2: USB plug-in plays the sweep and suppresses the warning; wired
    // samples never qualify it. Unplug resets confidence; the warning then
    // starts with activity exactly 9,999 ms old (the inside of the boundary).
    usb_connected = true;
    usb_traffic = true;
    advance_quiet_to(27000);
    assert(sweep_writes > 0); // the plug-in animation actually ran
    usb_connected = false;
    usb_traffic = false;
    advance_quiet_to(34502);
    poke();
    advance_quiet_to(44500); // qualified at 44,501; dark until then
    tick();
    assert(now_ms == 44501 && warning_lit());
    assert(low_battery()->red == 0); // pulse starts on a dark frame

    // --- E3: two-bar pulse shape: soft red peak, symmetric fall, release.
    poke();
    advance_to(45013); // elapsed 512: peak
    assert(low_battery()->red == 127);
    advance_to(45269); // elapsed 768: mirrored fall
    assert(low_battery()->red == 24); // half of CIE1931[ease(128)] = 48
    advance_to(45525); // elapsed 1024: pulse over, the base return starts (C4)
    assert(!warning_lit() && warning_returning());
    assert(low_battery()->background < 32);
    advance_to(45525 + 219);
    assert(warning_returning() && low_battery()->background > 200);
    advance_to(45525 + 220); // return complete: released, no stale pixel
    assert(!warning_lit() && low_battery()->index == NO_LED && low_battery()->background == 0);

    // --- E4: immediate escalation to the one-bar pattern after a single
    // new low median, far inside the five-minute two-bar interval.
    advance_to(45600);
    adc_raw = RAW_ONE_BAR;
    advance_dark_to(60250);
    tick();
    assert(now_ms == 60251 && warning_lit());
    assert(60251 - 44501 < 300000); // escalated without waiting out the repeat
    advance_to(60507); // elapsed 256: first one-bar peak
    assert(low_battery()->red == 127);
    advance_to(60801); // elapsed 550: dark gap between the two pulses
    assert(warning_lit() && low_battery()->red == 0);
    advance_to(61147); // elapsed 896: second peak
    assert(low_battery()->red == 127);
    advance_to(61403); // elapsed 1152: released
    assert(!warning_lit());

    // --- E5: repeat interval, Fn interruption, and Caps Lock coexistence.
    advance_dark_to(180250);
    tick();
    assert(now_ms == 180251 && warning_lit()); // one-bar repeat: exactly 120 s
    advance_to(180500);
    fn_held = true; // Fn also raises the Windows profile marker on W (LED 16)
    snowfox_lighting_show_status(); // as pressing Q or W does, without the 250 ms wait
    tick();
    assert(!warning_lit()); // interrupted mid-rise
    assert(slots[SNOWFOX_INDICATOR_PROFILE_WINDOWS].index == EXPECTED_LED_PROFILE_WINDOWS);
    assert(slots[SNOWFOX_INDICATOR_PROFILE_WINDOWS].green == 255);
    advance_to(181000);
    fn_held = false;
    advance_dark_to(300250); // interrupted pulse does not restart early
    assert(slots[SNOWFOX_INDICATOR_PROFILE_WINDOWS].index == NO_LED);
    tick();
    assert(now_ms == 300251 && warning_lit()); // next repeat at +120 s
    advance_to(300300);
    caps_led = true; // Caps Lock is a separate pixel and does not defer
    advance_to(300400);
    assert(warning_lit() && slots[SNOWFOX_INDICATOR_CAPS].index == EXPECTED_LED_CAPS);
    advance_to(300450);
    caps_led = false;
    advance_to(300500);
    assert(warning_lit()); // releasing Caps does not interrupt the pulse
    advance_to(301403);
    assert(!warning_lit());
    assert(slots[SNOWFOX_INDICATOR_CAPS].index == NO_LED);
    assert(slots[SNOWFOX_INDICATOR_CAPS].red == 0 &&
           slots[SNOWFOX_INDICATOR_CAPS].green == 0 &&
           slots[SNOWFOX_INDICATOR_CAPS].blue == 0);

    // --- E6: a Bluetooth cue defers the warning across its due boundary and
    // through its release fade; the warning resumes afterwards.
    advance_dark_to(415000);
    radio_signal = RADIO_LIGHT_CONNECTED;
    advance_dark_to(425000); // covers the 420,251 due boundary
    assert(slots[SNOWFOX_INDICATOR_RADIO].index == EXPECTED_LED_Z);
    assert(slots[SNOWFOX_INDICATOR_RADIO].red == 0);
    assert(slots[SNOWFOX_INDICATOR_RADIO].green == 255);
    assert(slots[SNOWFOX_INDICATOR_RADIO].blue == 51);
    radio_signal = RADIO_LIGHT_OFF;
    advance_dark_to(425540); // release fade keeps the cue visible for 540 ms
    tick();
    assert(now_ms == 425541 && warning_lit());
    assert(slots[SNOWFOX_INDICATOR_RADIO].index == NO_LED);
    assert(slots[SNOWFOX_INDICATOR_RADIO].red == 0 &&
           slots[SNOWFOX_INDICATOR_RADIO].green == 0 &&
           slots[SNOWFOX_INDICATOR_RADIO].blue == 0);
    advance_to(426693);
    assert(!warning_lit());

    // --- E7: the manual gauge wins the shared digit pixel, pauses sampling
    // (no stale estimate can be re-observed), and its release fade defers the
    // warning before the next pulse starts.
    advance_dark_to(430000);
    fn_held = true;
    snowfox_battery_hold(true, true);
    tick();
    assert(slots[SNOWFOX_INDICATOR_BATTERY].index == EXPECTED_LED_PHYSICAL_1);
    assert(slots[SNOWFOX_INDICATOR_BATTERY].red == 255); // one-bar gauge, red
    const uint32_t batches_at_hold = adc_batches;
    advance_dark_to(550000); // covers the 545,541 due boundary
    assert(adc_batches == batches_at_hold); // ADC idle while the gauge is held
    snowfox_battery_hold(false, false);
    fn_held = false;
    tick();
    assert(slots[SNOWFOX_INDICATOR_BATTERY].index == NO_LED); // no stale gauge
    assert(adc_batches == batches_at_hold + 1); // sampling resumes immediately
    assert(!warning_lit()); // profile marker release fade still owns the row
    advance_dark_to(550540);
    tick();
    assert(now_ms == 550541 && warning_lit());
    advance_to(551693);
    assert(!warning_lit());

    // --- E8: manually disabled RGB does not disable the warning; the
    // indicator compositor draws it on a black background.
    advance_dark_to(560000);
    rgb_enabled = false;
    const uint32_t blackouts = color_all_calls;
    advance_dark_to(670540);
    tick();
    assert(now_ms == 670541 && warning_lit());
    advance_to(670797);
    assert(low_battery()->red == 127);
    assert(color_all_calls > blackouts); // drawn through the indicators-only path
    advance_to(671693);
    assert(!warning_lit());

    // --- E9: radio-side USB suspend and host suspend both defer the warning
    // across due boundaries; resume restores it.
    advance_dark_to(680000);
    radio_usb_suspended = true;
    tick();
    assert(!rgb_suspend_state); // the background fades out first
    advance_ms(300);
    assert(rgb_suspend_state); // rgb sleep state follows usb sleep
    advance_dark_to(800000); // covers the 790,541 due boundary
    radio_usb_suspended = false;
    tick();
    assert(now_ms == 800001 && warning_lit() && !rgb_suspend_state);
    advance_to(801153);
    assert(!warning_lit());
    advance_dark_to(810000);
    const uint32_t suspends = lighting_suspend_calls;
    suspend_power_down_kb();
    assert(lighting_suspend_calls == suspends + 1);
    advance_dark_to(925000); // covers the 920,001 due boundary while suspended
    suspend_wakeup_init_kb();
    tick();
    assert(now_ms == 925001 && warning_lit());
    advance_to(926153);
    assert(!warning_lit());

    // --- E10: failed ADC batches are unknown, not empty: six consecutive
    // failures cancel qualification, the due boundary passes dark, one fresh
    // median is not enough to re-qualify, and the second one restores the
    // warning (a stale sample never counts twice).
    advance_dark_to(930000);
    adc_fail = true;
    advance_dark_to(1070000); // covers the 1,045,001 due boundary, disqualified
    adc_fail = false;
    advance_dark_to(1090000); // first valid median back: still dark
    const uint32_t qualified_at = advance_until_lit(1105000);
    assert(qualified_at >= 1092000 && qualified_at <= 1105000);

    // --- E11: a healthy estimate recovers the state; no stale frame remains.
    advance_to(qualified_at + 1152);
    assert(!warning_lit());
    advance_dark_to(qualified_at + 2000);
    adc_raw = RAW_HEALTHY;
    advance_dark_to(1230000); // covers the qualified_at + 120,000 boundary

    // --- Added scenarios: real ADC path and mapping, destinations,
    // suppression, host switching, profile feedback, row 7 idle and Fn term.
    scenario_adc_acceptance();
    scenario_adc_total_failure();
    scenario_lighting_load_compensation();
    scenario_profile_markers_and_locks();
    scenario_radio_destinations();
    scenario_host_switch_and_profile_feedback();
    scenario_row7_held_across_idle_deadline();
    scenario_fn_term_isolation();
    scenario_gauge_pending_and_unavailable();

    // Final state: every indicator slot released, no forbidden write of any
    // kind happened in the whole run, and the real ADC path was exercised.
    for (uint8_t slot = 0; slot < SNOWFOX_INDICATOR_COUNT; ++slot) {
        assert(slots[slot].index == NO_LED);
        assert(slots[slot].red == 0 && slots[slot].green == 0 && slots[slot].blue == 0);
    }
    assert(invalid_indicator_writes == 0);
    assert(hid_writes == 0);       // no HID report was ever sent
    assert(eeconfig_writes == 0);  // no EEPROM/persistence write
    assert(radio_writes == 0);     // no radio select/connect/disconnect
    assert(!rgb_suspend_state);
    assert(adc_batches > 100 && wait_ms_total > 0);
    assert(adc_scripted_batches_completed > 0);
    puts("Snowfox battery warning integration checks passed.");
    return 0;
}

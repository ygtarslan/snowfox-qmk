// SPDX-License-Identifier: GPL-2.0-or-later
/* Native integration test for idle lighting work after RGB blanking.
 *
 * Compiles the real board indicators.c and sled1734x.c against a fake clock,
 * QMK driver sinks, injectable battery/radio/USB state and an SPI capture
 * perimeter. Drives housekeeping order (snowfox_lighting_task), records every
 * rgb_matrix_update_pwm_buffers() request and every SPI transaction, and
 * checks output duty/current/power from the real driver.
 *
 * Simulated at the perimeter: SPI capture, QMK effect rendering cadence,
 * USB frame traffic, radio light state, battery gauge/warning values and
 * EEPROM/VIA exclusion. No device I/O or physical observation is implied.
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
#include "test_battery_dimming.d/board_led_map.h"

// The real QMK lightness table the board build links.
#define USE_CIE1931_CURVE
#include "../../quantum/led_tables.c"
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

enum {
    RGB_IDLE_DEFAULT_MS = 180000,
    IDLE_WINDOW_MS = 1000,
    FRAME_LIMIT_MS = 16,
};

#if SNOWFOX_LOW_BATTERY_DIMMING
static uint8_t fake_dim_cap = UINT8_MAX;
uint8_t snowfox_battery_dimming_cap(void) { return fake_dim_cap; }
#endif

// ---------------------------------------------------------------------------
// Fake perimeter state
// ---------------------------------------------------------------------------

static uint32_t now_ms;
static uint32_t last_activity_ms = (uint32_t)-100000;
static bool usb_connected;
static bool usb_traffic;
static bool caps_led;
static bool fn_held;
static bool frow_held;
static snowfox_radio_light_t radio_signal = RADIO_LIGHT_OFF;
static bool radio_automatic; // injected provenance of radio_signal
static uint8_t radio_active_slot = 1;
static bool radio_switching_host;
static bool radio_usb_suspended;
static bool rgb_enabled = true;
static bool rgb_suspend_state;
static bool suspended;
static uint8_t requested_val = 255;
static uint8_t base_red = 255;
static uint8_t base_green = 255;
static uint8_t base_blue = 255;
static matrix_row_t matrix_rows[MATRIX_ROWS];
static uint8_t fake_battery_level = SNOWFOX_BATTERY_HIDDEN;
static bool fake_battery_gliding;
static int16_t fake_warning = -1;
static uint32_t hid_writes, eeconfig_writes, radio_writes;
layer_state_t default_layer_state;

snowfox_fake_usb_regs_t snowfox_fake_usb_regs;

// QMK driver sink counters. Only the board's snowfox_lighting_task calls
// rgb_matrix_update_pwm_buffers(); simulated QMK frames call the driver
// directly so they are not mixed into the board idle-work counter.
static uint32_t pwm_update_calls;
static uint32_t color_all_calls;
static uint32_t qmk_frame_calls;
static uint32_t qmk_suspend_flushes;
static bool gap_tracking;
static uint32_t last_pwm_call_ms;
static uint32_t max_pwm_gap_ms;

// SPI capture: transactions are framed by the chip-select lines A19/B16.
enum { SPI_CAPTURE_MAX = 160 };
static bool spi_tx_active;
static uint8_t spi_tx_chip;
static uint8_t spi_tx_buf[SPI_CAPTURE_MAX];
static size_t spi_tx_len;
static uint8_t spi_power[2];
static uint8_t spi_current_units[2];
static uint8_t spi_pwm[2][144];
static uint32_t spi_writes, spi_bytes;
static uint32_t spi_power_writes, spi_current_writes, spi_pwm_writes;

// FNV-1a over every SPI transaction (chip, bytes), so a compositor change can
// be shown to leave unaffected cue frames byte-identical.
static uint32_t spi_stream_hash = 2166136261u;
static void spi_stream_fold(uint8_t byte) { spi_stream_hash = (spi_stream_hash ^ byte) * 16777619u; }

static void spi_capture_finish(void) {
    assert(spi_tx_len >= 2);
    spi_stream_fold(spi_tx_chip);
    for (size_t i = 0; i < spi_tx_len; ++i) spi_stream_fold(spi_tx_buf[i]);
    const uint8_t page = spi_tx_buf[0] & 0x1F;
    const uint8_t reg = spi_tx_buf[1];
    const uint8_t *data = &spi_tx_buf[2];
    const size_t count = spi_tx_len - 2;
    ++spi_writes;
    spi_bytes += spi_tx_len;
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

void palSetLineMode(ioline_t line, uint32_t mode) {
    (void)line;
    (void)mode;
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
void wait_ms(uint32_t ms) { (void)ms; }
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

// RGB matrix sinks and counters. The fake QMK effect frame renders through
// the real driver directly to model rgb_matrix_task's active flushes.
uint8_t rgb_matrix_get_val(void) { return requested_val; }
void rgb_matrix_set_color_all(uint8_t red, uint8_t green, uint8_t blue) {
    ++color_all_calls;
    rgb_matrix_driver.set_color_all(red, green, blue);
}
void rgb_matrix_update_pwm_buffers(void) {
    ++pwm_update_calls;
    if (gap_tracking) {
        if (last_pwm_call_ms != (uint32_t)-1) {
            const uint32_t gap = now_ms - last_pwm_call_ms;
            if (gap > max_pwm_gap_ms) {
                max_pwm_gap_ms = gap;
            }
        }
        last_pwm_call_ms = now_ms;
    }
    rgb_matrix_driver.flush();
}
void rgb_matrix_set_suspend_state(bool suspend) {
    if (suspend && !rgb_suspend_state) {
        // QMK renders effect NONE and flushes black once on suspend entry.
        rgb_matrix_driver.set_color_all(0, 0, 0);
        rgb_matrix_driver.flush();
        ++qmk_suspend_flushes;
    }
    rgb_suspend_state = suspend;
}
bool rgb_matrix_get_suspend_state(void) { return rgb_suspend_state; }
bool rgb_matrix_is_enabled(void) { return rgb_enabled; }

// Battery perimeter: values are injected; warning cadence is covered by the
// existing real-battery native suite.
uint8_t snowfox_battery_level(void) { return fake_battery_level; }
snowfox_gauge_status_t snowfox_battery_gauge_status(void) {
    return fake_battery_level == SNOWFOX_BATTERY_HIDDEN ? SNOWFOX_GAUGE_STATUS_OFF : SNOWFOX_GAUGE_STATUS_LEVEL;
}
bool snowfox_battery_gliding(void) { return fake_battery_gliding; }
int16_t snowfox_battery_warning(bool allowed) {
    (void)allowed;
    return fake_warning;
}

// Radio perimeter: state is injected; writes are forbidden and counted.
snowfox_radio_light_t snowfox_radio_light(bool show_selected) {
    (void)show_selected;
    return radio_signal;
}
bool snowfox_radio_light_automatic(void) { return radio_automatic; }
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
// Driver/SPI invariants and frame helpers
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

static void check_spi_matches_driver(void) {
    assert(!spi_tx_active);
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

static void expect_led(uint8_t led, uint8_t red, uint8_t green, uint8_t blue, uint8_t units) {
    assert(led_units(led) == units);
    assert(led_duty(led, 0) == red);
    assert(led_duty(led, 1) == green);
    assert(led_duty(led, 2) == blue);
}

static uint8_t scale_channel(uint8_t base, uint8_t val) {
    return (uint16_t)base * val / 255u;
}

// Model an active rgb_matrix_task flush through the real driver.
static void qmk_render_frame(void) {
    ++qmk_frame_calls;
    if (rgb_enabled && !rgb_suspend_state) {
        rgb_matrix_driver.set_color_all(scale_channel(base_red, requested_val),
                                        scale_channel(base_green, requested_val),
                                        scale_channel(base_blue, requested_val));
    } else {
        rgb_matrix_driver.set_color_all(0, 0, 0);
    }
    rgb_matrix_driver.flush();
}

static void tick(void) {
    ++now_ms;
    if (usb_traffic) {
        snowfox_fake_usb_regs.INFO = now_ms;
    }
    if (now_ms % FRAME_LIMIT_MS == 0 && !suspended && rgb_enabled && !rgb_suspend_state) {
        qmk_render_frame();
    }
    snowfox_lighting_task();
    assert(!spi_tx_active);
}

static void advance_ms(uint32_t ms) {
    const uint32_t target = now_ms + ms;
    while (now_ms < target) {
        tick();
    }
}

static void poke(void) { last_activity_ms = now_ms; }

static void schedule_timeout_in(uint32_t ms) {
    assert(ms <= RGB_IDLE_DEFAULT_MS);
    last_activity_ms = now_ms + ms - RGB_IDLE_DEFAULT_MS;
}

static void start_gap_tracking(void) {
    gap_tracking = true;
    last_pwm_call_ms = (uint32_t)-1;
    max_pwm_gap_ms = 0;
}

static uint32_t stop_gap_tracking(void) {
    gap_tracking = false;
    return max_pwm_gap_ms;
}

static uint32_t wait_first_board_update(uint32_t calls_before, uint32_t *elapsed) {
    const uint32_t start = now_ms;
    while (now_ms < start + 32 && pwm_update_calls == calls_before) {
        tick();
    }
    assert(pwm_update_calls != calls_before);
    *elapsed = now_ms - start;
    return *elapsed;
}

static void reset_slot_counters(void) {
    pwm_update_calls = 0;
    color_all_calls = 0;
    spi_writes = 0;
    spi_bytes = 0;
    spi_power_writes = 0;
    spi_current_writes = 0;
    spi_pwm_writes = 0;
}

static void return_to_active_white(void) {
    caps_led = false;
    fn_held = false;
    frow_held = false;
    radio_signal = RADIO_LIGHT_OFF;
    radio_switching_host = false;
    radio_usb_suspended = false;
    fake_battery_level = SNOWFOX_BATTERY_HIDDEN;
    fake_battery_gliding = false;
    fake_warning = -1;
    usb_connected = false;
    usb_traffic = false;
    rgb_enabled = true;
    requested_val = 255;
    base_red = base_green = base_blue = 255;
    memset(matrix_rows, 0, sizeof(matrix_rows));
    if (suspended) {
        suspend_wakeup_init_kb();
    }
    poke();
    advance_ms(800);
    assert(!rgb_suspend_state);
    assert(!suspended);
    assert(spi_power[0] && spi_power[1]);
    assert(led_duty(0, 0) == 255 && led_duty(0, 1) == 255 && led_duty(0, 2) == 255);
    check_spi_matches_driver();
}

// ---------------------------------------------------------------------------
// Scenarios
// ---------------------------------------------------------------------------

static void scenario_idle_windows_with_static_indicator(void) {
    return_to_active_white();

    // A slot status cue stays solid while the main RGB timeout blanks the effect.
    radio_signal = RADIO_LIGHT_DISCONNECTED;
    advance_ms(400);
    expect_led(EXPECTED_LED_Z, 255, 85, 0, MAX_CURRENT);
    assert(!rgb_suspend_state);

    schedule_timeout_in(100);
    advance_ms(100);
    assert(!rgb_suspend_state); // the background fades out first
    advance_ms(600);
    assert(rgb_suspend_state);
    assert(spi_power[0] && spi_power[1]);
    expect_led(EXPECTED_LED_Z, 255, 85, 0, MAX_CURRENT);
    expect_led(0, 0, 0, 0, MAX_CURRENT); // Background blanked; the cue keeps chip 0 at full current.
    check_spi_matches_driver();

    // Let any entry frame settle, then compare equivalent 1 s idle windows.
    advance_ms(64);
    uint32_t p0 = pwm_update_calls, c0 = color_all_calls, s0 = spi_writes;
    uint32_t b0 = spi_bytes;
    advance_ms(IDLE_WINDOW_MS);
    const uint32_t w1_pwm = pwm_update_calls - p0;
    const uint32_t w1_color = color_all_calls - c0;
    const uint32_t w1_spi = spi_writes - s0;
    const uint32_t w1_bytes = spi_bytes - b0;

    p0 = pwm_update_calls;
    c0 = color_all_calls;
    s0 = spi_writes;
    b0 = spi_bytes;
    advance_ms(IDLE_WINDOW_MS);
    const uint32_t w2_pwm = pwm_update_calls - p0;
    const uint32_t w2_color = color_all_calls - c0;
    const uint32_t w2_spi = spi_writes - s0;
    const uint32_t w2_bytes = spi_bytes - b0;

    printf("idle-window cue: 1s pwm=%u color=%u spi=%u bytes=%u; 1s pwm=%u color=%u spi=%u bytes=%u\n",
           w1_pwm, w1_color, w1_spi, w1_bytes, w2_pwm, w2_color, w2_spi, w2_bytes);
    assert(w1_pwm == 0 && w2_pwm == 0);
    assert(w1_color == 0 && w2_color == 0);
    assert(w1_spi == 0 && w2_spi == 0);
    assert(w1_bytes == 0 && w2_bytes == 0);
    expect_led(EXPECTED_LED_Z, 255, 85, 0, MAX_CURRENT);
    check_spi_matches_driver();

    // Manually disabled RGB takes the same blanking path; a static indicator
    // still emits once and then remains quiescent.
    rgb_enabled = false;
    advance_ms(64);
    p0 = pwm_update_calls;
    s0 = spi_writes;
    advance_ms(IDLE_WINDOW_MS);
    printf("idle-window cue rgb-off: pwm=%u spi=%u\n", pwm_update_calls - p0, spi_writes - s0);
    assert(pwm_update_calls == p0 && spi_writes == s0);
    expect_led(EXPECTED_LED_Z, 255, 85, 0, MAX_CURRENT);
    check_spi_matches_driver();
}

static void scenario_animation_and_override(void) {
    // The cue releases with its 320/220 ms fade, then the driver sleeps.
    uint32_t p0 = pwm_update_calls;
    radio_signal = RADIO_LIGHT_OFF;
    uint32_t latency = 0;
    wait_first_board_update(p0, &latency);
    printf("caps-release first changed update: %u ms\n", latency);
    // The cue steps its own frame, then the blanking path's 16 ms gate.
    assert(latency <= 2 * FRAME_LIMIT_MS + 1);
    advance_ms(700 - latency);
    const uint32_t caps_fade_calls = pwm_update_calls - p0;
    printf("caps-release fade updates=%u\n", caps_fade_calls);
    assert(caps_fade_calls >= 20);
    advance_ms(1100);
    assert(spi_power[0] == 0 && spi_power[1] == 0);
    p0 = pwm_update_calls;
    uint32_t s0 = spi_writes;
    advance_ms(IDLE_WINDOW_MS);
    assert(pwm_update_calls == p0 && spi_writes == s0);

    // F-row lock pulse is an animation: changed frames continue while visible.
    // Switching it on takes a key press, which also wakes the keyboard.
    poke();
    advance_ms(64);
    advance_ms(1100);
    frow_held = true;
    p0 = pwm_update_calls;
    wait_first_board_update(p0, &latency);
    assert(latency <= FRAME_LIMIT_MS + 1);
    p0 = pwm_update_calls;
    start_gap_tracking();
    advance_ms(IDLE_WINDOW_MS);
    const uint32_t pulse_gap = stop_gap_tracking();
    const uint32_t pulse_calls = pwm_update_calls - p0;
    printf("frow-pulse first update: %u ms; 1s pwm=%u max_gap=%u ms\n", latency, pulse_calls, pulse_gap);
    assert(pulse_calls >= 40);
    assert(pulse_gap <= 100);
    assert(spi_power[0] && spi_power[1]);
    assert(led_duty(EXPECTED_LED_F_ROW, 0) > 0);
    check_spi_matches_driver();

    // Releasing F-row fades out and returns to idle with no repeated frames.
    frow_held = false;
    advance_ms(700);
    advance_ms(1100);
    assert(spi_power[0] == 0 && spi_power[1] == 0);
    p0 = pwm_update_calls;
    s0 = spi_writes;
    advance_ms(IDLE_WINDOW_MS);
    assert(pwm_update_calls == p0 && spi_writes == s0);

    // Static battery gauge on battery: one frame on change, then quiescent.
    fake_battery_level = 2;
    p0 = pwm_update_calls;
    wait_first_board_update(p0, &latency);
    assert(latency <= FRAME_LIMIT_MS + 1);
    advance_ms(64 - latency);
    expect_led(EXPECTED_LED_PHYSICAL_1, 255, 0, 0, MAX_CURRENT);
    assert(led_duty(EXPECTED_LED_PHYSICAL_0, 0) == 0);
    p0 = pwm_update_calls;
    s0 = spi_writes;
    advance_ms(IDLE_WINDOW_MS);
    printf("gauge first update: %u ms; idle-window gauge: pwm=%u spi=%u\n", latency,
           pwm_update_calls - p0, spi_writes - s0);
    assert(pwm_update_calls == p0 && spi_writes == s0);
    check_spi_matches_driver();

    fake_battery_level = SNOWFOX_BATTERY_HIDDEN;
    advance_ms(64);
    advance_ms(1100);
    assert(spi_power[0] == 0 && spi_power[1] == 0);
    p0 = pwm_update_calls;
    advance_ms(IDLE_WINDOW_MS);
    assert(pwm_update_calls == p0);
}

static void scenario_first_frame_wake_and_brightness(void) {
    return_to_active_white();
    // All indicators off, sleeping with both LED drivers powered down.
    schedule_timeout_in(100);
    advance_ms(700);
    assert(rgb_suspend_state);
    advance_ms(1100);
    assert(spi_power[0] == 0 && spi_power[1] == 0);
    assert(rgb_suspend_state);

    // Brightness edited while blanked: the first wake frame must use 80.
    requested_val = 80;
    const uint32_t wake_at = now_ms;
    const uint32_t pwm_before = spi_pwm_writes;
    poke();
    while (now_ms < wake_at + 32 && spi_pwm_writes == pwm_before) {
        tick();
    }
    const uint32_t first_frame_ms = now_ms;
    assert(first_frame_ms - wake_at <= FRAME_LIMIT_MS + 1);
    assert(!rgb_suspend_state);
    assert(spi_power[0] && spi_power[1]);
    assert(spi_current_units[0] == 16 && spi_current_units[1] == 16);
    advance_ms(128); // the 120 ms wake fade completes
    for (uint8_t led = 0; led < RGB_MATRIX_LED_COUNT; ++led) {
        expect_led(led, 205, 205, 205, 16);
    }
    check_spi_matches_driver();
    printf("first-frame wake brightness 80: %u ms, pwm=%u bytes=%u\n",
           first_frame_ms - wake_at, spi_pwm_writes - pwm_before, spi_bytes);

    // Restore full brightness and repeat the timeout/power-down cycle with the
    // same output as before sleep: wake must still restore the full frame.
    requested_val = 255;
    poke();
    advance_ms(100);
    expect_led(0, 255, 255, 255, MAX_CURRENT);
    schedule_timeout_in(100);
    advance_ms(700);
    assert(rgb_suspend_state);
    advance_ms(1100);
    assert(spi_power[0] == 0 && spi_power[1] == 0);
    const uint32_t wake2_at = now_ms;
    const uint32_t pwm2_before = spi_pwm_writes;
    poke();
    while (now_ms < wake2_at + 32 && spi_pwm_writes == pwm2_before) {
        tick();
    }
    const uint32_t first2_ms = now_ms;
    assert(first2_ms - wake2_at <= FRAME_LIMIT_MS);
    assert(spi_power[0] && spi_power[1]);
    assert(spi_current_units[0] == MAX_CURRENT && spi_current_units[1] == MAX_CURRENT);
    advance_ms(128);
    for (uint8_t led = 0; led < RGB_MATRIX_LED_COUNT; ++led) {
        expect_led(led, 255, 255, 255, MAX_CURRENT);
    }
    check_spi_matches_driver();
    printf("first-frame wake unchanged output: %u ms\n", first2_ms - wake2_at);

    // Active brightness change still updates on the next QMK frame.
    poke();
    advance_ms(64);
    requested_val = 120;
    advance_ms(32);
    assert(spi_current_units[0] == 20 && spi_current_units[1] == 20);
    for (uint8_t led = 0; led < RGB_MATRIX_LED_COUNT; ++led) {
        expect_led(led, 246, 246, 246, 20);
    }
    check_spi_matches_driver();
    requested_val = 255;
    advance_ms(64);
    check_spi_matches_driver();
}

static void scenario_suspend_wake(void) {
    poke();
    advance_ms(64);
    assert(spi_power[0] && spi_power[1]);
    uint32_t pwm_before = spi_pwm_writes;
    suspend_power_down_kb();
    rgb_matrix_set_suspend_state(true);
    assert(spi_power[0] == 0 && spi_power[1] == 0);
    assert(spi_pwm_writes > pwm_before);
    for (uint8_t chip = 0; chip < CHIP_COUNT; ++chip) {
        for (uint8_t channel = 0; channel < CHANNELS_PER_CHIP; ++channel) {
            assert(spi_pwm[chip][channel] == 0);
        }
    }

    // Time passes in USB suspend without housekeeping task calls.
    now_ms += 100;
    rgb_matrix_set_suspend_state(false);
    suspend_wakeup_init_kb();
    const uint32_t wake_at = now_ms;
    pwm_before = spi_pwm_writes;
    while (now_ms < wake_at + 32 && (spi_pwm_writes == pwm_before || !spi_power[0] || !spi_power[1])) {
        tick();
    }
    assert(now_ms - wake_at <= FRAME_LIMIT_MS);
    assert(spi_power[0] && spi_power[1]);
    assert(spi_current_units[0] == MAX_CURRENT && spi_current_units[1] == MAX_CURRENT);
    for (uint8_t led = 0; led < RGB_MATRIX_LED_COUNT; ++led) {
        expect_led(led, 255, 255, 255, MAX_CURRENT);
    }
    check_spi_matches_driver();
    printf("first-frame suspend resume: %u ms\n", now_ms - wake_at);
}

static void scenario_usb_transition(void) {
    return_to_active_white();
    caps_led = true;
    advance_ms(400);
    expect_led(EXPECTED_LED_CAPS, 255, 0, 0, MAX_CURRENT);
    assert(spi_power[0] && spi_power[1]);

    // USB suspend fades the background and lock lights, then turns drivers off.
    radio_usb_suspended = true;
    advance_ms(32);
    assert(spi_power[0] && spi_power[1]);
    advance_ms(600);
    assert(spi_power[0] == 0 && spi_power[1] == 0);
    for (uint8_t channel = 0; channel < CHANNELS_PER_CHIP; ++channel) {
        assert(spi_pwm[0][channel] == 0 && spi_pwm[1][channel] == 0);
    }

    // Resuming writes the first lit frame promptly, then restores Caps.
    const uint32_t resume_at = now_ms;
    const uint32_t writes_before = spi_pwm_writes;
    radio_usb_suspended = false;
    while (now_ms < resume_at + 32 && spi_pwm_writes == writes_before) {
        tick();
    }
    const uint32_t first_call_ms = now_ms - resume_at;
    assert(first_call_ms <= FRAME_LIMIT_MS + 1);
    advance_ms(400);
    assert(spi_power[0] && spi_power[1]);
    expect_led(EXPECTED_LED_CAPS, 255, 0, 0, MAX_CURRENT);
    check_spi_matches_driver();
    printf("usb resume first update: %u ms\n", first_call_ms);

    // USB plug sweep while awake still drives its 12 ms frames, then stops.
    return_to_active_white();
    poke();
    advance_ms(64);
    usb_connected = true;
    usb_traffic = true;
    advance_ms(260);
    uint32_t p0 = pwm_update_calls;
    start_gap_tracking();
    advance_ms(300);
    const uint32_t sweep_gap = stop_gap_tracking();
    const uint32_t sweep_pwm = pwm_update_calls - p0;
    printf("usb-sweep 300ms: pwm=%u max_gap=%u ms\n", sweep_pwm, sweep_gap);
    assert(sweep_pwm >= 20);
    assert(sweep_gap <= 13);
    usb_connected = false;
    usb_traffic = false;
    advance_ms(32);
    p0 = pwm_update_calls;
    advance_ms(300);
    assert(pwm_update_calls == p0);
    check_spi_matches_driver();
}

static void scenario_reconnect_indicator(void) {
    return_to_active_white();
    // Enter RGB timeout with no indicator; driver powers down after 1 s.
    schedule_timeout_in(100);
    advance_ms(700);
    assert(rgb_suspend_state);
    advance_ms(1100);
    assert(spi_power[0] == 0 && spi_power[1] == 0);

    // A Bluetooth reconnect cue wakes the indicator path with its breath.
    radio_signal = RADIO_LIGHT_CONNECTING;
    const uint32_t link_at = now_ms;
    uint32_t p0 = pwm_update_calls;
    uint32_t latency = 0;
    wait_first_board_update(p0, &latency);
    assert(latency <= FRAME_LIMIT_MS + 1);
    advance_ms(48 - latency);
    printf("reconnect first update: %u ms\n", latency);
    assert(spi_power[0] && spi_power[1]);
    assert(led_duty(EXPECTED_LED_Z, 2) > 0); // blue channel lit
    check_spi_matches_driver();

    // Breath frames continue at the 16 ms service cadence.
    p0 = pwm_update_calls;
    start_gap_tracking();
    advance_ms(300);
    const uint32_t breath_gap = stop_gap_tracking();
    const uint32_t breath_calls = pwm_update_calls - p0;
    printf("radio-breath 300ms: pwm=%u max_gap=%u ms\n", breath_calls, breath_gap);
    assert(breath_calls >= 15);
    assert(breath_gap <= 16);

    // Connected green rise, then OFF release fade, then idle quiescence.
    radio_signal = RADIO_LIGHT_CONNECTED;
    const uint32_t green_at = now_ms;
    advance_ms(260);
    assert(pwm_update_calls > p0);
    assert(now_ms >= green_at);
    expect_led(EXPECTED_LED_Z, 0, 255, 51, MAX_CURRENT);
    radio_signal = RADIO_LIGHT_OFF;
    advance_ms(700);
    advance_ms(1100);
    assert(spi_power[0] == 0 && spi_power[1] == 0);
    p0 = pwm_update_calls;
    uint32_t s0 = spi_writes;
    advance_ms(IDLE_WINDOW_MS);
    printf("idle-window radio-off: pwm=%u spi=%u\n", pwm_update_calls - p0, spi_writes - s0);
    assert(pwm_update_calls == p0 && spi_writes == s0);
    assert(now_ms - link_at > 0);
    check_spi_matches_driver();
}

// ---------------------------------------------------------------------------
// C2: Bluetooth cue release envelope (failed and breathing cues)
// ---------------------------------------------------------------------------

enum {
    EXPECTED_LED_Z_NEIGHBOUR = 41, // Left Shift, same chip as Z
    RADIO_FRAME_MS = 12,
    RELEASE_FADE_MS = 320,
    RELEASE_RETURN_MS = 220,
    // Envelopes ease in perceived lightness (CIE 1931): duty steps are larger
    // near full brightness, and the dim tail reads as dark up to 4 frames early.
    CURVE_DARK_EARLY_MS = 4 * RADIO_FRAME_MS,
    CURVE_MAX_STEP = 64,
    // With RGB enabled the composited frame reaches the SPI at QMK's 16 ms
    // flush, so a 12 ms radio frame can land up to one flush late and two
    // radio frames can share one flush: the 220 ms eased return then moves
    // at most 1.5 x 255 x 24 / 220 = 42 duty per flush.
};

static bool animate_base;

static uint32_t led_light_ch(uint8_t led, uint8_t component) {
    return spi_power[led_chip(led)] ? (uint32_t)led_duty(led, component) * led_units(led) : 0;
}
static bool z_matches_base(void) {
    for (uint8_t c = 0; c < 3; ++c) {
        if (led_light_ch(EXPECTED_LED_Z, c) != led_light_ch(EXPECTED_LED_Z_NEIGHBOUR, c)) return false;
    }
    return true;
}
static bool z_dark(void) {
    return !led_light_ch(EXPECTED_LED_Z, 0) && !led_light_ch(EXPECTED_LED_Z, 1) && !led_light_ch(EXPECTED_LED_Z, 2);
}
// The fade's last sampled flush can land one rounding step above black.
static bool z_near_dark(void) {
    return led_light_ch(EXPECTED_LED_Z, 0) <= 2u * MAX_CURRENT && led_light_ch(EXPECTED_LED_Z, 1) <= 2u * MAX_CURRENT &&
           led_light_ch(EXPECTED_LED_Z, 2) <= 2u * MAX_CURRENT;
}

typedef struct {
    uint32_t first_light[3];   // Z light on the first tick after the cue ends
    uint32_t dark_from;        // first tick (relative) with Z fully dark
    uint32_t base_from;        // first tick from which Z stays equal to the base
    uint32_t max_step;         // largest per-tick change of Z duty on any channel
    uint32_t power_on;         // driver power-on writes during the release window
    bool cue_colour_after_dark; // the cue colour reappeared after the dark point
} release_trace_t;

static uint32_t power_on_writes(void) {
    static uint8_t seen[2];
    uint32_t events = 0;
    for (uint8_t chip = 0; chip < 2; ++chip) {
        if (spi_power[chip] && !seen[chip]) ++events;
        seen[chip] = spi_power[chip];
    }
    return events;
}

static void animate_tick(void) {
    if (animate_base) {
        base_red = (uint8_t)(now_ms * 3);
        base_green = (uint8_t)(255 - now_ms * 5);
        base_blue = (uint8_t)(now_ms * 7 + 40);
    }
    tick();
}

static release_trace_t trace_release(uint32_t window_ms) {
    release_trace_t t = {0};
    uint8_t previous[3] = {led_duty(EXPECTED_LED_Z, 0), led_duty(EXPECTED_LED_Z, 1), led_duty(EXPECTED_LED_Z, 2)};
    (void)power_on_writes();
    radio_signal = RADIO_LIGHT_OFF;
    t.dark_from = t.base_from = UINT32_MAX;
    for (uint32_t ms = 1; ms <= window_ms; ++ms) {
        animate_tick();
        t.power_on += power_on_writes();
        for (uint8_t c = 0; c < 3; ++c) {
            if (ms == 1) t.first_light[c] = led_light_ch(EXPECTED_LED_Z, c);
            const uint8_t duty = led_duty(EXPECTED_LED_Z, c);
            const uint32_t step = duty > previous[c] ? duty - previous[c] : previous[c] - duty;
            if (!animate_base) t.max_step = MAX(t.max_step, step);
            previous[c] = duty;
        }
        if (t.dark_from == UINT32_MAX && z_near_dark()) t.dark_from = ms;
        if (z_matches_base()) {
            if (t.base_from == UINT32_MAX) t.base_from = ms;
        } else {
            t.base_from = UINT32_MAX;
        }
        if (t.dark_from != UINT32_MAX && !z_matches_base() && led_duty(EXPECTED_LED_Z, 2) > led_duty(EXPECTED_LED_Z, 1) + 64) {
            t.cue_colour_after_dark = true;
        }
    }
    return t;
}

static void radio_settle(snowfox_radio_light_t signal, uint32_t ms) {
    radio_signal = signal;
    for (uint32_t i = 0; i < ms; ++i) animate_tick();
}

static void scenario_radio_release_envelope(void) {
    return_to_active_white();
    radio_active_slot = 1;

    // Failed (steady red) over a white base: fade from the displayed red,
    // dark by 320 ms, live base back by 540 ms, no one-frame jump.
    radio_settle(RADIO_LIGHT_FAILED, 400);
    expect_led(EXPECTED_LED_Z, 255, 0, 0, MAX_CURRENT);
    release_trace_t t = trace_release(800);
    printf("release failed: first red=%u dark@%u base@%u max_step=%u\n", t.first_light[0], t.dark_from,
           t.base_from, t.max_step);
    assert(t.first_light[0] >= 200u * MAX_CURRENT && !t.first_light[1] && !t.first_light[2]);
    assert(t.dark_from >= RELEASE_FADE_MS - CURVE_DARK_EARLY_MS && t.dark_from <= RELEASE_FADE_MS + RADIO_FRAME_MS + FRAME_LIMIT_MS);
    assert(t.base_from <= RELEASE_FADE_MS + RELEASE_RETURN_MS + RADIO_FRAME_MS + FRAME_LIMIT_MS);
    assert(t.base_from > RELEASE_FADE_MS + RELEASE_RETURN_MS - 2 * RADIO_FRAME_MS);
    assert(t.max_step <= CURVE_MAX_STEP);

    // Connecting breath released at its peak: fades from the displayed blue.
    radio_settle(RADIO_LIGHT_OFF, 700);
    radio_settle(RADIO_LIGHT_CONNECTING, 340); // 320 ms rise, inside the 48 ms peak
    assert(led_duty(EXPECTED_LED_Z, 2) == 255);
    t = trace_release(800);
    printf("release connecting@peak: first blue=%u dark@%u base@%u max_step=%u\n", t.first_light[2],
           t.dark_from, t.base_from, t.max_step);
    assert(t.first_light[2] >= 200u * MAX_CURRENT && t.first_light[0] == 0);
    assert(t.dark_from >= RELEASE_FADE_MS - CURVE_DARK_EARLY_MS && t.dark_from <= RELEASE_FADE_MS + RADIO_FRAME_MS + FRAME_LIMIT_MS);
    assert(t.base_from <= RELEASE_FADE_MS + RELEASE_RETURN_MS + RADIO_FRAME_MS + FRAME_LIMIT_MS);
    assert(t.max_step <= CURVE_MAX_STEP);

    // Connecting breath released inside its dark trough: there is nothing to
    // fade, so the live base returns at once over 220 ms and no blue reappears.
    radio_settle(RADIO_LIGHT_OFF, 700);
    radio_settle(RADIO_LIGHT_CONNECTING, 700); // 688-720 ms is the owned black trough
    assert(z_dark());
    t = trace_release(800);
    printf("release connecting@trough: dark@%u base@%u max_step=%u\n", t.dark_from, t.base_from, t.max_step);
    assert(t.dark_from == 1);
    assert(t.base_from <= RELEASE_RETURN_MS + RADIO_FRAME_MS + FRAME_LIMIT_MS && t.base_from > RELEASE_RETURN_MS - 2 * RADIO_FRAME_MS);
    assert(!t.cue_colour_after_dark && t.max_step <= CURVE_MAX_STEP);

    // Pairing breath released during its first rise, while it is still blending
    // in over the base: it blends straight back without going through black.
    radio_settle(RADIO_LIGHT_OFF, 700);
    radio_settle(RADIO_LIGHT_PAIRING, 120);
    assert(led_duty(EXPECTED_LED_Z, 2) == 255);
    assert(led_duty(EXPECTED_LED_Z, 0) > 0 && led_duty(EXPECTED_LED_Z, 0) < 255);
    t = trace_release(800);
    assert(t.dark_from == UINT32_MAX);
    assert(t.base_from <= RELEASE_FADE_MS + RADIO_FRAME_MS + FRAME_LIMIT_MS);
    assert(t.max_step <= CURVE_MAX_STEP);

    // Existing green and orange releases are unchanged: 320 + 220 ms.
    radio_settle(RADIO_LIGHT_OFF, 700);
    radio_settle(RADIO_LIGHT_DISCONNECTED, 300);
    t = trace_release(800);
    assert(t.dark_from >= RELEASE_FADE_MS - CURVE_DARK_EARLY_MS && t.dark_from <= RELEASE_FADE_MS + RADIO_FRAME_MS + FRAME_LIMIT_MS);
    assert(t.base_from <= RELEASE_FADE_MS + RELEASE_RETURN_MS + RADIO_FRAME_MS + FRAME_LIMIT_MS);

    // A new signal mid-fade replaces the release at once (no red lingers).
    radio_settle(RADIO_LIGHT_OFF, 700);
    radio_settle(RADIO_LIGHT_FAILED, 300);
    radio_settle(RADIO_LIGHT_OFF, 100);
    assert(led_duty(EXPECTED_LED_Z, 0) > 100 && !z_matches_base());
    radio_settle(RADIO_LIGHT_CONNECTING, FRAME_LIMIT_MS + 1); // next QMK flush
    assert(led_duty(EXPECTED_LED_Z, 0) == 0 && led_duty(EXPECTED_LED_Z, 1) <= led_duty(EXPECTED_LED_Z, 2));
    // Fast reversal: OFF and back to FAILED within one frame shows full red.
    radio_settle(RADIO_LIGHT_FAILED, 200);
    radio_settle(RADIO_LIGHT_OFF, 1);
    radio_settle(RADIO_LIGHT_FAILED, FRAME_LIMIT_MS + 1);
    expect_led(EXPECTED_LED_Z, 255, 0, 0, MAX_CURRENT);

    // A slot change mid-release finishes the fade on the old key and never
    // paints the fading colour on the new slot.
    radio_settle(RADIO_LIGHT_OFF, 1);
    radio_settle(RADIO_LIGHT_OFF, 100);
    radio_active_slot = 2;
    advance_ms(FRAME_LIMIT_MS + 1);
    assert(!z_matches_base() && led_duty(EXPECTED_LED_Z, 0) > 0 && !led_duty(EXPECTED_LED_Z, 2));
    for (uint8_t c = 0; c < 3; ++c) {
        assert(led_light_ch(EXPECTED_LED_X, c) == led_light_ch(EXPECTED_LED_Z_NEIGHBOUR, c));
    }
    advance_ms(600);
    assert(z_matches_base());
    radio_active_slot = 1;
    advance_ms(700);

    // Animated base: the return lands on the live, changing base.
    animate_base = true;
    radio_settle(RADIO_LIGHT_FAILED, 300);
    t = trace_release(800);
    assert(t.dark_from >= RELEASE_FADE_MS - CURVE_DARK_EARLY_MS && t.dark_from <= RELEASE_FADE_MS + RADIO_FRAME_MS + FRAME_LIMIT_MS);
    assert(t.base_from <= RELEASE_FADE_MS + RELEASE_RETURN_MS + FRAME_LIMIT_MS + RADIO_FRAME_MS);
    animate_base = false;
    base_red = base_green = base_blue = 255;

    // RGB off and RGB zero: the release fades to black and the drivers then
    // power down; nothing is lit after the fade.
    for (uint8_t mode = 0; mode < 2; ++mode) {
        return_to_active_white();
        if (mode) {
            requested_val = 0;
        } else {
            rgb_enabled = false;
        }
        radio_settle(RADIO_LIGHT_FAILED, 300);
        assert(led_duty(EXPECTED_LED_Z, 0) == 255);
        t = trace_release(800);
        assert(t.first_light[0] >= 200u * MAX_CURRENT);
        assert(t.dark_from <= RELEASE_FADE_MS + RADIO_FRAME_MS + FRAME_LIMIT_MS);
        assert(!t.cue_colour_after_dark);
        advance_ms(1100);
        assert(spi_power[0] == 0 && spi_power[1] == 0);
        const uint32_t s0 = spi_writes;
        advance_ms(IDLE_WINDOW_MS);
        assert(spi_writes == s0);
    }

    // USB sleep starting mid-release ends the release: the drivers turn off
    // and are not woken again by the tail.
    return_to_active_white();
    radio_settle(RADIO_LIGHT_FAILED, 300);
    radio_settle(RADIO_LIGHT_OFF, 100);
    radio_usb_suspended = true;
    advance_ms(FRAME_LIMIT_MS + 1);
    assert(z_matches_base() || z_dark()); // the cue ends on the next frame
    advance_ms(320);
    assert(spi_power[0] == 0 && spi_power[1] == 0);
    (void)power_on_writes();
    uint32_t woke = 0;
    for (uint32_t ms = 0; ms < 1200; ++ms) {
        tick();
        woke += power_on_writes();
    }
    assert(woke == 0);
    radio_usb_suspended = false;

    // 32-bit and 16-bit timer wrap inside the release.
    return_to_active_white();
    radio_settle(RADIO_LIGHT_OFF, 700);
    now_ms = UINT32_MAX - 1000;
    poke();
    advance_ms(400);
    radio_settle(RADIO_LIGHT_FAILED, 400);
    t = trace_release(800);
    assert(now_ms < 1000); // the release crossed the wrap
    assert(t.first_light[0] >= 200u * MAX_CURRENT);
    assert(t.dark_from >= RELEASE_FADE_MS - CURVE_DARK_EARLY_MS && t.dark_from <= RELEASE_FADE_MS + RADIO_FRAME_MS + FRAME_LIMIT_MS);
    assert(t.base_from <= RELEASE_FADE_MS + RELEASE_RETURN_MS + RADIO_FRAME_MS + FRAME_LIMIT_MS);
    check_spi_matches_driver();
}

int main(void) {
    memset(&snowfox_fake_usb_regs, 0, sizeof(snowfox_fake_usb_regs));
    memset(matrix_rows, 0, sizeof(matrix_rows));
    default_layer_state = (layer_state_t)1u << SNOWFOX_WINDOWS;
    reset_slot_counters();
    rgb_matrix_driver.init();
    assert(spi_current_units[0] == MIN_CURRENT && spi_current_units[1] == MIN_CURRENT);
    assert(spi_power[0] == 0 && spi_power[1] == 0);
    assert(spi_current_writes == 2);
    assert(g_led_config.matrix_co[2][0] == EXPECTED_LED_CAPS);
    assert(g_led_config.matrix_co[3][2] == EXPECTED_LED_Z);
    assert(g_led_config.matrix_co[6][7] == EXPECTED_LED_F_ROW);
    assert(g_led_config.matrix_co[0][1] == EXPECTED_LED_PHYSICAL_1);

    // First active frame after boot.
    poke();
    advance_ms(64);
    assert(!rgb_suspend_state);
    assert(qmk_frame_calls >= 4);
    check_spi_matches_driver();

    scenario_idle_windows_with_static_indicator();
    scenario_animation_and_override();
    scenario_first_frame_wake_and_brightness();
    scenario_suspend_wake();
    scenario_usb_transition();
    scenario_reconnect_indicator();
    scenario_radio_release_envelope();
    return_to_active_white();

    assert(eeconfig_writes == 0);
    assert(hid_writes == 0);
    assert(radio_writes == 0);
    printf("spi stream hash: %08x\n", spi_stream_hash);
    puts("Snowfox idle lighting work checks passed.");
    return 0;
}

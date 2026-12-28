// SPDX-License-Identifier: GPL-2.0-or-later
/* Native production-path status-lighting suite.
 *
 * Compiles the real board radio.c, indicators.c and sled1734x.c in one
 * translation unit. radio.c talks to a scripted fake factory radio over the
 * fake UART; indicators.c consumes the real snowfox_radio_light(); the real
 * SLED1734x compositor writes into an SPI capture that records PWM duty,
 * per-chip current and driver power. The clock, QMK effect cadence, USB
 * state and battery gauge/warning values are simulated at the perimeter.
 *
 * Each scenario also folds the radio-visible behaviour (UART commands,
 * module lines, HID frames and EEPROM writes, with timestamps) into an
 * FNV-1a trace hash that is printed, so lighting-only changes can be shown
 * not to change radio behaviour under identical stimuli.
 *
 * No device I/O or physical observation is implied.
 */

#define _POSIX_C_SOURCE 200809L

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>

// unistd.h would declare link(), which radio.c uses as a file-scope name.
pid_t fork(void);
void _exit(int status);

#include "quantum.h"
#include "bluetooth.h"
#include "snowfox.h"
#include "radio.h"
#include "sled1734x.h"
#include "battery_warning.h"
#include "test_battery_dimming.d/board_led_map.h"

// The real QMK lightness table the board build links.
#define USE_CIE1931_CURVE
#include "../../quantum/led_tables.c"
#include "../../keyboards/kemove/snowfox/v1_5/radio.c"
#include "../../keyboards/kemove/snowfox/v1_5/indicators.c"
#include "../../keyboards/kemove/snowfox/v1_5/sled1734x.c"

// Independent expected destinations from the v0.9.8 board map.
enum expected_led_indices {
    EXPECTED_LED_PHYSICAL_1 = 1,
    EXPECTED_LED_PHYSICAL_2 = 2,
    EXPECTED_LED_PHYSICAL_0 = 10,
    EXPECTED_LED_Z = 42,
    EXPECTED_LED_X = 43,
    EXPECTED_LED_C = 44,
};

enum {
    FRAME_LIMIT_MS = 16,
    RGB_IDLE_DEFAULT_MS = 180000,
    T_FEEDBACK_MS = 1600,
    T_LINK_TIMEOUT_MS = 12000,
    T_RADIO_SETTLE_MS = 1800,
    T_ATTENTION_MS = 10000,
};

// ---------------------------------------------------------------------------
// Fake perimeter state
// ---------------------------------------------------------------------------

static uint32_t now_ms;
static uint32_t last_activity_ms; // QMK starts the matrix activity clock at 0 (boot)
static uint32_t boot_origin;      // boot time; non-zero to run across the 32-bit wrap
// SNOWFOX_TRACE_ONLY=1 records radio traces with lighting assertions disabled,
// so a baseline trace can be captured on firmware that predates a lighting fix.
static bool lighting_checks = true;
#define LIGHT_ASSERT(cond) \
    do {                   \
        if (lighting_checks) assert(cond); \
    } while (0)
static bool usb_connected;
static bool usb_power;
static bool fn_held;
static bool caps_led;
static bool rgb_enabled = true;
static bool rgb_suspend_state;
static uint8_t requested_val = 255;
static uint8_t base_red = 255, base_green = 255, base_blue = 255;
static matrix_row_t matrix_rows[MATRIX_ROWS];
static uint32_t eeprom_kb;
static uint32_t eeprom_writes;
layer_state_t default_layer_state;
snowfox_fake_usb_regs_t snowfox_fake_usb_regs;
USBDriver USB_DRIVER;
SerialDriver SD1;
SPIDriver SPID1;

// Injected battery gauge and advisory perimeter (real battery_warning.h frame).
static snowfox_gauge_status_t fake_gauge_status = SNOWFOX_GAUGE_STATUS_OFF;
static uint8_t fake_gauge_level = SNOWFOX_BATTERY_HIDDEN;
static snowfox_battery_warning_t fake_warning;
static bool fake_warning_armed;

uint8_t snowfox_battery_level(void) { return fake_gauge_level; }
bool snowfox_battery_gliding(void) { return false; }
snowfox_gauge_status_t snowfox_battery_gauge_status(void) { return fake_gauge_status; }
int16_t snowfox_battery_warning(bool allowed) {
    if (!fake_warning_armed) return -1;
    return snowfox_battery_warning_frame(&fake_warning, now_ms, allowed && !usb_connected);
}

// ---------------------------------------------------------------------------
// Radio-visible trace (lighting-independent)
// ---------------------------------------------------------------------------

static uint32_t trace_hash = 2166136261u;
static uint32_t trace_events;
static void trace_bytes(const void *data, size_t length) {
    const uint8_t *bytes = data;
    for (size_t i = 0; i < length; ++i) {
        trace_hash = (trace_hash ^ bytes[i]) * 16777619u;
    }
}
static void trace_event(char kind, const void *data, size_t length) {
    const uint32_t since_boot = now_ms - boot_origin;
    trace_bytes(&kind, 1);
    trace_bytes(&since_boot, sizeof(since_boot));
    trace_bytes(data, length);
    ++trace_events;
}
static void trace_reset(void) {
    trace_hash = 2166136261u;
    trace_events = 0;
}

// ---------------------------------------------------------------------------
// Scripted fake factory radio on the UART
// ---------------------------------------------------------------------------

enum { RX_CAPACITY = 64, LINE_CAPACITY = 24 };
typedef struct {
    uint32_t due;
    char line[LINE_CAPACITY];
} rx_entry_t;
static rx_entry_t rx_queue[RX_CAPACITY];
static uint8_t rx_count;
static const char *rx_current;
static bool host_present[4];
static uint8_t module_slot;
static uint32_t conn_commands, slot_commands, disconnect_commands, hid_frames;
static uint32_t last_conn_at;

static void module_reply(uint32_t delay, const char *line) {
    assert(rx_count < RX_CAPACITY);
    rx_entry_t *entry = &rx_queue[rx_count++];
    entry->due = now_ms + delay;
    snprintf(entry->line, sizeof(entry->line), "%s\r\n", line);
}

static void module_cancel_pending(void) {
    rx_count = 0;
    rx_current = NULL;
}

void sdWriteI(SerialDriver *driver, const uint8_t *data, size_t length) {
    (void)driver;
    if (length >= 7 && !memcmp(data, "AT+HID=", 7)) {
        ++hid_frames;
        trace_event('H', data, length);
        return;
    }
    trace_event('T', data, length);
    if (length >= 12 && !memcmp(data, "AT+KEYBOARD=", 12)) {
        ++slot_commands;
        module_slot = data[12] - '0';
        char line[16];
        snprintf(line, sizeof(line), "+KEYBOARD:%u", module_slot);
        module_reply(30, line);
        module_reply(30, "OK");
    } else if (length == 9 && !memcmp(data, "AT+CONN\r\n", 9)) {
        ++conn_commands;
        last_conn_at = now_ms;
        module_reply(40, "+EVENT:40");
        if (host_present[module_slot]) {
            module_reply(1500, "+EVENT:04");
        }
    } else if (length == 12 && !memcmp(data, "AT+DISCONN\r\n", 12)) {
        ++disconnect_commands;
        module_cancel_pending();
        module_reply(20, "OK");
        module_reply(40, "+EVENT:08");
    } else if (length == 13 && !memcmp(data, "AT+DISCOVER\r\n", 13)) {
        module_reply(30, "+EVENT:02");
    }
}

size_t oqGetEmptyI(const output_queue_t *queue) {
    (void)queue;
    return 48; // rules.mk SERIAL_BUFFERS_SIZE
}

msg_t sdGetTimeout(SerialDriver *driver, sysinterval_t timeout) {
    (void)driver;
    (void)timeout;
    if (!rx_current) {
        if (!rx_count || rx_queue[0].due > now_ms) return -1;
        trace_event('R', rx_queue[0].line, strlen(rx_queue[0].line));
        rx_current = rx_queue[0].line;
    }
    const char value = *rx_current++;
    if (!*rx_current) {
        memmove(rx_queue, rx_queue + 1, (size_t)(rx_count - 1) * sizeof(rx_queue[0]));
        --rx_count;
        rx_current = NULL;
    }
    return (uint8_t)value;
}

void sdStart(SerialDriver *driver, const SerialConfig *config) {
    (void)driver;
    (void)config;
}
void sdStop(SerialDriver *driver) { (void)driver; }
void chSysLock(void) {}
void chSysUnlock(void) {}

// ---------------------------------------------------------------------------
// SPI capture (framed by the SLED chip-select lines)
// ---------------------------------------------------------------------------

enum { SPI_CAPTURE_MAX = 160 };
static bool spi_tx_active;
static uint8_t spi_tx_chip;
static uint8_t spi_tx_buf[SPI_CAPTURE_MAX];
static size_t spi_tx_len;
static uint8_t spi_power[2];
static uint8_t spi_current_units[2];
static uint8_t spi_pwm[2][144];
static uint32_t spi_power_on_events;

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
    if (page == 0x0B && reg == 0x0A) {
        assert(count == 1);
        if (data[0] && !spi_power[spi_tx_chip]) ++spi_power_on_events;
        spi_power[spi_tx_chip] = data[0];
    } else if (page == 0x0B && reg == 0x0F) {
        assert(count == 1 && (data[0] & 0x80));
        spi_current_units[spi_tx_chip] = (data[0] & 0x3F) + MIN_CURRENT;
    } else if (page == 0x00 && reg >= 0x24 && reg <= 0x24 + 143) {
        const size_t start = reg - 0x24;
        assert(start + count <= 144);
        memcpy(&spi_pwm[spi_tx_chip][start], data, count);
    }
}

void palClearLine(ioline_t line) {
    if (line != A19 && line != B16) return;
    assert(!spi_tx_active);
    spi_tx_active = true;
    spi_tx_chip = line == A19 ? 0 : 1;
    spi_tx_len = 0;
}
void palSetLine(ioline_t line) {
    if (line != A19 && line != B16) return;
    if (spi_tx_active) {
        spi_capture_finish();
        spi_tx_active = false;
    }
}
void palSetLineMode(ioline_t line, uint32_t mode) {
    (void)line;
    (void)mode;
}
void spiStart(SPIDriver *spip, const SPIConfig *config) {
    (void)spip;
    (void)config;
}
void spiSend(SPIDriver *spip, size_t n, const void *txbuf) {
    (void)spip;
    assert(spi_tx_active && spi_tx_len + n <= sizeof(spi_tx_buf));
    memcpy(&spi_tx_buf[spi_tx_len], txbuf, n);
    spi_tx_len += n;
}

// ---------------------------------------------------------------------------
// Clock, QMK and host perimeter
// ---------------------------------------------------------------------------

uint32_t timer_read32(void) { return now_ms; }
uint16_t timer_read(void) { return (uint16_t)now_ms; }
uint32_t timer_elapsed32(uint32_t timestamp) { return now_ms - timestamp; }
uint16_t timer_elapsed(uint16_t timestamp) { return (uint16_t)(timer_read() - timestamp); }
uint32_t last_matrix_activity_elapsed(void) { return now_ms - last_activity_ms; }
void wait_ms(uint32_t ms) { (void)ms; }
bool layer_state_is(uint8_t layer) { return layer == SNOWFOX_FN && fn_held; }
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
led_t host_keyboard_led_state(void) { return (led_t){.caps_lock = caps_led}; }
uint32_t eeconfig_read_kb(void) { return eeprom_kb; }
void eeconfig_update_kb(uint32_t value) {
    eeprom_kb = value;
    ++eeprom_writes;
    trace_event('E', &value, sizeof(value));
}
bool usb_connected_state(void) { return usb_connected; }
bool snowfox_usb_power_present(void) { return usb_power; }
connection_host_t connection_get_host_raw(void) { return CONNECTION_HOST_AUTO; }
void usbWakeupHost(USBDriver *driver) { (void)driver; }
void suspend_power_down_user(void) {}
void suspend_wakeup_init_user(void) {}

uint8_t rgb_matrix_get_val(void) { return requested_val; }
void rgb_matrix_set_color_all(uint8_t red, uint8_t green, uint8_t blue) {
    rgb_matrix_driver.set_color_all(red, green, blue);
}
static uint32_t board_flushes;
void rgb_matrix_update_pwm_buffers(void) {
    ++board_flushes;
    rgb_matrix_driver.flush();
}
void rgb_matrix_set_suspend_state(bool suspend) {
    if (suspend && !rgb_suspend_state) {
        rgb_matrix_driver.set_color_all(0, 0, 0);
        rgb_matrix_driver.flush();
    }
    rgb_suspend_state = suspend;
}
bool rgb_matrix_get_suspend_state(void) { return rgb_suspend_state; }
bool rgb_matrix_is_enabled(void) { return rgb_enabled; }

// ---------------------------------------------------------------------------
// Frame helpers
// ---------------------------------------------------------------------------

static uint8_t scale(uint8_t base, uint8_t val) { return (uint16_t)base * val / 255u; }

static void qmk_render_frame(void) {
    if (rgb_enabled && !rgb_suspend_state) {
        rgb_matrix_driver.set_color_all(scale(base_red, requested_val), scale(base_green, requested_val),
                                        scale(base_blue, requested_val));
    } else {
        rgb_matrix_driver.set_color_all(0, 0, 0);
    }
    rgb_matrix_driver.flush();
}

// A position without a light must fail the test, not read past the table.
static uint8_t led_chip(uint8_t led) {
    assert(led < RGB_MATRIX_LED_COUNT);
    return red_channel[led] / CHANNELS_PER_CHIP;
}
static uint8_t led_sink(uint8_t led) { return red_channel[led] % CHANNELS_PER_CHIP; }
static uint8_t led_duty(uint8_t led, uint8_t component) {
    return spi_pwm[led_chip(led)][led_sink(led) + 12 * component];
}
static uint8_t led_units(uint8_t led) { return spi_current_units[led_chip(led)]; }
// Emitted light on one channel in duty * current units, comparable across currents.
static uint32_t led_light(uint8_t led, uint8_t component) {
    return spi_power[led_chip(led)] ? (uint32_t)led_duty(led, component) * led_units(led) : 0;
}
static bool led_dark(uint8_t led) {
    return !led_light(led, 0) && !led_light(led, 1) && !led_light(led, 2);
}
static bool any_power(void) { return spi_power[0] || spi_power[1]; }
enum { EXPECTED_LED_Z_NEIGHBOUR = 41 }; // Left Shift, same chip as Z
static bool led_matches_base(uint8_t led) {
    for (uint8_t c = 0; c < 3; ++c) {
        if (led_light(led, c) != led_light(EXPECTED_LED_Z_NEIGHBOUR, c)) return false;
    }
    return true;
}

static uint32_t emitted_load(void) {
    uint32_t load = 0;
    for (uint8_t chip = 0; chip < CHIP_COUNT; ++chip) {
        uint16_t sum = 0;
        for (uint8_t channel = 0; channel < CHANNELS_PER_CHIP; ++channel) sum += spi_pwm[chip][channel];
        load += (uint32_t)sum * spi_current_units[chip];
    }
    return load;
}

static void check_spi_matches_driver(void) {
    assert(!spi_tx_active);
    for (uint8_t chip = 0; chip < CHIP_COUNT; ++chip) {
        assert(spi_current_units[chip] == current[chip]);
        for (uint8_t channel = 0; channel < CHANNELS_PER_CHIP; ++channel) {
            assert(spi_pwm[chip][channel] == sent[chip][channel]);
        }
    }
    assert(powered == (spi_power[0] && spi_power[1]));
    if (powered) assert(lighting_load == emitted_load());
}

static void tick(void) {
    ++now_ms;
    if (now_ms % FRAME_LIMIT_MS == 0 && rgb_enabled && !rgb_suspend_state) {
        qmk_render_frame(); // rgb_matrix_task runs inside keyboard_task
    }
    bluetooth_task();      // end of keyboard_task
    snowfox_lighting_task(); // housekeeping_task_kb after the battery task
    assert(!spi_tx_active);
}

static void advance_ms(uint32_t ms) {
    const uint32_t target = now_ms + ms;
    while (now_ms != target) tick();
}

// A physical key press: matrix activity plus the board's radio keypress hook.
static void physical_press(void) {
    last_activity_ms = now_ms;
    snowfox_radio_keypress();
}

static void boot(uint8_t saved_slot, bool battery) {
    now_ms = boot_origin;
    last_activity_ms = boot_origin;
    usb_connected = usb_power = !battery;
    eeprom_kb = SNOWFOX_RADIO_SETTINGS | saved_slot | SNOWFOX_GAUGE_READY | SNOWFOX_PROFILE_READY;
    default_layer_state = (layer_state_t)1u << SNOWFOX_WINDOWS;
    rgb_matrix_driver.init();
    bluetooth_init();
    trace_reset();
}

// Per-tick observation of one cue key over an interval.
typedef struct {
    uint32_t lit_ms, power_on, max_red, max_blue, frames_jump;
    uint32_t first_lit_at, last_lit_at;
} cue_stats_t;

static void observe_ms(uint32_t ms, uint8_t led, cue_stats_t *stats) {
    const uint32_t power0 = spi_power_on_events;
    for (uint32_t i = 0; i < ms; ++i) {
        tick();
        if (!led_dark(led)) {
            if (!stats->lit_ms) stats->first_lit_at = now_ms;
            stats->last_lit_at = now_ms;
            ++stats->lit_ms;
        }
        stats->max_red = MAX(stats->max_red, led_light(led, 0));
        stats->max_blue = MAX(stats->max_blue, led_light(led, 2));
    }
    stats->power_on += spi_power_on_events - power0;
}

// Golden radio traces recorded on the S08 baseline (C0, before C2/C3). A
// lighting change must leave UART commands, module lines, HID frames and
// EEPROM writes byte- and millisecond-identical under the same stimuli.
static void check_trace(const char *name, uint32_t events, uint32_t hash) {
    printf("    trace %-34s events=%u hash=%08x%s\n", name, trace_events, trace_hash, events ? "" : " UNPINNED");
    assert(events != 0); // every trace must be pinned to a recorded baseline
    assert(trace_events == events && trace_hash == hash);
}
// C3 stimuli recorded on the pre-C3 (C2) radio with SNOWFOX_TRACE_ONLY=1.
#define C3_TRACE_BOUNDARY 12, 0x0e8dcf86u
#define C3_TRACE_LATE 12, 0x94244377u
#define C3_TRACE_LATE_EXPLICIT 24, 0x357855d4u
static const uint32_t c3_trace_returns[][2] = {
    {8, 0x9aaf11eau}, {8, 0x9aaf11eau}, {11, 0x82cb72c5u}, {19, 0xadf55488u}};
#define C3_TRACE_RETURNS(mode) c3_trace_returns[mode][0], c3_trace_returns[mode][1]

// C2 (was: red cut straight to the live base in one tick, recorded at C0):
// the tick after the last full red is still a dimmer pure red, not the base.
#define RED_RELEASE_EXPECT(after, final)                                              \
    do {                                                                              \
        assert((after)[0] > 0 && (after)[0] < 255u * MAX_CURRENT);                    \
        assert((after)[1] == 0 && (after)[2] == 0);                                   \
        assert((after)[0] != (final)[0] || (after)[1] != (final)[1] || (after)[2] != (final)[2]); \
    } while (0)

// ---------------------------------------------------------------------------
// C0 baseline: unattended automatic reconnect on battery, missing host
// ---------------------------------------------------------------------------

static void scenario_unattended_missing_host(bool rgb_on) {
    memset(host_present, 0, sizeof(host_present));
    module_cancel_pending();
    rgb_enabled = rgb_on;
    base_red = base_green = base_blue = 255;
    requested_val = 255;
    rgb_suspend_state = false;
    boot(1, true);

    // Boot restore reaches slot 1 and starts the first AT+CONN; the cue shows
    // on Z inside the boot attention window (power switch, no key yet).
    cue_stats_t boot_stats = {0};
    observe_ms(T_RADIO_SETTLE_MS + 200, EXPECTED_LED_Z, &boot_stats);
    assert(slot_commands == 1 && conn_commands == 1);
    assert(snowfox_radio_light(false) == RADIO_LIGHT_CONNECTING);
    assert(boot_stats.max_blue > 0);

    // 12 s link timeout: red failure feedback for 1.6 s on Z.
    const uint32_t first_conn = last_conn_at;
    while (now_ms < first_conn + T_LINK_TIMEOUT_MS - 1) tick();
    assert(snowfox_radio_light(false) == RADIO_LIGHT_CONNECTING);
    tick();
    assert(snowfox_radio_light(false) == RADIO_LIGHT_FAILED);
    const uint32_t failed_at = now_ms;
    // C3 (was at C0: full red on Z for 1.6 s, then a one-tick cut): the boot
    // attempt is automatic and nobody has touched a key for ~14 s, so its
    // failure stays dark. Z shows the live base (white, or black with RGB off).
    LIGHT_ASSERT(last_matrix_activity_elapsed() >= T_ATTENTION_MS);
    while (now_ms < failed_at + T_FEEDBACK_MS + 600) {
        tick();
        if (now_ms > failed_at + FRAME_LIMIT_MS + 12) LIGHT_ASSERT(led_matches_base(EXPECTED_LED_Z));
    }

    // Steady backoff: run until the RGB idle timeout has blanked the base and
    // the retry delay has reached 48 s, then measure two full cycles.
    while (now_ms < RGB_IDLE_DEFAULT_MS + 60000) tick();
    assert(rgb_on ? rgb_suspend_state : true);
    const uint32_t conn0 = conn_commands;
    cue_stats_t unattended = {0};
    observe_ms(2 * 60000, EXPECTED_LED_Z, &unattended);
    const uint32_t attempts = conn_commands - conn0;
    printf("    unattended rgb=%s: attempts=%u lit=%u ms of 120000 power_on=%u max_red=%u max_blue=%u\n",
           rgb_on ? "idle" : "off", attempts, unattended.lit_ms, unattended.power_on, unattended.max_red,
           unattended.max_blue);
    assert(attempts == 2); // 48 s wait + 12 s attempt per cycle
    // C3 (was at C0: every attempt woke the drivers from off and lit Z blue,
    // then red, about 25.6 s in 120 s): headless retries stay dark and never
    // power the drivers back on.
    LIGHT_ASSERT(unattended.power_on == 0);
    LIGHT_ASSERT(unattended.lit_ms == 0 && unattended.max_blue == 0 && unattended.max_red == 0);
    LIGHT_ASSERT(!any_power());
    assert(hid_frames == 0);
    check_trace(rgb_on ? "unattended_missing_host_idle" : "unattended_missing_host_off", 22, 0x361ffecbu);
}

// ---------------------------------------------------------------------------
// C0 baseline: attended explicit selection of a missing host, and a
// connected host's input reports
// ---------------------------------------------------------------------------

static void connect_slot1_present(void) {
    memset(host_present, 0, sizeof(host_present));
    host_present[1] = true;
    module_cancel_pending();
    rgb_enabled = true;
    requested_val = 255;
    base_red = base_green = base_blue = 255;
    rgb_suspend_state = false;
    boot(1, true);
    while (!bluetooth_is_connected() && now_ms < 6000) tick();
    assert(bluetooth_is_connected());
    advance_ms(T_FEEDBACK_MS + 600); // green feedback and its release are over
    assert(snowfox_radio_light(false) == RADIO_LIGHT_OFF);
}

static void scenario_explicit_missing_host(void) {
    connect_slot1_present();
    const uint32_t ee0 = eeprom_writes;
    // Fn+X tap at t: the user selects slot 2, whose host is missing.
    physical_press();
    fn_held = true;
    snowfox_radio_slot_key(2, true);
    advance_ms(60);
    snowfox_radio_slot_key(2, false);
    advance_ms(40);
    fn_held = false;
    assert(eeprom_writes == ee0 + 1); // the selection is the user's write
    cue_stats_t stats = {0};
    while (snowfox_radio_light(false) != RADIO_LIGHT_FAILED && now_ms < 60000) {
        observe_ms(1, EXPECTED_LED_X, &stats);
    }
    assert(snowfox_radio_light(false) == RADIO_LIGHT_FAILED);
    assert(last_matrix_activity_elapsed() > T_ATTENTION_MS); // the user looked away
    const uint32_t failed_at = now_ms;
    advance_ms(100); // red blends in over 80 ms
    // Explicit failure is shown at full red even with stale activity.
    assert(led_duty(EXPECTED_LED_X, 0) == 255 && !led_duty(EXPECTED_LED_X, 1) && !led_duty(EXPECTED_LED_X, 2));
    assert(led_dark(EXPECTED_LED_Z) || led_duty(EXPECTED_LED_Z, 0) == 255); // no stale old-slot cue colour
    enum { RELEASE_WINDOW = T_FEEDBACK_MS + 700 };
    static uint32_t x_light[RELEASE_WINDOW][3];
    uint32_t red_until = 0;
    while (now_ms < failed_at + RELEASE_WINDOW - 1) {
        tick();
        for (uint8_t c = 0; c < 3; ++c) x_light[now_ms - failed_at][c] = led_light(EXPECTED_LED_X, c);
        if (led_duty(EXPECTED_LED_X, 0) == 255 && !led_duty(EXPECTED_LED_X, 2)) red_until = now_ms;
    }
    const uint32_t *after = x_light[red_until - failed_at + 1];
    const uint32_t *final = x_light[RELEASE_WINDOW - 2];
    printf("    explicit failure: red until +%u ms, next tick X light=(%u,%u,%u), final=(%u,%u,%u)\n",
           red_until - failed_at, after[0], after[1], after[2], final[0], final[1], final[2]);
    assert(red_until - failed_at >= T_FEEDBACK_MS - 2);
    RED_RELEASE_EXPECT(after, final);
    LIGHT_ASSERT(led_matches_base(EXPECTED_LED_X));
    check_trace("explicit_missing_host", 31, 0x4b38a187u);
}

static void scenario_connected_reports(void) {
    connect_slot1_present();
    const uint32_t frames0 = hid_frames;
    report_keyboard_t report = {0};
    report.keys[0] = 0x04; // A
    bluetooth_send_keyboard(&report);
    advance_ms(30);
    memset(&report, 0, sizeof(report));
    bluetooth_send_keyboard(&report);
    advance_ms(100);
    assert(hid_frames >= frames0 + 2);
    check_trace("connected_reports", 19, 0x542113e7u);
}

// ---------------------------------------------------------------------------
// C1 compositor: gauge placeholders on the real driver
// ---------------------------------------------------------------------------

static uint8_t sag_counts(uint32_t load) {
    const uint32_t reference = 61u * (255u + 36u) * 41u; // battery.c reference load
    load = MIN(load, reference);
    return (load * 20u + reference / 2) / reference;
}

static void boot_usb_quiet(void) {
    memset(host_present, 0, sizeof(host_present));
    module_cancel_pending();
    rgb_suspend_state = false;
    boot(0, false); // USB data: Bluetooth is not allowed, no reconnect cues
    USB_DRIVER.state = 4;
    advance_ms(3000);
    assert(snowfox_radio_light(false) == RADIO_LIGHT_OFF);
}

static const uint8_t gauge_vals[] = {0, 1, 3, 20, 128, 255};
static void scenario_gauge_placeholder_compositor(int v) {
    {
        const uint8_t *vals = gauge_vals;
        const bool off = v >= (int)ARRAY_SIZE(gauge_vals);
        rgb_enabled = !off;
        requested_val = vals[v % ARRAY_SIZE(gauge_vals)];
        base_red = 0;
        base_green = 255;
        base_blue = 36; // the sag reference colour
        boot_usb_quiet();
        fake_gauge_status = SNOWFOX_GAUGE_STATUS_OFF;
        advance_ms(1200);
        const uint32_t load_idle = snowfox_lighting_load();
        const uint8_t units_before = led_units(EXPECTED_LED_PHYSICAL_2);
        for (uint8_t state = 0; state < 2; ++state) {
            fake_gauge_status = state ? SNOWFOX_GAUGE_STATUS_NONE : SNOWFOX_GAUGE_STATUS_PENDING;
            // Visible at the first serviced frame (QMK flush or board flush,
            // at most one 16 ms render cadence away), dim neutral white near the peak.
            uint32_t waited = 0;
            while (led_duty(EXPECTED_LED_PHYSICAL_1, 2) != led_duty(EXPECTED_LED_PHYSICAL_1, 0) ||
                   led_duty(EXPECTED_LED_PHYSICAL_1, 0) < 39 || led_duty(EXPECTED_LED_PHYSICAL_1, 0) > 40) {
                tick();
                assert(++waited <= FRAME_LIMIT_MS);
            }
            assert(led_units(EXPECTED_LED_PHYSICAL_1) == MAX_CURRENT);
            assert(any_power());
            uint32_t worst = 0;
            for (uint32_t ms = 0; ms < 800; ++ms) {
                tick();
                check_spi_matches_driver();
                worst = MAX(worst, snowfox_lighting_load());
                // Never a bar colour: neutral on every frame, never above 40.
                assert(led_duty(EXPECTED_LED_PHYSICAL_1, 0) == led_duty(EXPECTED_LED_PHYSICAL_1, 1) &&
                       led_duty(EXPECTED_LED_PHYSICAL_1, 1) == led_duty(EXPECTED_LED_PHYSICAL_1, 2));
                assert(led_duty(EXPECTED_LED_PHYSICAL_1, 0) <= 40);
                if (state) {
                    assert(led_duty(EXPECTED_LED_PHYSICAL_0, 0) == 40 && led_duty(EXPECTED_LED_PHYSICAL_0, 2) == 40);
                }
            }
            const int delta = (int)sag_counts(worst) - (int)sag_counts(load_idle);
            printf("    gauge %s rgb=%s val=%3u: load %u -> %u (+%d) sag %u -> %u, chip1 units %u -> 41\n",
                   state ? "none   " : "pending", off ? "off" : "on ", requested_val, load_idle, worst,
                   (int)((int32_t)worst - (int32_t)load_idle), sag_counts(load_idle), sag_counts(worst), units_before);
            // The dim overlay moves the sag correction by at most one count.
            // It adds at most two keys at 3 x 40 duty plus per-key current
            // quantization, and removes at most the two keys it covers.
            const int32_t load_delta = (int32_t)worst - (int32_t)load_idle;
            assert(delta >= -1 && delta <= 1);
            assert(load_delta <= 2 * 3 * 40 * 41 + 61 * 3 * 41);
            assert(load_delta >= -2 * 3 * 255 * 41);
        }
        // Edit RGB during the hold, then release: physical 1 restores the
        // live base on the next frame, matching its neighbour 2.
        if (!off) {
            requested_val = requested_val / 2;
            advance_ms(40);
        }
        fake_gauge_status = SNOWFOX_GAUGE_STATUS_OFF;
        advance_ms(FRAME_LIMIT_MS + 1);
        for (uint8_t c = 0; c < 3; ++c) {
            assert(led_light(EXPECTED_LED_PHYSICAL_1, c) == led_light(EXPECTED_LED_PHYSICAL_2, c));
            assert(led_light(EXPECTED_LED_PHYSICAL_0, c) == led_light(EXPECTED_LED_PHYSICAL_2, c));
        }
        advance_ms(1200);
        if (off || !requested_val) assert(!any_power());
    }
    rgb_enabled = true;
    requested_val = 255;
    base_red = base_green = base_blue = 255;
}

// ---------------------------------------------------------------------------
// C3: attention policy for automatic reconnect cues
// ---------------------------------------------------------------------------

#ifdef SNOWFOX_PRE_C3
static bool snowfox_radio_light_automatic_or_false(void) { return false; }
#else
static bool snowfox_radio_light_automatic_or_false(void) { return snowfox_radio_light_automatic(); }
#endif

static void boot_missing_host_rgb_off(uint32_t origin) {
    memset(host_present, 0, sizeof(host_present));
    module_cancel_pending();
    rgb_enabled = false;
    rgb_suspend_state = false;
    boot_origin = origin;
    boot(1, true);
}

// Wait for the next automatic AT+CONN and return when it was sent.
static uint32_t wait_next_attempt(uint32_t limit_ms) {
    const uint32_t conn0 = conn_commands;
    const uint32_t limit = now_ms + limit_ms;
    while (conn_commands == conn0) {
        assert(now_ms != limit);
        tick();
    }
    return last_conn_at;
}

static void wait_light(snowfox_radio_light_t light, uint32_t limit_ms) {
    const uint32_t limit = now_ms + limit_ms;
    while (snowfox_radio_light(false) != light) {
        assert(now_ms != limit);
        tick();
    }
}

// The production attention gate, evaluated at the boundary tick itself (the
// SPI frame cadence cannot resolve one millisecond). Fn always attends.
#ifdef SNOWFOX_PRE_C3
#    define ATTENDED_ASSERT(expected) ((void)0)
#else
#    define ATTENDED_ASSERT(expected)                  \
        do {                                           \
            LIGHT_ASSERT(radio_attended(false) == (expected)); \
            LIGHT_ASSERT(radio_attended(true));        \
        } while (0)
#endif

// 9,999 / 10,000 ms boundary on an automatic failure that is already visible,
// optionally across the 32-bit timer wrap. When attention expires, the red
// is released with the C2 envelope (fade, then the live base), not cut.
static void scenario_attention_boundary(int wrap) {
    boot_missing_host_rgb_off(wrap ? UINT32_MAX - 20000u : 0);
    const uint32_t attempt = wait_next_attempt(4000); // boot restore attempt
    while (now_ms != attempt + T_LINK_TIMEOUT_MS - 8600) tick();
    physical_press(); // someone touches a key 8.6 s before the timeout
    wait_light(RADIO_LIGHT_FAILED, 9000);
    LIGHT_ASSERT(last_matrix_activity_elapsed() < T_ATTENTION_MS);
    while (last_matrix_activity_elapsed() < T_ATTENTION_MS - 1) tick();
    // Age 9,999 ms: still attended, full red on Z.
    ATTENDED_ASSERT(true);
    LIGHT_ASSERT(led_duty(EXPECTED_LED_Z, 0) == 255 && !led_duty(EXPECTED_LED_Z, 1) && !led_duty(EXPECTED_LED_Z, 2));
    LIGHT_ASSERT(any_power());
    tick(); // age 10,000 ms: unattended from here
    ATTENDED_ASSERT(false);
    LIGHT_ASSERT(snowfox_radio_light(false) == RADIO_LIGHT_FAILED); // the radio still reports it
    advance_ms(FRAME_LIMIT_MS + 12 + 1);
    const uint8_t fading = led_duty(EXPECTED_LED_Z, 0);
    printf("    attention boundary%s: red at 10,000+29 ms = %u\n", wrap ? " (wrap)" : "", fading);
    LIGHT_ASSERT(fading > 0 && fading < 255 && !led_duty(EXPECTED_LED_Z, 2));
    advance_ms(320 + 220 + 40);
    LIGHT_ASSERT(led_dark(EXPECTED_LED_Z));
    advance_ms(1100);
    LIGHT_ASSERT(!any_power());
    // Two more automatic attempts and their failures stay dark.
    const uint32_t power0 = spi_power_on_events;
    const uint32_t conn0 = conn_commands;
    while (conn_commands < conn0 + 2) tick();
    wait_light(RADIO_LIGHT_FAILED, T_LINK_TIMEOUT_MS + 100);
    advance_ms(T_FEEDBACK_MS + 600);
    LIGHT_ASSERT(spi_power_on_events == power0 && !any_power());
    if (wrap) assert(now_ms < boot_origin); // the run crossed the 32-bit wrap
    check_trace(wrap ? "attention_boundary_wrap" : "attention_boundary", C3_TRACE_BOUNDARY);
}

// Attention arriving in the middle of a dark automatic attempt, and explicit
// actions taken while an automatic attempt is already underway.
enum { RETURN_KEY, RETURN_FN, MANUAL_SAME_SLOT, MANUAL_OTHER_SLOT, RETURN_MODES };
static void scenario_attention_returns(int mode) {
    boot_missing_host_rgb_off(0);
    wait_next_attempt(4000);                // boot restore attempt
    wait_light(RADIO_LIGHT_FAILED, 13000);  // dark failure
    const uint32_t attempt = wait_next_attempt(4000); // first automatic retry
    advance_ms(600);
    LIGHT_ASSERT(snowfox_radio_light(false) == RADIO_LIGHT_CONNECTING);
    LIGHT_ASSERT(!any_power() && led_dark(EXPECTED_LED_Z));
    const uint32_t ee0 = eeprom_writes;
    const uint32_t power_before = spi_power_on_events;
    uint8_t led = EXPECTED_LED_Z;
    switch (mode) {
        case RETURN_KEY:
            physical_press();
            break;
        case RETURN_FN:
            fn_held = true; // Fn held exposes status without a fresh key event
            break;
        case MANUAL_SAME_SLOT:
        case MANUAL_OTHER_SLOT: {
            const uint8_t slot = mode == MANUAL_SAME_SLOT ? 1 : 2;
            led = mode == MANUAL_SAME_SLOT ? EXPECTED_LED_Z : EXPECTED_LED_X;
            physical_press();
            fn_held = true;
            snowfox_radio_slot_key(slot, true);
            advance_ms(60);
            snowfox_radio_slot_key(slot, false);
            advance_ms(20);
            fn_held = false;
            assert(eeprom_writes == ee0 + 1);
            break;
        }
    }
    // The current phase of the attempt appears within one breath period.
    cue_stats_t shown = {0};
    observe_ms(720, led, &shown);
    LIGHT_ASSERT(shown.max_blue >= 200u * MAX_CURRENT && spi_power_on_events > power_before);
    if (mode == RETURN_FN) {
        fn_held = false;
        advance_ms(1);
        // Without Fn and with stale activity the cue is released (C2), not cut.
        advance_ms(320 + 220 + 40);
        LIGHT_ASSERT(led_dark(EXPECTED_LED_Z));
    }
    if (mode == MANUAL_SAME_SLOT || mode == MANUAL_OTHER_SLOT) {
        // The explicit request keeps its feedback through the full timeout,
        // although the activity is more than 10 s old when it fails.
        wait_light(RADIO_LIGHT_FAILED, T_LINK_TIMEOUT_MS + 3000);
        const uint32_t conn_at_failure = conn_commands;
        LIGHT_ASSERT(last_matrix_activity_elapsed() >= T_ATTENTION_MS || mode == MANUAL_OTHER_SLOT);
        cue_stats_t red = {0};
        observe_ms(T_FEEDBACK_MS - 20, led, &red);
        LIGHT_ASSERT(red.max_red == 255u * MAX_CURRENT && red.lit_ms >= T_FEEDBACK_MS - 40);
        advance_ms(600);
        // The next attempt is automatic again and stays dark, including the
        // drivers, which went off after the explicit red released.
        advance_ms(1100);
        while (conn_commands == conn_at_failure) tick();
        const uint32_t power0 = spi_power_on_events;
        cue_stats_t later = {0};
        observe_ms(T_LINK_TIMEOUT_MS + T_FEEDBACK_MS + 600, led, &later);
        LIGHT_ASSERT(later.lit_ms == 0 && spi_power_on_events == power0);
    }
    (void)attempt;
    static const char *names[] = {"attention_returns_key", "attention_returns_fn", "manual_same_slot_mid_retry",
                                  "manual_other_slot_mid_retry"};
    check_trace(names[mode], C3_TRACE_RETURNS(mode));
}

// Late or unsolicited module events while nobody is at the keyboard.
static void scenario_late_events_unattended(int unused) {
    (void)unused;
    boot_missing_host_rgb_off(0);
    wait_next_attempt(4000);
    wait_light(RADIO_LIGHT_FAILED, 13000);
    advance_ms(T_FEEDBACK_MS + 1600);
    LIGHT_ASSERT(!any_power());
    const uint32_t power0 = spi_power_on_events;
    // Unsolicited paging and its end while the link is idle between retries.
    while (snowfox_radio_light(false) != RADIO_LIGHT_OFF) tick();
    module_reply(0, "+EVENT:40");
    advance_ms(400);
    LIGHT_ASSERT(snowfox_radio_light(false) == RADIO_LIGHT_CONNECTING);
    module_reply(0, "+EVENT:01");
    advance_ms(T_FEEDBACK_MS + 1600);
    LIGHT_ASSERT(spi_power_on_events == power0 && !any_power());
    // A key afterwards does not bring back a stale indication.
    physical_press();
    advance_ms(400);
    LIGHT_ASSERT(snowfox_radio_light(false) != RADIO_LIGHT_FAILED);
    check_trace("late_events_unattended", C3_TRACE_LATE);
}

// Unsolicited module events that follow an explicit attempt are automatic:
// late paging during the explicit red, and the module reconnecting on its own.
static void scenario_late_event_after_explicit(int unused) {
    (void)unused;
    boot_missing_host_rgb_off(0);
    wait_next_attempt(4000);
    wait_light(RADIO_LIGHT_FAILED, 13000);
    advance_ms(T_FEEDBACK_MS + 1600);
    physical_press();
    fn_held = true;
    snowfox_radio_slot_key(1, true);
    advance_ms(60);
    snowfox_radio_slot_key(1, false);
    advance_ms(20);
    fn_held = false;
    wait_light(RADIO_LIGHT_FAILED, T_LINK_TIMEOUT_MS + 3000);
    LIGHT_ASSERT(last_matrix_activity_elapsed() >= T_ATTENTION_MS);
    advance_ms(200);
    LIGHT_ASSERT(led_duty(EXPECTED_LED_Z, 0) == 255); // explicit red is shown
    module_reply(800, "+EVENT:40"); // late paging 1 s into the red
    cue_stats_t late = {0};
    advance_ms(800 + 40);
    observe_ms(1400, EXPECTED_LED_Z, &late);
    LIGHT_ASSERT(late.max_blue == 0); // the automatic paging never shows blue
    module_reply(0, "+EVENT:01");
    advance_ms(T_FEEDBACK_MS + 1600);
    LIGHT_ASSERT(!any_power());
    // A second explicit attempt fails; after its red, the module reconnects
    // the host by itself: no green while unattended.
    physical_press();
    fn_held = true;
    snowfox_radio_slot_key(1, true);
    advance_ms(60);
    snowfox_radio_slot_key(1, false);
    advance_ms(20);
    fn_held = false;
    wait_light(RADIO_LIGHT_FAILED, T_LINK_TIMEOUT_MS + 3000);
    LIGHT_ASSERT(!snowfox_radio_light_automatic_or_false());
    advance_ms(T_FEEDBACK_MS + 600);
    LIGHT_ASSERT(snowfox_radio_light(false) == RADIO_LIGHT_OFF);
    advance_ms(400);
    const uint32_t power0 = spi_power_on_events;
    module_reply(0, "+EVENT:04");
    cue_stats_t green = {0};
    observe_ms(T_FEEDBACK_MS + 600, EXPECTED_LED_Z, &green);
    assert(bluetooth_is_connected());
    LIGHT_ASSERT(green.lit_ms == 0 && spi_power_on_events == power0);
    // Fn held still shows the connected status.
    fn_held = true;
    cue_stats_t status = {0};
    observe_ms(400, EXPECTED_LED_Z, &status); // after the 250 ms quiet delay
    fn_held = false;
    LIGHT_ASSERT(status.lit_ms > 0 && led_duty(EXPECTED_LED_Z, 1) == 255);
    check_trace("late_event_after_explicit", C3_TRACE_LATE_EXPLICIT);
}

// ---------------------------------------------------------------------------
// C4: low-battery advisory envelope on physical 1
// ---------------------------------------------------------------------------

enum {
    ADV_WHITE,
    ADV_SATURATED_BLUE,
    ADV_DIM_WHITE,
    ADV_ANIMATED,
    ADV_RGB_OFF,
    ADV_RGB_ZERO,
    ADV_LIVE_EDIT,
    ADV_PREEMPT_GAUGE,
    ADV_PREEMPT_PROFILE,
    ADV_PREEMPT_SUSPEND,
    ADV_ONE_BAR,
    ADV_MODES,
    ADV_LEAD_IN_MS = 120,
    ADV_RETURN_MS = 220,
    ADV_MAX_STEP = 60, // eased 120 ms lead-in sampled at 16 ms flushes: 1.5 x 255 x 16 / 120 = 51
};
static const char *const adv_names[ADV_MODES] = {
    "white", "saturated_blue", "dim_white", "animated", "rgb_off", "rgb_zero",
    "live_edit", "preempt_gauge", "preempt_profile", "preempt_suspend", "one_bar",
};

static bool adv_animated;
static void adv_tick(void) {
    if (adv_animated) {
        base_red = (uint8_t)(now_ms * 3);
        base_green = (uint8_t)(200 - now_ms * 5);
        base_blue = (uint8_t)(now_ms * 7 + 40);
    }
    tick();
}

static bool led1_matches_led2(void) {
    for (uint8_t c = 0; c < 3; ++c) {
        if (led_light(EXPECTED_LED_PHYSICAL_1, c) != led_light(EXPECTED_LED_PHYSICAL_2, c)) return false;
    }
    return true;
}

static uint8_t duty_step(uint8_t a, uint8_t b) { return a > b ? a - b : b - a; }

static void scenario_advisory_envelope(int mode) {
    memset(host_present, 0, sizeof(host_present));
    module_cancel_pending();
    rgb_enabled = mode != ADV_RGB_OFF;
    requested_val = mode == ADV_RGB_ZERO ? 0 : mode == ADV_DIM_WHITE ? 20 : 255;
    base_red = mode == ADV_SATURATED_BLUE ? 0 : 255;
    base_green = mode == ADV_SATURATED_BLUE ? 0 : 255;
    base_blue = 255;
    adv_animated = mode == ADV_ANIMATED;
    rgb_suspend_state = false;
    boot_origin = 0;
    boot(1, true);
    eeprom_kb |= 4u; // manual disconnect saved: no radio cues compete
    bluetooth_init();
    advance_ms(3000);
    assert(snowfox_radio_light(false) == RADIO_LIGHT_OFF);
    const bool lit_base = mode != ADV_RGB_OFF && mode != ADV_RGB_ZERO;
    const uint32_t neighbour_before[3] = {led_light(EXPECTED_LED_PHYSICAL_2, 0), led_light(EXPECTED_LED_PHYSICAL_2, 1),
                                          led_light(EXPECTED_LED_PHYSICAL_2, 2)};

    // Qualify the advisory (two low medians) and give it attention.
    const uint8_t bars = mode == ADV_ONE_BAR ? 1 : 2;
    snowfox_battery_warning_observe(&fake_warning, bars);
    snowfox_battery_warning_observe(&fake_warning, bars);
    fake_warning_armed = true;
    snowfox_battery_warning_t shadow = fake_warning; // independent copy of the real frame state
    physical_press();

    uint32_t t0 = 0, t_end = 0;
    uint8_t prev[3] = {led_duty(EXPECTED_LED_PHYSICAL_1, 0), led_duty(EXPECTED_LED_PHYSICAL_1, 1),
                       led_duty(EXPECTED_LED_PHYSICAL_1, 2)};
    uint8_t max_base_step = 0, peak_red = 0;
    bool first_frame_checked = false, preempted = false;
    int16_t last_w = -1;
    for (uint32_t ms = 0; ms < 4000; ++ms) {
        adv_tick();
        const int16_t w = snowfox_battery_warning_frame(&shadow, now_ms, true);
        const int16_t prev_w = last_w;
        last_w = w;
        if (w >= 0 && !t0) t0 = now_ms;
        if (w < 0 && t0 && !t_end) t_end = now_ms;
        const uint8_t r = led_duty(EXPECTED_LED_PHYSICAL_1, 0), g = led_duty(EXPECTED_LED_PHYSICAL_1, 1),
                      b = led_duty(EXPECTED_LED_PHYSICAL_1, 2);
        if (t0 && !t_end && now_ms - t0 > ADV_LEAD_IN_MS + FRAME_LIMIT_MS) {
            peak_red = MAX(peak_red, (uint8_t)(led_light(EXPECTED_LED_PHYSICAL_1, 0) / MAX_CURRENT));
        }
        if (lit_base && !adv_animated && mode != ADV_LIVE_EDIT && !preempted) {
            max_base_step = MAX(max_base_step, MAX(duty_step(g, prev[1]), duty_step(b, prev[2])));
        }
        prev[0] = r;
        prev[1] = g;
        prev[2] = b;
        if (!t0) continue;
        const uint32_t since = now_ms - t0;
        // First serviced frame of the advisory: the base on 1 has not dropped to black.
        if (lit_base && !first_frame_checked && since >= FRAME_LIMIT_MS + 1) {
            first_frame_checked = true;
            const uint32_t base_light = led_light(EXPECTED_LED_PHYSICAL_2, 2);
            printf("    advisory %s: first frame 1=(%u,%u,%u) base 2 blue light=%u\n", adv_names[mode], r, g, b,
                   base_light);
            if (!adv_animated) LIGHT_ASSERT(led_light(EXPECTED_LED_PHYSICAL_1, 2) * 10 >= base_light * 7);
        }
        if (mode == ADV_LIVE_EDIT && since == 60) {
            requested_val = 128;
            base_green = 40;
        }
        // After the lead-in the pulse is the unchanged red over black.
        if (!t_end && since >= ADV_LEAD_IN_MS + FRAME_LIMIT_MS + 1 && w >= 0) {
            LIGHT_ASSERT(g == 0 && b == 0);
            // QMK flushes before the board task in each tick, so the frame on
            // the wire at a flush tick is the one computed one tick earlier.
            // (RGB off flushes on the board's own cadence; its stream is
            // compared byte for byte with the pre-C4 build instead.)
            if (lit_base && now_ms % FRAME_LIMIT_MS == 0 && prev_w >= 0 && mode != ADV_ANIMATED) {
                const uint8_t expected = snowfox_cue_curve((uint8_t)prev_w) / 2;
                LIGHT_ASSERT(r == expected);
            }
        }
        if (lit_base && !t_end && w >= 0 && mode != ADV_ANIMATED) {
            LIGHT_ASSERT(r >= g); // additive red over the fading base never wraps
            // During the lead-in the red rises on top of the fading base.
            if (since < ADV_LEAD_IN_MS && now_ms % FRAME_LIMIT_MS == 0 && prev_w >= 0 && mode != ADV_LIVE_EDIT) {
                const uint8_t added = snowfox_cue_curve((uint8_t)prev_w) / 2;
                LIGHT_ASSERT(r >= g + added - 1 || r == 255);
            }
        }
        if (t_end) {
            const uint32_t after = now_ms - t_end;
            if (mode == ADV_PREEMPT_GAUGE && after == 60) {
                fake_gauge_status = SNOWFOX_GAUGE_STATUS_PENDING;
                preempted = true;
            }
            if (mode == ADV_PREEMPT_GAUGE && after == 60 + FRAME_LIMIT_MS + 1) {
                LIGHT_ASSERT(r == g && g == b && r >= 39 && r <= 40); // the request owns 1 at once
                fake_gauge_status = SNOWFOX_GAUGE_STATUS_OFF;
            }
            if (mode == ADV_PREEMPT_GAUGE && after == 60 + 2 * (FRAME_LIMIT_MS + 1)) {
                LIGHT_ASSERT(led1_matches_led2()); // no tail resumes after the gauge
            }
            if (mode == ADV_PREEMPT_PROFILE && after == 60) {
                snowfox_profile_lighting_changed(SNOWFOX_MAC);
                preempted = true;
            }
            if (mode == ADV_PREEMPT_PROFILE && after > 60 + FRAME_LIMIT_MS && after < 600) {
                LIGHT_ASSERT(led1_matches_led2()); // 1 joins the tinted base, no tail scaling
            }
            if (mode == ADV_PREEMPT_SUSPEND && after == 60) {
                usb_power = true;
                USB_DRIVER.state = USB_SUSPENDED;
                preempted = true;
            }
            if (mode == ADV_PREEMPT_SUSPEND && after == 1460) {
                LIGHT_ASSERT(!any_power());
                USB_DRIVER.state = 4;
                usb_power = false;
                physical_press();
            }
            if (mode == ADV_PREEMPT_SUSPEND && after > 1460 + FRAME_LIMIT_MS && after < 1460 + 400 && any_power()) {
                LIGHT_ASSERT(led1_matches_led2()); // waking never replays the tail
            }
            if (mode == ADV_LIVE_EDIT && after == 100) {
                requested_val = 200;
                base_blue = 90;
            }
            if (after >= ADV_RETURN_MS + FRAME_LIMIT_MS + 1 && after < ADV_RETURN_MS + 600 &&
                mode != ADV_PREEMPT_SUSPEND && mode != ADV_PREEMPT_PROFILE) {
                LIGHT_ASSERT(led1_matches_led2()); // exact live frame
            }
            if (lit_base && !preempted && !adv_animated && after <= FRAME_LIMIT_MS + 1 && mode != ADV_LIVE_EDIT) {
                LIGHT_ASSERT(!led1_matches_led2() || after == 0); // the base returns over 220 ms, not at once
            }
            if (!lit_base && after > FRAME_LIMIT_MS) {
                LIGHT_ASSERT(led_dark(EXPECTED_LED_PHYSICAL_1)); // RGB off: unchanged immediate release
            }
            if (after >= ADV_RETURN_MS + 1500) break;
        }
        // The one-bar dark gap stays black.
        if (mode == ADV_ONE_BAR && !t_end && since >= 512 + FRAME_LIMIT_MS + 1 && since < 640) {
            LIGHT_ASSERT(r == 0 && g == 0 && b == 0);
        }
    }
    assert(t0 && t_end);
    printf("    advisory %s: start=%u end=+%u peak_red=%u max_base_step=%u\n", adv_names[mode], t0, t_end - t0,
           peak_red, max_base_step);
    LIGHT_ASSERT(peak_red >= 120 && peak_red <= 128);
    if (lit_base && !adv_animated && mode != ADV_LIVE_EDIT) LIGHT_ASSERT(max_base_step <= ADV_MAX_STEP);
    // The neighbour on the same chip keeps its light within one current step.
    if (!adv_animated && mode != ADV_LIVE_EDIT && mode != ADV_PREEMPT_PROFILE) {
        for (uint8_t c = 0; c < 3; ++c) {
            const uint32_t now_light = led_light(EXPECTED_LED_PHYSICAL_2, c);
            if (mode == ADV_PREEMPT_SUSPEND) break;
            assert(now_light + MAX_CURRENT >= neighbour_before[c] && now_light <= neighbour_before[c] + MAX_CURRENT);
        }
    }
    if (!lit_base) {
        advance_ms(1200);
        LIGHT_ASSERT(!any_power());
    }
    adv_animated = false;
}

// RGB off: physical 1 carries red curve(frame)/2 at 41 units on every flush and
// releases at once.
static void scenario_advisory_rgb_off_exact(int bars) {
    memset(host_present, 0, sizeof(host_present));
    module_cancel_pending();
    rgb_enabled = false;
    rgb_suspend_state = false;
    boot_origin = 0;
    boot(1, true);
    eeprom_kb |= 4u;
    bluetooth_init();
    advance_ms(3000);
    snowfox_battery_warning_observe(&fake_warning, (uint8_t)bars);
    snowfox_battery_warning_observe(&fake_warning, (uint8_t)bars);
    fake_warning_armed = true;
    physical_press();
    // The SPI stream of this scenario is compared byte for byte with the
    // pre-C4 build (printed per scenario hash).
    uint32_t mismatches = 0;
    for (uint32_t ms = 0; ms < 2500; ++ms) {
        tick();
        const uint8_t r = led_duty(EXPECTED_LED_PHYSICAL_1, 0);
        assert(!led_duty(EXPECTED_LED_PHYSICAL_1, 1) && !led_duty(EXPECTED_LED_PHYSICAL_1, 2));
        if (r && led_units(EXPECTED_LED_PHYSICAL_1) != MAX_CURRENT) ++mismatches;
    }
    assert(mismatches == 0);
    printf("    advisory rgb-off bars=%d: board flushes=%u spi=%08x\n", bars, board_flushes, spi_stream_hash);
    // Change detector for RGB-off SPI bytes and board flush cadence, pinned
    // with the CIE pulse envelope (fewer distinct low steps than before).
    assert(board_flushes == (bars == 1 ? 60u : 54u));
    assert(spi_stream_hash == (bars == 1 ? 0xdad2e61au : 0x18c1816cu));
}

// Board state lives in file-scope statics, so each scenario boots in its own
// child process, like a power cycle. A failing child fails the suite.
// ---------------------------------------------------------------------------
// Cue rules: blend from the base, quiet Fn status, hold glow, sleep and wake
// fades, loader frame, lock lights, plug sweep and indicator brightness.
// ---------------------------------------------------------------------------

static bool usb_traffic_on;

static void cue_tick(void) {
    if (usb_traffic_on) snowfox_fake_usb_regs.INFO = (now_ms + 1) & USB_INFO_FRAME_NR_MASK;
    tick();
}
static void cue_advance(uint32_t ms) {
    for (uint32_t i = 0; i < ms; ++i) cue_tick();
}
static uint32_t total_light(uint8_t led) { return led_light(led, 0) + led_light(led, 1) + led_light(led, 2); }
static uint8_t led_at(uint8_t row, uint8_t col) { return g_led_config.matrix_co[row][col]; }

// A lit white base, Bluetooth manually disconnected so no radio cue competes.
static void cue_setup(bool battery) {
    memset(host_present, 0, sizeof(host_present));
    module_cancel_pending();
    rgb_enabled = true;
    requested_val = 255;
    base_red = base_green = base_blue = 255;
    usb_traffic_on = false;
    boot_origin = 0;
    boot(1, battery);
    eeprom_kb |= 4u;
    bluetooth_init();
    cue_advance(3000);
    last_activity_ms = now_ms;
}

static void scenario_blend_from_base(int unused) {
    (void)unused;
    cue_setup(true);
    const uint8_t caps = led_at(2, 0);
    const uint32_t base = total_light(caps);
    caps_led = true;
    uint32_t lowest = UINT32_MAX;
    for (uint32_t ms = 0; ms < 400; ++ms) {
        cue_tick();
        lowest = MIN(lowest, total_light(caps));
    }
    printf("    caps blend: base=%u lowest=%u final_red=%u\n", base, lowest, led_light(caps, 0));
    assert(lowest * 4 >= base); // never cut to black on the way in
    assert(led_light(caps, 0) == 255u * MAX_CURRENT && !led_light(caps, 1));

    // A connecting breath starts over the base the same way.
    caps_led = false;
    cue_advance(700);
    const uint8_t z = led_at(3, 2);
    physical_press();
    snowfox_radio_select(1, false);
    lowest = UINT32_MAX;
    for (uint32_t ms = 0; ms < 320; ++ms) {
        cue_tick();
        lowest = MIN(lowest, total_light(z));
    }
    printf("    connect blend: lowest=%u\n", lowest);
    assert(lowest * 6 >= base);
}

static void scenario_quiet_fn_status(int unused) {
    (void)unused;
    cue_setup(true);
    const uint8_t q = led_at(1, 1), w = led_at(1, 2), z = led_at(3, 2), neighbour = led_at(3, 0);
    fn_held = true;
    cue_advance(200);
    assert(total_light(w) == total_light(neighbour) && total_light(z) == total_light(neighbour));
    cue_advance(100);
    assert(led_light(w, 0) == 0 && led_light(w, 1) == 255u * MAX_CURRENT); // Windows marker
    assert(led_light(z, 0) == 255u * MAX_CURRENT && !led_light(z, 2));     // disconnected orange
    assert(total_light(q) == total_light(neighbour));
    fn_held = false;
    cue_advance(700);
    // Pressing Q, W or a slot key shows them at once.
    fn_held = true;
    snowfox_lighting_show_status();
    cue_advance(16);
    assert(led_light(w, 1) == 255u * MAX_CURRENT);
}

static void scenario_hold_glow(int unused) {
    (void)unused;
    cue_setup(true);
    const uint8_t key = led_at(1, 4); // Fn+R factory reset
    fn_held = true;
    snowfox_lighting_hold_begin(1, 4, SNOWFOX_HOLD_RESET);
    cue_advance(1500);
    const uint32_t halfway_green = led_light(key, 1);
    assert(halfway_green > 0 && halfway_green < 255u * MAX_CURRENT); // base fading under the red
    cue_advance(1500 + 40);
    assert(total_light(key) == 0); // armed: first blink is dark
    cue_advance(80);
    assert(led_light(key, 0) == 255u * MAX_CURRENT && !led_light(key, 1));
    cue_advance(400);
    assert(led_light(key, 0) == 255u * MAX_CURRENT); // armed and steady
    snowfox_lighting_hold_end();
    cue_advance(700);
    assert(total_light(key) == total_light(led_at(1, 5)));
    // Releasing Fn cancels and the glow leaves.
    snowfox_lighting_hold_begin(1, 4, SNOWFOX_HOLD_RESET);
    cue_advance(1000);
    fn_held = false;
    cue_advance(700);
    assert(total_light(key) == total_light(led_at(1, 5)));
}

static void scenario_sleep_and_wake_fade(int unused) {
    (void)unused;
    cue_setup(true);
    const uint8_t led = led_at(3, 0);
    const uint32_t full = total_light(led);
    last_activity_ms = now_ms - 180000u + 1u;
    uint32_t previous = full, largest_drop = 0, dimmed_at = 0, black_at = 0;
    const uint32_t start = now_ms;
    for (uint32_t ms = 0; ms < 800; ++ms) {
        cue_tick();
        const uint32_t light = total_light(led);
        if (previous > light) largest_drop = MAX(largest_drop, previous - light);
        if (!dimmed_at && light < full) dimmed_at = now_ms - start;
        if (!black_at && !light) black_at = now_ms - start;
        previous = light;
    }
    printf("    idle fade: from %u ms to %u ms, largest step %u of %u\n", dimmed_at, black_at, largest_drop, full);
    assert(black_at - dimmed_at >= 350 && black_at <= 640);
    assert(largest_drop * 5 <= full);
    assert(rgb_suspend_state);
    last_activity_ms = now_ms;
    cue_advance(17);
    assert(total_light(led) * 5 >= full); // the first frame answers
    cue_advance(150);
    assert(total_light(led) == full);
}

static void scenario_loader_frame(int unused) {
    (void)unused;
    cue_setup(true);
    fn_held = true;
    snowfox_lighting_hold_begin(3, 6, SNOWFOX_HOLD_UPDATE);
    cue_advance(1100);
    snowfox_lighting_hold_end();
    snowfox_lighting_update_mode();
    const uint8_t b = led_at(3, 6);
    for (uint8_t i = 0; i < RGB_MATRIX_LED_COUNT; ++i) {
        if (i != b) assert(total_light(i) == 0);
    }
    assert(led_light(b, 0) && led_light(b, 0) == led_light(b, 1) && led_light(b, 1) == led_light(b, 2));
    assert(spi_power[0] && spi_power[1]);
}

static void scenario_lock_lights(int unused) {
    (void)unused;
    cue_setup(true);
    const uint8_t gui = led_at(4, 2), caps = led_at(2, 0);
    rgb_enabled = false;
    cue_advance(100);
    snowfox_lighting_gui_lock(true);
    cue_advance(400);
    assert(led_light(gui, 0) > 0 && led_light(gui, 0) < 100u * MAX_CURRENT);
    caps_led = true;
    cue_advance(400);
    assert(led_light(caps, 0) == 255u * MAX_CURRENT);
    // Lock lights rest with the idle keyboard and return with the next key.
    last_activity_ms = now_ms - 180000u;
    cue_advance(1800);
    assert(total_light(gui) == 0 && total_light(caps) == 0);
    assert(!spi_power[0] && !spi_power[1]);
    last_activity_ms = now_ms;
    cue_advance(400);
    assert(led_light(caps, 0) == 255u * MAX_CURRENT && led_light(gui, 0) > 0);
    snowfox_lighting_gui_lock(false);
    cue_advance(700);
    assert(total_light(gui) == 0);
}

static void scenario_sweep_only_on_new_session(int unused) {
    (void)unused;
    cue_setup(true);
    rgb_enabled = false;
    cue_advance(1500);
    const uint8_t tab = led_at(1, 0);
    usb_connected = usb_power = true;
    usb_traffic_on = true;
    snowfox_lighting_usb_reset();
    uint32_t lit = 0;
    for (uint32_t ms = 0; ms < 2500; ++ms) {
        cue_tick();
        if (total_light(tab)) {
            ++lit;
            assert(led_light(tab, 0) == led_light(tab, 1) && led_light(tab, 1) == led_light(tab, 2)); // white
        }
    }
    assert(lit > 100);
    // Sleep and resume: traffic stops and returns without a bus reset.
    for (int reconnect = 0; reconnect < 2; ++reconnect) {
        usb_traffic_on = usb_connected = false;
        cue_advance(1500);
        usb_traffic_on = usb_connected = true;
        if (reconnect) snowfox_lighting_usb_reset();
        lit = 0;
        for (uint32_t ms = 0; ms < 2500; ++ms) {
            cue_tick();
            if (total_light(tab)) ++lit;
        }
        printf("    sweep after %s: lit %u ms\n", reconnect ? "replug" : "resume", lit);
        assert(reconnect ? lit > 100 : lit == 0);
    }
}

static void scenario_indicator_brightness(int unused) {
    (void)unused;
    cue_setup(true);
    const uint8_t caps = led_at(2, 0);
    requested_val = 80;
    caps_led = true;
    cue_advance(500);
    assert(led_light(caps, 0) == 255u * MAX_CURRENT); // Full is the default
    snowfox_lighting_cue_match(true);
    cue_advance(32);
    // Match: lightness floor 112 on the CIE curve.
    const uint32_t expected = (uint32_t)CIE1931_CURVE[112] * MAX_CURRENT;
    assert(led_light(caps, 0) + MAX_CURRENT >= expected && led_light(caps, 0) <= expected);
    snowfox_lighting_cue_match(false);
    cue_advance(32);
    assert(led_light(caps, 0) == 255u * MAX_CURRENT);
}

static void scenario_slot_switch_fades_old_key(int unused) {
    (void)unused;
    cue_setup(true);
    const uint8_t z = led_at(3, 2), x = led_at(3, 3), neighbour = led_at(3, 0);
    fn_held = true;
    snowfox_lighting_show_status();
    cue_advance(100);
    assert(led_light(z, 0) == 255u * MAX_CURRENT);
    physical_press();
    snowfox_radio_select(2, false);
    cue_advance(40);
    assert(total_light(z) != total_light(neighbour) && led_light(z, 0) > led_light(z, 2)); // still fading orange
    fn_held = false;
    cue_advance(700);
    assert(total_light(z) == total_light(neighbour));
    assert(led_light(x, 2) > 0);
}

// Going back to the slot just left, while the new one is still blending in,
// must not let the old key's fading copy blank it.
static void scenario_slot_reselect_stays_lit(int unused) {
    (void)unused;
    cue_setup(true);
    const uint8_t z = led_at(3, 2);
    fn_held = true;
    snowfox_lighting_show_status();
    cue_advance(100);
    physical_press();
    snowfox_radio_select(2, false);
    cue_advance(100);
    snowfox_radio_select(1, false);
    fn_held = false;
    // The new breath rises for 320 ms and peaks: its blue must only grow while
    // the copy left behind on this key would have been fading.
    uint32_t previous = 0, peak = 0;
    for (uint32_t ms = 0; ms < 350; ++ms) {
        cue_tick();
        const uint32_t blue = led_light(z, 2);
        if (ms > 150) assert(blue >= previous);
        previous = blue;
        peak = MAX(peak, blue);
    }
    assert(peak == 255u * MAX_CURRENT);
}

// QK_BOOTLOADER from a remapped key lights B, not an earlier held key.
static void scenario_loader_frame_after_other_hold(int unused) {
    (void)unused;
    cue_setup(true);
    snowfox_lighting_hold_begin(3, 2, SNOWFOX_HOLD_PAIR);
    cue_advance(60);
    snowfox_lighting_hold_end();
    cue_advance(700);
    snowfox_lighting_update_mode();
    assert(total_light(led_at(3, 6)) && !total_light(led_at(3, 2)));
}

static int failures;
static void run_isolated(const char *name, void (*scenario)(int), int arg) {
    fflush(stdout);
    const pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        scenario(arg);
        printf("    spi %s(%d) %08x\n", name, arg, spi_stream_hash);
        fflush(stdout);
        _exit(0);
    }
    int status = 0;
    while (waitpid(child, &status, 0) < 0) {}
    const bool passed = WIFEXITED(status) && WEXITSTATUS(status) == 0;
    printf("  %s %s\n", passed ? "PASS" : "FAIL", name);
    failures += !passed;
}

static void run_unattended(int rgb_on) { scenario_unattended_missing_host(rgb_on); }
static void run_explicit(int unused) { (void)unused; scenario_explicit_missing_host(); }
static void run_reports(int unused) { (void)unused; scenario_connected_reports(); }

int main(void) {
    lighting_checks = getenv("SNOWFOX_TRACE_ONLY") == NULL;
    memset(&snowfox_fake_usb_regs, 0, sizeof(snowfox_fake_usb_regs));
    assert(g_led_config.matrix_co[3][2] == EXPECTED_LED_Z);
    assert(g_led_config.matrix_co[3][3] == EXPECTED_LED_X);
    assert(g_led_config.matrix_co[3][4] == EXPECTED_LED_C);
    assert(g_led_config.matrix_co[0][1] == EXPECTED_LED_PHYSICAL_1);

    run_isolated("unattended_missing_host_rgb_idle", run_unattended, 1);
    run_isolated("unattended_missing_host_rgb_off", run_unattended, 0);
    run_isolated("explicit_missing_host", run_explicit, 0);
    run_isolated("connected_reports", run_reports, 0);
    run_isolated("attention_boundary", scenario_attention_boundary, 0);
    run_isolated("attention_boundary_wrap", scenario_attention_boundary, 1);
    for (int mode = 0; mode < RETURN_MODES; ++mode) {
        run_isolated("attention_returns", scenario_attention_returns, mode);
    }
    run_isolated("late_events_unattended", scenario_late_events_unattended, 0);
    run_isolated("late_event_after_explicit", scenario_late_event_after_explicit, 0);
    for (int mode = 0; mode < ADV_MODES; ++mode) {
        run_isolated(adv_names[mode], scenario_advisory_envelope, mode);
    }
    run_isolated("advisory_rgb_off_exact", scenario_advisory_rgb_off_exact, 1);
    run_isolated("advisory_rgb_off_exact", scenario_advisory_rgb_off_exact, 2);
    run_isolated("blend_from_base", scenario_blend_from_base, 0);
    run_isolated("quiet_fn_status", scenario_quiet_fn_status, 0);
    run_isolated("hold_glow", scenario_hold_glow, 0);
    run_isolated("sleep_and_wake_fade", scenario_sleep_and_wake_fade, 0);
    run_isolated("loader_frame", scenario_loader_frame, 0);
    run_isolated("lock_lights", scenario_lock_lights, 0);
    run_isolated("sweep_only_on_new_session", scenario_sweep_only_on_new_session, 0);
    run_isolated("indicator_brightness", scenario_indicator_brightness, 0);
    run_isolated("slot_switch_fades_old_key", scenario_slot_switch_fades_old_key, 0);
    run_isolated("slot_reselect_stays_lit", scenario_slot_reselect_stays_lit, 0);
    run_isolated("loader_frame_after_other_hold", scenario_loader_frame_after_other_hold, 0);
    for (int v = 0; v < 2 * (int)ARRAY_SIZE(gauge_vals); ++v) {
        run_isolated("gauge_placeholder_compositor", scenario_gauge_placeholder_compositor, v);
    }

    if (failures) {
        printf("Snowfox status lighting: %d scenario(s) failed.\n", failures);
        return 1;
    }
    puts("Snowfox status lighting checks passed.");
    return 0;
}

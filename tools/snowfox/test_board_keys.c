// SPDX-License-Identifier: GPL-2.0-or-later
/* Board key handling: the real v1_5.c, plus QMK's Grave Escape with the board
 * config. Offline simulation; lighting, radio and QMK core are recorded stubs. */
#include <stdio.h>
#include <string.h>

#define BLUETOOTH_ENABLE 1
#define RGB_MATRIX_ENABLE 1

#include "quantum.h"
#include "snowfox.h"
#include "config.h"

#include "../../keyboards/kemove/snowfox/v1_5/v1_5.c"
#include "../../keyboards/kemove/snowfox/v1_5/watchdog.c"
#include "../../keyboards/kemove/snowfox/v1_5/usb_link.c"
#include "../../quantum/process_keycode/process_grave_esc.c"

fake_usb_t    fake_usb;
fake_usb_driver_t fake_usb_driver;
fake_wwdt_t   fake_wwdt;
fake_syscon_t fake_syscon;
layer_state_t default_layer_state;

keymap_config_t keymap_config;

static uint32_t now;
static bool     layers[8];
static uint8_t  mods, added;
static unsigned resets, soft_resets, erases, system_resets, keypresses, slot_events;
static unsigned hold_begins, hold_ends, status_shows, update_frames;
static snowfox_hold_t hold_kind;
static unsigned usb_sessions;
static bool gui_cue;
static int failures;
uint16_t        snowfox_eeprom_writes;
static unsigned flushes;
static uint32_t idle_ms, waited_ms, longest_wait;
static unsigned waits, unfed_waits;

#define CHECK(c) ((c) ? 0 : (++failures, fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c)))

uint32_t timer_read32(void) { return now; }
uint32_t last_input_activity_elapsed(void) { return idle_ms; }
void wait_ms(uint32_t ms) {
    ++waits;
    waited_ms += ms;
    if (ms > longest_wait) longest_wait = ms;
    if (fake_wwdt.FEED != 0x55) ++unfed_waits;
    fake_wwdt.FEED = 0;
}
uint32_t timer_elapsed32(uint32_t since) { return now - since; }
void layer_on(uint8_t layer) { layers[layer] = true; }
void layer_off(uint8_t layer) { layers[layer] = false; }
void layer_invert(uint8_t layer) { layers[layer] = !layers[layer]; }
bool layer_state_is(uint8_t layer) { return layers[layer]; }
uint8_t layer_switch_get_layer(keypos_t key) { (void)key; return layers[SNOWFOX_FN] ? SNOWFOX_FN : 0; }
uint8_t get_highest_layer(layer_state_t state) { (void)state; return 0; }
void tap_code16(uint16_t code) { (void)code; }
void eeconfig_disable(void) { ++erases; }
void soft_reset_keyboard(void) { ++soft_resets; }
void reset_keyboard(void) { ++resets; }
void NVIC_SystemReset(void) { ++system_resets; }
uint8_t get_mods(void) { return mods; }
void add_key(uint8_t code) { added = code; }
void del_key(uint8_t code) { (void)code; }
void send_keyboard_report(void) {}
void palClearLine(int line) { (void)line; }
void palSetLineMode(int line, int mode) { (void)line; (void)mode; }
bool process_record_user(uint16_t keycode, keyrecord_t *record) { (void)keycode; (void)record; return true; }
bool shutdown_user(bool jump) { (void)jump; return true; }
void keyboard_pre_init_user(void) {}
void keyboard_post_init_user(void) {}
void housekeeping_task_user(void) {}
void snowfox_battery_task(void) {}
void snowfox_radio_flush(void) { ++flushes; }
void snowfox_battery_hold(bool held, bool requires_fn) { (void)held; (void)requires_fn; }
void snowfox_lighting_task(void) {}
void snowfox_radio_slot_key(uint8_t slot, bool pressed) { (void)slot; (void)pressed; ++slot_events; }
void snowfox_radio_toggle_link(void) {}
void snowfox_radio_keypress(void) { ++keypresses; }
void snowfox_profiles_init(void) {}
void snowfox_profile_select(uint8_t layer) { (void)layer; }
void snowfox_profile_lighting_enable(void) {}
void snowfox_lighting_hold_begin(uint8_t row, uint8_t col, snowfox_hold_t kind) { (void)row; (void)col; hold_kind = kind; ++hold_begins; }
void snowfox_lighting_hold_end(void) { ++hold_ends; }
void snowfox_lighting_show_status(void) { ++status_shows; }
void snowfox_lighting_update_mode(void) { ++update_frames; }
void snowfox_lighting_usb_reset(void) { ++usb_sessions; }
void snowfox_lighting_gui_lock(bool locked) { gui_cue = locked; }
void notify_usb_device_state_change_user(struct usb_device_state state) { (void)state; }
uint8_t rgb_matrix_get_mode(void) { return 1; }
void eeconfig_update_rgb_matrix_default(void) {}

static void key(uint16_t code, uint8_t row, uint8_t col, bool pressed) {
    keyrecord_t record = {.event = {.key = {.row = row, .col = col}, .pressed = pressed}};
    process_record_kb(code, &record);
}

enum { FN_LEFT_ROW = 2, FN_RIGHT_ROW = 6 };
static void fn(bool right, bool pressed) { key(MO(SNOWFOX_FN), right ? FN_RIGHT_ROW : FN_LEFT_ROW, right ? 7 : 0, pressed); }

static void reset_state(void) {
    fn(false, false);
    fn(true, false);
    memset(layers, 0, sizeof(layers));
    resets = soft_resets = erases = system_resets = keypresses = slot_events = 0;
    hold_begins = hold_ends = status_shows = update_frames = 0;
    mods = added = 0;
    now += 100000;
}

static void test_fn_keys(void) {
    reset_state();
    fn(false, true);
    fn(true, true);
    fn(false, false);
    CHECK(layers[SNOWFOX_FN]);
    fn(true, false);
    CHECK(!layers[SNOWFOX_FN]);
    // The held cell is remapped in VIA: its release arrives as another keycode.
    reset_state();
    fn(false, true);
    key(KC_A, FN_LEFT_ROW, 0, false);
    CHECK(!layers[SNOWFOX_FN]);
    fn(true, true);
    fn(true, false);
    CHECK(!layers[SNOWFOX_FN]);
    // Fn types nothing, so it does not count as a key for waking a computer.
    CHECK(keypresses == 0);
    key(KC_A, 1, 1, true);
    CHECK(keypresses == 1);
}

static void test_update_needs_a_hold(void) {
    reset_state();
    fn(false, true);
    key(SNOWFOX_UPDATE, 3, 6, true);
    now += SNOWFOX_UPDATE_HOLD_MS - 1;
    key(SNOWFOX_UPDATE, 3, 6, false);
    CHECK(resets == 0 && hold_begins == 1 && hold_ends == 1 && hold_kind == SNOWFOX_HOLD_UPDATE);
    key(SNOWFOX_UPDATE, 3, 6, true);
    CHECK(resets == 0);
    now += SNOWFOX_UPDATE_HOLD_MS;
    key(SNOWFOX_UPDATE, 3, 6, false);
    CHECK(resets == 1);
    // Releasing Fn first cancels.
    reset_state();
    fn(false, true);
    key(SNOWFOX_UPDATE, 3, 6, true);
    now += 2000;
    fn(false, false);
    key(SNOWFOX_UPDATE, 3, 6, false);
    CHECK(resets == 0);
    // A user's base-layer mapping still works, with the same hold.
    reset_state();
    key(SNOWFOX_UPDATE, 0, 0, true);
    now += SNOWFOX_UPDATE_HOLD_MS;
    key(SNOWFOX_UPDATE, 0, 0, false);
    CHECK(resets == 1);
}

static void test_factory_reset_hold(void) {
    reset_state();
    fn(false, true);
    key(SNOWFOX_RESET, 1, 4, true);
    now += SNOWFOX_FACTORY_RESET_HOLD_MS - 1;
    key(SNOWFOX_RESET, 1, 4, false);
    CHECK(erases == 0 && soft_resets == 0);
    key(SNOWFOX_RESET, 1, 4, true);
    now += SNOWFOX_FACTORY_RESET_HOLD_MS;
    key(SNOWFOX_RESET, 1, 4, false);
    CHECK(erases == 1 && soft_resets == 1 && hold_kind == SNOWFOX_HOLD_RESET);
    // Never without Fn.
    reset_state();
    key(SNOWFOX_RESET, 1, 4, true);
    now += 2 * SNOWFOX_FACTORY_RESET_HOLD_MS;
    key(SNOWFOX_RESET, 1, 4, false);
    CHECK(erases == 0);
}

static void test_cancelled_reset_stays_cancelled(void) {
    // Letting Fn go cancels for good, even if Fn returns before the release.
    reset_state();
    fn(false, true);
    key(SNOWFOX_RESET, 1, 4, true);
    now += 1000;
    fn(false, false);
    fn(false, true);
    now += SNOWFOX_FACTORY_RESET_HOLD_MS;
    key(SNOWFOX_RESET, 1, 4, false);
    CHECK(erases == 0 && soft_resets == 0);
    key(SNOWFOX_UPDATE, 3, 6, true);
    fn(false, false);
    fn(false, true);
    now += SNOWFOX_UPDATE_HOLD_MS;
    key(SNOWFOX_UPDATE, 3, 6, false);
    CHECK(resets == 0);
    // Reset outside the Fn layer can never fire, so it shows no progress.
    reset_state();
    key(SNOWFOX_RESET, 1, 4, true);
    CHECK(hold_begins == 0);
    key(SNOWFOX_RESET, 1, 4, false);
}

static void test_status_and_hold_cues(void) {
    reset_state();
    fn(false, true);
    CHECK(status_shows == 0);
    key(SNOWFOX_BT_2, 3, 3, true);
    CHECK(status_shows == 1 && hold_begins == 1 && hold_kind == SNOWFOX_HOLD_PAIR && slot_events == 1);
    key(SNOWFOX_BT_2, 3, 3, false);
    CHECK(hold_ends == 1 && slot_events == 2 && keypresses == 0);
    key(SNOWFOX_PROFILE_MAC, 1, 1, true);
    CHECK(status_shows == 2);
}

static void test_loader_entry_and_faults(void) {
    reset_state();
    CHECK(shutdown_kb(false) && update_frames == 0);
    CHECK(shutdown_kb(true) && update_frames == 1);
    _unhandled_exception();
    CHECK(system_resets == 1);
}

// Lighting mirrors the Win/Cmd lock and only counts new USB connections.
static void test_lighting_state_feeds(void) {
    keymap_config.no_gui = true;
    housekeeping_task_kb();
    CHECK(gui_cue);
    keymap_config.no_gui = false;
    housekeeping_task_kb();
    CHECK(!gui_cue);
    notify_usb_device_state_change_kb((struct usb_device_state){USB_DEVICE_STATE_CONFIGURED});
    CHECK(usb_sessions == 0);
    notify_usb_device_state_change_kb((struct usb_device_state){USB_DEVICE_STATE_INIT});
    CHECK(usb_sessions == 1);
}

// The watchdog starts with the board and is fed by the main loop.
static void test_watchdog(void) {
    // Feeding before the start must not touch the peripheral.
    fake_wwdt.FEED = 0;
    snowfox_watchdog_feed();
    CHECK(fake_wwdt.FEED == 0);
    keyboard_post_init_kb();
    CHECK(fake_wwdt.MOD == 3 && fake_wwdt.CLKSEL == 0);
    CHECK(fake_wwdt.TC == 4 * 3000000u && fake_wwdt.TC <= 0xFFFFFFu);
    CHECK(fake_syscon.SYSAHBCLKCTRL & SYSCON_SYSAHBCLKCTRL_WWDT);
    fake_wwdt.FEED = 0;
    housekeeping_task_kb();
    CHECK(fake_wwdt.FEED == 0x55);
}

// A macro may pause for longer than the watchdog allows.
static void test_long_macro_delay(void) {
    waits = unfed_waits = waited_ms = longest_wait = 0;
    fake_wwdt.FEED = 0;
    send_string_wait_ms(12345);
    CHECK(waited_ms == 12345 && longest_wait <= 1000 && unfed_waits == 0);
    waits = waited_ms = 0;
    send_string_wait_ms(0);
    CHECK(waits == 1 && waited_ms == 0);
}

// A host may queue VIA requests faster than the main loop comes around again.
static void test_via_traffic_feeds(void) {
    uint8_t data[32] = {0};
    fake_wwdt.FEED = 0;
    CHECK(!via_command_kb(data, sizeof(data))); // VIA still handles the command
    CHECK(fake_wwdt.FEED == 0x55);
}

// Let the loop run with a live host: one frame per millisecond.
static bool host_runs(uint32_t ms) {
    bool connected = false;
    while (ms--) {
        ++now;
        fake_usb.INFO = (fake_usb.INFO + 1) & 0x7FF;
        connected     = usb_connected_state();
    }
    return connected;
}

// Recorded on the board: after the cable is pulled the driver stays active, VBUS
// still reads present and the frame number jumps now and then. None of that is a
// host, or keys go to the dead cable instead of Bluetooth.
static void test_dead_cable_is_not_connected(void) {
    fake_usb.DEVCMDSTAT   = 1u << 28;
    fake_usb_driver.state = USB_ACTIVE;
    CHECK(host_runs(100));
    // A busy loop: many frames pass between two looks.
    now += 3000;
    fake_usb.INFO = (fake_usb.INFO + 3000) & 0x7FF;
    CHECK(usb_connected_state());
    CHECK(host_runs(20));
    now += 100; // the cable is out: frames stop
    host_runs(1);
    for (uint32_t i = 0; i < 100; ++i) {
        ++now;
        const bool connected = usb_connected_state();
        CHECK(i < 80 || !connected);
    }
    // Stray jumps never look like a host.
    for (uint32_t i = 0; i < 2000; ++i) {
        ++now;
        if (i % 37 == 0) fake_usb.INFO = (fake_usb.INFO + 1 + i % 613) & 0x7FF;
        CHECK(!usb_connected_state());
    }
    // Nor does a count that runs at the wrong speed.
    for (uint32_t i = 0; i < 2000; ++i) {
        ++now;
        fake_usb.INFO = (fake_usb.INFO + (i % 2 ? 0 : 3)) & 0x7FF;
        CHECK(!usb_connected_state());
    }
    CHECK(host_runs(100)); // plugged in again
    fake_usb_driver.state = USB_SUSPENDED;
    CHECK(!usb_connected_state());
    fake_usb.DEVCMDSTAT = 0;
}

// Saving from VIA writes settings with interrupts off, so the millisecond clock
// falls behind the USB frames. That must not look like a pulled cable.
static void test_settings_writes_keep_usb(void) {
    fake_usb_driver.state = USB_ACTIVE;
    CHECK(host_runs(100));
    for (uint32_t i = 0; i < 500; ++i) {
        ++now;
        fake_usb.INFO = (fake_usb.INFO + 3) & 0x7FF; // two milliseconds lost each
        ++snowfox_eeprom_writes;
        CHECK(usb_connected_state());
    }
    CHECK(host_runs(100));
}

// The core only sleeps without a computer once typing has paused. VBUS reads
// present after an unplug on this board, so it cannot decide.
static void test_battery_nap(void) {
    fake_usb.DEVCMDSTAT   = 1u << 28;
    fake_usb_driver.state = USB_ACTIVE;
    now += 100;
    usb_connected_state();
    for (int i = 0; i < 6; ++i) {
        now += 20;
        usb_connected_state();
    }
    waits = waited_ms = 0;
    idle_ms = 999;
    housekeeping_task_kb();
    CHECK(waits == 0);
    idle_ms = 1000;
    housekeeping_task_kb();
    CHECK(waits == 1 && waited_ms == 1);
    CHECK(host_runs(100)); // a live computer: stay fast
    housekeeping_task_kb();
    CHECK(waits == 1);
    fake_usb.DEVCMDSTAT = 0;
    idle_ms = 0;
}

// A macro pause must not hold back the keys typed before it on Bluetooth.
static void test_macro_pause_sends_first(void) {
    flushes = 0;
    send_string_wait_ms(0);
    CHECK(flushes == 0);
    send_string_wait_ms(1000);
    CHECK(flushes == 1);
}

// Force Quit and Task Manager must reach the host as Escape.
static void test_grave_escape_chords(void) {
    static const struct { uint8_t mods, expected; } cases[] = {
        {0, KC_ESCAPE},
        {0x02, KC_GRAVE},        // Shift+Esc types ~
        {0x08, KC_GRAVE},        // Cmd+Esc is Cmd+`
        {0x08 | 0x04, KC_ESCAPE}, // Cmd+Option+Esc
        {0x01 | 0x02, KC_ESCAPE}, // Ctrl+Shift+Esc
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        keyrecord_t record = {.event = {.pressed = true}};
        mods = cases[i].mods;
        process_grave_esc(QK_GRAVE_ESCAPE, &record);
        CHECK(added == cases[i].expected);
        record.event.pressed = false;
        process_grave_esc(QK_GRAVE_ESCAPE, &record);
    }
}

int main(void) {
    test_fn_keys();
    test_update_needs_a_hold();
    test_factory_reset_hold();
    test_cancelled_reset_stays_cancelled();
    test_status_and_hold_cues();
    test_loader_entry_and_faults();
    test_lighting_state_feeds();
    test_grave_escape_chords();
    test_watchdog();
    test_long_macro_delay();
    test_via_traffic_feeds();
    test_dead_cable_is_not_connected();
    test_battery_nap();
    test_settings_writes_keep_usb();
    test_macro_pause_sends_first();
    if (failures) {
        printf("Snowfox board key checks failed: %d\n", failures);
        return 1;
    }
    printf("Snowfox board key checks passed.\n");
    return 0;
}

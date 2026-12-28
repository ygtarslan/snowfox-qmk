// SPDX-License-Identifier: GPL-2.0-or-later
/* Native host harness for the Phase 15 Snowfox VIA contract.
 *
 * Compiles the real board via_board.c and profiles.c (through wrappers) with
 * minimised fake QMK headers in stubs/ and perimeter functions defined here.
 * It checks malformed/unknown custom requests, no-write rules, RGB idle and
 * profile persistence, USB rollover, radio controls, old IDs, EEPROM word bit
 * ownership, and legacy/battery/profile/label migrations including resume.
 *
 * Usage:
 *   via_harness selftest
 *   via_harness migrate --kb 0x... --user 0x... [--keymap file.hex]
 *       [--via-valid 0|1] [--keymap-word 0x...] [--fail-kb N]
 *       [--fail-dyn N] [--fail-user N] [--partial-dyn 0|1]
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VIA_ENABLE 1
#include "qmk_keyboard.h"
#include "via.h"
#include "connection.h"
#include "snowfox.h"
#include "fn_presets.h"
#include "radio.h"
#include "sled1734x.h"

#define H_LAYERS 4
#define H_ROWS 8
#define H_COLS 9
#define H_MAP_BYTES (H_LAYERS * H_ROWS * H_COLS * 2)

enum {
    H_RADIO_STATUS = 0x30,
    H_RADIO_SLOT = 0x31,
    H_RADIO_PAIR = 0x32,
    H_RADIO_CONNECT = 0x34,
    H_RADIO_DISCONNECT = 0x35,
    H_HOST_PROFILE_USB = 0x36,
    H_USB_ROLLOVER = 0x3A,
    H_RGB_IDLE = 0x41,
};

typedef struct {
    uint32_t kb;
    uint32_t user;
    uint16_t keymap_word;
    uint16_t default_layer;
    uint16_t keymap[H_LAYERS][H_ROWS][H_COLS];
    uint16_t raw_default[H_LAYERS][H_ROWS][H_COLS];
    bool     via_valid;
    bool     eeprom_erased;

    int fail_kb_writes;
    int fail_user_writes;
    int fail_dyn_writes;
    bool fail_dyn_partial;
    int fail_keymap_writes;

    uint32_t kb_writes;
    uint32_t user_writes;
    uint32_t keymap_writes;
    uint32_t default_layer_writes;
    uint32_t dyn_attempts;
    uint32_t process_magic_calls;
    uint16_t last_magic_keycode;
    bool     last_magic_pressed;
    uint32_t clear_keyboard_calls;

    uint8_t  rgb_idle_choice;
    uint32_t rgb_idle_set_calls;
    uint32_t rgb_idle_save_calls;
    bool     rgb_save_fail;

    const char *radio_status;
    uint8_t     radio_slot;
    uint32_t    radio_select_calls;
    uint8_t     radio_last_slot;
    bool        radio_last_pair;
    uint32_t    radio_connect_calls;
    uint32_t    radio_disconnect_calls;

    connection_host_t connection_host;
    uint8_t     default_layer_calls;
    uint8_t     last_default_layer;
    uint32_t    persistent_default_calls;

    /* S08 preset-apply input guard perimeter (defaults: input fully clear). */
    bool        matrix_any_on;
    bool        tapping_pending;
    uint8_t     mods;
    uint8_t     weak_mods;
    uint8_t     oneshot_mods;
    uint8_t     oneshot_locked_mods;
} h_state_t;

static h_state_t H;
keymap_config_t keymap_config;
static uint16_t h_keymap_eeprom;
layer_state_t default_layer_state;

static void h_reset(void) {
    memset(&H, 0, sizeof(H));
    H.via_valid = true;
    H.radio_status = "Connected";
    H.radio_slot = 2;
    H.connection_host = CONNECTION_HOST_USB;
    H.keymap_word = 0;
    memset(&keymap_config, 0, sizeof(keymap_config));
    h_keymap_eeprom = 0;
    default_layer_state = 0;
}

bool via_eeprom_is_valid(void) {
    return H.via_valid;
}

bool snowfox_eeprom_settings_erased(void) {
    return H.eeprom_erased;
}

uint32_t eeconfig_read_kb(void) {
    return H.kb;
}

void eeconfig_update_kb(uint32_t value) {
    H.kb_writes++;
    if (H.fail_kb_writes > 0) {
        H.fail_kb_writes--;
        return;
    }
    H.kb = value;
}

uint32_t eeconfig_read_user(void) {
    return H.user;
}

void eeconfig_update_user(uint32_t value) {
    H.user_writes++;
    if (H.fail_user_writes > 0) {
        H.fail_user_writes--;
        return;
    }
    H.user = value;
}

void eeconfig_read_keymap(keymap_config_t *config) {
    config->raw = h_keymap_eeprom;
}

void eeconfig_update_keymap(const keymap_config_t *config) {
    H.keymap_writes++;
    if (H.fail_keymap_writes > 0) {
        H.fail_keymap_writes--;
        return;
    }
    h_keymap_eeprom = config->raw;
}

layer_state_t eeconfig_read_default_layer(void) {
    return H.default_layer;
}

void eeconfig_update_default_layer(layer_state_t state) {
    H.default_layer_writes++;
    H.default_layer = state;
}

uint16_t dynamic_keymap_get_keycode(uint8_t layer, uint8_t row, uint8_t column) {
    if (layer >= H_LAYERS || row >= H_ROWS || column >= H_COLS) {
        return KC_NO;
    }
    return H.keymap[layer][row][column];
}

void dynamic_keymap_set_keycode(uint8_t layer, uint8_t row, uint8_t column, uint16_t keycode) {
    if (layer >= H_LAYERS || row >= H_ROWS || column >= H_COLS) {
        return;
    }
    H.dyn_attempts++;
    if (H.fail_dyn_writes > 0) {
        H.fail_dyn_writes--;
        if (H.fail_dyn_partial) {
            H.keymap[layer][row][column] = (uint16_t)((keycode & 0xFF00u) | (H.keymap[layer][row][column] & 0x00FFu));
        }
        return;
    }
    H.keymap[layer][row][column] = keycode;
}

uint16_t keycode_at_keymap_location_raw(uint8_t layer, uint8_t row, uint8_t column) {
    if (layer >= H_LAYERS || row >= H_ROWS || column >= H_COLS) {
        return KC_NO;
    }
    return H.raw_default[layer][row][column];
}

bool process_magic(uint16_t keycode, keyrecord_t *record) {
    if (!record || !record->event.pressed || (keycode != NK_ON && keycode != NK_OFF)) {
        return true;
    }
    H.process_magic_calls++;
    H.last_magic_keycode = keycode;
    H.last_magic_pressed = record->event.pressed;
    H.clear_keyboard_calls++;
    keymap_config_t config;
    eeconfig_read_keymap(&config);
    config.nkro = (keycode == NK_ON);
    eeconfig_update_keymap(&config);
    keymap_config = config;
    return false;
}

/* RGB idle perimeter: mirrors the real indicators.c cache/bit-save rules. */
uint8_t snowfox_rgb_idle_get(void) {
    return H.rgb_idle_choice;
}

bool snowfox_rgb_idle_set(uint8_t choice) {
    H.rgb_idle_set_calls++;
    if (choice >= 5) {
        return false;
    }
    H.rgb_idle_choice = choice;
    return true;
}

static bool h_cue_match;
void snowfox_lighting_cue_match(bool match) { h_cue_match = match; }
bool snowfox_lighting_cue_matches(void) { return h_cue_match; }

bool snowfox_rgb_idle_save(void) {
    H.rgb_idle_save_calls++;
    if (H.rgb_save_fail) {
        return false;
    }
    const uint32_t previous = eeconfig_read_kb();
    if (!snowfox_settings_valid(previous)) {
        return false;
    }
    const uint32_t next = (previous & ~SNOWFOX_RGB_IDLE_BITS) | ((uint32_t)H.rgb_idle_choice << SNOWFOX_RGB_IDLE_SHIFT);
    if (next != previous) {
        eeconfig_update_kb(next);
    }
    return eeconfig_read_kb() == next;
}

/* Radio perimeter: records calls; real radio.c owns selection/pairing actions. */
const char *snowfox_radio_status(void) {
    return H.radio_status;
}

uint8_t snowfox_radio_slot(void) {
    return H.radio_slot;
}

void snowfox_radio_select(uint8_t slot, bool pair) {
    H.radio_select_calls++;
    H.radio_last_slot = slot;
    H.radio_last_pair = pair;
}

void snowfox_radio_connect(void) {
    H.radio_connect_calls++;
}

void snowfox_radio_disconnect(void) {
    H.radio_disconnect_calls++;
}

uint8_t snowfox_radio_connected_slot(void) {
    return 0;
}

/* Profiles.c perimeter. */
connection_host_t connection_get_host(void) {
    return H.connection_host;
}

layer_state_t default_layer_state_set_user(layer_state_t state) {
    return state;
}

void set_single_default_layer(uint8_t layer) {
    H.default_layer_calls++;
    H.last_default_layer = layer;
    default_layer_state = (layer_state_t)(1u << layer);
}

void set_single_persistent_default_layer(uint8_t layer) {
    H.persistent_default_calls++;
    H.last_default_layer = layer;
    default_layer_state = (layer_state_t)(1u << layer);
    eeconfig_update_default_layer(default_layer_state);
}

uint8_t get_highest_layer(layer_state_t state) {
    uint8_t result = 0;
    while (state >>= 1) {
        result++;
    }
    return result;
}

void matrix_scan_user(void) {}
void host_task(void) {}

/* S08 preset-apply input guard perimeter. Defaults (h_reset memset) are input
 * fully clear, so explicit apply succeeds; tests can set these to exercise the
 * reject-before-write branch. */
bool matrix_is_on(uint8_t row, uint8_t col) { (void)row; (void)col; return H.matrix_any_on; }
bool action_tapping_is_pending(void) { return H.tapping_pending; }
uint8_t get_mods(void) { return H.mods; }
uint8_t get_weak_mods(void) { return H.weak_mods; }
uint8_t get_oneshot_mods(void) { return H.oneshot_mods; }
uint8_t get_oneshot_locked_mods(void) { return H.oneshot_locked_mods; }

void snowfox_profiles_init(void);
void snowfox_profile_select(uint8_t layer);
uint8_t snowfox_host_profile_get(uint8_t host);
bool snowfox_host_profile_set(uint8_t host, uint8_t preference);
void via_init_kb(void);
void eeconfig_init_kb(void);
void via_custom_value_command_kb(uint8_t *data, uint8_t length);
void matrix_scan_kb(void);

/* ------------------------------------------------------------------------- */
#define CHECK(cond)                                                                                  \
    do {                                                                                             \
        if (!(cond)) {                                                                               \
            fprintf(stderr, "VIA harness check failed line %d: %s\n", __LINE__, #cond);              \
            return 1;                                                                                \
        }                                                                                            \
    } while (0)

static void h_fill_keymap(uint16_t value) {
    for (int l = 0; l < H_LAYERS; ++l)
        for (int r = 0; r < H_ROWS; ++r)
            for (int c = 0; c < H_COLS; ++c)
                H.keymap[l][r][c] = value;
}

static void h_clear_raw_defaults(void) {
    memset(H.raw_default, 0, sizeof(H.raw_default));
}

static void h_set_keymap_eeprom(uint16_t value) {
    h_keymap_eeprom = value;
    keymap_config.raw = value;
}

static uint16_t h_get_keymap_eeprom(void) {
    keymap_config_t config;
    eeconfig_read_keymap(&config);
    return config.raw;
}

static int test_malformed(void) {
    h_reset();
    uint8_t buf[32];
    memset(buf, 0xAA, sizeof(buf));
    via_custom_value_command_kb(buf, 0);
    CHECK(buf[0] == 0xAA);
    CHECK(H.kb_writes == 0 && H.user_writes == 0 && H.dyn_attempts == 0);
    for (uint8_t len = 1; len <= 3; ++len) {
        memset(buf, 0xAA, sizeof(buf));
        buf[0] = id_custom_get_value;
        buf[1] = id_custom_channel;
        buf[2] = H_RGB_IDLE;
        buf[3] = 0;
        uint8_t before[32];
        memcpy(before, buf, sizeof(buf));
        via_custom_value_command_kb(buf, len);
        CHECK(buf[0] == id_unhandled);
        for (int i = 1; i < 32; ++i) {
            CHECK(buf[i] == before[i]);
        }
        CHECK(H.kb_writes == 0 && H.user_writes == 0 && H.radio_select_calls == 0);
    }
    for (int ch = 1; ch <= 5; ++ch) {
        uint8_t b[32] = {id_custom_get_value, (uint8_t)ch, H_RGB_IDLE, 0};
        via_custom_value_command_kb(b, 4);
        CHECK(b[0] == id_unhandled);
        CHECK(H.kb_writes == 0);
    }
    for (int cmd = 0; cmd < 256; ++cmd) {
        if (cmd == id_custom_get_value || cmd == id_custom_set_value || cmd == id_custom_save) {
            continue;
        }
        uint8_t b[32] = {0};
        b[0] = (uint8_t)cmd;
        b[1] = id_custom_channel;
        b[2] = H_RGB_IDLE;
        b[3] = 1;
        via_custom_value_command_kb(b, 4);
        CHECK(b[0] == id_unhandled);
    }
    const uint8_t unknown_ids[] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09,
                                   0x0A, 0x0B, 0x0C, 0x33, 0x3B, 0x40, 0x80, 0xFF};
    for (size_t i = 0; i < sizeof(unknown_ids); ++i) {
        for (int cmd = 0; cmd <= 1; ++cmd) {
            uint8_t b[32] = {0};
            b[0] = cmd ? id_custom_set_value : id_custom_get_value;
            b[1] = id_custom_channel;
            b[2] = unknown_ids[i];
            b[3] = 1;
            uint32_t kw = H.kb_writes, uw = H.user_writes, rs = H.radio_select_calls,
                     rc = H.radio_connect_calls, rd = H.radio_disconnect_calls, mc = H.process_magic_calls;
            via_custom_value_command_kb(b, 32);
            CHECK(b[0] == id_unhandled);
            CHECK(H.kb_writes == kw && H.user_writes == uw && H.radio_select_calls == rs &&
                  H.radio_connect_calls == rc && H.radio_disconnect_calls == rd &&
                  H.process_magic_calls == mc);
        }
    }
    return 0;
}

static int test_status_and_radio(void) {
    h_reset();
    uint8_t buf[32];
    H.radio_status = "Connected; USB priority";
    memset(buf, 0xCC, sizeof(buf));
    buf[0] = id_custom_get_value;
    buf[1] = id_custom_channel;
    buf[2] = H_RADIO_STATUS;
    via_custom_value_command_kb(buf, 32);
    CHECK(buf[0] == id_custom_get_value);
    CHECK(strcmp((char *)buf + 3, "Connected; USB priority") == 0);
    CHECK(buf[3 + strlen(H.radio_status) + 1] == 0xCC);
    memset(buf, 0xCC, sizeof(buf));
    buf[0] = id_custom_get_value;
    buf[1] = id_custom_channel;
    buf[2] = H_RADIO_STATUS;
    via_custom_value_command_kb(buf, 7);
    CHECK(buf[0] == id_custom_get_value);
    CHECK(memcmp(buf + 3, "Con", 3) == 0);
    CHECK(buf[6] == '\0');
    CHECK(buf[7] == 0xCC);
    memset(buf, 0xCC, sizeof(buf));
    buf[0] = id_custom_get_value;
    buf[1] = id_custom_channel;
    buf[2] = H_RADIO_STATUS;
    via_custom_value_command_kb(buf, 4);
    CHECK(buf[0] == id_custom_get_value);
    CHECK(buf[3] == '\0');
    CHECK(buf[4] == 0xCC);
    memset(buf, 0, sizeof(buf));
    buf[0] = id_custom_set_value;
    buf[1] = id_custom_channel;
    buf[2] = H_RADIO_STATUS;
    buf[3] = 1;
    via_custom_value_command_kb(buf, 32);
    CHECK(buf[0] == id_unhandled);
    /* Slot GET/SET. */
    memset(buf, 0, sizeof(buf));
    buf[0] = id_custom_get_value;
    buf[1] = id_custom_channel;
    buf[2] = H_RADIO_SLOT;
    buf[3] = 0xEE;
    via_custom_value_command_kb(buf, 4);
    CHECK(buf[0] == id_custom_get_value && buf[3] == 2);
    CHECK(H.radio_select_calls == 0);
    for (int v = 0; v < 256; ++v) {
        uint8_t b[32] = {id_custom_set_value, id_custom_channel, H_RADIO_SLOT, (uint8_t)v};
        uint32_t calls = H.radio_select_calls;
        via_custom_value_command_kb(b, 4);
        if (v >= 1 && v <= 3) {
            CHECK(b[0] == id_custom_set_value);
            CHECK(H.radio_select_calls == calls + 1);
            CHECK(H.radio_last_slot == v && H.radio_last_pair == false);
        } else {
            CHECK(b[0] == id_unhandled);
            CHECK(H.radio_select_calls == calls);
        }
    }
    /* Pair GET returns 0; SET 0 no-op; any nonzero pairs the selected slot. */
    uint32_t before = H.radio_select_calls;
    uint8_t pair[32] = {id_custom_set_value, id_custom_channel, H_RADIO_PAIR, 0};
    via_custom_value_command_kb(pair, 4);
    CHECK(pair[0] == id_custom_set_value && H.radio_select_calls == before);
    const uint8_t nonzero_values[] = {1, 2, 127, 255};
    for (size_t i = 0; i < sizeof(nonzero_values); ++i) {
        uint8_t get[32] = {id_custom_get_value, id_custom_channel, H_RADIO_PAIR, 0x77};
        via_custom_value_command_kb(get, 4);
        CHECK(get[0] == id_custom_get_value && get[3] == 0);
        uint8_t set[32] = {id_custom_set_value, id_custom_channel, H_RADIO_PAIR, nonzero_values[i]};
        via_custom_value_command_kb(set, 4);
        CHECK(set[0] == id_custom_set_value);
        CHECK(H.radio_select_calls == before + 1);
        CHECK(H.radio_last_slot == 2 && H.radio_last_pair == true);
        before = H.radio_select_calls;
    }
    /* Connect/disconnect GET returns 0; SET 0 no-op; nonzero triggers. */
    for (int id = 0; id < 2; ++id) {
        uint8_t vid = id ? H_RADIO_DISCONNECT : H_RADIO_CONNECT;
        uint32_t *counter = id ? &H.radio_disconnect_calls : &H.radio_connect_calls;
        uint8_t get[32] = {id_custom_get_value, id_custom_channel, vid, 0x77};
        via_custom_value_command_kb(get, 4);
        CHECK(get[0] == id_custom_get_value && get[3] == 0);
        uint32_t old = *counter;
        uint8_t off[32] = {id_custom_set_value, id_custom_channel, vid, 0};
        via_custom_value_command_kb(off, 4);
        CHECK(*counter == old);
        uint8_t on[32] = {id_custom_set_value, id_custom_channel, vid, 1};
        via_custom_value_command_kb(on, 4);
        CHECK(*counter == old + 1);
    }
    /* SAVE on channel 0 with radio enabled but without RGB save semantics is not reached here (RGB enabled). */
    return 0;
}

static int test_idle_and_save(void) {
    h_reset();
    H.kb = SNOWFOX_RADIO_SETTINGS | 0x01u | SNOWFOX_GAUGE_READY | SNOWFOX_PROFILE_READY |
           (3u << SNOWFOX_RGB_IDLE_SHIFT);
    H.rgb_idle_choice = 0;
    uint8_t get[32] = {id_custom_get_value, id_custom_channel, H_RGB_IDLE, 0xEE};
    via_custom_value_command_kb(get, 4);
    CHECK(get[0] == id_custom_get_value && get[3] == 0);
    for (int v = 0; v < 256; ++v) {
        uint8_t b[32] = {id_custom_set_value, id_custom_channel, H_RGB_IDLE, (uint8_t)v};
        uint8_t prev = H.rgb_idle_choice;
        uint32_t kw = H.kb_writes;
        via_custom_value_command_kb(b, 4);
        if (v < 5) {
            CHECK(b[0] == id_custom_set_value);
            CHECK(H.rgb_idle_choice == v);
        } else {
            CHECK(b[0] == id_unhandled);
            CHECK(H.rgb_idle_choice == prev);
        }
        CHECK(H.kb_writes == kw);
    }
    H.kb = SNOWFOX_RADIO_SETTINGS | 0x05u | SNOWFOX_GAUGE_READY | SNOWFOX_PROFILE_READY |
           (1u << SNOWFOX_RGB_IDLE_SHIFT);
    H.rgb_idle_choice = 4;
    H.kb_writes = 0;
    uint8_t save[32] = {id_custom_save, id_custom_channel, 0x99, 0};
    via_custom_value_command_kb(save, 4);
    CHECK(save[0] == id_custom_save);
    CHECK(H.kb_writes == 1);
    CHECK(H.kb == (SNOWFOX_RADIO_SETTINGS | 0x05u | SNOWFOX_GAUGE_READY | SNOWFOX_PROFILE_READY |
                   (4u << SNOWFOX_RGB_IDLE_SHIFT)));
    H.kb_writes = 0;
    via_custom_value_command_kb(save, 4);
    CHECK(save[0] == id_custom_save && H.kb_writes == 0);
    H.kb = 0x53464D05u;
    H.kb_writes = 0;
    uint8_t bad[32] = {id_custom_save, id_custom_channel, 0, 0};
    via_custom_value_command_kb(bad, 4);
    CHECK(bad[0] == id_unhandled && H.kb_writes == 0 && H.kb == 0x53464D05u);
    H.kb = SNOWFOX_RADIO_SETTINGS | SNOWFOX_GAUGE_READY | SNOWFOX_PROFILE_READY;
    H.rgb_save_fail = true;
    via_custom_value_command_kb(bad, 4);
    CHECK(bad[0] == id_unhandled && H.kb_writes == 0);
    H.rgb_save_fail = false;
    /* Validation gate accepts only signature (0x53465000) plus allocated bits. */
    CHECK(snowfox_settings_valid(SNOWFOX_RADIO_SETTINGS | SNOWFOX_SETTINGS_BITS));
    CHECK(!snowfox_settings_valid(0xFFFFFFFFu));
    CHECK(!snowfox_settings_valid(0));
    for (int bit = 0; bit < 32; ++bit) {
        uint32_t word = (SNOWFOX_RADIO_SETTINGS ^ (1u << bit));
        bool allocated = ((SNOWFOX_SETTINGS_BITS >> bit) & 1u) != 0;
        CHECK(snowfox_settings_valid(word) == allocated);
    }
    return 0;
}

static int test_profiles_and_rollover(void) {
    h_reset();
    H.user = SNOWFOX_VIA_SETTINGS | 0x9C;
    snowfox_profiles_init();
    CHECK(snowfox_host_profile_get(0) == 0);
    CHECK(snowfox_host_profile_get(1) == 0); /* stored value 3 maps to remember */
    CHECK(snowfox_host_profile_get(2) == 1);
    CHECK(snowfox_host_profile_get(3) == 2);
    for (uint8_t host = 0; host < 4; ++host) {
        uint8_t b[32] = {id_custom_get_value, id_custom_channel, (uint8_t)(H_HOST_PROFILE_USB + host), 0xEE};
        via_custom_value_command_kb(b, 4);
        CHECK(b[0] == id_custom_get_value);
        CHECK(b[3] == snowfox_host_profile_get(host));
    }
    /* Invalid preference values and out-of-range host IDs. */
    for (int pref = 3; pref < 256; pref += 63) {
        uint8_t b[32] = {id_custom_set_value, id_custom_channel, H_HOST_PROFILE_USB, (uint8_t)pref};
        uint32_t uw = H.user_writes;
        via_custom_value_command_kb(b, 4);
        CHECK(b[0] == id_unhandled && H.user_writes == uw);
    }
    for (int id = H_HOST_PROFILE_USB + 4; id < 0x3A; ++id) {
        uint8_t b[32] = {id_custom_set_value, id_custom_channel, (uint8_t)id, 1};
        via_custom_value_command_kb(b, 4);
        CHECK(b[0] == id_unhandled);
    }
    /* Unchanged preference does not write. */
    H.user_writes = 0;
    uint8_t same[32] = {id_custom_set_value, id_custom_channel, (uint8_t)(H_HOST_PROFILE_USB + 3), 2};
    via_custom_value_command_kb(same, 4);
    CHECK(same[0] == id_custom_set_value && H.user_writes == 0);
    /* Changed preference preserves signature, label bits and bit 15. */
    H.user = SNOWFOX_VIA_SETTINGS | 0x9C | (5u << SNOWFOX_LABEL_MIGRATION_SHIFT) | 0x8000u;
    snowfox_profiles_init();
    uint8_t changed[32] = {id_custom_set_value, id_custom_channel, (uint8_t)(H_HOST_PROFILE_USB + 1), 1};
    H.user_writes = 0;
    via_custom_value_command_kb(changed, 4);
    CHECK(changed[0] == id_custom_set_value);
    CHECK(H.user_writes == 1);
    CHECK(H.user == (SNOWFOX_VIA_SETTINGS | 0x94 | (5u << SNOWFOX_LABEL_MIGRATION_SHIFT) | 0x8000u));
    CHECK(snowfox_host_profile_get(1) == 1);
    /* Readback failure leaves cache and word unchanged and reports unhandled. */
    uint32_t before_user = H.user;
    H.fail_user_writes = 1;
    uint8_t fail[32] = {id_custom_set_value, id_custom_channel, (uint8_t)(H_HOST_PROFILE_USB + 2), 2};
    via_custom_value_command_kb(fail, 4);
    CHECK(fail[0] == id_unhandled);
    CHECK(H.user == before_user);
    CHECK(snowfox_host_profile_get(2) == 1);
    /* Invalid/erased user word resets to signature defaults before writing. */
    H.user = 0xFFFFFFFFu;
    snowfox_profiles_init();
    CHECK(snowfox_host_profile_get(0) == 0);
    uint8_t fresh[32] = {id_custom_set_value, id_custom_channel, H_HOST_PROFILE_USB, 2};
    via_custom_value_command_kb(fresh, 4);
    CHECK(fresh[0] == id_custom_set_value);
    CHECK(H.user == (SNOWFOX_VIA_SETTINGS | 2u));
    /* Profile key selection: USB persists, Bluetooth is temporary. */
    H.connection_host = CONNECTION_HOST_USB;
    matrix_scan_kb(); /* resolves active_host = USB */
    uint32_t p = H.persistent_default_calls;
    uint32_t d = H.default_layer_writes;
    snowfox_profile_select(SNOWFOX_MAC);
    CHECK(H.persistent_default_calls == p + 1 && H.default_layer_writes == d + 1);
    CHECK(H.last_default_layer == SNOWFOX_MAC && default_layer_state == (1u << SNOWFOX_MAC));
    H.connection_host = CONNECTION_HOST_BLUETOOTH;
    matrix_scan_kb(); /* connected slot 0 -> NO_PROFILE_HOST */
    uint32_t temp = H.default_layer_calls;
    p = H.persistent_default_calls;
    snowfox_profile_select(SNOWFOX_WINDOWS);
    CHECK(H.persistent_default_calls == p);
    CHECK(H.default_layer_calls == temp + 1 && H.last_default_layer == SNOWFOX_WINDOWS);
    /* USB rollover QMK keymap word path. */
    h_set_keymap_eeprom(0x0F55);
    H.keymap_writes = 0;
    H.process_magic_calls = 0;
    uint8_t rget[32] = {id_custom_get_value, id_custom_channel, H_USB_ROLLOVER, 0xEE};
    via_custom_value_command_kb(rget, 4);
    CHECK(rget[0] == id_custom_get_value && rget[3] == 0);
    for (int v = 2; v < 256; v += 51) {
        uint8_t b[32] = {id_custom_set_value, id_custom_channel, H_USB_ROLLOVER, (uint8_t)v};
        uint32_t kw = H.keymap_writes, pm = H.process_magic_calls;
        via_custom_value_command_kb(b, 4);
        CHECK(b[0] == id_unhandled && H.keymap_writes == kw && H.process_magic_calls == pm);
    }
    /* Same value no-op. */
    uint8_t same_r[32] = {id_custom_set_value, id_custom_channel, H_USB_ROLLOVER, 0};
    via_custom_value_command_kb(same_r, 4);
    CHECK(same_r[0] == id_custom_set_value && H.keymap_writes == 0 && H.process_magic_calls == 0);
    /* Change enables NKRO, clears keyboard via process_magic, preserves other bits. */
    uint8_t on[32] = {id_custom_set_value, id_custom_channel, H_USB_ROLLOVER, 1};
    via_custom_value_command_kb(on, 4);
    CHECK(on[0] == id_custom_set_value);
    CHECK(H.process_magic_calls == 1 && H.last_magic_keycode == NK_ON && H.last_magic_pressed);
    CHECK(H.clear_keyboard_calls == 1 && H.keymap_writes == 1);
    CHECK(h_get_keymap_eeprom() == 0x0FD5u);
    uint8_t rget1[32] = {id_custom_get_value, id_custom_channel, H_USB_ROLLOVER, 0xEE};
    keymap_config_t cfg;
    eeconfig_read_keymap(&cfg);
    keymap_config = cfg;
    via_custom_value_command_kb(rget1, 4);
    CHECK(rget1[0] == id_custom_get_value && rget1[3] == 1);
    uint8_t off[32] = {id_custom_set_value, id_custom_channel, H_USB_ROLLOVER, 0};
    via_custom_value_command_kb(off, 4);
    CHECK(off[0] == id_custom_set_value);
    CHECK(H.process_magic_calls == 2 && H.last_magic_keycode == NK_OFF);
    CHECK(h_get_keymap_eeprom() == 0x0F55u);
    /* Readback failure reports unhandled and leaves stored word unchanged. */
    eeconfig_read_keymap(&cfg);
    keymap_config = cfg;
    H.fail_keymap_writes = 1;
    H.keymap_writes = 0;
    uint8_t fail_r[32] = {id_custom_set_value, id_custom_channel, H_USB_ROLLOVER, 1};
    via_custom_value_command_kb(fail_r, 4);
    CHECK(fail_r[0] == id_unhandled);
    CHECK(H.keymap_writes == 1 && h_get_keymap_eeprom() == 0x0F55u);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Migration scenarios use the real via_init_kb()/eeconfig_init_kb(). */

static void h_setup_legacy_fixture(void) {
    h_reset();
    H.via_valid = true;
    H.kb = 0;
    H.user = 0xFFFFFFFFu;
    h_fill_keymap(KC_TRNS);
    h_clear_raw_defaults();
    H.keymap[0][0][0] = KC_A;   /* custom base, old default is QK_GESC */
    H.keymap[0][0][2] = KC_2;   /* unchanged old_base default */
    H.keymap[1][1][1] = KC_TRNS;/* earlier_transparent Q/w -> old_fn becomes KC_NO */
    H.keymap[3][3][2] = KC_TRNS;/* earlier_transparent Z -> old_fn becomes SNOWFOX_BT_1 */
    H.keymap[1][1][4] = KC_B;   /* customized Fn cell preserved */
    H.keymap[1][0][4] = SNOWFOX_SCREENSHOT; /* custom keycode preserved */
    H.keymap[2][0][1] = KC_F10; /* old spare custom moves to Mac */
    H.raw_default[0][0][2] = 0x2001; /* Windows default marker for old_base KC_2 */
    H.raw_default[1][0][2] = 0x2002; /* Mac default marker */
    H.raw_default[2][0][1] = KC_F1;  /* new F-row default installed during legacy migration */
    H.raw_default[2][0][2] = KC_F2;
    H.raw_default[3][1][1] = SNOWFOX_PROFILE_MAC;
    H.raw_default[3][3][2] = SNOWFOX_BT_1;
    H.raw_default[3][7][4] = SNOWFOX_BATTERY;
}

typedef struct {
    uint32_t kb;
    uint32_t user;
    uint16_t default_layer;
    uint16_t keymap_word;
    uint16_t keymap[H_LAYERS][H_ROWS][H_COLS];
} h_snapshot_t;

static void h_snapshot(h_snapshot_t *s) {
    s->kb = H.kb;
    s->user = H.user;
    s->default_layer = H.default_layer;
    s->keymap_word = h_get_keymap_eeprom();
    memcpy(s->keymap, H.keymap, sizeof(s->keymap));
}

static int h_same_snapshot(const h_snapshot_t *a, const h_snapshot_t *b) {
    return a->kb == b->kb && a->user == b->user && a->default_layer == b->default_layer &&
           a->keymap_word == b->keymap_word && memcmp(a->keymap, b->keymap, sizeof(a->keymap)) == 0;
}

static int test_legacy_migration(void) {
    h_setup_legacy_fixture();
    H.keymap_word = 0;
    h_set_keymap_eeprom(0x0F55); /* no_gui bit 4 is set */
    via_init_kb();
    CHECK(H.kb == (SNOWFOX_RADIO_SETTINGS | SNOWFOX_GAUGE_READY | SNOWFOX_PROFILE_READY));
    CHECK(H.user == 0xFFFFFFFFu);
    CHECK(H.default_layer == (1u << SNOWFOX_WINDOWS));
    CHECK((h_get_keymap_eeprom() & EECONFIG_KEYMAP_NO_GUI) == 0);
    CHECK(h_get_keymap_eeprom() == 0x0F45u); /* only no_gui cleared; other keymap bits preserved */
    CHECK(H.keymap[0][0][0] == KC_A);
    CHECK(H.keymap[0][0][2] == 0x2001);
    CHECK(H.keymap[1][0][0] == KC_A);
    CHECK(H.keymap[1][0][1] == KC_F10);
    CHECK(H.keymap[1][0][2] == 0x2002);
    CHECK(H.keymap[2][0][1] == KC_F1);
    CHECK(H.keymap[2][0][2] == KC_F2);
    CHECK(H.keymap[3][1][1] == SNOWFOX_PROFILE_MAC);
    CHECK(H.keymap[3][3][2] == SNOWFOX_BT_1);
    CHECK(H.keymap[3][1][4] == KC_B);
    CHECK(H.keymap[3][0][4] == SNOWFOX_SCREENSHOT);
    h_snapshot_t baseline;
    h_snapshot(&baseline);
    /* Uninterrupted second boot with labels pending updates only user labels. */
    H.user_writes = 0;
    via_init_kb();
    CHECK(H.user == (SNOWFOX_VIA_SETTINGS | (5u << SNOWFOX_LABEL_MIGRATION_SHIFT)));
    CHECK(H.kb == baseline.kb && H.default_layer == baseline.default_layer);
    CHECK(memcmp(H.keymap, baseline.keymap, sizeof(H.keymap)) == 0);
    uint32_t writes = H.user_writes;
    via_init_kb();
    CHECK(H.user_writes == writes); /* labels ready is a no-op */
    /* Interrupted legacy/profile migration resumes to the identical state. */
    const int kb_fail_points[] = {1, 2, 3, 4, 5, 8, 13, 21, 34, 55, 89};
    for (size_t i = 0; i < sizeof(kb_fail_points) / sizeof(kb_fail_points[0]); ++i) {
        h_setup_legacy_fixture();
        h_set_keymap_eeprom(0x0F55);
        H.fail_kb_writes = kb_fail_points[i];
        via_init_kb();
        H.fail_kb_writes = 0;
        via_init_kb();
        h_snapshot_t got;
        h_snapshot(&got);
        CHECK(h_same_snapshot(&got, &baseline));
    }
    const int dyn_fail_points[] = {1, 2, 3, 7, 15, 31, 64, 127, 200};
    for (size_t i = 0; i < sizeof(dyn_fail_points) / sizeof(dyn_fail_points[0]); ++i) {
        h_setup_legacy_fixture();
        h_set_keymap_eeprom(0x0F55);
        H.fail_dyn_writes = dyn_fail_points[i];
        via_init_kb();
        H.fail_dyn_writes = 0;
        via_init_kb();
        h_snapshot_t got;
        h_snapshot(&got);
        CHECK(h_same_snapshot(&got, &baseline));
    }
    /* Interrupted two-byte keycode write (partial high byte) also resumes. */
    for (int i = 0; i < 4; ++i) {
        h_setup_legacy_fixture();
        h_set_keymap_eeprom(0x0F55);
        H.fail_dyn_writes = 1 + i * 7;
        H.fail_dyn_partial = true;
        via_init_kb();
        H.fail_dyn_writes = 0;
        H.fail_dyn_partial = false;
        via_init_kb();
        h_snapshot_t got;
        h_snapshot(&got);
        CHECK(h_same_snapshot(&got, &baseline));
    }
    /* F-row installation is skipped when the old F-row layer has live bindings. */
    h_setup_legacy_fixture();
    H.keymap[3][0][1] = KC_A;
    via_init_kb();
    CHECK(H.keymap[2][0][1] == KC_A);
    CHECK(H.kb == (SNOWFOX_RADIO_SETTINGS | SNOWFOX_GAUGE_READY | SNOWFOX_PROFILE_READY));
    return 0;
}

static int test_battery_and_link_migrations(void) {
    /* FN_DONE: preserve customized V and battery; fill transparent battery cell. */
    h_reset();
    H.kb = 0x53464F00u; /* FN_MIGRATION_DONE */
    H.user = 0xFFFFFFFFu;
    h_fill_keymap(KC_TRNS);
    h_clear_raw_defaults();
    H.raw_default[3][3][5] = SNOWFOX_BT_LINK;
    H.raw_default[3][7][4] = SNOWFOX_BATTERY;
    H.keymap[1][3][5] = KC_A; /* customized Fn V */
    H.keymap[1][7][4] = KC_B; /* customized battery key */
    via_init_kb();
    CHECK(H.kb == (SNOWFOX_RADIO_SETTINGS | SNOWFOX_GAUGE_READY | SNOWFOX_PROFILE_READY));
    CHECK(H.keymap[3][7][4] == KC_B); /* customized battery cell preserved */
    CHECK(H.keymap[3][3][5] == KC_A);  /* customized Fn V preserved */
    H.user = 0xFFFFFFFFu;
    via_init_kb();
    CHECK(H.user == (SNOWFOX_VIA_SETTINGS | (5u << SNOWFOX_LABEL_MIGRATION_SHIFT)));
    /* RADIO_LINK_MIGRATION_PENDING fills transparent V and battery. */
    h_reset();
    H.kb = 0x53464F01u;
    H.user = 0xFFFFFFFFu;
    h_fill_keymap(KC_TRNS);
    h_clear_raw_defaults();
    H.raw_default[3][3][5] = SNOWFOX_BT_LINK;
    H.raw_default[3][7][4] = SNOWFOX_BATTERY;
    via_init_kb();
    CHECK(H.kb == (SNOWFOX_RADIO_SETTINGS | SNOWFOX_GAUGE_READY | SNOWFOX_PROFILE_READY));
    CHECK(H.keymap[3][3][5] == SNOWFOX_BT_LINK);
    CHECK(H.keymap[3][7][4] == SNOWFOX_BATTERY);
    /* Battery migration with pending journal and interruption resume. */
    h_reset();
    H.kb = SNOWFOX_RADIO_SETTINGS | 0x05u | SNOWFOX_GAUGE_PENDING |
           (2u << SNOWFOX_RGB_IDLE_SHIFT);
    h_fill_keymap(KC_TRNS);
    h_clear_raw_defaults();
    H.keymap[1][7][4] = KC_TRNS; /* legacy Fn battery cell */
    H.raw_default[2][7][4] = SNOWFOX_BATTERY;
    H.raw_default[3][3][5] = SNOWFOX_BT_LINK;
    H.raw_default[3][7][4] = SNOWFOX_BATTERY;
    H.fail_dyn_writes = 1; /* battery key write fails */
    via_init_kb();
    CHECK((H.kb & SNOWFOX_GAUGE_PENDING) != 0);
    CHECK((H.kb & SNOWFOX_GAUGE_READY) == 0);
    CHECK((H.kb & SNOWFOX_RADIO_SELECTION_BITS) == 0x05u);
    CHECK((H.kb & SNOWFOX_RGB_IDLE_BITS) == (2u << SNOWFOX_RGB_IDLE_SHIFT));
    CHECK(H.keymap[1][7][4] == KC_TRNS);
    H.fail_dyn_writes = 0;
    via_init_kb();
    /* Completing legacy settings continues through profile migration. */
    CHECK(H.kb == (SNOWFOX_RADIO_SETTINGS | 0x05u | SNOWFOX_GAUGE_READY | SNOWFOX_PROFILE_READY));
    CHECK(H.keymap[3][7][4] == SNOWFOX_BATTERY);
    return 0;
}

static int test_journal_and_labels(void) {
    /* Handcrafted profile journal resumes at stage/index and preserves selection. */
    h_reset();
    H.kb = 0xA0000000u | 2u | (5u << 3) | (2u << 10) | (0x1234u << 13);
    h_fill_keymap(KC_TRNS);
    h_clear_raw_defaults();
    H.raw_default[3][3][5] = SNOWFOX_BT_LINK;
    H.raw_default[3][7][4] = SNOWFOX_BATTERY;
    via_init_kb();
    CHECK(H.kb == (SNOWFOX_RADIO_SETTINGS | 2u | SNOWFOX_GAUGE_READY | SNOWFOX_PROFILE_READY));
    CHECK(H.default_layer == (1u << SNOWFOX_WINDOWS));
    /* Profile-ready + labels pending: migrate only labels, preserve custom cells. */
    h_reset();
    H.kb = SNOWFOX_RADIO_SETTINGS | 1u | SNOWFOX_GAUGE_READY | SNOWFOX_PROFILE_READY;
    H.user = SNOWFOX_VIA_SETTINGS | 0x9C | 0x8000u;
    h_fill_keymap(KC_TRNS);
    h_clear_raw_defaults();
    /* Real old-label codes at the four VIA label positions on the Fn layer. */
    H.keymap[SNOWFOX_FN][1][1] = PDF(SNOWFOX_MAC);
    H.keymap[SNOWFOX_FN][1][2] = PDF(SNOWFOX_WINDOWS);
    H.keymap[SNOWFOX_FN][5][6] = TG(SNOWFOX_F_ROW);
    H.keymap[SNOWFOX_FN][3][6] = QK_BOOT;
    H.keymap[SNOWFOX_FN][1][3] = KC_A; /* unrelated custom cell */
    H.keymap[SNOWFOX_FN][3][2] = SNOWFOX_PROFILE_MAC; /* already-new keycode */
    H.keymap[SNOWFOX_FN][3][3] = SNOWFOX_UPDATE;
    via_init_kb();
    CHECK(H.user == (SNOWFOX_VIA_SETTINGS | 0x9C | (5u << SNOWFOX_LABEL_MIGRATION_SHIFT) | 0x8000u));
    CHECK(H.keymap[SNOWFOX_FN][1][1] == SNOWFOX_PROFILE_MAC);
    CHECK(H.keymap[SNOWFOX_FN][1][2] == SNOWFOX_PROFILE_WINDOWS);
    CHECK(H.keymap[SNOWFOX_FN][5][6] == SNOWFOX_F_ROW_LOCK);
    CHECK(H.keymap[SNOWFOX_FN][3][6] == SNOWFOX_UPDATE);
    CHECK(H.keymap[SNOWFOX_FN][1][3] == KC_A);
    CHECK(H.keymap[SNOWFOX_FN][3][2] == SNOWFOX_PROFILE_MAC);
    CHECK(H.keymap[SNOWFOX_FN][3][3] == SNOWFOX_UPDATE);
    CHECK(H.default_layer_writes == 0);
    h_snapshot_t baseline;
    h_snapshot(&baseline);
    /* Interrupted label migration resumes identically (user and keymap writes). */
    const int user_fail[] = {1, 2, 3, 4, 5};
    for (size_t i = 0; i < sizeof(user_fail) / sizeof(user_fail[0]); ++i) {
        h_reset();
        H.kb = SNOWFOX_RADIO_SETTINGS | 1u | SNOWFOX_GAUGE_READY | SNOWFOX_PROFILE_READY;
        H.user = SNOWFOX_VIA_SETTINGS | 0x9C | 0x8000u;
        h_fill_keymap(KC_TRNS);
        H.keymap[SNOWFOX_FN][1][1] = PDF(SNOWFOX_MAC);
        H.keymap[SNOWFOX_FN][1][2] = PDF(SNOWFOX_WINDOWS);
        H.keymap[SNOWFOX_FN][5][6] = TG(SNOWFOX_F_ROW);
        H.keymap[SNOWFOX_FN][3][6] = QK_BOOT;
        H.keymap[SNOWFOX_FN][1][3] = KC_A;
        H.keymap[SNOWFOX_FN][3][2] = SNOWFOX_PROFILE_MAC;
        H.keymap[SNOWFOX_FN][3][3] = SNOWFOX_UPDATE;
        H.fail_user_writes = user_fail[i];
        via_init_kb();
        H.fail_user_writes = 0;
        via_init_kb();
        h_snapshot_t got;
        h_snapshot(&got);
        CHECK(h_same_snapshot(&got, &baseline));
    }
    const int map_fail[] = {1, 2, 3, 4, 5, 6, 7, 8};
    for (size_t i = 0; i < sizeof(map_fail) / sizeof(map_fail[0]); ++i) {
        h_reset();
        H.kb = SNOWFOX_RADIO_SETTINGS | 1u | SNOWFOX_GAUGE_READY | SNOWFOX_PROFILE_READY;
        H.user = SNOWFOX_VIA_SETTINGS | 0x9C | 0x8000u;
        h_fill_keymap(KC_TRNS);
        H.keymap[SNOWFOX_FN][1][1] = PDF(SNOWFOX_MAC);
        H.keymap[SNOWFOX_FN][1][2] = PDF(SNOWFOX_WINDOWS);
        H.keymap[SNOWFOX_FN][5][6] = TG(SNOWFOX_F_ROW);
        H.keymap[SNOWFOX_FN][3][6] = QK_BOOT;
        H.keymap[SNOWFOX_FN][1][3] = KC_A;
        H.keymap[SNOWFOX_FN][3][2] = SNOWFOX_PROFILE_MAC;
        H.keymap[SNOWFOX_FN][3][3] = SNOWFOX_UPDATE;
        H.fail_dyn_writes = map_fail[i];
        via_init_kb();
        H.fail_dyn_writes = 0;
        via_init_kb();
        h_snapshot_t got;
        h_snapshot(&got);
        CHECK(h_same_snapshot(&got, &baseline));
    }
    /* Customized cell at an old-label position is not relabelled. */
    h_reset();
    H.kb = SNOWFOX_RADIO_SETTINGS | SNOWFOX_GAUGE_READY | SNOWFOX_PROFILE_READY;
    H.user = SNOWFOX_VIA_SETTINGS;
    h_fill_keymap(KC_TRNS);
    H.keymap[SNOWFOX_FN][1][1] = KC_A;
    H.keymap[SNOWFOX_FN][1][2] = PDF(SNOWFOX_WINDOWS);
    via_init_kb();
    CHECK(H.keymap[SNOWFOX_FN][1][1] == KC_A);
    CHECK(H.keymap[SNOWFOX_FN][1][2] == SNOWFOX_PROFILE_WINDOWS);
    CHECK(H.user == (SNOWFOX_VIA_SETTINGS | (5u << SNOWFOX_LABEL_MIGRATION_SHIFT)));
    return 0;
}

static int test_fresh_and_init(void) {
    h_reset();
    H.via_valid = false;
    H.kb = 0xFFFFFFFFu;
    H.user = 0xFFFFFFFFu;
    via_init_kb();
    CHECK(H.kb == (SNOWFOX_RADIO_SETTINGS | SNOWFOX_GAUGE_READY | SNOWFOX_PROFILE_READY));
    CHECK(H.user == 0xFFFFFFFFu);
    CHECK(H.kb_writes == 1 && H.user_writes == 0);
    h_reset();
    eeconfig_init_kb();
    CHECK(H.kb == (SNOWFOX_RADIO_SETTINGS | SNOWFOX_GAUGE_READY | SNOWFOX_PROFILE_READY));
    CHECK(H.user == (SNOWFOX_VIA_SETTINGS | (5u << SNOWFOX_LABEL_MIGRATION_SHIFT)));
    CHECK(H.kb_writes == 1 && H.user_writes == 1);
    return 0;
}

static int test_preset_input_guard(void);

static int selftest(void) {
    if (test_malformed()) return 1;
    if (test_status_and_radio()) return 1;
    if (test_idle_and_save()) return 1;
    if (test_profiles_and_rollover()) return 1;
    if (test_legacy_migration()) return 1;
    if (test_battery_and_link_migrations()) return 1;
    if (test_journal_and_labels()) return 1;
    if (test_fresh_and_init()) return 1;
    if (test_preset_input_guard()) return 1;
    puts("Snowfox VIA contract checks passed.");
    return 0;
}

static int hex_nibble(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int load_keymap_hex(const char *path) {
    FILE *file = fopen(path, "r");
    if (!file) {
        fprintf(stderr, "cannot open keymap fixture %s\n", path);
        return 1;
    }
    char digits[H_MAP_BYTES * 2 + 1];
    size_t count = 0;
    int ch;
    while ((ch = fgetc(file)) != EOF) {
        if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r') continue;
        if (hex_nibble(ch) < 0 || count >= H_MAP_BYTES * 2) {
            fclose(file);
            fprintf(stderr, "invalid keymap fixture length/digit in %s\n", path);
            return 1;
        }
        digits[count++] = (char)ch;
    }
    fclose(file);
    if (count != H_MAP_BYTES * 2) {
        fprintf(stderr, "keymap fixture %s has %zu hex digits, expected %d\n", path, count, H_MAP_BYTES * 2);
        return 1;
    }
    for (int layer = 0; layer < H_LAYERS; ++layer) {
        for (int row = 0; row < H_ROWS; ++row) {
            for (int col = 0; col < H_COLS; ++col) {
                size_t index = (((size_t)layer * H_ROWS + row) * H_COLS + col) * 4;
                uint16_t value = (uint16_t)((hex_nibble(digits[index]) << 12) |
                                            (hex_nibble(digits[index + 1]) << 8) |
                                            (hex_nibble(digits[index + 2]) << 4) |
                                            hex_nibble(digits[index + 3]));
                H.keymap[layer][row][col] = value;
            }
        }
    }
    return 0;
}

static uint32_t parse_u32(const char *text, int *ok) {
    char *end = NULL;
    unsigned long value = strtoul(text, &end, 0);
    *ok = (end && *end == '\0');
    return (uint32_t)value;
}

static int migrate_cli(int argc, char **argv) {
    h_reset();
    H.kb = 0xFFFFFFFFu;
    H.user = 0xFFFFFFFFu;
    h_fill_keymap(KC_TRNS);
    h_clear_raw_defaults();
    for (int i = 0; i < argc; ++i) {
        const char *arg = argv[i];
        if (i + 1 >= argc && (strcmp(arg, "--keymap") != 0)) {
            /* handled below with value check */
        }
        if (!strcmp(arg, "--kb") || !strcmp(arg, "--user") || !strcmp(arg, "--keymap-word") ||
            !strcmp(arg, "--via-valid") || !strcmp(arg, "--fail-kb") || !strcmp(arg, "--fail-dyn") ||
            !strcmp(arg, "--fail-user") || !strcmp(arg, "--partial-dyn")) {
            if (i + 1 >= argc) {
                fprintf(stderr, "missing value for %s\n", arg);
                return 2;
            }
            const char *val = argv[++i];
            if (!strcmp(arg, "--keymap")) {
                if (load_keymap_hex(val)) return 2;
            } else {
                int ok = 0;
                uint32_t number = parse_u32(val, &ok);
                if (!ok) {
                    fprintf(stderr, "bad number for %s: %s\n", arg, val);
                    return 2;
                }
                if (!strcmp(arg, "--kb")) H.kb = number;
                else if (!strcmp(arg, "--user")) H.user = number;
                else if (!strcmp(arg, "--keymap-word")) {
                    H.keymap_word = (uint16_t)number;
                    h_set_keymap_eeprom(H.keymap_word);
                } else if (!strcmp(arg, "--via-valid")) H.via_valid = number != 0;
                else if (!strcmp(arg, "--fail-kb")) H.fail_kb_writes = (int)number;
                else if (!strcmp(arg, "--fail-dyn")) H.fail_dyn_writes = (int)number;
                else if (!strcmp(arg, "--fail-user")) H.fail_user_writes = (int)number;
                else if (!strcmp(arg, "--partial-dyn")) H.fail_dyn_partial = number != 0;
            }
        } else if (!strcmp(arg, "--keymap")) {
            if (i + 1 >= argc) {
                fprintf(stderr, "missing value for --keymap\n");
                return 2;
            }
            if (load_keymap_hex(argv[++i])) return 2;
        } else {
            fprintf(stderr, "unknown argument %s\n", arg);
            return 2;
        }
    }
    via_init_kb();
    printf("{\"kb\":\"0x%08x\",\"user\":\"0x%08x\",\"default_layer\":\"0x%04x\","
           "\"keymap_word\":\"0x%04x\",\"kb_writes\":%u,\"user_writes\":%u,"
           "\"dyn_attempts\":%u,\"keymap_writes\":%u,\"keymap\":\"",
           H.kb, H.user, H.default_layer, h_get_keymap_eeprom(), H.kb_writes, H.user_writes,
           H.dyn_attempts, H.keymap_writes);
    for (int layer = 0; layer < H_LAYERS; ++layer) {
        for (int row = 0; row < H_ROWS; ++row) {
            for (int col = 0; col < H_COLS; ++col) {
                printf("%04x", H.keymap[layer][row][col]);
            }
        }
    }
    puts("\"}");
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Phase 15.1 Fn preset scenarios. Each runs in a fresh process (CLI), so the
 * board's static fresh-install flag starts clear every time. */

enum { H_FN_STATUS = 0x42, H_FN_APPLY_CLASSIC = 0x43, H_FN_APPLY_ENHANCED = 0x44 };

static int h_load_raw_default(const char *path) {
    FILE *file = fopen(path, "r");
    if (!file) {
        fprintf(stderr, "cannot open enhanced snapshot %s\n", path);
        return 1;
    }
    char digits[H_MAP_BYTES * 2 + 1];
    size_t count = 0;
    int ch;
    while ((ch = fgetc(file)) != EOF) {
        if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r') continue;
        if (hex_nibble(ch) < 0 || count >= H_MAP_BYTES * 2) {
            fclose(file);
            fprintf(stderr, "invalid enhanced snapshot %s\n", path);
            return 1;
        }
        digits[count++] = (char)ch;
    }
    fclose(file);
    if (count != H_MAP_BYTES * 2) {
        fprintf(stderr, "enhanced snapshot %s wrong length %zu\n", path, count);
        return 1;
    }
    for (int layer = 0; layer < H_LAYERS; ++layer) {
        for (int row = 0; row < H_ROWS; ++row) {
            for (int col = 0; col < H_COLS; ++col) {
                size_t index = (((size_t)layer * H_ROWS + row) * H_COLS + col) * 4;
                H.raw_default[layer][row][col] = (uint16_t)((hex_nibble(digits[index]) << 12) |
                    (hex_nibble(digits[index + 1]) << 8) | (hex_nibble(digits[index + 2]) << 4) |
                    hex_nibble(digits[index + 3]));
            }
        }
    }
    return 0;
}

static void h_seed_from_raw(void) {
    for (int l = 0; l < H_LAYERS; ++l)
        for (int r = 0; r < H_ROWS; ++r)
            for (int c = 0; c < H_COLS; ++c)
                H.keymap[l][r][c] = H.raw_default[l][r][c];
}

static uint8_t h_apply(uint8_t id, uint8_t val) {
    uint8_t b[32] = {id_custom_set_value, id_custom_channel, id, val};
    via_custom_value_command_kb(b, 32);
    return b[0];
}

/* S08: explicit preset apply is rejected before the first write while input is
 * outstanding (held switch, pending tap, or registered modifier), and an
 * explicit retry succeeds once input is clear. Zero-value cancel stays inert. */
static int test_preset_input_guard(void) {
    h_reset();
    CHECK(h_apply(H_FN_APPLY_CLASSIC, 1) == id_custom_set_value); /* input clear */
    h_reset();
    H.matrix_any_on = true;
    uint32_t dyn = H.dyn_attempts;
    CHECK(h_apply(H_FN_APPLY_CLASSIC, 1) == id_unhandled);
    CHECK(H.dyn_attempts == dyn);
    H.matrix_any_on = false;
    H.tapping_pending = true;
    dyn = H.dyn_attempts;
    CHECK(h_apply(H_FN_APPLY_ENHANCED, 1) == id_unhandled);
    CHECK(H.dyn_attempts == dyn);
    H.tapping_pending = false;
    H.mods = 0x02;
    dyn = H.dyn_attempts;
    CHECK(h_apply(H_FN_APPLY_CLASSIC, 1) == id_unhandled);
    CHECK(H.dyn_attempts == dyn);
    H.mods = 0;
    CHECK(h_apply(H_FN_APPLY_CLASSIC, 1) == id_custom_set_value); /* retry clear */
    H.matrix_any_on = true;
    dyn = H.dyn_attempts;
    CHECK(h_apply(H_FN_APPLY_CLASSIC, 0) == id_custom_set_value); /* cancel inert */
    CHECK(H.dyn_attempts == dyn);
    return 0;
}

static void h_status(char *out) {
    uint8_t b[32] = {id_custom_get_value, id_custom_channel, H_FN_STATUS, 0};
    via_custom_value_command_kb(b, 32);
    snprintf(out, 32, "%s", (char *)b + 3);
}

static void h_dump_common(void) {
    printf("\"kb\":\"0x%08x\",\"user\":\"0x%08x\",\"default_layer\":\"0x%04x\","
           "\"keymap_word\":\"0x%04x\",\"kb_writes\":%u,\"user_writes\":%u,"
           "\"dyn_attempts\":%u,\"keymap_writes\":%u,\"process_magic_calls\":%u,"
           "\"clear_keyboard_calls\":%u,\"default_layer_calls\":%u,"
           "\"persistent_default_calls\":%u,\"radio_select_calls\":%u,"
           "\"radio_connect_calls\":%u,\"radio_disconnect_calls\":%u,\"keymap\":\"",
           H.kb, H.user, H.default_layer, h_get_keymap_eeprom(), H.kb_writes, H.user_writes,
           H.dyn_attempts, H.keymap_writes, H.process_magic_calls, H.clear_keyboard_calls,
           H.default_layer_calls, H.persistent_default_calls, H.radio_select_calls,
           H.radio_connect_calls, H.radio_disconnect_calls);
    for (int l = 0; l < H_LAYERS; ++l)
        for (int r = 0; r < H_ROWS; ++r)
            for (int c = 0; c < H_COLS; ++c)
                printf("%04x", H.keymap[l][r][c]);
    printf("\"");
}

static int sc_fresh_classic(const char *enhanced) {
    h_reset();
    H.via_valid = false; H.eeprom_erased = true;
    H.kb = 0xFFFFFFFFu; H.user = 0xFFFFFFFFu;
    h_fill_keymap(0xFFFF);
    if (enhanced && h_load_raw_default(enhanced)) return 2;
    via_init_kb();                       /* detects fresh, writes KB word */
    h_seed_from_raw();                   /* QMK seeds compiled (Enhanced) defaults */
    H.via_valid = true;
    H.dyn_attempts = 0; H.kb_writes = 0; H.user_writes = 0;
    eeconfig_init_kb();                  /* one-shot Classic install */
    unsigned install_dyn = H.dyn_attempts, install_kb = H.kb_writes, install_user = H.user_writes;
    H.dyn_attempts = 0; H.kb_writes = 0; H.user_writes = 0;
    via_init_kb();                       /* reboot: valid signature, no re-install */
    unsigned reboot_dyn = H.dyn_attempts;
    printf("{\"install_dyn\":%u,\"install_kb\":%u,\"install_user\":%u,\"reboot_dyn\":%u,",
           install_dyn, install_kb, install_user, reboot_dyn);
    h_dump_common();
    printf("}\n");
    return 0;
}

static int sc_invalid_not_fresh(const char *enhanced) {
    h_reset();
    H.via_valid = false; H.eeprom_erased = false;   /* recoverable data or failed read */
    H.kb = 0xFFFFFFFFu; H.user = 0xFFFFFFFFu;
    if (enhanced && h_load_raw_default(enhanced)) return 2;
    h_seed_from_raw();
    via_init_kb();                       /* erased()==false -> no fresh flag */
    H.dyn_attempts = 0; H.kb_writes = 0; H.user_writes = 0;
    eeconfig_init_kb();                  /* must not install Classic */
    printf("{\"install_dyn\":%u,", H.dyn_attempts);
    h_dump_common();
    printf("}\n");
    return 0;
}

static int sc_upgrade_retain(const char *enhanced, int custom, int pre_classic) {
    h_reset();
    H.via_valid = true; H.eeprom_erased = false;
    H.kb = SNOWFOX_RADIO_SETTINGS | SNOWFOX_GAUGE_READY | SNOWFOX_PROFILE_READY;
    H.user = SNOWFOX_VIA_SETTINGS | (5u << SNOWFOX_LABEL_MIGRATION_SHIFT);
    if (enhanced && h_load_raw_default(enhanced)) return 2;
    h_seed_from_raw();
    if (pre_classic) h_apply(H_FN_APPLY_CLASSIC, 1);
    if (custom) {
        dynamic_keymap_set_keycode(SNOWFOX_FN, 1, 1, 0x1234);
        dynamic_keymap_set_keycode(SNOWFOX_FN, 2, 3, 0xABCD);
        dynamic_keymap_set_keycode(SNOWFOX_FN, 0, 0, KC_NO);
        dynamic_keymap_set_keycode(SNOWFOX_FN, 3, 2, KC_TRNS);
    }
    H.dyn_attempts = 0; H.kb_writes = 0; H.user_writes = 0;
    via_init_kb();                       /* labels ready -> no-op */
    printf("{");
    h_dump_common();
    printf("}\n");
    return 0;
}

static int sc_legacy_no_preset(const char *enhanced) {
    (void)enhanced;
    h_reset();
    H.via_valid = true; H.eeprom_erased = false;
    H.kb = 0; H.user = 0xFFFFFFFFu;      /* legacy settings word */
    h_fill_keymap(KC_TRNS);
    h_clear_raw_defaults();
    via_init_kb();                       /* legacy migration path, not fresh */
    H.dyn_attempts = 0; H.kb_writes = 0; H.user_writes = 0;
    eeconfig_init_kb();                  /* fresh flag false -> must not install */
    printf("{\"install_dyn\":%u,", H.dyn_attempts);
    h_dump_common();
    printf("}\n");
    return 0;
}

static int sc_apply(const char *enhanced, uint8_t id, int pre_classic, int fail, int partial, int reapply) {
    h_reset();
    H.via_valid = true;
    if (enhanced && h_load_raw_default(enhanced)) return 2;
    h_seed_from_raw();
    if (pre_classic) h_apply(H_FN_APPLY_CLASSIC, 1);
    H.dyn_attempts = 0; H.kb_writes = 0; H.user_writes = 0;
    H.process_magic_calls = 0; H.clear_keyboard_calls = 0;
    H.fail_dyn_writes = fail; H.fail_dyn_partial = partial != 0;
    uint8_t r1 = h_apply(id, 1);
    unsigned first_dyn = H.dyn_attempts;
    H.fail_dyn_writes = 0; H.fail_dyn_partial = false;
    uint8_t r2 = 0; unsigned second_dyn = 0;
    if (reapply) {
        H.dyn_attempts = 0;
        r2 = h_apply(id, 1);
        second_dyn = H.dyn_attempts;
    }
    printf("{\"first_reply\":%u,\"first_dyn\":%u,\"second_reply\":%u,\"second_dyn\":%u,",
           r1, first_dyn, r2, second_dyn);
    h_dump_common();
    printf("}\n");
    return 0;
}

static int sc_status(const char *enhanced, int mode) {
    h_reset();
    H.via_valid = true;
    if (enhanced && h_load_raw_default(enhanced)) return 2;
    h_seed_from_raw();
    if (mode == 1) h_apply(H_FN_APPLY_CLASSIC, 1);
    else if (mode == 2) dynamic_keymap_set_keycode(SNOWFOX_FN, 1, 1, 0x1234);
    char s[32];
    h_status(s);
    printf("{\"status\":\"%s\",", s);
    h_dump_common();
    printf("}\n");
    return 0;
}

static int sc_noop(const char *enhanced) {
    h_reset();
    H.via_valid = true;
    if (enhanced && h_load_raw_default(enhanced)) return 2;
    h_seed_from_raw();
    H.dyn_attempts = 0; H.kb_writes = 0; H.user_writes = 0;
    h_apply(H_FN_APPLY_CLASSIC, 0);      /* cancel */
    h_apply(H_FN_APPLY_ENHANCED, 0);     /* cancel */
    uint8_t sv[32] = {id_custom_save, id_custom_channel, H_FN_APPLY_CLASSIC, 0};
    via_custom_value_command_kb(sv, 32);
    uint8_t ss[32] = {id_custom_set_value, id_custom_channel, H_FN_STATUS, 1};
    via_custom_value_command_kb(ss, 32);
    uint8_t ga[32] = {id_custom_get_value, id_custom_channel, H_FN_APPLY_CLASSIC, 0xEE};
    via_custom_value_command_kb(ga, 32);
    printf("{\"save_reply\":%u,\"status_set_reply\":%u,\"apply_get\":%u,", sv[0], ss[0], ga[3]);
    h_dump_common();
    printf("}\n");
    return 0;
}

static int sc_menu_refresh(const char *enhanced) {
    h_reset();
    H.via_valid = true;
    H.kb = SNOWFOX_RADIO_SETTINGS | SNOWFOX_GAUGE_READY | SNOWFOX_PROFILE_READY;
    H.user = SNOWFOX_VIA_SETTINGS | (5u << SNOWFOX_LABEL_MIGRATION_SHIFT);
    if (enhanced && h_load_raw_default(enhanced)) return 2;
    h_seed_from_raw();
    /* Saved edits must survive any number of read-only menu refreshes. */
    dynamic_keymap_set_keycode(SNOWFOX_FN, 1, 1, 0x1234);
    dynamic_keymap_set_keycode(SNOWFOX_FN, 2, 3, 0xABCD);
    H.dyn_attempts = 0; H.kb_writes = 0; H.user_writes = 0; H.keymap_writes = 0;
    H.process_magic_calls = 0; H.clear_keyboard_calls = 0;
    H.default_layer_calls = 0; H.persistent_default_calls = 0;
    H.radio_select_calls = 0; H.radio_connect_calls = 0; H.radio_disconnect_calls = 0;
    static const uint8_t ids[] = {
        H_RADIO_STATUS, H_RADIO_SLOT, H_RADIO_PAIR, H_RADIO_CONNECT, H_RADIO_DISCONNECT,
        H_HOST_PROFILE_USB, H_HOST_PROFILE_USB + 1, H_HOST_PROFILE_USB + 2, H_HOST_PROFILE_USB + 3,
        H_USB_ROLLOVER, H_RGB_IDLE, H_FN_STATUS, H_FN_APPLY_CLASSIC, H_FN_APPLY_ENHANCED,
        0x45, // indicator brightness
    };
    int ok = 1;
    unsigned gets = 0;
    for (int pass = 0; pass < 2; ++pass) {
        for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); ++i) {
            uint8_t b[32];
            memset(b, 0xEE, sizeof(b));
            b[0] = id_custom_get_value;
            b[1] = id_custom_channel;
            b[2] = ids[i];
            via_custom_value_command_kb(b, 32);
            if (b[0] != id_custom_get_value) ok = 0;
            ++gets;
        }
    }
    char s[32];
    h_status(s);
    printf("{\"menu_get_ok\":%d,\"menu_gets\":%u,\"status\":\"%s\",", ok, gets, s);
    h_dump_common();
    printf("}\n");
    return 0;
}

static int sc_restore(const char *enhanced) {
    h_reset();
    H.via_valid = true;
    if (enhanced && h_load_raw_default(enhanced)) return 2;
    h_seed_from_raw();
    uint16_t backup[H_ROWS][H_COLS];
    memcpy(backup, H.keymap[SNOWFOX_FN], sizeof(backup));
    h_apply(H_FN_APPLY_CLASSIC, 1);
    for (int r = 0; r < H_ROWS; ++r)
        for (int c = 0; c < H_COLS; ++c)
            dynamic_keymap_set_keycode(SNOWFOX_FN, r, c, backup[r][c]);
    int match = memcmp(backup, H.keymap[SNOWFOX_FN], sizeof(backup)) == 0;
    printf("{\"restored_match\":%d,", match);
    h_dump_common();
    printf("}\n");
    return 0;
}

static int sc_edit_reboot(const char *enhanced) {
    h_reset();
    H.via_valid = true;
    H.kb = SNOWFOX_RADIO_SETTINGS | SNOWFOX_GAUGE_READY | SNOWFOX_PROFILE_READY;
    H.user = SNOWFOX_VIA_SETTINGS | (5u << SNOWFOX_LABEL_MIGRATION_SHIFT);
    if (enhanced && h_load_raw_default(enhanced)) return 2;
    h_seed_from_raw();
    h_apply(H_FN_APPLY_CLASSIC, 1);
    dynamic_keymap_set_keycode(SNOWFOX_FN, 1, 1, 0x0041);   /* user edit after apply */
    H.dyn_attempts = 0;
    via_init_kb();                       /* reboot retains the edit */
    printf("{\"edit_retained\":%d,\"reboot_dyn\":%u,",
           H.keymap[SNOWFOX_FN][1][1] == 0x0041, H.dyn_attempts);
    h_dump_common();
    printf("}\n");
    return 0;
}

/* A migrated keymap whose board settings word was damaged (interrupted write,
 * or a newer firmware's extra bit). Booting must not migrate it again. */
static int sc_damaged_word(const char *enhanced, int mode, uint32_t labels) {
    static const uint32_t words[] = {0x00000000u, 0xFFFFFFFFu, 0x53465000u, 0x53460029u, 0x53465229u};
    if (mode < 0 || mode >= (int)(sizeof(words) / sizeof(words[0]))) return 2;
    h_reset();
    H.via_valid = true; H.eeprom_erased = false;
    H.kb = words[mode];
    H.user = SNOWFOX_VIA_SETTINGS | (labels << SNOWFOX_LABEL_MIGRATION_SHIFT) | 0x09u;
    if (enhanced && h_load_raw_default(enhanced)) return 2;
    h_seed_from_raw();
    H.dyn_attempts = 0; H.kb_writes = 0; H.user_writes = 0;
    via_init_kb();
    printf("{");
    h_dump_common();
    printf("}\n");
    return 0;
}

/* Indicator brightness: RAM until SAVE, user bit 11 only, loaded at boot. */
static int sc_brightness(void) {
    h_reset();
    H.kb = SNOWFOX_RADIO_SETTINGS | SNOWFOX_GAUGE_READY | SNOWFOX_PROFILE_READY;
    H.user = SNOWFOX_VIA_SETTINGS | (5u << SNOWFOX_LABEL_MIGRATION_SHIFT) | 0x09u;
    const uint32_t before = H.user;
    uint8_t set[32] = {id_custom_set_value, id_custom_channel, 0x45, 1};
    via_custom_value_command_kb(set, 32);
    CHECK(set[0] == id_custom_set_value && h_cue_match && H.user == before);
    uint8_t bad[32] = {id_custom_set_value, id_custom_channel, 0x45, 2};
    via_custom_value_command_kb(bad, 32);
    CHECK(bad[0] == id_unhandled && h_cue_match);
    uint8_t save[32] = {id_custom_save, id_custom_channel, 0x45, 0};
    H.user_writes = 0;
    via_custom_value_command_kb(save, 32);
    CHECK(save[0] == id_custom_save && H.user == (before | SNOWFOX_CUE_MATCH_BIT) && H.user_writes == 1);
    via_custom_value_command_kb(save, 32);
    CHECK(H.user_writes == 1); // unchanged: no write
    h_cue_match = false;
    snowfox_cue_match_load();
    CHECK(h_cue_match);
    uint8_t get[32] = {id_custom_get_value, id_custom_channel, 0x45, 0};
    via_custom_value_command_kb(get, 32);
    CHECK(get[3] == 1);
    CHECK(snowfox_host_profile_set(1, 2));
    CHECK(H.user & SNOWFOX_CUE_MATCH_BIT); // host layout writes keep it
    printf("{\"ok\":true}\n");
    return 0;
}

static int preset_cli(int argc, char **argv) {
    if (argc < 1) {
        fprintf(stderr, "preset requires a scenario name\n");
        return 2;
    }
    const char *scenario = argv[0];
    const char *enhanced = NULL;
    int mode = 0, fail = 0, partial = 0, reapply = 0, pre_classic = 0, custom = 0;
    uint8_t id = H_FN_APPLY_CLASSIC;
    for (int i = 1; i < argc; ++i) {
        const char *arg = argv[i];
        if (!strcmp(arg, "--enhanced")) {
            if (i + 1 >= argc) return 2;
            enhanced = argv[++i];
        } else if (!strcmp(arg, "--mode") || !strcmp(arg, "--fail") || !strcmp(arg, "--id")) {
            if (i + 1 >= argc) return 2;
            int ok = 0;
            uint32_t v = parse_u32(argv[++i], &ok);
            if (!ok) return 2;
            if (!strcmp(arg, "--mode")) mode = (int)v;
            else if (!strcmp(arg, "--fail")) fail = (int)v;
            else id = (uint8_t)v;
        } else if (!strcmp(arg, "--partial")) partial = 1;
        else if (!strcmp(arg, "--reapply")) reapply = 1;
        else if (!strcmp(arg, "--pre-classic")) pre_classic = 1;
        else if (!strcmp(arg, "--custom")) custom = 1;
        else {
            fprintf(stderr, "unknown preset option %s\n", arg);
            return 2;
        }
    }
    if (!strcmp(scenario, "fresh_classic")) return sc_fresh_classic(enhanced);
    if (!strcmp(scenario, "invalid_not_fresh")) return sc_invalid_not_fresh(enhanced);
    if (!strcmp(scenario, "upgrade_retain")) return sc_upgrade_retain(enhanced, custom, pre_classic);
    if (!strcmp(scenario, "legacy_no_preset")) return sc_legacy_no_preset(enhanced);
    if (!strcmp(scenario, "brightness")) return sc_brightness();
    if (!strcmp(scenario, "damaged_word")) return sc_damaged_word(enhanced, mode, reapply ? 1u : 5u);
    if (!strcmp(scenario, "apply")) return sc_apply(enhanced, id, pre_classic, fail, partial, reapply);
    if (!strcmp(scenario, "status")) return sc_status(enhanced, mode);
    if (!strcmp(scenario, "noop")) return sc_noop(enhanced);
    if (!strcmp(scenario, "menu_refresh")) return sc_menu_refresh(enhanced);
    if (!strcmp(scenario, "restore")) return sc_restore(enhanced);
    if (!strcmp(scenario, "edit_reboot")) return sc_edit_reboot(enhanced);
    fprintf(stderr, "unknown preset scenario %s\n", scenario);
    return 2;
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "selftest")) {
        return selftest();
    }
    if (argc >= 2 && !strcmp(argv[1], "migrate")) {
        return migrate_cli(argc - 2, argv + 2);
    }
    if (argc >= 2 && !strcmp(argv[1], "preset")) {
        return preset_cli(argc - 2, argv + 2);
    }
    fprintf(stderr, "usage: %s selftest | migrate [options] | preset <scenario> [options]\n", argv[0]);
    return 2;
}

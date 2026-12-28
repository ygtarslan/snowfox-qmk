// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

bool snowfox_usb_power_present(void);

// Risky or slow actions are hold-to-confirm. Lighting shows the progress.
#define SNOWFOX_FACTORY_RESET_HOLD_MS 3000
#define SNOWFOX_UPDATE_HOLD_MS 1000
#define SNOWFOX_PAIR_HOLD_MS 3000

typedef enum {
    SNOWFOX_HOLD_UPDATE,
    SNOWFOX_HOLD_RESET,
    SNOWFOX_HOLD_PAIR,
} snowfox_hold_t;

#ifdef RGB_MATRIX_ENABLE
void snowfox_lighting_hold_begin(uint8_t row, uint8_t col, snowfox_hold_t kind);
void snowfox_lighting_hold_end(void);
// Show the held-Fn status markers now instead of after the quiet delay.
void snowfox_lighting_show_status(void);
// Leave a recognisable frame on the LEDs while the loader runs.
void snowfox_lighting_update_mode(void);
// State the lighting mirrors, pushed by its owners.
void snowfox_lighting_usb_reset(void);
void snowfox_lighting_gui_lock(bool locked);
void snowfox_lighting_cue_match(bool match);
bool snowfox_lighting_cue_matches(void);
#endif

#define SNOWFOX_RADIO_SETTINGS 0x53465000u
#define SNOWFOX_RADIO_SELECTION_BITS 0x07u
#define SNOWFOX_GAUGE_READY 0x08u
#define SNOWFOX_GAUGE_PENDING 0x10u
#define SNOWFOX_GAUGE_MIGRATION_BITS (SNOWFOX_GAUGE_READY | SNOWFOX_GAUGE_PENDING)
#define SNOWFOX_PROFILE_READY 0x20u
#define SNOWFOX_RGB_IDLE_SHIFT 6
#define SNOWFOX_RGB_IDLE_BITS (0x07u << SNOWFOX_RGB_IDLE_SHIFT)
#define SNOWFOX_SETTINGS_BITS (SNOWFOX_RADIO_SELECTION_BITS | SNOWFOX_GAUGE_MIGRATION_BITS | SNOWFOX_PROFILE_READY | SNOWFOX_RGB_IDLE_BITS)

static inline bool snowfox_settings_valid(uint32_t settings) {
    return (settings & ~SNOWFOX_SETTINGS_BITS) == SNOWFOX_RADIO_SETTINGS;
}

#ifdef VIA_ENABLE
// The VIA keymap owns QMK's user word. Keep the legacy board word and VIA
// keymap/macro addresses compatible with earlier firmware.
#    define SNOWFOX_VIA_SETTINGS 0x53460000u
#    define SNOWFOX_HOST_PROFILES_BITS 0xffu
#    define SNOWFOX_LABEL_MIGRATION_SHIFT 8
#    define SNOWFOX_LABEL_MIGRATION_BITS (0x07u << SNOWFOX_LABEL_MIGRATION_SHIFT)
// Indicators follow the backlight brightness. Kept in the user word: older
// firmware preserves it, and the board word must not gain unknown bits.
#    define SNOWFOX_CUE_MATCH_BIT (1u << 11)
void snowfox_cue_match_load(void);

static inline uint32_t snowfox_via_settings(void) {
    const uint32_t settings = eeconfig_read_user();
    return (settings & 0xffff0000u) == SNOWFOX_VIA_SETTINGS ? settings : SNOWFOX_VIA_SETTINGS;
}
#endif

#define SNOWFOX_HOST_PROFILE_COUNT 4
void snowfox_profiles_init(void);
void snowfox_profile_select(uint8_t layer);
#ifdef RGB_MATRIX_ENABLE
void snowfox_profile_lighting_enable(void);
void snowfox_profile_lighting_changed(uint8_t profile);
void snowfox_profile_lighting_cancel(void);
bool snowfox_usb_host_traffic(void);
#endif
uint8_t snowfox_host_profile_get(uint8_t host);
bool snowfox_host_profile_set(uint8_t host, uint8_t preference);

enum snowfox_layers {
    SNOWFOX_WINDOWS,
    SNOWFOX_MAC,
    SNOWFOX_F_ROW,
    SNOWFOX_FN,
};

// VIA exposes the custom keycodes in this order.
enum snowfox_keycodes {
    SNOWFOX_BT_1 = QK_KB_0,
    SNOWFOX_BT_2,
    SNOWFOX_BT_3,
    SNOWFOX_RESET,
    SNOWFOX_BT_LINK,
    SNOWFOX_BATTERY,
    SNOWFOX_SCREENSHOT,
    SNOWFOX_PROFILE_MAC,
    SNOWFOX_PROFILE_WINDOWS,
    SNOWFOX_F_ROW_LOCK,
    SNOWFOX_UPDATE,
};

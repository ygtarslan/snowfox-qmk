// SPDX-License-Identifier: GPL-2.0-or-later
#include "quantum.h"
#include "connection.h"
#include "host.h"
#include "radio.h"
#include "snowfox.h"

enum { USB_PROFILE = 0, NO_PROFILE_HOST = UINT8_MAX };
enum { PROFILE_REMEMBER, PROFILE_MAC, PROFILE_WINDOWS };

static uint8_t active_host = NO_PROFILE_HOST;
static uint8_t host_profiles;
#ifdef RGB_MATRIX_ENABLE
static bool lighting_ready;
static bool applying_host_profile;
static bool bluetooth_profile_pending;
static layer_state_t last_bluetooth_profile;
static layer_state_t previous_host_profile;
static uint32_t host_changed_at;

static bool is_bluetooth_host(uint8_t host) {
    return host != USB_PROFILE && host != NO_PROFILE_HOST;
}

layer_state_t default_layer_state_set_kb(layer_state_t state) {
    state = default_layer_state_set_user(state);
    if (lighting_ready && !applying_host_profile && state != default_layer_state &&
        (state == ((layer_state_t)1 << SNOWFOX_MAC) || state == ((layer_state_t)1 << SNOWFOX_WINDOWS))) {
        // A manual selection can play its breath between Bluetooth connections.
        // Compare the next automatic change with that cue even while no slot is active.
        if (is_bluetooth_host(active_host) || (active_host == NO_PROFILE_HOST && !snowfox_usb_host_traffic())) {
            last_bluetooth_profile = state;
            bluetooth_profile_pending = false;
        }
        snowfox_profile_lighting_changed(get_highest_layer(state));
    }
    return state;
}

void snowfox_profile_lighting_enable(void) {
    lighting_ready = true;
}
#endif

void snowfox_profiles_init(void) {
#ifdef VIA_ENABLE
    host_profiles = snowfox_via_settings() & SNOWFOX_HOST_PROFILES_BITS;
#endif
}

uint8_t snowfox_host_profile_get(uint8_t host) {
    const uint8_t preference = (host_profiles >> (2 * host)) & 3u;
    return preference <= PROFILE_WINDOWS ? preference : PROFILE_REMEMBER;
}

static uint8_t profile_host(void) {
    const connection_host_t output = connection_get_host();
    if (output == CONNECTION_HOST_USB) {
        return USB_PROFILE;
    }
#ifdef BLUETOOTH_ENABLE
    if (output == CONNECTION_HOST_BLUETOOTH) {
        const uint8_t slot = snowfox_radio_connected_slot();
        if (slot) {
            return slot;
        }
    }
#endif
    return NO_PROFILE_HOST;
}

static void apply_host_profile(uint8_t host) {
    const uint8_t preference = snowfox_host_profile_get(host);
    if (preference == PROFILE_MAC) {
        set_single_default_layer(SNOWFOX_MAC);
    } else if (preference == PROFILE_WINDOWS) {
        set_single_default_layer(SNOWFOX_WINDOWS);
    } else if (host == USB_PROFILE) {
        set_single_default_layer(eeconfig_read_default_layer() == (1u << SNOWFOX_MAC) ? SNOWFOX_MAC : SNOWFOX_WINDOWS);
    }
}

#ifdef VIA_ENABLE
bool snowfox_host_profile_set(uint8_t host, uint8_t preference) {
    if (host >= SNOWFOX_HOST_PROFILE_COUNT || preference > PROFILE_WINDOWS) {
        return false;
    }
    const uint8_t shift = 2 * host;
    const uint8_t profiles = (host_profiles & ~(3u << shift)) | (preference << shift);
    if (profiles != host_profiles) {
        const uint32_t next = (snowfox_via_settings() & ~SNOWFOX_HOST_PROFILES_BITS) | profiles;
        eeconfig_update_user(next);
        if (eeconfig_read_user() != next) {
            return false;
        }
        host_profiles = profiles;
        if (host == active_host) {
            apply_host_profile(host);
        }
    }
    return true;
}
#endif

void snowfox_profile_select(uint8_t layer) {
    if (active_host == USB_PROFILE) {
        set_single_persistent_default_layer(layer);
    } else {
        set_single_default_layer(layer);
    }
}

void matrix_scan_kb(void) {
    const uint8_t host = profile_host();
    if (host != active_host) {
        active_host = host;
        // Sync QMK's report destination and base layer before resolving this scan's keys.
        host_task();
#ifdef RGB_MATRIX_ENABLE
        previous_host_profile = default_layer_state;
        applying_host_profile = true;
#endif
        if (host != NO_PROFILE_HOST) {
            apply_host_profile(host);
        }
#ifdef RGB_MATRIX_ENABLE
        applying_host_profile = false;
        bluetooth_profile_pending = lighting_ready && is_bluetooth_host(host);
        host_changed_at = timer_read32();
        if (host == USB_PROFILE) {
            snowfox_profile_lighting_cancel();
        }
#endif
    }
#ifdef RGB_MATRIX_ENABLE
    // Let the transport settle before showing an automatic Bluetooth profile change.
    if (bluetooth_profile_pending && timer_elapsed32(host_changed_at) >= 300) {
        bluetooth_profile_pending = false;
        const layer_state_t previous = last_bluetooth_profile ? last_bluetooth_profile : previous_host_profile;
        last_bluetooth_profile = default_layer_state;
        if (!snowfox_usb_host_traffic() && default_layer_state != previous &&
            (default_layer_state == ((layer_state_t)1 << SNOWFOX_MAC) ||
             default_layer_state == ((layer_state_t)1 << SNOWFOX_WINDOWS))) {
            snowfox_profile_lighting_changed(get_highest_layer(default_layer_state));
        }
    }
#endif
    matrix_scan_user();
}

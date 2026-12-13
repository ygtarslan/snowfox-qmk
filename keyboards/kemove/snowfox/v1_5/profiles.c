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
        if (host != NO_PROFILE_HOST) {
            apply_host_profile(host);
        }
    }
    matrix_scan_user();
}

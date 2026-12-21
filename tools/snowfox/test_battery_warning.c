// SPDX-License-Identifier: GPL-2.0-or-later
#include <assert.h>
#include <stdio.h>
#include "battery_warning.h"

static void low(snowfox_battery_warning_t *w, uint8_t bars) {
    snowfox_battery_warning_observe(w, bars);
    snowfox_battery_warning_observe(w, bars);
}

int main(void) {
    snowfox_battery_warning_t w = {0};
    // Unknown and isolated transient readings never trigger warnings.
    assert(snowfox_battery_warning_frame(&w, 0, true) == -1);
    snowfox_battery_warning_observe(&w, 1);
    assert(snowfox_battery_warning_frame(&w, 1, true) == -1);
    snowfox_battery_warning_observe(&w, 0);
    snowfox_battery_warning_observe(&w, 2);
    assert(snowfox_battery_warning_frame(&w, 2, true) == -1);
    snowfox_battery_warning_observe(&w, 2);
    // Idle, manual gauge, Fn, pairing, etc. defer the first cue.
    assert(snowfox_battery_warning_frame(&w, 100, false) == -1);
    assert(snowfox_battery_warning_frame(&w, 1000, true) == 0);
    assert(snowfox_battery_warning_frame(&w, 1256, true) == 128);
    assert(snowfox_battery_warning_frame(&w, 1512, true) == 255);
    assert(snowfox_battery_warning_frame(&w, 1768, true) == 128);
    assert(snowfox_battery_warning_frame(&w, 2024, true) == -1);
    assert(snowfox_battery_warning_frame(&w, 300999, true) == -1);
    assert(snowfox_battery_warning_frame(&w, 301000, true) == 0);
    // A higher-priority cue interrupts the warning but does not permit spam.
    assert(snowfox_battery_warning_frame(&w, 301100, false) == -1);
    assert(snowfox_battery_warning_frame(&w, 301101, true) == -1);
    // One bar advances the next warning, with a second distinguishable pulse.
    low(&w, 1);
    assert(snowfox_battery_warning_frame(&w, 302000, true) == 0);
    assert(snowfox_battery_warning_frame(&w, 302256, true) == 255);
    assert(snowfox_battery_warning_frame(&w, 302512, true) == 0);
    assert(snowfox_battery_warning_frame(&w, 302639, true) == 0);
    assert(snowfox_battery_warning_frame(&w, 302896, true) == 255);
    assert(snowfox_battery_warning_frame(&w, 303152, true) == -1);
    assert(snowfox_battery_warning_frame(&w, 421999, true) == -1);
    assert(snowfox_battery_warning_frame(&w, 422000, true) == 0);
    // Invalid/normal readings stop the cue, and do not reset rate limiting.
    snowfox_battery_warning_observe(&w, 0);
    assert(snowfox_battery_warning_frame(&w, 422001, true) == -1);
    low(&w, 1);
    assert(snowfox_battery_warning_frame(&w, 422002, true) == -1);
    snowfox_battery_warning_observe(&w, 3);
    assert(snowfox_battery_warning_frame(&w, 600000, true) == -1);
    // Connection transitions reset confidence, with wrap-safe timing.
    snowfox_battery_warning_reset(&w);
    assert(snowfox_battery_warning_frame(&w, 600001, true) == -1);
    low(&w, 2);
    assert(snowfox_battery_warning_frame(&w, UINT32_MAX - 100, true) == 0);
    assert(snowfox_battery_warning_frame(&w, 411, true) == 255);
    assert(snowfox_battery_warning_frame(&w, 923, true) == -1);
    assert(snowfox_battery_warning_frame(&w, 299898, true) == -1);
    assert(snowfox_battery_warning_frame(&w, 299899, true) == 0);
    // A recovered estimate cancels a running pulse immediately, and the
    // repeat interval survives the recovery.
    assert(snowfox_battery_warning_frame(&w, 300200, true) == 150);
    snowfox_battery_warning_observe(&w, 3);
    assert(snowfox_battery_warning_frame(&w, 300201, true) == -1);
    low(&w, 2);
    assert(snowfox_battery_warning_frame(&w, 300202, true) == -1);
    // A one-bar estimate arriving mid-pulse keeps the two-bar shape until the
    // pulse ends; escalation applies from the next pulse, without waiting out
    // the five-minute two-bar interval.
    assert(snowfox_battery_warning_frame(&w, 599899, true) == 0);
    low(&w, 1);
    assert(snowfox_battery_warning_frame(&w, 600411, true) == 255);
    assert(snowfox_battery_warning_frame(&w, 600923, true) == -1);
    assert(snowfox_battery_warning_frame(&w, 600924, true) == 0);
    assert(snowfox_battery_warning_frame(&w, 601180, true) == 255);
    assert(snowfox_battery_warning_frame(&w, 601436, true) == 0);
    assert(snowfox_battery_warning_frame(&w, 601563, true) == 0);
    assert(snowfox_battery_warning_frame(&w, 601820, true) == 255);
    assert(snowfox_battery_warning_frame(&w, 602076, true) == -1);
    // Timer wrap across the one-bar rise, dark gap and second pulse.
    snowfox_battery_warning_reset(&w);
    low(&w, 1);
    assert(snowfox_battery_warning_frame(&w, UINT32_MAX - 300, true) == 0);
    assert(snowfox_battery_warning_frame(&w, UINT32_MAX, true) == 212);
    assert(snowfox_battery_warning_frame(&w, 211, true) == 0);
    assert(snowfox_battery_warning_frame(&w, 340, true) == 1);
    assert(snowfox_battery_warning_frame(&w, 595, true) == 255);
    assert(snowfox_battery_warning_frame(&w, 597, true) == 254);
    assert(snowfox_battery_warning_frame(&w, 851, true) == -1);
    puts("Snowfox low-battery warning checks passed.");
}

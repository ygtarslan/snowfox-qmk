// SPDX-License-Identifier: GPL-2.0-or-later
#include "quantum.h"
#include "bootloader.h"
#include "eeprom_fault.h"
#include "radio.h"
#include "usb_device_state.h"
#include "usb_main.h"
#include "watchdog.h"

extern usb_endpoint_in_t usb_endpoints_in[USB_ENDPOINT_IN_COUNT];
bool matrix_scan_custom(matrix_row_t current_matrix[]);

enum {
    USB_RELEASE_LIMIT_MS = 250,
    CONFIRM_HOLD_MS = 2000,
    ESC_ROW = 0,
    ESC_COL = 0,
    B_ROW = 3,
    B_COL = 6,
};

static usb_in_progress_t last_usb_report;
static usb_hid_protocol_t last_usb_protocol;

void eeprom_driver_usb_report(void) {
    usb_in_progress_t progress = usb_endpoint_in_progress(&usb_endpoints_in[USB_ENDPOINT_IN_SHARED]);
    if (progress.active) {
        last_usb_report = progress;
        last_usb_protocol = usb_device_state_get_protocol();
    }
}

static bool wired_confirmation(bool usb_active) {
    static bool saw_all_up, holding;
    static uint32_t hold_started;
    matrix_row_t keys[MATRIX_ROWS] = {0};

    if (!usb_active) {
        saw_all_up = holding = false;
        return false;
    }
    matrix_scan_custom(keys);
    bool all_up = true;
    bool chord = true;
    for (uint8_t row = 0; row < MATRIX_ROWS; ++row) {
        const matrix_row_t expected = row == ESC_ROW ? (1u << ESC_COL) : row == B_ROW ? (1u << B_COL) : 0;
        all_up &= keys[row] == 0;
        chord &= keys[row] == expected;
    }
    saw_all_up |= all_up;
    if (!saw_all_up || !chord) {
        holding = false;
        return false;
    }
    if (!holding) {
        holding = true;
        hold_started = timer_read32();
    }
    return timer_elapsed32(hold_started) >= CONFIRM_HOLD_MS;
}

void eeprom_driver_recovery_task(void) {
    static const uint8_t boot_neutral[8] = {0};
    static const report_keyboard_t keyboard_neutral = {.report_id = REPORT_ID_KEYBOARD};
    static const report_nkro_t nkro_neutral = {.report_id = REPORT_ID_NKRO};
    static const report_extra_t consumer_neutral = {.report_id = REPORT_ID_CONSUMER};
    static const report_extra_t system_neutral = {.report_id = REPORT_ID_SYSTEM};
    static const struct {
        const void *bytes;
        uint8_t size;
    } reports[] = {
        {&keyboard_neutral, sizeof(keyboard_neutral)},
        {&nkro_neutral, sizeof(nkro_neutral)},
        {&consumer_neutral, sizeof(consumer_neutral)},
        {&system_neutral, sizeof(system_neutral)},
    };
    static bool started, awaiting_completion, manual;
    static uint8_t next_report;
    static uint32_t started_at;
    static usb_in_progress_t pending;
    static usb_hid_protocol_t protocol;
    usb_endpoint_in_t *endpoint = &usb_endpoints_in[USB_ENDPOINT_IN_SHARED];

    // This loop waits for the owner and may run for a long time.
    snowfox_watchdog_feed();
    usb_event_queue_task();
    usb_in_progress_t progress = usb_endpoint_in_progress(endpoint);
    const usb_hid_protocol_t current_protocol = usb_device_state_get_protocol();
#ifdef BLUETOOTH_ENABLE
    const bool radio_stopped = snowfox_radio_recovery_task();
#else
    const bool radio_stopped = true;
#endif

    if (!started) {
        started = true;
        started_at = timer_read32();
        protocol = current_protocol;
        pending = progress;
        manual = !last_usb_report.active || last_usb_report.epoch != progress.epoch || last_usb_protocol != protocol;
#ifdef BLUETOOTH_ENABLE
        manual |= snowfox_radio_recovery_needs_confirmation();
#endif
    }

    if (!progress.active || progress.epoch != pending.epoch || current_protocol != protocol) {
        manual = true;
        wired_confirmation(false);
        pending = progress;
        protocol = current_protocol;
        next_report = 0;
        awaiting_completion = false;
    } else if (awaiting_completion && progress.completed == (uint16_t)(pending.completed + 1)) {
        ++next_report;
        awaiting_completion = false;
    }

    const uint8_t report_count = protocol == USB_PROTOCOL_BOOT ? 1 : ARRAY_SIZE(reports);
    if (progress.active && !awaiting_completion && next_report < report_count) {
        const void *data = protocol == USB_PROTOCOL_BOOT ? boot_neutral : reports[next_report].bytes;
        const size_t size = protocol == USB_PROTOCOL_BOOT ? sizeof(boot_neutral) : reports[next_report].size;
        if (usb_endpoint_in_try_send_tracked(endpoint, data, size, progress)) {
            pending = progress;
            awaiting_completion = true;
        }
    }

    const bool usb_drained = next_report == report_count && progress.active;
    const bool timed_out = timer_elapsed32(started_at) >= USB_RELEASE_LIMIT_MS;
    if (timed_out && !usb_drained) manual = true;
    // In the manual path the chord confirms release on the old host. It is
    // interpreted from physical positions and never uses EEPROM or Bootmagic.
    if (radio_stopped && ((!manual && usb_drained) ||
        (manual && (usb_drained || timed_out) && wired_confirmation(progress.active)))) {
        bootloader_jump();
    }
    wait_ms(1);
}

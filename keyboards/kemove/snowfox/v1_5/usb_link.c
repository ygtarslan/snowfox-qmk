// SPDX-License-Identifier: GPL-2.0-or-later
// Whether a USB computer is really there. Kept apart so host tests run it
// against a model of this board's cable behaviour.
#include "quantum.h"
#include "usb_main.h"
#include "usb_util.h"
#include "eeprom_writes.h"

#define USB_FRAME_NUMBER 0x7FFu
// A live host starts one frame every millisecond. Compare the two clocks over
// short windows: a few matching windows mean a host, more misses mean none.
#define USB_WINDOW_MS 20
#define USB_WINDOWS_TO_CONNECT 3
#define USB_WINDOWS_TO_DROP 3

// Pulling the cable can leave the driver active, with VBUS still reading present
// and the frame number jumping now and then. Auto mode must then use Bluetooth,
// so only frames that keep pace with the clock count as a connection.
bool usb_connected_state(void) {
    static uint16_t frame;
    static uint32_t window_started_at;
    static uint8_t  matches, misses;
    static bool     host_present;
    static uint16_t writes_seen;

    const uint32_t elapsed = timer_elapsed32(window_started_at);
    if (elapsed >= USB_WINDOW_MS) {
        const uint16_t now_frame = LPC_USB->INFO & USB_FRAME_NUMBER;
        // Both clocks tick in whole milliseconds, so allow one either way.
        const uint16_t error = (now_frame - frame - elapsed + 1u) & USB_FRAME_NUMBER;
        frame = now_frame;
        window_started_at += elapsed;
        if (writes_seen != snowfox_eeprom_writes) {
            // The clock lost ticks in this window, so it proves nothing.
            writes_seen = snowfox_eeprom_writes;
        } else if (error <= 2u) {
            misses = 0;
            if (matches < USB_WINDOWS_TO_CONNECT && ++matches == USB_WINDOWS_TO_CONNECT) {
                host_present = true;
            }
        } else {
            matches = 0;
            if (misses < USB_WINDOWS_TO_DROP && ++misses == USB_WINDOWS_TO_DROP) {
                host_present = false;
            }
        }
    }
    return host_present && usbGetDriverStateI(&USB_DRIVER) == USB_ACTIVE;
}

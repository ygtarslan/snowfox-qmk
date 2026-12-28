// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
typedef enum { USB_DEVICE_STATE_INIT = 1, USB_DEVICE_STATE_CONFIGURED } usb_configure_state_t;
struct usb_device_state {
    usb_configure_state_t configure_state;
};
void notify_usb_device_state_change_user(struct usb_device_state usb_device_state);

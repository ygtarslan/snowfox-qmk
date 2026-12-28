// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
typedef enum { USB_PROTOCOL_BOOT = 0, USB_PROTOCOL_REPORT = 1 } usb_hid_protocol_t;
usb_hid_protocol_t usb_device_state_get_protocol(void);

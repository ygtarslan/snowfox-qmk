// SPDX-License-Identifier: GPL-2.0-or-later
// Fake ChibiOS/QMK USB driver object at the perimeter. radio.c only reads
// USB_DRIVER.status, USB_DRIVER.state and calls usbWakeupHost().
#pragma once

#include <stdint.h>

#define USB_SUSPENDED 3u
#define USB_ACTIVE 4u

typedef struct {
    uint32_t status;
    uint32_t state;
} USBDriver;

extern USBDriver USB_DRIVER;

void usbWakeupHost(USBDriver *drv);

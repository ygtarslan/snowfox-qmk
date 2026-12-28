// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
typedef struct { int unused; } usb_endpoint_in_t;
typedef struct {
    uint16_t epoch;
    uint16_t completed;
    bool     active;
} usb_in_progress_t;
enum { USB_ENDPOINT_IN_SHARED, USB_ENDPOINT_IN_COUNT };
usb_in_progress_t usb_endpoint_in_progress(usb_endpoint_in_t *endpoint);
bool usb_endpoint_in_try_send_tracked(usb_endpoint_in_t *endpoint, const uint8_t *data, size_t size, usb_in_progress_t before);
void usb_event_queue_task(void);

// SPDX-License-Identifier: GPL-2.0-or-later
// Snowfox VIA-shape interface/endpoint identifiers for the native USB report
// handling harness: shared keyboard/interfaces plus Raw HID. Endpoint numbers
// match the actual VIA build (raw IN 1, raw OUT 2, shared IN 3).
#pragma once

#define SHARED_INTERFACE   0
#define RAW_INTERFACE      1
#define KEYBOARD_INTERFACE SHARED_INTERFACE

enum {
    UNMAPPED_INTERFACE = 2,
    TOTAL_INTERFACES,
};

#define IS_VALID_INTERFACE(i) ((i) >= 0 && (i) < TOTAL_INTERFACES)

#define KEYBOARD_EPSIZE 8
#define SHARED_EPSIZE   32
#define RAW_EPSIZE      32

#define RAW_IN_EPNUM    1
#define RAW_OUT_EPNUM   2
#define SHARED_IN_EPNUM 3

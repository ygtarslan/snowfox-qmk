// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// Keep the installed firmware's first 2 KiB separate for rollback.
// The LPC11U35 reserves the final 64 bytes.
#define EEPROM_SIZE 1984

// Bump only when the persistent VIA layout changes.
#define VIA_EEPROM_SIGNATURE 0x534601u
// Bumped to 2 for the Fn Layout controls (status + explicit Classic/Enhanced
// apply) and to 3 for Indicator brightness. The definition gates each on
// {id_firmware_version} so older firmware hides them; the EEPROM signature
// above is unchanged.
#define VIA_FIRMWARE_VERSION 3u

#define RAW_IN_CAPACITY 2
#define RAW_OUT_CAPACITY 2
#define SHARED_IN_CAPACITY 2

// Force Quit (Cmd+Option+Esc) and Task Manager (Ctrl+Shift+Esc) must send Esc.
#define GRAVE_ESC_ALT_OVERRIDE
#define GRAVE_ESC_CTRL_OVERRIDE

#define RGB_MATRIX_KEYPRESSES
#define RGB_MATRIX_LED_PROCESS_LIMIT 12

// Snowfox opt-in: keep the generated g_led_config RGB layout in read-only
// flash. Every linked reference is a read, so the generator emits a weak
// const definition and rgb_matrix.h declares the matching const extern.
// Keyboards without this define keep the normal mutable weak default.
#define RGB_MATRIX_LED_CONFIG_CONST

// Snowfox opt-in: keep immutable USB report storage descriptors, report
// pointer arrays and the interface lookup table in read-only flash. The
// usb_fs_report_t report objects they reference remain writable in RAM.
// Keyboards without this define keep the normal mutable metadata.
#define USB_REPORT_METADATA_CONST

// Snowfox opt-in: every enabled USB HID report fits in 32 bytes (keyboard 9,
// System/Consumer 3, NKRO 32, Raw HID 32). This bounds only the cached report
// storage used for GET_REPORT and idle retransmission; USB descriptors and
// 32-byte endpoint packets are unchanged. Keyboards without this define keep
// the historical 64-byte report buffer.
#define USB_FS_REPORT_DATA_CAPACITY 32

// Snowfox opt-in: low-charge background RGB brightness cap, default off.
// The caps, release margin and fade duration live in battery_dimming.h.
#ifndef SNOWFOX_LOW_BATTERY_DIMMING
#    define SNOWFOX_LOW_BATTERY_DIMMING 0
#endif

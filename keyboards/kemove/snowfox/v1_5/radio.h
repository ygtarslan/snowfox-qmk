// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    RADIO_LIGHT_OFF,
    RADIO_LIGHT_DARK,
    RADIO_LIGHT_SELECTED,
    RADIO_LIGHT_CONNECTING,
    RADIO_LIGHT_PAIRING,
    RADIO_LIGHT_CONNECTED,
    RADIO_LIGHT_DISCONNECTED,
    RADIO_LIGHT_FAILED,
} snowfox_radio_light_t;

void snowfox_radio_select(uint8_t slot, bool pair);
void snowfox_radio_connect(void);
void snowfox_radio_disconnect(void);
void snowfox_radio_toggle_link(void);
void snowfox_radio_slot_key(uint8_t slot, bool pressed);
uint8_t snowfox_radio_slot(void);
uint8_t snowfox_radio_connected_slot(void);
snowfox_radio_light_t snowfox_radio_light(bool show_selected);
const char *snowfox_radio_status(void);
#define SNOWFOX_RADIO_DIAGNOSTICS_SIZE 11
void snowfox_radio_diagnostics(uint8_t *data);
void snowfox_radio_keypress(void);
bool snowfox_radio_usb_suspended(void);

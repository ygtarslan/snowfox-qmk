// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "qmk_keyboard.h"
#include "connection.h"
#include "host.h"
extern layer_state_t default_layer_state;
layer_state_t default_layer_state_set_user(layer_state_t state);
void set_single_default_layer(uint8_t layer);
void set_single_persistent_default_layer(uint8_t layer);
uint8_t get_highest_layer(layer_state_t state);
void matrix_scan_user(void);

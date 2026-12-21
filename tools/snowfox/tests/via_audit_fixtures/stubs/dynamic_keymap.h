// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stdint.h>
uint16_t dynamic_keymap_get_keycode(uint8_t layer, uint8_t row, uint8_t column);
void     dynamic_keymap_set_keycode(uint8_t layer, uint8_t row, uint8_t column, uint16_t keycode);

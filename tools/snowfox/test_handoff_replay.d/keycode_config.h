// SPDX-License-Identifier: GPL-2.0-or-later
// Minimal keymap_config_t matching the real NKRO bit used by report.c.
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "compiler_support.h"

typedef union keymap_config_t {
    uint16_t raw;
    struct {
        bool swap_control_capslock : 1;
        bool capslock_to_control : 1;
        bool swap_lalt_lgui : 1;
        bool swap_ralt_rgui : 1;
        bool no_gui : 1;
        bool swap_grave_esc : 1;
        bool swap_backslash_backspace : 1;
        bool nkro : 1;
        bool swap_lctl_lgui : 1;
        bool swap_rctl_lgui : 1;
        bool oneshot_enable : 1;
        bool swap_escape_capslock : 1;
        bool autocorrect_enable : 1;
    };
} keymap_config_t;

STATIC_ASSERT(sizeof(keymap_config_t) == sizeof(uint16_t), "keymap_config_t shape");

extern keymap_config_t keymap_config;

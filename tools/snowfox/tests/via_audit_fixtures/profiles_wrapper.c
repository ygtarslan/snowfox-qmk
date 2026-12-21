// SPDX-License-Identifier: GPL-2.0-or-later
/* Compiles the real board profiles.c without RGB lighting dependencies. */
#define QMK_KEYBOARD_H "qmk_keyboard.h"
#define VIA_ENABLE 1
#define BLUETOOTH_ENABLE 1
#include "profiles.c"

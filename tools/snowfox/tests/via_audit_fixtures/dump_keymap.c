// SPDX-License-Identifier: GPL-2.0-or-later
/* Dumps the real compiled board keymap (all 4 layers, row-major) as hex.
 * Used to lock the pre-change Enhanced layout as a regression snapshot that is
 * independent of the Fn preset tables: it reads keymaps/default/keymap.c only.
 * Build: cc -std=c11 -I stubs -I <board> dump_keymap.c -o dump_keymap
 */
#define QMK_KEYBOARD_H "qmk_keyboard.h"
#define PROGMEM
#define VIA_ENABLE 1
#include "keymaps/default/keymap.c"
#include <stdio.h>

int main(void) {
    for (int layer = 0; layer < 4; ++layer) {
        for (int row = 0; row < MATRIX_ROWS; ++row) {
            for (int col = 0; col < MATRIX_COLS; ++col) {
                printf("%04x", (unsigned)keymaps[layer][row][col]);
            }
        }
    }
    printf("\n");
    return 0;
}

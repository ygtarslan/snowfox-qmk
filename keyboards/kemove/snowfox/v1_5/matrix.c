// SPDX-License-Identifier: GPL-2.0-or-later
#include "quantum.h"

static const pin_t rows[] = MATRIX_ROW_PINS;
static const pin_t cols[] = MATRIX_COL_PINS;

static iomode_t gpio_function(pin_t pin) {
    // RESET and the four SWD/JTAG pins use function 1 for GPIO.
    return pin == A0 || (pin >= A11 && pin <= A14) ? MODE_FUNC_ALT1 : 0;
}

void matrix_init_custom(void) {
    for (uint8_t row = 0; row < MATRIX_ROWS; ++row) {
        palSetLineMode(rows[row], gpio_function(rows[row]) | PAL_MODE_INPUT_PULLUP);
    }
    for (uint8_t col = 0; col < MATRIX_COLS; ++col) {
        palSetLine(cols[col]);
        palSetLineMode(cols[col], gpio_function(cols[col]) | PAL_MODE_OUTPUT_PUSHPULL);
    }
}

bool matrix_scan_custom(matrix_row_t current_matrix[]) {
    matrix_row_t scanned[MATRIX_ROWS] = {0};

    for (uint8_t col = 0; col < MATRIX_COLS; ++col) {
        const matrix_row_t col_mask = (matrix_row_t)1 << col;
        bool pressed = false;

        palClearLine(cols[col]);
        wait_cpuclock(96);

        for (uint8_t row = 0; row < MATRIX_ROWS; ++row) {
            if (!palReadLine(rows[row])) {
                scanned[row] |= col_mask;
                pressed = true;
            }
        }

        palSetLine(cols[col]);
        if (pressed) {
            // Let any rows pulled low recover before driving the next column.
            // wait_cpuclock takes up to 135 cycles per call.
            for (uint8_t i = 0; i < 12; ++i) {
                wait_cpuclock(120);
            }
        }
    }

    bool changed = false;
    for (uint8_t row = 0; row < MATRIX_ROWS; ++row) {
        changed |= current_matrix[row] != scanned[row];
        current_matrix[row] = scanned[row];
    }
    return changed;
}

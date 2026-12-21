// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <stdbool.h>
#include <stdint.h>

// Fn layout presets. Classic is the port's verified v0.3.5-lineage factory-style
// map; Enhanced is the current compiled Snowfox Fn layer. Custom is any other
// live map and is only ever reported, never applied.
enum snowfox_fn_preset {
    SNOWFOX_FN_CUSTOM = 0,
    SNOWFOX_FN_CLASSIC = 1,
    SNOWFOX_FN_ENHANCED = 2,
};

// Constant Classic table in flash. Enhanced is not duplicated: it is the
// compiled keymap read through keycode_at_keymap_location_raw(SNOWFOX_FN, ...).
extern const uint16_t snowfox_fn_classic[MATRIX_ROWS][MATRIX_COLS];

// Derive Classic / Enhanced / Custom from the live dynamic Fn bindings.
uint8_t snowfox_fn_preset_current(void);

// Apply a preset to the dynamic Fn layer only. Per-cell conditional writes with
// readback; idempotent (an identical map writes nothing). Returns false on the
// first write/readback failure, leaving earlier cells written. Touches no other
// layer, macro, setting, report buffer, layer state or reset path.
bool snowfox_fn_preset_apply(uint8_t preset);

// One-shot Classic install used only after positively-verified fresh storage.
void snowfox_fn_preset_install_fresh(void);

// Board EEPROM helper (eeprom.c): true only when every settings byte reads 0xFF
// and every IAP read succeeds. A failed read returns false so it is never
// mistaken for virgin storage.
bool snowfox_eeprom_settings_erased(void);

// SPDX-License-Identifier: GPL-2.0-or-later
#include QMK_KEYBOARD_H
#include "via.h"
#include "dynamic_keymap.h"
#include "keymap_introspection.h"
#include "snowfox.h"
#include "fn_presets.h"

#ifdef NKRO_ENABLE
#    include "process_magic.h"
#endif
#ifdef RGB_MATRIX_ENABLE
#    include "sled1734x.h"
#endif
#ifdef BLUETOOTH_ENABLE
#    include "radio.h"
#endif

enum {
    RADIO_STATUS = 0x30,
    RADIO_SLOT = 0x31,
    RADIO_PAIR = 0x32,
    RADIO_CONNECT_SELECTED = 0x34,
    RADIO_DISCONNECT_SELECTED = 0x35,
    HOST_PROFILE_USB = 0x36, // USB and Bluetooth slots 1–3 are consecutive.
    USB_ROLLOVER = 0x3A,
    RGB_IDLE_TIMEOUT = 0x41,
    FN_LAYOUT_STATUS = 0x42,
    FN_APPLY_CLASSIC = 0x43,
    FN_APPLY_ENHANCED = 0x44,
    INDICATOR_BRIGHTNESS = 0x45,
};

#define FN_MIGRATION_KEEP_F_ROW 0x53464D00u
#define FN_MIGRATION_ADD_F_ROW 0x53464E00u
#define FN_MIGRATION_DONE 0x53464F00u
#define RADIO_LINK_MIGRATION_PENDING 0x53464F01u

enum { OLD_FN = 1, OLD_SPARE = 2, OLD_F_ROW = 3 };

static const uint16_t old_base[MATRIX_ROWS][MATRIX_COLS] = LAYOUT_60_ansi(
    QK_GESC, KC_1,    KC_2,    KC_3,    KC_4,    KC_5,    KC_6,    KC_7,    KC_8,    KC_9,    KC_0,    KC_MINS, KC_EQL,  KC_BSPC,
    KC_TAB,  KC_Q,    KC_W,    KC_E,    KC_R,    KC_T,    KC_Y,    KC_U,    KC_I,    KC_O,    KC_P,    KC_LBRC, KC_RBRC, KC_BSLS,
    KC_CAPS, KC_A,    KC_S,    KC_D,    KC_F,    KC_G,    KC_H,    KC_J,    KC_K,    KC_L,    KC_SCLN, KC_QUOT, KC_ENT,
    KC_LSFT, KC_Z,    KC_X,    KC_C,    KC_V,    KC_B,    KC_N,    KC_M,    KC_COMM, KC_DOT,  KC_SLSH, KC_RSFT,
    KC_LCTL, KC_LGUI, KC_LALT,                            KC_SPC,                            KC_RALT, KC_APP,  KC_RCTL, MO(OLD_FN)
);

static const uint16_t old_fn[MATRIX_ROWS][MATRIX_COLS] = LAYOUT_60_ansi(
    KC_GRV,        KC_F1,        KC_F2,        KC_F3,        KC_F4,   KC_F5,   KC_F6,   KC_F7,   KC_F8,   KC_F9,   KC_F10,  KC_F11,  KC_F12,  RM_TOGG,
    SNOWFOX_RESET, XXXXXXX,      XXXXXXX,      XXXXXXX,      XXXXXXX, XXXXXXX, _______, KC_PSCR, KC_SCRL, KC_PAUS, RM_VALD, RM_VALU, XXXXXXX, RM_NEXT,
    RM_HUEU,       KC_MPLY,      KC_MPRV,      KC_MNXT,      KC_MUTE, KC_VOLD, KC_VOLU, KC_INS,  KC_HOME, KC_PGUP, RM_SPDD, RM_SPDU, _______,
    _______,       SNOWFOX_BT_1, SNOWFOX_BT_2, SNOWFOX_BT_3, SNOWFOX_BT_LINK, QK_BOOT, _______, KC_DEL, KC_END, KC_PGDN, KC_UP, SNOWFOX_BATTERY,
    _______,       GU_TOGG,      _______,                            TG(OLD_F_ROW),                   KC_LEFT, KC_DOWN, KC_RGHT, _______
);

static const uint16_t legacy_fn[MATRIX_ROWS][MATRIX_COLS] = LAYOUT_60_ansi(
    KC_GRV,  KC_F1,   KC_F2,   KC_F3,   KC_F4,   KC_F5,   KC_F6,   KC_F7,   KC_F8,   KC_F9,   KC_F10,  KC_F11,  KC_F12,  KC_DEL,
    _______, RM_TOGG, RM_PREV, RM_NEXT, _______, RM_VALD, RM_VALU, KC_PSCR, _______, _______, _______, KC_HOME, KC_PGUP, _______,
    _______, KC_MPLY, KC_MPRV, KC_MNXT, KC_MUTE, KC_VOLD, KC_VOLU, _______, _______, _______, _______, _______, _______,
    _______, QK_KB_0, QK_KB_1, QK_KB_2, _______, QK_BOOT, _______, KC_DEL,  KC_END,  KC_PGDN, KC_UP,   _______,
    _______, _______, _______,                            _______,                            KC_LEFT, KC_DOWN, KC_RGHT, _______
);

// These key positions were also transparent in earlier releases before RGB and Bluetooth were added.
static const uint16_t earlier_transparent[MATRIX_ROWS] = {
    [1] = (1u << 1) | (1u << 2) | (1u << 3) | (1u << 5) | (1u << 6), // Q W E T Y
    [3] = (1u << 2) | (1u << 3) | (1u << 4),                       // Z X C
};

static bool f_row_available(void) {
    for (uint8_t row = 0; row < MATRIX_ROWS; ++row) {
        for (uint8_t col = 0; col < MATRIX_COLS; ++col) {
            if (legacy_fn[row][col] != KC_NO && dynamic_keymap_get_keycode(OLD_F_ROW, row, col) != KC_TRNS) {
                return false;
            }
        }
    }
    return true;
}

static void migrate_battery_key(uint32_t settings) {
    const keypos_t shift = {.row = 7, .col = 4};
    const uint16_t binding = dynamic_keymap_get_keycode(OLD_FN, shift.row, shift.col);
    if ((settings & SNOWFOX_GAUGE_PENDING) || binding == KC_NO || binding == KC_TRNS) {
        const uint32_t pending = settings | SNOWFOX_GAUGE_PENDING;
        eeconfig_update_kb(pending);
        if (eeconfig_read_kb() != pending) {
            return;
        }
        dynamic_keymap_set_keycode(OLD_FN, shift.row, shift.col, SNOWFOX_BATTERY);
        if (dynamic_keymap_get_keycode(OLD_FN, shift.row, shift.col) != SNOWFOX_BATTERY) {
            return;
        }
    }
    eeconfig_update_kb((settings & ~SNOWFOX_GAUGE_PENDING) | SNOWFOX_GAUGE_READY);
}

static void migrate_legacy_settings(uint32_t migration) {
    if (snowfox_settings_valid(migration)) {
        if (!(migration & SNOWFOX_GAUGE_READY)) {
            migrate_battery_key(migration);
        }
        return;
    }

    if (migration == FN_MIGRATION_DONE || migration == RADIO_LINK_MIGRATION_PENDING) {
        // Fn+V was transparent in v0.3.5 and v0.3.6. Preserve any user binding on V.
        const keypos_t link_key = {.row = 3, .col = 5};
        if (migration == RADIO_LINK_MIGRATION_PENDING || dynamic_keymap_get_keycode(OLD_FN, link_key.row, link_key.col) == KC_TRNS) {
            eeconfig_update_kb(RADIO_LINK_MIGRATION_PENDING);
            if (eeconfig_read_kb() != RADIO_LINK_MIGRATION_PENDING) {
                return;
            }
            dynamic_keymap_set_keycode(OLD_FN, link_key.row, link_key.col, SNOWFOX_BT_LINK);
            if (dynamic_keymap_get_keycode(OLD_FN, link_key.row, link_key.col) != SNOWFOX_BT_LINK) {
                return;
            }
        }
        eeconfig_update_kb(SNOWFOX_RADIO_SETTINGS);
        if (eeconfig_read_kb() == SNOWFOX_RADIO_SETTINGS) {
            migrate_battery_key(SNOWFOX_RADIO_SETTINGS);
        }
        return;
    }

    const uint32_t stored_mode = migration & ~UINT32_C(0xff);
    const bool resuming = stored_mode == FN_MIGRATION_KEEP_F_ROW || stored_mode == FN_MIGRATION_ADD_F_ROW;
    const bool install_f_row = resuming ? stored_mode == FN_MIGRATION_ADD_F_ROW : f_row_available();
    const uint32_t mode = install_f_row ? FN_MIGRATION_ADD_F_ROW : FN_MIGRATION_KEEP_F_ROW;
    const uint8_t pending = resuming ? migration & 0xff : UINT8_MAX;
    if (!resuming) {
        eeconfig_update_kb(mode | UINT8_MAX);
        if (eeconfig_read_kb() != (mode | UINT8_MAX)) {
            return;
        }
    }

    for (uint8_t row = 0; row < MATRIX_ROWS; ++row) {
        for (uint8_t col = 0; col < MATRIX_COLS; ++col) {
            const uint16_t new_f_row = keycode_at_keymap_location_raw(SNOWFOX_F_ROW, row, col);
            if (install_f_row && new_f_row > KC_TRNS) {
                dynamic_keymap_set_keycode(OLD_F_ROW, row, col, new_f_row);
                if (dynamic_keymap_get_keycode(OLD_F_ROW, row, col) != new_f_row) {
                    return;
                }
            }

            const uint16_t current = dynamic_keymap_get_keycode(OLD_FN, row, col);
            const uint16_t updated = old_fn[row][col];
            const bool old_default = current == legacy_fn[row][col] ||
                                     (current == KC_TRNS && (earlier_transparent[row] & (1u << col)));
            const uint8_t index = row * MATRIX_COLS + col;
            if ((old_default || index == pending) && current != updated && (updated != TG(OLD_F_ROW) || install_f_row)) {
                // Remember this cell so an interrupted two-byte write can be completed.
                eeconfig_update_kb(mode | index);
                if (eeconfig_read_kb() != (mode | index)) {
                    return;
                }
                dynamic_keymap_set_keycode(OLD_FN, row, col, updated);
                if (dynamic_keymap_get_keycode(OLD_FN, row, col) != updated) {
                    return;
                }
            }
        }
    }
    eeconfig_update_kb(SNOWFOX_RADIO_SETTINGS | SNOWFOX_GAUGE_READY);
}

#define PROFILE_JOURNAL_TAG UINT32_C(0xa0000000)
#define PROFILE_JOURNAL_TAG_MASK UINT32_C(0xe0000000)
enum { JOURNAL_INDEX_SHIFT = 3, JOURNAL_STAGE_SHIFT = 10, JOURNAL_KEYCODE_SHIFT = 13 };
_Static_assert(MATRIX_ROWS * MATRIX_COLS < 128, "Migration index is seven bits");

static uint16_t move_layer_reference(uint16_t code) {
    static const uint8_t new_layer[] = {SNOWFOX_WINDOWS, SNOWFOX_FN, SNOWFOX_MAC, SNOWFOX_F_ROW};
    uint8_t shift = 0;
    uint16_t mask = 0x1f;
    if (IS_QK_LAYER_TAP(code)) {
        shift = 8;
        mask = 0xf;
    } else if (IS_QK_LAYER_MOD(code)) {
        shift = 5;
        mask = 0xf;
    } else if (!(IS_QK_TO(code) || IS_QK_MOMENTARY(code) || IS_QK_DEF_LAYER(code) ||
                 IS_QK_PERSISTENT_DEF_LAYER(code) || IS_QK_TOGGLE_LAYER(code) ||
                 IS_QK_ONE_SHOT_LAYER(code) || IS_QK_LAYER_TAP_TOGGLE(code))) {
        return code;
    }

    const uint8_t layer = (code >> shift) & mask;
    return layer < ARRAY_SIZE(new_layer) ? (code & ~(mask << shift)) | (new_layer[layer] << shift) : code;
}

static bool write_key(uint8_t layer, keypos_t key, uint16_t code) {
    if (dynamic_keymap_get_keycode(layer, key.row, key.col) != code) {
        dynamic_keymap_set_keycode(layer, key.row, key.col, code);
    }
    return dynamic_keymap_get_keycode(layer, key.row, key.col) == code;
}

static bool write_journal(uint8_t selection, uint8_t index, uint8_t stage, uint16_t keycode) {
    const uint32_t next = PROFILE_JOURNAL_TAG | selection | ((uint32_t)index << JOURNAL_INDEX_SHIFT) |
                          ((uint32_t)stage << JOURNAL_STAGE_SHIFT) | ((uint32_t)keycode << JOURNAL_KEYCODE_SHIFT);
    eeconfig_update_kb(next);
    return eeconfig_read_kb() == next;
}

static void migrate_profiles(uint32_t journal) {
    const uint8_t selection = journal & SNOWFOX_RADIO_SELECTION_BITS;
    uint8_t index = (journal >> JOURNAL_INDEX_SHIFT) & 0x7f;
    uint8_t stage = (journal >> JOURNAL_STAGE_SHIFT) & 7;
    uint16_t saved = journal >> JOURNAL_KEYCODE_SHIFT;
    for (; index < MATRIX_ROWS * MATRIX_COLS; ++index, stage = 0) {
        const keypos_t key = {.row = index / MATRIX_COLS, .col = index % MATRIX_COLS};
        const uint16_t base_default = old_base[key.row][key.col];
        switch (stage) {
            case 0:
                // Save the old spare cell before rotating the three upper layers in place.
                saved = dynamic_keymap_get_keycode(OLD_SPARE, key.row, key.col);
                if (!write_journal(selection, index, 1, saved)) return;
                /* fall through */
            case 1:
                if (!write_key(SNOWFOX_F_ROW, key, move_layer_reference(dynamic_keymap_get_keycode(OLD_F_ROW, key.row, key.col))) ||
                    !write_journal(selection, index, 2, saved)) return;
                /* fall through */
            case 2: {
                const uint16_t previous = dynamic_keymap_get_keycode(OLD_FN, key.row, key.col);
                const uint16_t code = previous == old_fn[key.row][key.col] ?
                    keycode_at_keymap_location_raw(SNOWFOX_FN, key.row, key.col) : move_layer_reference(previous);
                if (!write_key(SNOWFOX_FN, key, code) || !write_journal(selection, index, 3, saved)) return;
            }
                /* fall through */
            case 3: {
                const uint16_t base = dynamic_keymap_get_keycode(SNOWFOX_WINDOWS, key.row, key.col);
                uint16_t mac = move_layer_reference(saved);
                if (saved == KC_TRNS) {
                    mac = base == base_default ? keycode_at_keymap_location_raw(SNOWFOX_MAC, key.row, key.col) : move_layer_reference(base);
                }
                if (!write_key(SNOWFOX_MAC, key, mac) || !write_journal(selection, index, 4, base)) return;
                saved = base;
            }
                /* fall through */
            case 4: {
                const uint16_t windows = saved == base_default ?
                    keycode_at_keymap_location_raw(SNOWFOX_WINDOWS, key.row, key.col) : move_layer_reference(saved);
                if (!write_key(SNOWFOX_WINDOWS, key, windows) || !write_journal(selection, index + 1, 0, 0)) return;
                break;
            }
            default:
                return;
        }
    }

    keymap_config_t config;
    eeconfig_read_keymap(&config);
    if (config.no_gui) {
        config.no_gui = false;
        eeconfig_update_keymap(&config);
    }
    eeconfig_update_default_layer(1u << SNOWFOX_WINDOWS);
    eeconfig_update_kb(SNOWFOX_RADIO_SETTINGS | selection | SNOWFOX_GAUGE_READY | SNOWFOX_PROFILE_READY);
}

enum { LABELS_READY = 5 };

static void migrate_via_labels(void) {
    static const struct {
        keypos_t key;
        uint16_t old_code;
        uint16_t new_code;
    } bindings[] = {
        {{.row = 1, .col = 1}, PDF(SNOWFOX_MAC), SNOWFOX_PROFILE_MAC},
        {{.row = 1, .col = 2}, PDF(SNOWFOX_WINDOWS), SNOWFOX_PROFILE_WINDOWS},
        {{.row = 5, .col = 6}, TG(SNOWFOX_F_ROW), SNOWFOX_F_ROW_LOCK},
        {{.row = 3, .col = 6}, QK_BOOT, SNOWFOX_UPDATE},
    };
    const uint32_t settings = snowfox_via_settings();
    const uint8_t pending = (settings & SNOWFOX_LABEL_MIGRATION_BITS) >> SNOWFOX_LABEL_MIGRATION_SHIFT;
    if (pending == LABELS_READY) {
        return;
    }

    const uint32_t base = settings & ~SNOWFOX_LABEL_MIGRATION_BITS;
    for (uint8_t i = 0; i < ARRAY_SIZE(bindings); ++i) {
        const keypos_t key = bindings[i].key;
        if (pending == i + 1 || dynamic_keymap_get_keycode(SNOWFOX_FN, key.row, key.col) == bindings[i].old_code) {
            // A keycode takes two EEPROM writes. Resume the marked cell after a reset.
            const uint32_t journal = base | ((uint32_t)(i + 1) << SNOWFOX_LABEL_MIGRATION_SHIFT);
            eeconfig_update_user(journal);
            if (eeconfig_read_user() != journal || !write_key(SNOWFOX_FN, key, bindings[i].new_code)) {
                return;
            }
        }
    }
    eeconfig_update_user(base | (LABELS_READY << SNOWFOX_LABEL_MIGRATION_SHIFT));
}

#ifdef RGB_MATRIX_ENABLE
void snowfox_cue_match_load(void) {
    snowfox_lighting_cue_match(snowfox_via_settings() & SNOWFOX_CUE_MATCH_BIT);
}

static bool cue_match_save(void) {
    const uint32_t previous = snowfox_via_settings();
    const uint32_t next = snowfox_lighting_cue_matches() ? previous | SNOWFOX_CUE_MATCH_BIT :
                                                           previous & ~SNOWFOX_CUE_MATCH_BIT;
    if (next != eeconfig_read_user()) {
        eeconfig_update_user(next);
    }
    return eeconfig_read_user() == next;
}
#endif

// The user word's label stage is written only after the profile migration (or a
// reset), so it proves the layers were already rearranged.
static bool layers_already_migrated(void) {
    const uint32_t settings = eeconfig_read_user();
    return (settings & 0xffff0000u) == SNOWFOX_VIA_SETTINGS && (settings & SNOWFOX_LABEL_MIGRATION_BITS);
}

// Set only when via_init_kb positively identifies virgin storage (invalid VIA
// signature AND every settings byte verified erased with successful reads).
// Consumed once by eeconfig_init_kb after QMK has seeded the compiled defaults.
// A valid signature, recoverable data, a failed read or an interrupted migration
// never sets it, so no saved Fn layout is ever auto-replaced.
static bool fresh_install_pending;

void via_init_kb(void) {
    uint32_t settings = eeconfig_read_kb();
    if (!via_eeprom_is_valid()) {
        // VIA initializes the new defaults after this hook. Detect fresh storage
        // here, before QMK seeds/erases anything. Note: eeconfig_disable() writes
        // EECONFIG_MAGIC_NUMBER_OFF (0xFFFF, the erased value), so a completed
        // factory reset is byte-identical to virgin storage; both are empty and
        // both safely receive the Classic factory default. Recoverable data or a
        // failed read is not erased, so it is preserved (no preset).
        fresh_install_pending = snowfox_eeprom_settings_erased();
        const uint32_t selection = snowfox_settings_valid(settings) ?
            settings & SNOWFOX_RADIO_SELECTION_BITS : 0;
        eeconfig_update_kb(SNOWFOX_RADIO_SETTINGS | selection | SNOWFOX_GAUGE_READY | SNOWFOX_PROFILE_READY);
        return;
    }
    fresh_install_pending = false;
    if ((settings & PROFILE_JOURNAL_TAG_MASK) == PROFILE_JOURNAL_TAG) {
        migrate_profiles(settings);
        return;
    }
    if (snowfox_settings_valid(settings) && (settings & SNOWFOX_PROFILE_READY)) {
        migrate_via_labels();
        return;
    }
    if (layers_already_migrated()) {
        // A damaged or newer settings word must not move saved layers again.
        // Keep the keymap and repair only the board preferences.
        eeconfig_update_kb(SNOWFOX_RADIO_SETTINGS | SNOWFOX_GAUGE_READY | SNOWFOX_PROFILE_READY);
        migrate_via_labels();
        return;
    }
    migrate_legacy_settings(settings);
    settings = eeconfig_read_kb();
    if (snowfox_settings_valid(settings) && (settings & SNOWFOX_GAUGE_READY) &&
        write_journal(settings & SNOWFOX_RADIO_SELECTION_BITS, 0, 0, 0)) {
        migrate_profiles(eeconfig_read_kb());
    }
}

void eeconfig_init_kb(void) {
    eeconfig_update_kb(SNOWFOX_RADIO_SETTINGS | SNOWFOX_GAUGE_READY | SNOWFOX_PROFILE_READY);
    eeconfig_update_user(SNOWFOX_VIA_SETTINGS | (LABELS_READY << SNOWFOX_LABEL_MIGRATION_SHIFT));
    if (fresh_install_pending) {
        // QMK has already seeded the compiled (Enhanced) defaults. On positively
        // verified fresh storage only, replace the Fn layer with Classic once.
        fresh_install_pending = false;
        snowfox_fn_preset_install_fresh();
    }
}

// An explicit Classic/Enhanced apply rewrites the live Fn layer. This build has
// no KEYCODE_CACHE_ENABLE, so a held key's release re-reads the live keycode at
// the layer cached on press (action_layer.c store_or_get_action), and a pending
// tap-hold decision or buffered press/release is re-resolved against the live
// keymap when it finally settles (action_tapping.c / get_event_keycode). If any
// of that input is outstanding, rewriting Fn cells could change a held key's
// release action and strand a modifier. The debounced matrix proves which
// switches are physically held (any layer, including transparent fallbacks);
// the tapping state proves whether an event is still unsettled even with the
// matrix clear; the emitted/one-shot modifier state proves a modifier is still
// logically held. Only when all are clear is the rewrite safe. This check is
// read-only: it never clears the keyboard, drops reports, or queues an apply.
static bool fn_preset_input_clear(void) {
    for (uint8_t row = 0; row < MATRIX_ROWS; ++row) {
        for (uint8_t col = 0; col < MATRIX_COLS; ++col) {
            if (matrix_is_on(row, col)) {
                return false;
            }
        }
    }
#ifndef NO_ACTION_TAPPING
    if (action_tapping_is_pending()) {
        return false;
    }
#endif
    if (get_mods() | get_weak_mods() | get_oneshot_mods() | get_oneshot_locked_mods()) {
        return false;
    }
    return true;
}

void via_custom_value_command_kb(uint8_t *data, uint8_t length) {
    if (!length) {
        return;
    }
    if (length < 4 || data[1] != id_custom_channel) {
        data[0] = id_unhandled;
        return;
    }

    // Fn layout: a read-only status plus two explicit apply actions. GET, SAVE,
    // a zero SET (cancel) and any malformed/unsupported request never write.
    if (data[2] == FN_LAYOUT_STATUS) {
        if (data[0] == id_custom_get_value) {
            const uint8_t preset = snowfox_fn_preset_current();
            const char *name = preset == SNOWFOX_FN_CLASSIC ? "Classic" :
                               preset == SNOWFOX_FN_ENHANCED ? "Enhanced" : "Custom";
            const size_t count = MIN(strlen(name), length - 4u);
            memcpy(data + 3, name, count);
            data[3 + count] = '\0';
            return;
        }
        data[0] = id_unhandled;
        return;
    }
    if (data[2] == FN_APPLY_CLASSIC || data[2] == FN_APPLY_ENHANCED) {
        if (data[0] == id_custom_get_value) {
            data[3] = 0;
            return;
        }
        if (data[0] == id_custom_set_value) {
            if (data[3] == 0) {
                return; // explicit cancel / no-op
            }
            if (!fn_preset_input_clear()) {
                // Held key or unsettled tap/release: reject before the first
                // write so no release action can change. The host may retry the
                // same explicit SET once input is clear. Nothing is cleared and
                // no apply is queued.
                data[0] = id_unhandled;
                return;
            }
            const uint8_t preset = data[2] == FN_APPLY_CLASSIC ? SNOWFOX_FN_CLASSIC : SNOWFOX_FN_ENHANCED;
            if (!snowfox_fn_preset_apply(preset)) {
                data[0] = id_unhandled;
            }
            return;
        }
        if (data[0] == id_custom_save) {
            return; // apply already persisted; SAVE must not re-apply
        }
        data[0] = id_unhandled;
        return;
    }

#ifdef NKRO_ENABLE
    if (data[2] == USB_ROLLOVER) {
        if (data[0] == id_custom_get_value) {
            data[3] = keymap_config.nkro;
            return;
        }
        if (data[0] == id_custom_set_value) {
            if (data[3] > 1) {
                data[0] = id_unhandled;
            } else if (data[3] != keymap_config.nkro) {
                // Use QMK's buffer clearing and EEPROM path for both report modes.
                keyrecord_t press = {.event.pressed = true};
                process_magic(data[3] ? NK_ON : NK_OFF, &press);
                eeconfig_read_keymap(&keymap_config);
                if (keymap_config.nkro != data[3]) {
                    data[0] = id_unhandled;
                }
            }
            return;
        }
    }
#endif

    if (data[2] >= HOST_PROFILE_USB && data[2] < HOST_PROFILE_USB + SNOWFOX_HOST_PROFILE_COUNT) {
        const uint8_t host = data[2] - HOST_PROFILE_USB;
        if (data[0] == id_custom_get_value) {
            data[3] = snowfox_host_profile_get(host);
            return;
        }
        if (data[0] == id_custom_set_value) {
            if (!snowfox_host_profile_set(host, data[3])) {
                data[0] = id_unhandled;
            }
            return;
        }
    }

    if (data[0] == id_custom_get_value) {
#ifdef RGB_MATRIX_ENABLE
        if (data[2] == RGB_IDLE_TIMEOUT) {
            data[3] = snowfox_rgb_idle_get();
            return;
        }
        if (data[2] == INDICATOR_BRIGHTNESS) {
            data[3] = snowfox_lighting_cue_matches();
            return;
        }
#endif
#ifdef BLUETOOTH_ENABLE
        if (data[2] == RADIO_STATUS) {
            const char *status = snowfox_radio_status();
            size_t count = MIN(strlen(status), length - 4u);
            memcpy(data + 3, status, count);
            data[3 + count] = '\0';
            return;
        }
        if (data[2] == RADIO_SLOT) {
            data[3] = snowfox_radio_slot();
            return;
        }
        if (data[2] == RADIO_PAIR || data[2] == RADIO_CONNECT_SELECTED || data[2] == RADIO_DISCONNECT_SELECTED) {
            data[3] = 0;
            return;
        }
#endif
    }

#ifdef RGB_MATRIX_ENABLE
    if (data[0] == id_custom_set_value && data[2] == RGB_IDLE_TIMEOUT) {
        if (!snowfox_rgb_idle_set(data[3])) {
            data[0] = id_unhandled;
        }
        return;
    }
    if (data[0] == id_custom_set_value && data[2] == INDICATOR_BRIGHTNESS) {
        if (data[3] > 1) {
            data[0] = id_unhandled;
        } else {
            snowfox_lighting_cue_match(data[3]);
        }
        return;
    }
    if (data[0] == id_custom_save) {
        const bool idle_saved = snowfox_rgb_idle_save();
        if (!cue_match_save() || !idle_saved) {
            data[0] = id_unhandled;
        }
        return;
    }
#endif

#ifdef BLUETOOTH_ENABLE
    if (data[0] == id_custom_set_value) {
        if (data[2] == RADIO_SLOT && data[3] >= 1 && data[3] <= 3) {
            snowfox_radio_select(data[3], false);
            return;
        }
        if (data[2] == RADIO_PAIR) {
            if (data[3]) {
                snowfox_radio_select(snowfox_radio_slot(), true);
            }
            return;
        }
        if (data[2] == RADIO_CONNECT_SELECTED || data[2] == RADIO_DISCONNECT_SELECTED) {
            if (data[3]) {
                if (data[2] == RADIO_CONNECT_SELECTED) {
                    snowfox_radio_connect();
                } else {
                    snowfox_radio_disconnect();
                }
            }
            return;
        }
    }
    if (data[0] == id_custom_save) {
        return; // The radio stores pairing and host selection.
    }
#endif
    data[0] = id_unhandled;
}

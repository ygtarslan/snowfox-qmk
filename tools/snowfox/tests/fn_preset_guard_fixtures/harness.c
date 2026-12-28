// SPDX-License-Identifier: GPL-2.0-or-later
// S08 production-path regression: an explicit Fn preset apply must not change a
// held key's release action. Compiles the real VIA command path, QMK action
// resolver, tapping state machine, dynamic keymap and EEPROM stack (see build.py).
//
// The core case reproduces the final-independent-review finding: with a custom
// Fn cell mapped to Left Shift, press resolves 0x00e1; an explicit Apply Classic
// SET rewrites the Fn cell; release then re-reads the live keycode and resolves
// 0x0035, stranding Shift. The S08 guard rejects the apply before the first
// write while input is outstanding, so release keeps 0x00e1 and EEPROM is
// untouched; an explicit retry after input clears succeeds and touches only Fn.
#define main baseline_main
#include "base_harness.c"
#undef main
#include "eeprom_fault.h"
#include "eeprom_driver.h"
#include "action_tapping.h"

// Debounced matrix perimeter (mirrors quantum/matrix_common.c). The guard reads
// matrix_is_on; the harness drives the physical switch state.
matrix_row_t matrix[MATRIX_ROWS];
bool matrix_is_on(uint8_t row, uint8_t col) {
    return (matrix[row] & ((matrix_row_t)1 << col));
}
uint16_t timer_read(void) { return (uint16_t)now; }

// Action/perimeter stubs for the real action_tapping.c / action_util.c / report.c.
void test_simulate_restart(void);
static unsigned h_process_record_calls;
void process_record(keyrecord_t *record) { (void)record; h_process_record_calls++; }
void process_record_tap_hint(keyrecord_t *record) { (void)record; }
void clear_keyboard(void) {}
static report_keyboard_t h_last_kb_report;
static unsigned h_kb_sends;
void host_keyboard_send(report_keyboard_t *report) { h_last_kb_report = *report; h_kb_sends++; }
void host_nkro_send(report_nkro_t *report) { (void)report; }

#define CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "GUARD CHECK failed line %d: %s\n", __LINE__, #cond); \
    exit(1); } } while (0)

static uint8_t apply_set(uint8_t id, uint8_t val) {
    uint8_t msg[32] = {id_custom_set_value, 0, id, val};
    raw_hid_receive(msg, sizeof(msg));
    return msg[0];
}

static void input_reset(void) {
    memset(matrix, 0, sizeof(matrix));
    layer_state = 0;
    clear_mods();
    clear_weak_mods();
    clear_oneshot_mods();
    clear_oneshot_locked_mods();
}

static void fresh_healthy(void) {
    test_simulate_restart();
    healthy();
    input_reset();
    writes = erases = attempts = 0;
}

// Count changed bytes in [a,b) against the `before` snapshot.
static unsigned region_diffs(int a, int b) {
    unsigned n = 0;
    for (int i = a; i < b; ++i) n += bytes[i] != before[i];
    return n;
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    setup_healthy();
    const keypos_t pos = {.row = 0, .col = 0};

    // 1. Held custom Fn Left Shift + explicit Apply Classic: reject before any
    //    write; the release keeps the press action; EEPROM unchanged.
    fresh_healthy();
    write_cell_direct(SNOWFOX_FN, 0, 0, KC_LSFT);
    eeprom_driver_startup_complete();
    memcpy(before, bytes, sizeof(before));
    layer_on(SNOWFOX_FN);
    matrix[0] |= (matrix_row_t)1 << 0;
    action_t press = store_or_get_action(true, pos);
    CHECK(press.code == KC_LSFT);
    uint8_t reply = apply_set(0x43, 1);
    action_t release = store_or_get_action(false, pos);
    printf("held-classic press=%04x release=%04x reply=%02x writes=%d\n",
           press.code, release.code, reply, writes);
    CHECK(reply == id_unhandled);
    CHECK(release.code == KC_LSFT);
    CHECK(writes == 0 && attempts == 0);
    CHECK(!memcmp(before, bytes, sizeof(bytes)));
    CHECK(dynamic_keymap_get_keycode(SNOWFOX_FN, 0, 0) == KC_LSFT);

    // 2. Clean explicit retry once input is clear: accepted, Fn-only EEPROM diff.
    matrix[0] &= ~((matrix_row_t)1 << 0);
    layer_off(SNOWFOX_FN);
    CHECK(!action_tapping_is_pending());
    memcpy(before, bytes, sizeof(before));
    writes = attempts = 0;
    reply = apply_set(0x43, 1);
    CHECK(reply == id_custom_set_value);
    CHECK(snowfox_fn_preset_current() == SNOWFOX_FN_CLASSIC);
    CHECK(region_diffs(0, FN) == 0);
    CHECK(region_diffs(MACROS, EEPROM_SIZE) == 0);
    CHECK(region_diffs(FN, MACROS) > 0);
    printf("retry-classic writes=%d fn_diff=%u nonfn_diff=%u\n",
           writes, region_diffs(FN, MACROS), region_diffs(0, FN) + region_diffs(MACROS, EEPROM_SIZE));

    // 3. Held custom Fn Left Shift + explicit Apply Enhanced: also rejected.
    fresh_healthy();
    write_cell_direct(SNOWFOX_FN, 0, 0, KC_LSFT);
    eeprom_driver_startup_complete();
    memcpy(before, bytes, sizeof(before));
    layer_on(SNOWFOX_FN);
    matrix[0] |= (matrix_row_t)1 << 0;
    press = store_or_get_action(true, pos);
    reply = apply_set(0x44, 1);
    release = store_or_get_action(false, pos);
    printf("held-enhanced press=%04x release=%04x reply=%02x writes=%d\n",
           press.code, release.code, reply, writes);
    CHECK(press.code == KC_LSFT);
    CHECK(reply == id_unhandled);
    CHECK(release.code == KC_LSFT);
    CHECK(writes == 0 && !memcmp(before, bytes, sizeof(bytes)));
    matrix[0] &= ~((matrix_row_t)1 << 0);
    layer_off(SNOWFOX_FN);
    reply = apply_set(0x44, 1);
    CHECK(reply == id_custom_set_value);
    CHECK(snowfox_fn_preset_current() == SNOWFOX_FN_ENHANCED);

    // 4. Registered modifier with the matrix clear (e.g. a release still to be
    //    processed / one-shot): reject until the modifier state is clear.
    fresh_healthy();
    eeprom_driver_startup_complete();
    memcpy(before, bytes, sizeof(before));
    add_mods(MOD_BIT(KC_LSFT));
    CHECK(get_mods() != 0);
    reply = apply_set(0x43, 1);
    CHECK(reply == id_unhandled);
    CHECK(writes == 0 && !memcmp(before, bytes, sizeof(bytes)));
    clear_mods();
    reply = apply_set(0x43, 1);
    CHECK(reply == id_custom_set_value);

    // 5. A real pending tap-hold decision (mod-tap on the Fn layer) blocks apply
    //    even though no matrix bit is set after the release is buffered.
    fresh_healthy();
    write_cell_direct(SNOWFOX_FN, 0, 0, MT(MOD_LSFT, KC_A));
    eeprom_driver_startup_complete();
    memcpy(before, bytes, sizeof(before));
    layer_on(SNOWFOX_FN);
    now = 100;
    keyrecord_t tap_press = {.event = MAKE_KEYEVENT(0, 0, true)};
    action_tapping_process(tap_press);
    CHECK(action_tapping_is_pending());
    // Release within the tapping term: the release is buffered, matrix clears,
    // but the tap decision is still unsettled.
    matrix[0] &= ~((matrix_row_t)1 << 0);
    now = 120;
    keyrecord_t tap_release = {.event = MAKE_KEYEVENT(0, 0, false)};
    action_tapping_process(tap_release);
    CHECK(action_tapping_is_pending());
    reply = apply_set(0x43, 1);
    printf("pending-tap reply=%02x writes=%d pending=%d\n", reply, writes, action_tapping_is_pending());
    CHECK(reply == id_unhandled);
    CHECK(writes == 0 && !memcmp(before, bytes, sizeof(bytes)));
    // Let the tapping term expire and drain the buffer; then retry succeeds.
    now = 1000;
    action_tapping_process((keyrecord_t){.event = MAKE_TICK_EVENT});
    CHECK(!action_tapping_is_pending());
    layer_off(SNOWFOX_FN);
    reply = apply_set(0x43, 1);
    CHECK(reply == id_custom_set_value);

    // 6. Idle apply (no held keys, no mods, no pending tap) touches only Fn for
    //    both presets; GET/SAVE/zero-cancel remain inert.
    fresh_healthy();
    eeprom_driver_startup_complete();
    memcpy(before, bytes, sizeof(before));
    writes = attempts = 0;
    reply = apply_set(0x44, 1);
    CHECK(reply == id_custom_set_value);
    CHECK(region_diffs(0, FN) == 0 && region_diffs(MACROS, EEPROM_SIZE) == 0);
    memcpy(before, bytes, sizeof(before));
    writes = attempts = 0;
    reply = apply_set(0x43, 1);
    CHECK(reply == id_custom_set_value);
    CHECK(region_diffs(0, FN) == 0 && region_diffs(MACROS, EEPROM_SIZE) == 0);
    // zero-cancel and SAVE never write.
    memcpy(before, bytes, sizeof(before));
    writes = attempts = 0;
    CHECK(apply_set(0x43, 0) == id_custom_set_value);
    uint8_t save[32] = {id_custom_save, 0, 0x43, 0};
    raw_hid_receive(save, sizeof(save));
    CHECK(save[0] == id_custom_save);
    CHECK(writes == 0 && !memcmp(before, bytes, sizeof(bytes)));

    // 6b. VIA bulk transfers longer than the packet are refused without writes.
    fresh_healthy();
    memcpy(before, bytes, sizeof(before));
    writes = attempts = 0;
    static const uint8_t bulk[] = {id_dynamic_keymap_get_buffer, id_dynamic_keymap_set_buffer,
                                   id_dynamic_keymap_macro_get_buffer, id_dynamic_keymap_macro_set_buffer};
    for (size_t i = 0; i < sizeof(bulk); ++i) {
        uint8_t msg[32] = {bulk[i], 0, 0, 29}; // 29 data bytes do not fit after the header
        raw_hid_receive(msg, sizeof(msg));
        CHECK(msg[0] == id_unhandled);
    }
    CHECK(writes == 0 && !memcmp(before, bytes, sizeof(bytes)));
    printf("oversized-bulk refused=4 writes=%u\n", writes);

    // 7. Negative control: calling the preset apply directly while a key is held
    //    (the original, unguarded VIA behavior) DOES change the release action.
    fresh_healthy();
    write_cell_direct(SNOWFOX_FN, 0, 0, KC_LSFT);
    eeprom_driver_startup_complete();
    layer_on(SNOWFOX_FN);
    matrix[0] |= (matrix_row_t)1 << 0;
    press = store_or_get_action(true, pos);
    CHECK(snowfox_fn_preset_apply(SNOWFOX_FN_CLASSIC));
    release = store_or_get_action(false, pos);
    printf("unguarded-apply press=%04x release=%04x\n", press.code, release.code);
    CHECK(press.code == KC_LSFT);
    CHECK(release.code != KC_LSFT);  // the hazard the S08 guard prevents
    matrix[0] &= ~((matrix_row_t)1 << 0);
    layer_off(SNOWFOX_FN);

    puts("S08 fn-preset apply guard checks passed.");
    return 0;
}
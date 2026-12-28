# SPDX-License-Identifier: GPL-2.0-or-later
"""Self-contained build of the Snowfox Fn-preset apply-guard production harness.

Compiles the REAL board VIA command path (via_board.c, fn_presets.c), the QMK
action resolver (action_layer.c), the real tapping state machine
(action_tapping.c), modifier/report state (action_util.c, report.c), the dynamic
keymap + VIA dispatcher + EEPROM/NVM stack, and the board IAP driver with a fake
IAP perimeter. No device I/O, no .build dependency: board.h / quantum.h /
info_config.h / the LAYOUT macro are generated from keyboard.json here.

build_harness(outdir, root, guard=True) returns the harness binary path. With
guard=False the explicit-apply input guard is removed from a private copy of
via_board.c, reproducing the original (pre-S08) behavior as a negative control.
"""
from pathlib import Path
import json
import subprocess as sp
import sys

FIXTURE = Path(__file__).resolve().parent


def snippet(path, start, end):
    s = Path(path).read_text()
    return s[s.index(start):s.index(end, s.index(start))]


def layout_macro(kb):
    """Generate LAYOUT_60_ansi from keyboard.json physical positions."""
    entries = kb["layouts"]["LAYOUT_60_ansi"]["layout"]
    rows = len(kb["matrix_pins"]["rows"])
    cols = len(kb["matrix_pins"]["cols"])
    grid = [[None] * cols for _ in range(rows)]
    for index, item in enumerate(entries):
        r, c = item["matrix"]
        grid[r][c] = f"k{index}"
    params = ", ".join(f"k{i}" for i in range(len(entries)))
    body = []
    for r in range(rows):
        cells = ", ".join(grid[r][c] if grid[r][c] else "KC_NO" for c in range(cols))
        body.append("    { " + cells + " }")
    return "#define LAYOUT_60_ansi(" + params + ") { \\\n" + ", \\\n".join(body) + " \\\n}\n"


def info_config(kb):
    rows = len(kb["matrix_pins"]["rows"])
    cols = len(kb["matrix_pins"]["cols"])
    led_count = len(kb.get("rgb_matrix", {}).get("layout", []))
    anims = kb.get("rgb_matrix", {}).get("animations", {})
    ver = kb.get("usb", {}).get("device_version", "0.0.0")
    major, minor, patch = (int(x) for x in ver.split("."))
    device_ver = (major << 8) | (minor << 4) | patch
    lines = [
        "#pragma once",
        f"#define MATRIX_ROWS {rows}",
        f"#define MATRIX_COLS {cols}",
        f"#define RGB_MATRIX_LED_COUNT {led_count}",
        f"#define DEVICE_VER 0x{device_ver:04x}",
        f"#define VENDOR_ID 0x{int(kb['usb']['vid'], 16):04X}",
        f"#define PRODUCT_ID 0x{int(kb['usb']['pid'], 16):04X}",
        '#define MANUFACTURER "' + kb.get("manufacturer", "") + '"',
        '#define PRODUCT "' + kb.get("keyboard_name", "") + '"',
        "#define DIODE_DIRECTION ROW2COL",
        "#define RGB_MATRIX_SLEEP",
        "#define RGB_MATRIX_DEFAULT_MODE RGB_MATRIX_SOLID_COLOR",
    ]
    for name in anims:
        lines.append("#define ENABLE_RGB_MATRIX_" + name.upper())
    return "\n".join(lines) + "\n"


def build_harness(outdir, root, guard=True):
    outdir = Path(outdir)
    outdir.mkdir(parents=True, exist_ok=True)
    root = Path(root)
    b = root / "keyboards/kemove/snowfox/v1_5"
    kb = json.loads((b / "keyboard.json").read_text())

    def put(name, text):
        (outdir / name).write_text(text)

    put("_wait.h", "#include <stdint.h>\nvoid wait_ms(uint32_t ms);\n")
    put("hal.h", '''#pragma once
#include <stdint.h>
#define CPU_CLOCK 48000000u
static inline uint32_t __get_PRIMASK(void){return 0;}
static inline void __disable_irq(void){}
static inline void __set_PRIMASK(uint32_t s){}
void fake_iap(uintptr_t *args, uint32_t *result);
''')
    put("info_config.h", info_config(kb))
    # Host stub for lib8tion: via.c includes <lib/lib8tion/lib8tion.h> under
    # RGB_MATRIX_ENABLE; the real header pulls AVR-only trig8 asm that does not
    # compile on the host. Only scale8 is needed by the VIA command path.
    (outdir / "lib" / "lib8tion").mkdir(parents=True, exist_ok=True)
    put("lib/lib8tion/lib8tion.h", '''#pragma once
#include <stdint.h>
static inline uint8_t scale8(uint8_t a, uint8_t b) { return ((uint16_t)a * (b + 1u)) >> 8; }
''')
    put("version.h", '''#pragma once
#define QMK_VERSION "NA"
#define QMK_BUILDDATE "2026-01-01-00:00:00"
#define QMK_VERSION_BCD 0x00000000
#define QMK_GIT_HASH "NA"
#define CHIBIOS_VERSION "NA"
#define CHIBIOS_CONTRIB_VERSION "NA"
#define QMK_USERSPACE_VERSION "NA"
''')

    s = (b / "eeprom.c").read_text()
    assert s.count('    SNOWFOX_IAP_ENTRY(arguments, result);') == 1
    s += '\nvoid test_simulate_restart(void) { eeprom_fault = startup_complete = false; }\n'
    put("eeprom_native.c", s.replace('uint32_t arguments[5]', 'uintptr_t arguments[5]')
        .replace('    SNOWFOX_IAP_ENTRY(arguments, result);', '    fake_iap(arguments, result);'))

    put("board.h", '''#pragma once
#include <string.h>
#include "keycodes.h"
#include "action_layer.h"
#include "progmem.h"
#include "quantum_keycodes.h"
#include "eeconfig.h"
#include "keycode_config.h"
#include "rgb_matrix.h"
#include "connection.h"
#include "host.h"
#include "util.h"
#include "matrix.h"
#include "action_util.h"
#include "action_tapping.h"
#define XXX KC_NO
''' + layout_macro(kb) + '\n')
    put("quantum.h", '''#pragma once
#include "board.h"
#include "action.h"
#include "action_layer.h"
#include "action_util.h"
#include "keymap_common.h"
uint16_t get_event_keycode(keyevent_t event, bool update_layer_cache);
#include "keymap_introspection.h"
void matrix_scan_user(void);
void set_single_default_layer(uint8_t l);
void set_single_persistent_default_layer(uint8_t l);
void tap_code16(uint16_t code);
void reset_keyboard(void);
void soft_reset_keyboard(void);
''')
    put("startup.c", '''#include "quantum.h"
#include "via.h"
#include "debug.h"
#include "matrix.h"
#include "eeprom_driver.h"
#include "bootmagic.h"
#include "sync_timer.h"
#include "led.h"
void keyboard_post_init_quantum(void);
void bluetooth_init(void);
void keyboard_post_init_kb(void);
''' + snippet(root / 'quantum/keyboard.c', 'void quantum_init(void) {', 'static inline void generate_tick_event'))
    st = (outdir / 'startup.c').read_text()
    st = st[:st.index('\n}', st.index('void keyboard_init(void) {')) + 3]
    put('startup.c', st)
    put('board_actions.c', '''#include "quantum.h"
#include "snowfox.h"
#include "watchdog.h"
#include "battery.h"
#include "radio.h"
void keyboard_post_init_user(void);
bool process_record_user(uint16_t code, keyrecord_t *record);
void snowfox_rgb_idle_load(void);
// Lighting cues are outside this harness.
void snowfox_lighting_hold_begin(uint8_t row, uint8_t col, snowfox_hold_t kind) { (void)row; (void)col; (void)kind; }
void snowfox_lighting_hold_end(void) {}
void snowfox_lighting_show_status(void) {}
void snowfox_lighting_cue_match(bool match) { (void)match; }
bool snowfox_lighting_cue_matches(void) { return false; }
// The hardware watchdog is outside this harness.
void snowfox_watchdog_start(void) {}
void snowfox_watchdog_feed(void) {}
''' + snippet(b / 'v1_5.c', 'static void hold_cue_begin(', 'void mcu_reset(void)'))
    put('aux_persistence.c', '''#include "quantum.h"
#include "debug.h"
rgb_config_t rgb_matrix_config;
#ifdef RGB_MATRIX_KEYREACTIVE_ENABLED
last_hit_t g_last_hit_tracker;
static last_hit_t last_hit_buffer;
#endif
''' + snippet(root / 'quantum/rgb_matrix/rgb_matrix.c', 'EECONFIG_DEBOUNCE_HELPER(rgb_matrix,', 'void eeconfig_debug_rgb_matrix') +
'''uint8_t rgb_matrix_get_mode(void){return rgb_matrix_config.mode;}
void fake_rgb_init(void);
''' + snippet(root / 'quantum/rgb_matrix/rgb_matrix.c', 'void rgb_matrix_init(void) {', 'void rgb_matrix_set_suspend_state').replace('rgb_matrix_driver.init();', 'fake_rgb_init();').replace('    eeconfig_debug_rgb_matrix(); // display current eeprom values', ''))
    put('quantum_reset.c', '''#include "quantum.h"
''' + snippet(root / 'quantum/process_keycode/process_quantum.c', 'bool process_quantum(uint16_t', '\n    return true;') + '\n    return true;\n}\n')
    put('idle_storage.c', '''#include "quantum.h"
#include "snowfox.h"
#include "sled1734x.h"
''' + snippet(b / 'indicators.c', 'static const uint32_t rgb_idle_ms', 'static bool battery_backlight_idle'))
    put('connection_storage.c', '''#include "connection.h"
#include "eeconfig.h"
#define CONNECTION_HOST_INVALID 0xFF
#define CONNECTION_HOST_DEFAULT CONNECTION_HOST_AUTO
''' + snippet(root / 'quantum/connection/connection.c', 'static connection_config_t config', '__attribute__((weak)) void connection_host_changed_user'))
    put('keycode_lookup.c', '''#include "quantum.h"
#include "dynamic_keymap.h"
''' + snippet(root / 'quantum/quantum.c', 'uint16_t get_record_keycode', 'bool pre_process_record_quantum'))
    # Real tap-detection and debug helpers from action.c (action.c itself is not
    # compiled; the tapping state machine needs is_tap_record/is_tap_action).
    put('action_helpers.c', '''#include "quantum.h"
#include "action.h"
#include "action_layer.h"
#include "debug.h"
''' + snippet(root / 'quantum/action.c', 'bool is_tap_record', 'uint16_t get_tap_keycode')
        + snippet(root / 'quantum/action.c', 'void debug_event', 'void debug_action'))
    put('reset_impl.c', '#include "quantum.h"\n#include "eeprom_fault.h"\nvoid shutdown_quantum(bool);\nvoid bootloader_jump(void);\nvoid mcu_reset(void);\n' +
        snippet(root / 'quantum/quantum.c', 'void reset_keyboard(void) {', 'uint16_t get_record_keycode'))

    # VIA board source: optionally strip the S08 input guard (negative control).
    via_board_src = b / 'via_board.c'
    if not guard:
        text = via_board_src.read_text()
        guard_block = '''            if (!fn_preset_input_clear()) {
                // Held key or unsettled tap/release: reject before the first
                // write so no release action can change. The host may retry the
                // same explicit SET once input is clear. Nothing is cleared and
                // no apply is queued.
                data[0] = id_unhandled;
                return;
            }
'''
        assert guard_block in text, "guard block not found for negative control"
        put('via_board_noguard.c', text.replace(guard_block, ''))
        via_board_src = outdir / 'via_board_noguard.c'

    defs = ('EEPROM_DRIVER_FAULT_RECOVERY VIA_ENABLE EEPROM_DRIVER EEPROM_CUSTOM DYNAMIC_KEYMAP_ENABLE '
            'RGB_MATRIX_ENABLE RGB_MATRIX_CUSTOM BLUETOOTH_ENABLE NKRO_ENABLE CONNECTION_ENABLE NO_PRINT '
            'NO_DEBUG BOOTMAGIC_ENABLE RAW_ENABLE __arm__ FASTLED_SCALE8_FIXED=1 FASTLED_BLEND_FIXED=1').split()
    incs = [str(outdir), str(root), str(root / 'quantum'), str(root / 'quantum/nvm'),
            str(root / 'quantum/nvm/eeprom'), str(root / 'quantum/logging'), str(root / 'quantum/rgb_matrix'),
            str(root / 'quantum/connection'), str(root / 'quantum/bootmagic'), str(root / 'quantum/sequencer'),
            str(root / 'quantum/keymap_extras'), str(root / 'quantum/rgb_matrix/animations'),
            str(root / 'quantum/send_string'), str(root / 'quantum/process_keycode'), str(root / 'drivers/eeprom'),
            str(root / 'platforms'), str(root / 'tmk_core/protocol'), str(root / 'lib/lib8tion'), str(b)]
    flags = ['-std=gnu11', '-O0', '-g', '-ffunction-sections', '-fdata-sections',
             '-Wno-int-to-void-pointer-cast'] + [f'-I{x}' for x in incs] + [f'-D{x}' for x in defs] + \
            ['-DKEYMAP_C="via-userspace/keyboards/kemove/snowfox/v1_5/keymaps/via/keymap.c"',
             '-DQMK_KEYBOARD_H="board.h"', '-include', str(outdir / '_wait.h'),
             '-include', str(b / 'config.h'), '-include', str(outdir / 'info_config.h')]
    srcs = [root / 'quantum/bitwise.c', root / 'platforms/timer.c', root / 'quantum/bootmagic/bootmagic.c',
            root / 'quantum/action_layer.c', root / 'quantum/action_tapping.c', root / 'quantum/action_util.c',
            root / 'tmk_core/protocol/report.c', root / 'quantum/keymap_common.c', root / 'quantum/keycode_config.c',
            root / 'quantum/keymap_introspection.c', outdir / 'keycode_lookup.c', outdir / 'action_helpers.c',
            outdir / 'connection_storage.c',
            outdir / 'quantum_reset.c', outdir / 'idle_storage.c', outdir / 'eeprom_native.c', outdir / 'startup.c',
            outdir / 'board_actions.c', outdir / 'aux_persistence.c', root / 'drivers/eeprom/eeprom_driver.c',
            root / 'quantum/via.c', root / 'quantum/eeconfig.c', root / 'quantum/dynamic_keymap.c',
            root / 'quantum/nvm/eeprom/nvm_via.c', root / 'quantum/nvm/eeprom/nvm_eeconfig.c',
            root / 'quantum/nvm/eeprom/nvm_dynamic_keymap.c', via_board_src, b / 'profiles.c', b / 'fn_presets.c',
            outdir / 'reset_impl.c', FIXTURE / 'harness.c']
    objs = []
    errors = 0
    for src in srcs:
        obj = outdir / (Path(src).stem + '.o')
        cmd = ['clang', *flags, '-c', str(src), '-o', str(obj)]
        proc = sp.run(cmd, stdout=sp.PIPE, stderr=sp.STDOUT, text=True)
        if proc.returncode != 0:
            print(proc.stdout, file=sys.stderr)
            print("FAILED:", src, file=sys.stderr)
            errors += 1
        objs.append(str(obj))
    if errors:
        raise RuntimeError(f"{errors} source(s) failed to compile")
    binary = outdir / ('harness' if guard else 'harness-noguard')
    sp.run(['clang', '-Wl,-dead_strip', *objs, '-o', str(binary)], check=True)
    return binary


if __name__ == "__main__":
    root = Path.cwd()
    out = Path(sys.argv[1]) if len(sys.argv) > 1 else FIXTURE / "_build"
    guard = "--no-guard" not in sys.argv
    print(build_harness(out, root, guard=guard))
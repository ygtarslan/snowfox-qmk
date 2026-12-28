// SPDX-License-Identifier: GPL-2.0-or-later
/* Deterministic native replay harness for the Snowfox 61M v1.5 Bluetooth and
 * USB handoffs (roadmap Phase 06, reference v0.9.8, revision 09f1bf8b).
 *
 * Real production code compiled into this translation unit:
 *   - keyboards/kemove/snowfox/v1_5/radio.c    (slot handshake, reports,
 *     reconnect sync, UART queue, host LEDs, pairing, manual disconnect)
 *   - keyboards/kemove/snowfox/v1_5/profiles.c (USB/slot profile selection
 *     with VIA_ENABLE host-profile EEPROM mapping; RGB lighting excluded)
 *   - keyboards/kemove/snowfox/v1_5/matrix.c   (physical row/col scanner)
 *   - tmk_core/protocol/report.c               (6KRO/NKRO buffers, release fix)
 *
 * Stubbed at the perimeter (not real driver code): UART SD1 RX/TX queues and
 * baud phase, 1 ms clock/timers with 32-bit and 16-bit wrap, transport
 * selection (connection_get_host* mirrors quantum/connection/connection.c),
 * host driver switch (host_task mirrors tmk_core/protocol/host.c ordering),
 * report sinks for USB and for the radio module, host LED pages, EEPROM
 * backing words, GPIO matrix pins, USB suspend/wake register and lighting
 * indicators (not compiled). The radio module is a scripted responder; its
 * wire slot changes only when a scripted +EVENT:0004/0008 line is delivered.
 *
 * Traces marked RECORDED replay timings/sequences documented in SNOWFOX.md.
 * Traces marked SYNTHETIC are invented deterministic stimulus sequences.
 * The former Phase 06 KNOWN FAILURE (late stale +KEYBOARD after a handoff) is a
 * passing Phase 08 regression now; see tools/snowfox/README.md and
 * results/08-connectivity-fix.md. A scenario flagged expected_pass=false is a
 * known failure excluded from the pass gate (none remain after Phase 08).
 *
 * Each scenario runs in a freshly forked child so all production statics start
 * at their power-on values. Use `test_handoff_replay --run <name>` to inspect
 * a single trace directly.
 */

#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
extern pid_t fork(void);
extern void _exit(int status);

// Feature set of the VIA board build minus RGB lighting: VIA host profiles and
// the board EEPROM settings gate are compiled; NKRO report paths are compiled.
#define VIA_ENABLE 1
#define NKRO_ENABLE 1
#define BLUETOOTH_ENABLE 1
#define EEPROM_DRIVER_FAULT_RECOVERY 1

#include "quantum.h"
#include "bluetooth.h"
#include "snowfox.h"
#include "radio.h"

// ---------------------------------------------------------------------------
// Harness state (prefixed h_ to stay clear of production file-scope statics)
// ---------------------------------------------------------------------------

#define H_UART_CAPACITY 48 // rules.mk SERIAL_BUFFERS_SIZE=48
#define H_RX_CAPACITY 4096
#define H_TX_LOG_CAPACITY 2048
#define H_SCHED_CAPACITY 128
#define H_USB_EVENT_CAPACITY 512
#define H_TEXT_CAPACITY 96
#define H_PIN_COUNT 128

typedef struct {
    uint32_t    time;
    uint8_t     length;
    uint8_t     bytes[40];
} h_tx_frame_t;

typedef struct {
    uint32_t due;
    uint16_t length;
    int      wire_after; // -1 unchanged, 0 disconnect, 1..3 connected slot
    char     text[160];
} h_sched_entry_t;

typedef struct {
    uint32_t time;
    bool     nkro;
    uint8_t  mods;
    uint8_t  keys6[6];
    uint8_t  nkro_bits[30];
    uint8_t  key_count;
} h_usb_kb_event_t;

static const char *h_scenario_name;

static uint32_t h_clock_ms;
static uint32_t h_next_boot_clock;
static uint32_t h_boot_base;
static connection_host_t h_raw_host;
static bool     h_usb_data_connected;
static bool     h_usb_power_present;
static uint32_t h_usb_led_page;
static usb_hid_protocol_t h_usb_protocol;

static uint32_t h_eeprom_kb;
static uint32_t h_eeprom_user;
static bool     h_eeprom_user_write_fail;
static layer_state_t h_eeprom_default_layer;
static uint32_t h_eeconfig_kb_writes;
static uint32_t h_eeconfig_user_writes;
static uint32_t h_eeconfig_default_writes;
static uint32_t h_wake_calls;
static uint32_t h_wake_times[16];
static uint32_t h_dropped_reports;
static uint32_t h_unexpected_bt_nkro;

// Host driver simulation.
static connection_host_t h_active_host;
static uint32_t h_host_switches;
static uint32_t h_host_switch_times[64];
static uint8_t  h_host_switch_from[64];
static uint8_t  h_host_switch_to[64];

// Per-destination host state: 0 = USB host, 1..3 = Bluetooth slots.
static char     h_host_text[4][H_TEXT_CAPACITY];
static size_t   h_host_text_len[4];
static bool     h_host_down[4][256];
static uint8_t  h_host_last_mods[4];
static uint8_t  h_host_last_keys[4][6];
static uint8_t  h_host_last_key_count[4];
static uint32_t h_host_kb_frames[4];
static uint16_t h_host_last_consumer[4];
static uint32_t h_host_consumer_frames[4];
static uint8_t  h_host_last_system[4];
static uint32_t h_host_system_frames[4];
static uint32_t h_host_last_kb_time[4];

static int      h_wire_slot; // scripted radio module's connected slot, 0 none
static uint32_t h_unaddressed_hid_frames;
static uint32_t h_bt_hid_frames[3];

// USB sink.
static h_usb_kb_event_t h_usb_kb_events[H_USB_EVENT_CAPACITY];
static size_t   h_usb_kb_event_count;
static uint16_t h_usb_last_consumer;
static uint32_t h_usb_consumer_events;
static uint8_t  h_usb_last_system;
static uint32_t h_usb_system_events;

// UART perimeter.
static uint8_t  h_uart_tx_used;
static uint32_t h_uart_drain_per_tick = H_UART_CAPACITY;
static uint32_t h_uart_speed;
static uint32_t h_sd_start_calls;
static uint32_t h_sd_stop_calls;
static h_tx_frame_t h_tx_log[H_TX_LOG_CAPACITY];
static size_t   h_tx_count;
static uint8_t  h_rx_ring[H_RX_CAPACITY];
static size_t   h_rx_head;
static size_t   h_rx_tail;
static h_sched_entry_t h_sched[H_SCHED_CAPACITY];
static size_t   h_sched_count;

// Report buffer state (real report.c buffers are pointed at these).
static report_keyboard_t h_kb_report;
static report_nkro_t     h_nkro_report;
report_keyboard_t *keyboard_report = &h_kb_report;
report_nkro_t     *nkro_report = &h_nkro_report;
keymap_config_t    keymap_config;
static uint8_t h_mods;

// GPIO matrix perimeter.
static uint32_t h_pin_mode[H_PIN_COUNT];
static bool     h_pin_high[H_PIN_COUNT];
static bool     h_pressed[MATRIX_ROWS][MATRIX_COLS];
static uint32_t h_wait_cpuclock_calls;
static uint32_t h_wait_cpuclock_96;
static uint32_t h_wait_cpuclock_120;
static bool     h_bad_wait_cpuclock;
static bool     h_storage_fault;
static bool     h_drop_report_delivery;

bool eeprom_driver_faulted(void) { return h_storage_fault; }

// Layers.
layer_state_t default_layer_state;

// ---------------------------------------------------------------------------
// Real production sources under test
// ---------------------------------------------------------------------------

// The real cable detection, used by the board model scenarios. The others set
// the connection directly.
static fake_lpc_usb_t h_lpc_usb;
uint16_t               snowfox_eeprom_writes;
#define usb_connected_state board_usb_connected_state
#include "../../keyboards/kemove/snowfox/v1_5/usb_link.c"
#undef usb_connected_state
#include "../../keyboards/kemove/snowfox/v1_5/radio.c"
#include "../../keyboards/kemove/snowfox/v1_5/profiles.c"
#include "../../keyboards/kemove/snowfox/v1_5/matrix.c"
#include "../../tmk_core/protocol/report.c"

// ---------------------------------------------------------------------------
// Check macros
// ---------------------------------------------------------------------------

#define CHECK(cond)                                                                                  \
    do {                                                                                             \
        if (!(cond)) {                                                                               \
            printf("  CHECK FAIL [%s] %s:%d: %s\n", h_scenario_name, __FILE__, __LINE__, #cond);     \
            fflush(stdout);                                                                          \
            return 1;                                                                                \
        }                                                                                            \
    } while (0)

#define CHECK_EQ(actual, expected)                                                                   \
    do {                                                                                             \
        long long _actual = (long long)(actual);                                                     \
        long long _expected = (long long)(expected);                                                 \
        if (_actual != _expected) {                                                                  \
            printf("  CHECK FAIL [%s] %s:%d: %s == %s (got %lld expected %lld)\n",                   \
                   h_scenario_name, __FILE__, __LINE__, #actual, #expected, _actual, _expected);     \
            fflush(stdout);                                                                          \
            return 1;                                                                                \
        }                                                                                            \
    } while (0)

#define CHECK_STR(actual, expected)                                                                  \
    do {                                                                                             \
        const char *_a = (actual);                                                                   \
        const char *_e = (expected);                                                                 \
        if (strcmp(_a, _e) != 0) {                                                                   \
            printf("  CHECK FAIL [%s] %s:%d: %s == \"%s\" (got \"%s\")\n",                            \
                   h_scenario_name, __FILE__, __LINE__, #actual, _e, _a);                            \
            fflush(stdout);                                                                          \
            return 1;                                                                                \
        }                                                                                            \
    } while (0)

// ---------------------------------------------------------------------------
// Timer perimeter
// ---------------------------------------------------------------------------

uint32_t timer_read32(void) { return h_clock_ms; }
uint16_t timer_read(void) { return (uint16_t)h_clock_ms; }
uint32_t timer_elapsed32(uint32_t timestamp) { return h_clock_ms - timestamp; }
uint16_t timer_elapsed(uint16_t timestamp) { return (uint16_t)(timer_read() - timestamp); }
static void h_drain_uart(void);
// A blocking wait inside one key event: time passes and the UART drains, but no
// task runs, exactly as while QMK replays a macro.
void wait_ms(uint32_t ms) {
    while (ms--) {
        h_drain_uart();
        ++h_clock_ms;
    }
}

// ---------------------------------------------------------------------------
// EEPROM and layer perimeter
// ---------------------------------------------------------------------------

uint32_t eeconfig_read_kb(void) { return h_eeprom_kb; }
void eeconfig_update_kb(uint32_t value) {
    h_eeprom_kb = value;
    ++h_eeconfig_kb_writes;
}
uint32_t eeconfig_read_user(void) { return h_eeprom_user; }
void eeconfig_update_user(uint32_t value) {
    ++h_eeconfig_user_writes;
    if (!h_eeprom_user_write_fail) {
        h_eeprom_user = value;
    }
}
layer_state_t eeconfig_read_default_layer(void) { return h_eeprom_default_layer; }
void eeconfig_update_default_layer(layer_state_t state) {
    h_eeprom_default_layer = state;
    ++h_eeconfig_default_writes;
}

layer_state_t default_layer_state_set_user(layer_state_t state) { return state; }
void set_single_default_layer(uint8_t layer) {
    layer_state_t state = (layer_state_t)(1u << layer);
    state = default_layer_state_set_user(state);
    default_layer_state = state;
}
void set_single_persistent_default_layer(uint8_t layer) {
    eeconfig_update_default_layer((layer_state_t)(1u << layer));
    set_single_default_layer(layer);
}
uint8_t get_highest_layer(layer_state_t state) {
    for (int layer = 15; layer >= 0; --layer) {
        if (state & ((layer_state_t)1u << layer)) {
            return (uint8_t)layer;
        }
    }
    return 0;
}
void matrix_scan_user(void) {}

// ---------------------------------------------------------------------------
// USB and connection perimeter
// ---------------------------------------------------------------------------

USBDriver USB_DRIVER;

static bool h_board_cable; // model the cable as recorded on the board
bool usb_connected_state(void) { return h_board_cable ? board_usb_connected_state() : h_usb_data_connected; }
bool snowfox_usb_power_present(void) { return h_usb_power_present; }
usb_hid_protocol_t usb_device_state_get_protocol(void) { return h_usb_protocol; }

connection_host_t connection_get_host_raw(void) { return h_raw_host; }
connection_host_t connection_get_host(void) {
    if (h_raw_host == CONNECTION_HOST_AUTO) {
        if (h_usb_data_connected) {
            return CONNECTION_HOST_USB;
        }
        if (bluetooth_is_connected()) {
            return CONNECTION_HOST_BLUETOOTH;
        }
        return CONNECTION_HOST_NONE;
    }
    return h_raw_host;
}

void usbWakeupHost(USBDriver *driver) {
    // Recorded: with the cable out, a resume signal leaves the driver active.
    if (h_board_cable) {
        USB_DRIVER.state = USB_ACTIVE;
    }
    (void)driver;
    if (h_wake_calls < 16) {
        h_wake_times[h_wake_calls] = h_clock_ms;
    }
    ++h_wake_calls;
}

// ---------------------------------------------------------------------------
// Host driver/report sink perimeter (mirrors tmk_core/protocol/host.c order)
// ---------------------------------------------------------------------------

static char h_key_char(uint8_t usage, uint8_t mods) {
    if (mods & (MOD_LCTL | MOD_LALT | MOD_LGUI)) {
        return 0;
    }
    bool shift = (mods & (MOD_LSFT | MOD_RSFT)) != 0;
    if (usage >= 0x04 && usage <= 0x1D) { // A..Z
        char c = (char)('a' + (usage - 0x04));
        return shift ? (char)(c - 'a' + 'A') : c;
    }
    return 0;
}

static void h_reset_host_state(int host) {
    memset(h_host_down[host], 0, sizeof(h_host_down[host]));
    h_host_last_mods[host] = 0;
    memset(h_host_last_keys[host], 0, sizeof(h_host_last_keys[host]));
    h_host_last_key_count[host] = 0;
}

static void h_deliver_keyboard(int host, uint8_t mods, const uint8_t *keys, int count) {
    bool now[256] = {0};
    for (int i = 0; i < count; ++i) {
        if (keys[i]) {
            now[keys[i]] = true;
        }
    }
    for (int usage = 0; usage < 256; ++usage) {
        if (now[usage] && !h_host_down[host][usage]) {
            char c = h_key_char((uint8_t)usage, mods);
            if (c && h_host_text_len[host] + 1 < H_TEXT_CAPACITY) {
                h_host_text[host][h_host_text_len[host]++] = c;
                h_host_text[host][h_host_text_len[host]] = '\0';
            }
        }
    }
    memcpy(h_host_down[host], now, sizeof(now));
    h_host_last_mods[host] = mods;
    h_host_last_key_count[host] = (uint8_t)count;
    memset(h_host_last_keys[host], 0, sizeof(h_host_last_keys[host]));
    for (int i = 0; i < count && i < 6; ++i) {
        h_host_last_keys[host][i] = keys[i];
    }
    ++h_host_kb_frames[host];
    h_host_last_kb_time[host] = h_clock_ms;
}

static void h_usb_record_keyboard(const report_keyboard_t *report) {
    h_usb_kb_event_t *ev = NULL;
    if (h_usb_kb_event_count < H_USB_EVENT_CAPACITY) {
        ev = &h_usb_kb_events[h_usb_kb_event_count];
    }
    if (ev) {
        memset(ev, 0, sizeof(*ev));
        ev->time = h_clock_ms;
        ev->nkro = false;
        ev->mods = report->mods;
        memcpy(ev->keys6, report->keys, 6);
        ev->key_count = 0;
        for (int i = 0; i < 6; ++i) {
            if (report->keys[i]) {
                ++ev->key_count;
            }
        }
    }
    ++h_usb_kb_event_count;
    h_deliver_keyboard(0, report->mods, report->keys, 6);
}

static void h_usb_record_nkro(const report_nkro_t *report) {
    h_usb_kb_event_t *ev = NULL;
    if (h_usb_kb_event_count < H_USB_EVENT_CAPACITY) {
        ev = &h_usb_kb_events[h_usb_kb_event_count];
    }
    uint8_t keys[30];
    int count = 0;
    if (ev) {
        memset(ev, 0, sizeof(*ev));
        ev->time = h_clock_ms;
        ev->nkro = true;
        ev->mods = report->mods;
        memcpy(ev->nkro_bits, report->bits, sizeof(ev->nkro_bits));
        ev->key_count = 0;
    }
    for (int byte = 0; byte < 30; ++byte) {
        for (int bit = 0; bit < 8; ++bit) {
            if (report->bits[byte] & (1u << bit)) {
                if (count < (int)sizeof(keys)) {
                    keys[count++] = (uint8_t)(byte * 8 + bit);
                }
                if (ev) {
                    ++ev->key_count;
                }
            }
        }
    }
    ++h_usb_kb_event_count;
    h_deliver_keyboard(0, report->mods, keys, count);
}

static void h_route_consumer(uint16_t usage);
static void h_route_system(uint16_t usage);

void host_keyboard_send(report_keyboard_t *report) {
    if (h_active_host == CONNECTION_HOST_BLUETOOTH) {
        bluetooth_send_keyboard(report);
    } else if (h_active_host == CONNECTION_HOST_USB) {
        h_usb_record_keyboard(report);
    } else {
        ++h_dropped_reports;
    }
}

void host_nkro_send(report_nkro_t *report) {
    if (h_active_host == CONNECTION_HOST_BLUETOOTH) {
        // The board radio driver never sends NKRO; host_can_send_nkro() must
        // be false on Bluetooth so this path must not be reached.
        ++h_unexpected_bt_nkro;
    } else if (h_active_host == CONNECTION_HOST_USB) {
        h_usb_record_nkro(report);
    } else {
        ++h_dropped_reports;
    }
}

void host_system_send(uint16_t usage) { h_route_system((uint8_t)(usage & 0xFF)); }
void host_consumer_send(uint16_t usage) { h_route_consumer(usage); }

static void h_route_consumer(uint16_t usage) {
    if (h_active_host == CONNECTION_HOST_BLUETOOTH) {
        bluetooth_send_consumer(usage);
    } else if (h_active_host == CONNECTION_HOST_USB) {
        h_usb_last_consumer = usage;
        ++h_usb_consumer_events;
    } else {
        ++h_dropped_reports;
    }
}

static void h_route_system(uint16_t usage) {
    if (h_active_host == CONNECTION_HOST_BLUETOOTH) {
        bluetooth_send_system(usage);
    } else if (h_active_host == CONNECTION_HOST_USB) {
        h_usb_last_system = (uint8_t)(usage & 0xFF);
        ++h_usb_system_events;
    } else {
        ++h_dropped_reports;
    }
}

uint8_t host_keyboard_leds(void) {
    if (h_active_host == CONNECTION_HOST_BLUETOOTH) {
        return bluetooth_keyboard_leds();
    }
    if (h_active_host == CONNECTION_HOST_USB) {
        return (uint8_t)h_usb_led_page;
    }
    return 0;
}

bool host_can_send_nkro(void) {
    if (h_active_host == CONNECTION_HOST_BLUETOOTH) {
        return false; // weak bluetooth_can_send_nkro() default for this radio
    }
    if (h_active_host == CONNECTION_HOST_NONE) {
        return false;
    }
    return h_usb_protocol == USB_PROTOCOL_REPORT;
}

void host_disconnect_active_driver_user(connection_host_t host) { (void)host; }
void host_connect_active_driver_user(connection_host_t host) { (void)host; }
void host_connect_active_driver_kb(connection_host_t host) { (void)host; }

static void h_clear_keyboard_via_old_driver(void) {
    h_mods = 0;
    clear_keys_from_report(); // real report.c
    // Mirrors action.c clear_keyboard_but_mods_and_keys().
    h_route_system(0);
    h_route_consumer(0);
    keyboard_report->mods = 0;
#ifdef NKRO_ENABLE
    nkro_report->mods = 0;
#endif
    if (host_can_send_nkro() && keymap_config.nkro) {
        host_nkro_send(nkro_report);
    } else {
        host_keyboard_send(keyboard_report);
    }
}

void host_task(void) {
    connection_host_t next = connection_get_host();
    if (next == h_active_host) {
        return;
    }
    connection_host_t current = h_active_host;
    host_disconnect_active_driver_user(current);
    host_disconnect_active_driver_kb(current);
    if (current != CONNECTION_HOST_NONE) {
        h_clear_keyboard_via_old_driver();
    }
    host_connect_active_driver_user(next);
    host_connect_active_driver_kb(next);
    if (h_host_switches < 64) {
        h_host_switch_times[h_host_switches] = h_clock_ms;
        h_host_switch_from[h_host_switches] = (uint8_t)current;
        h_host_switch_to[h_host_switches] = (uint8_t)next;
    }
    ++h_host_switches;
    h_active_host = next;
}

// ---------------------------------------------------------------------------
// UART perimeter: SD1 output queue, commands/frames and scripted RX
// ---------------------------------------------------------------------------

SerialDriver SD1;

size_t oqGetEmptyI(const output_queue_t *queue) {
    (void)queue;
    return (size_t)(H_UART_CAPACITY - h_uart_tx_used);
}

static void h_parse_tx_frame(const uint8_t *bytes, size_t length) {
    if (length >= 8 && memcmp(bytes, "AT+HID=", 7) == 0) {
        int kind = (int)bytes[7] - 1;
        if (kind >= 0 && kind < 3) {
            ++h_bt_hid_frames[kind];
        }
        int dest = (h_wire_slot >= 1 && h_wire_slot <= 3) ? h_wire_slot : 0;
        if (dest == 0) {
            ++h_unaddressed_hid_frames;
            return;
        }
        if (kind == 0 && length == 15) {
            uint8_t mods = bytes[8];
            uint8_t keys[6];
            memcpy(keys, bytes + 9, 6);
            h_deliver_keyboard(dest, mods, keys, 6);
        } else if (kind == 1 && length == 14) {
            uint16_t usage = (uint16_t)(bytes[8] | ((uint16_t)bytes[9] << 8));
            h_host_last_consumer[dest] = usage;
            ++h_host_consumer_frames[dest];
        } else if (kind == 2 && length == 9) {
            h_host_last_system[dest] = bytes[8];
            ++h_host_system_frames[dest];
        }
    }
}

void sdWriteI(SerialDriver *driver, const uint8_t *data, size_t length) {
    (void)driver;
    if (length > H_UART_CAPACITY || h_uart_tx_used + length > H_UART_CAPACITY) {
        printf("  HARNESS ERROR [%s]: UART overfill\n", h_scenario_name);
        exit(3);
    }
    h_uart_tx_used = (uint8_t)(h_uart_tx_used + length);
    if (h_tx_count >= H_TX_LOG_CAPACITY) {
        printf("  HARNESS ERROR [%s]: TX log full\n", h_scenario_name);
        exit(3);
    }
    if (length > sizeof(h_tx_log[0].bytes)) {
        printf("  HARNESS ERROR [%s]: TX frame too large (%zu)\n", h_scenario_name, length);
        exit(3);
    }
    h_tx_frame_t *frame = &h_tx_log[h_tx_count++];
    memset(frame, 0, sizeof(*frame));
    frame->time = h_clock_ms;
    frame->length = (uint8_t)length;
    memcpy(frame->bytes, data, length);
    if (!h_drop_report_delivery) {
        h_parse_tx_frame(data, length);
    }
}

msg_t sdGetTimeout(SerialDriver *driver, sysinterval_t timeout) {
    (void)driver;
    (void)timeout;
    if (h_rx_head == h_rx_tail) {
        return -1;
    }
    uint8_t value = h_rx_ring[h_rx_head];
    h_rx_head = (h_rx_head + 1) % H_RX_CAPACITY;
    return (msg_t)value;
}

void sdStart(SerialDriver *driver, const SerialConfig *config) {
    (void)driver;
    h_uart_speed = config->speed;
    ++h_sd_start_calls;
}

void sdStop(SerialDriver *driver) {
    (void)driver;
    ++h_sd_stop_calls;
}

void chSysLock(void) {}
void chSysUnlock(void) {}

static void h_rx_push_char(uint8_t byte) {
    size_t next = (h_rx_tail + 1) % H_RX_CAPACITY;
    if (next == h_rx_head) {
        printf("  HARNESS ERROR [%s]: RX ring full\n", h_scenario_name);
        exit(3);
    }
    h_rx_ring[h_rx_tail] = byte;
    h_rx_tail = next;
}

static void h_feed_rx(const char *text) {
    while (*text) {
        h_rx_push_char((uint8_t)*text++);
    }
}

static void h_schedule_raw_at(uint32_t due, const char *text, int wire_after) {
    if (h_sched_count >= H_SCHED_CAPACITY) {
        printf("  HARNESS ERROR [%s]: schedule full\n", h_scenario_name);
        exit(3);
    }
    h_sched_entry_t *entry = &h_sched[h_sched_count++];
    memset(entry, 0, sizeof(*entry));
    entry->due = due;
    entry->length = (uint16_t)strlen(text);
    entry->wire_after = wire_after;
    memcpy(entry->text, text, entry->length);
}

static void h_schedule_line_at(uint32_t due, const char *line, int wire_after) {
    char buffer[160];
    int n = snprintf(buffer, sizeof(buffer), "%s\r\n", line);
    if (n < 0 || n >= (int)sizeof(buffer)) {
        printf("  HARNESS ERROR [%s]: line too long\n", h_scenario_name);
        exit(3);
    }
    h_schedule_raw_at(due, buffer, wire_after);
}

static void h_schedule_line(uint32_t delay_ms, const char *line, int wire_after) {
    h_schedule_line_at(h_clock_ms + delay_ms, line, wire_after);
}

static void h_deliver_due_rx(void) {
    for (size_t i = 0; i < h_sched_count;) {
        if ((int32_t)(h_clock_ms - h_sched[i].due) >= 0) {
            h_sched_entry_t entry = h_sched[i];
            // Remove entry, preserving order of the rest.
            for (size_t j = i + 1; j < h_sched_count; ++j) {
                h_sched[j - 1] = h_sched[j];
            }
            --h_sched_count;
            h_feed_rx(entry.text);
            if (entry.wire_after >= 0) {
                int next = entry.wire_after;
                if (h_wire_slot > 0 && h_wire_slot != next) {
                    h_reset_host_state(h_wire_slot);
                }
                if (next > 0 && next != h_wire_slot) {
                    h_reset_host_state(next);
                }
                h_wire_slot = next;
            }
            // Keep scanning from the same index for other due entries.
        } else {
            ++i;
        }
    }
}

// ---------------------------------------------------------------------------
// GPIO / matrix perimeter
// ---------------------------------------------------------------------------

static const pin_t h_row_pins[MATRIX_ROWS] = MATRIX_ROW_PINS;
static const pin_t h_col_pins[MATRIX_COLS] = MATRIX_COL_PINS;

void palSetLineMode(ioline_t line, uint32_t mode) {
    if (line < H_PIN_COUNT) {
        h_pin_mode[line] = mode;
    }
}
void palSetLine(ioline_t line) {
    if (line < H_PIN_COUNT) {
        h_pin_high[line] = true;
    }
}
void palClearLine(ioline_t line) {
    if (line < H_PIN_COUNT) {
        h_pin_high[line] = false;
    }
}
uint32_t palReadLine(ioline_t line) {
    for (int row = 0; row < MATRIX_ROWS; ++row) {
        if (h_row_pins[row] == line) {
            for (int col = 0; col < MATRIX_COLS; ++col) {
                if (!h_pin_high[h_col_pins[col]] && h_pressed[row][col]) {
                    return 0;
                }
            }
            return 1;
        }
    }
    return 1;
}
void wait_cpuclock(uint32_t cycles) {
    ++h_wait_cpuclock_calls;
    if (cycles == 96) {
        ++h_wait_cpuclock_96;
    } else if (cycles == 120) {
        ++h_wait_cpuclock_120;
    } else {
        h_bad_wait_cpuclock = true;
    }
}

// ---------------------------------------------------------------------------
// Device loop, report helpers and TX log queries
// ---------------------------------------------------------------------------

static void h_drain_uart(void) {
    if (h_uart_drain_per_tick >= H_UART_CAPACITY) {
        h_uart_tx_used = 0;
    } else if (h_uart_tx_used > h_uart_drain_per_tick) {
        h_uart_tx_used = (uint8_t)(h_uart_tx_used - h_uart_drain_per_tick);
    } else {
        h_uart_tx_used = 0;
    }
}

static void h_cable_tick(void);
static void h_step(void) {
    h_cable_tick();
    h_drain_uart();
    ++h_clock_ms;
    h_deliver_due_rx();
    matrix_scan_kb(); // real profiles.c scan-time host/profile sync
    host_task();      // mirrors quantum_task(); idempotent
    bluetooth_task(); // real radio.c task (RX, reports, sync, service_link)
}

static void h_advance(uint32_t ms) {
    for (uint32_t i = 0; i < ms; ++i) {
        h_step();
    }
}

static void h_sync_scan_before_key(void) {
    // profiles.c runs matrix_scan_kb() before QMK resolves keys in the scan.
    matrix_scan_kb();
    host_task();
}

static void h_send_keyboard_now(void) {
    keyboard_report->mods = h_mods;
#ifdef NKRO_ENABLE
    nkro_report->mods = h_mods;
#endif
    if (host_can_send_nkro() && keymap_config.nkro) {
        host_nkro_send(nkro_report);
    } else {
        host_keyboard_send(keyboard_report);
    }
}

static void h_key_press(uint8_t keycode) {
    h_sync_scan_before_key();
    add_key_to_report(keycode);
    h_send_keyboard_now();
}

static void h_key_release(uint8_t keycode) {
    h_sync_scan_before_key();
    del_key_from_report(keycode);
    h_send_keyboard_now();
}

static void h_tap_key(uint8_t keycode) {
    h_key_press(keycode);
    h_step();
    h_key_release(keycode);
    h_step();
}

static bool h_frame_starts(const h_tx_frame_t *frame, const char *prefix) {
    size_t length = strlen(prefix);
    return frame->length >= length && memcmp(frame->bytes, prefix, length) == 0;
}

static bool h_frame_equals_cmd(const h_tx_frame_t *frame, const char *cmd) {
    size_t length = strlen(cmd);
    return frame->length == length && memcmp(frame->bytes, cmd, length) == 0;
}

static uint32_t h_count_cmd(const char *cmd) {
    uint32_t count = 0;
    for (size_t i = 0; i < h_tx_count; ++i) {
        if (h_frame_equals_cmd(&h_tx_log[i], cmd)) {
            ++count;
        }
    }
    return count;
}

static size_t h_collect_cmd_times(const char *cmd, uint32_t *times, size_t max) {
    size_t count = 0;
    for (size_t i = 0; i < h_tx_count && count < max; ++i) {
        if (h_frame_equals_cmd(&h_tx_log[i], cmd)) {
            times[count++] = h_tx_log[i].time;
        }
    }
    return count;
}

static uint32_t h_count_prefix(const char *prefix) {
    uint32_t count = 0;
    for (size_t i = 0; i < h_tx_count; ++i) {
        if (h_frame_starts(&h_tx_log[i], prefix)) {
            ++count;
        }
    }
    return count;
}

static bool h_wait_cmd(const char *cmd, size_t *cursor, uint32_t max_ms, uint32_t *when) {
    uint32_t started = h_clock_ms;
    for (;;) {
        while (*cursor < h_tx_count) {
            const h_tx_frame_t *frame = &h_tx_log[*cursor];
            if (h_frame_equals_cmd(frame, cmd)) {
                if (when) {
                    *when = frame->time;
                }
                ++*cursor;
                return true;
            }
            ++*cursor;
        }
        if (h_clock_ms - started > max_ms) {
            return false;
        }
        h_step();
    }
}

static bool h_wait_keyboard_cmd(uint8_t slot, size_t *cursor, uint32_t max_ms, uint32_t *when) {
    uint32_t started = h_clock_ms;
    for (;;) {
        while (*cursor < h_tx_count) {
            const h_tx_frame_t *frame = &h_tx_log[*cursor];
            if (h_frame_starts(frame, "AT+KEYBOARD=") && frame->length == 15 && frame->bytes[12] == (uint8_t)('0' + slot)) {
                if (when) {
                    *when = frame->time;
                }
                ++*cursor;
                return true;
            }
            ++*cursor;
        }
        if (h_clock_ms - started > max_ms) {
            return false;
        }
        h_step();
    }
}

static uint32_t h_count_slot_cmds(void) { return h_count_prefix("AT+KEYBOARD="); }
static uint32_t h_count_discover(void) { return h_count_cmd("AT+DISCOVER\r\n"); }
static uint32_t h_count_disconnect(void) { return h_count_cmd("AT+DISCONN\r\n"); }
static uint32_t h_count_connect_cmds(void) { return h_count_cmd("AT+CONN\r\n"); }

static void h_dump_tx(const char *label) {
    printf("  TX log (%s) at t=%u:\n", label, h_clock_ms);
    for (size_t i = 0; i < h_tx_count; ++i) {
        const h_tx_frame_t *f = &h_tx_log[i];
        printf("    [%zu] t=%u len=%u ", i, f->time, f->length);
        if (f->length >= 8 && memcmp(f->bytes, "AT+HID=", 7) == 0) {
            printf("AT+HID=%u", (unsigned)f->bytes[7]);
            for (size_t j = 8; j < f->length; ++j) {
                printf(" %02X", f->bytes[j]);
            }
        } else {
            printf("\"%.*s\"", (int)f->length, f->bytes);
        }
        printf("\n");
    }
}

// Finish the three reconnect state resends (100/200/450 ms) after the initial
// resync burst. Returns 0 on timeout.
static int h_finish_reconnect_sync(uint32_t max_ms) {
    uint32_t started = h_clock_ms;
    while (reconnect_sync_step <= 3) {
        if (h_clock_ms - started > max_ms) {
            return 0;
        }
        h_step();
    }
    return 1;
}

// ---------------------------------------------------------------------------
// Scenario boot helpers
// ---------------------------------------------------------------------------

static void h_reset_harness(void) {
    h_clock_ms = 0;
    h_storage_fault = false;
    h_drop_report_delivery = false;
    last_radio_report_slot = 0;
    radio_may_hold_input = false;
    h_next_boot_clock = 0;
    h_raw_host = CONNECTION_HOST_AUTO;
    h_usb_data_connected = false;
    h_usb_power_present = false;
    h_usb_led_page = 0;
    h_usb_protocol = USB_PROTOCOL_REPORT;
    memset(&USB_DRIVER, 0, sizeof(USB_DRIVER));
    h_eeprom_kb = SNOWFOX_RADIO_SETTINGS;
    h_eeprom_user = SNOWFOX_VIA_SETTINGS;
    h_eeprom_user_write_fail = false;
    h_eeprom_default_layer = (layer_state_t)(1u << SNOWFOX_WINDOWS);
    h_eeconfig_kb_writes = 0;
    h_eeconfig_user_writes = 0;
    h_eeconfig_default_writes = 0;
    h_wake_calls = 0;
    memset(h_wake_times, 0, sizeof(h_wake_times));
    h_dropped_reports = 0;
    h_unexpected_bt_nkro = 0;
    h_active_host = CONNECTION_HOST_NONE;
    h_host_switches = 0;
    memset(h_host_switch_times, 0, sizeof(h_host_switch_times));
    memset(h_host_switch_from, 0, sizeof(h_host_switch_from));
    memset(h_host_switch_to, 0, sizeof(h_host_switch_to));
    memset(h_host_text, 0, sizeof(h_host_text));
    memset(h_host_text_len, 0, sizeof(h_host_text_len));
    memset(h_host_down, 0, sizeof(h_host_down));
    memset(h_host_last_mods, 0, sizeof(h_host_last_mods));
    memset(h_host_last_keys, 0, sizeof(h_host_last_keys));
    memset(h_host_last_key_count, 0, sizeof(h_host_last_key_count));
    memset(h_host_kb_frames, 0, sizeof(h_host_kb_frames));
    memset(h_host_last_consumer, 0, sizeof(h_host_last_consumer));
    memset(h_host_consumer_frames, 0, sizeof(h_host_consumer_frames));
    memset(h_host_last_system, 0, sizeof(h_host_last_system));
    memset(h_host_system_frames, 0, sizeof(h_host_system_frames));
    memset(h_host_last_kb_time, 0, sizeof(h_host_last_kb_time));
    h_wire_slot = 0;
    h_unaddressed_hid_frames = 0;
    memset(h_bt_hid_frames, 0, sizeof(h_bt_hid_frames));
    memset(h_usb_kb_events, 0, sizeof(h_usb_kb_events));
    h_usb_kb_event_count = 0;
    h_usb_last_consumer = 0;
    h_usb_consumer_events = 0;
    h_usb_last_system = 0;
    h_usb_system_events = 0;
    h_uart_tx_used = 0;
    h_uart_drain_per_tick = H_UART_CAPACITY;
    h_uart_speed = 0;
    h_sd_start_calls = 0;
    h_sd_stop_calls = 0;
    memset(h_tx_log, 0, sizeof(h_tx_log));
    h_tx_count = 0;
    memset(h_rx_ring, 0, sizeof(h_rx_ring));
    h_rx_head = 0;
    h_rx_tail = 0;
    memset(h_sched, 0, sizeof(h_sched));
    h_sched_count = 0;
    memset(&h_kb_report, 0, sizeof(h_kb_report));
    memset(&h_nkro_report, 0, sizeof(h_nkro_report));
    memset(&keymap_config, 0, sizeof(keymap_config));
    h_mods = 0;
    memset(h_pin_mode, 0, sizeof(h_pin_mode));
    memset(h_pin_high, 0, sizeof(h_pin_high));
    memset(h_pressed, 0, sizeof(h_pressed));
    h_wait_cpuclock_calls = 0;
    h_wait_cpuclock_96 = 0;
    h_wait_cpuclock_120 = 0;
    h_bad_wait_cpuclock = false;
    default_layer_state = 0;
}

static void h_boot(uint8_t saved_slot, bool paused, uint8_t host_profiles, layer_state_t usb_default_layer) {
    uint32_t start_clock = h_next_boot_clock;
    h_reset_harness();
    h_clock_ms = start_clock;
    h_boot_base = start_clock;
    h_eeprom_kb = SNOWFOX_RADIO_SETTINGS | (uint32_t)(saved_slot & 3u) | (paused ? 4u : 0u) | SNOWFOX_GAUGE_READY | SNOWFOX_PROFILE_READY;
    h_eeprom_user = SNOWFOX_VIA_SETTINGS | (uint32_t)host_profiles;
    h_eeprom_default_layer = usb_default_layer ? usb_default_layer : (layer_state_t)(1u << SNOWFOX_WINDOWS);
    default_layer_state = h_eeprom_default_layer;
    snowfox_profiles_init();
    bluetooth_init();
}

// Boot a normal connected Bluetooth slot using the documented factory slot
// acknowledgement sequence (+EVENT:0008 at 13 ms, OK at 36 ms) and a scripted
// connected event 50 ms after AT+CONN. Finishes the reconnect state resends.
static int h_boot_connected(uint8_t slot, uint8_t host_profiles, layer_state_t usb_default_layer) {
    h_boot(slot, false, host_profiles, usb_default_layer);
    CHECK_EQ(h_uart_speed, 9600);
    size_t cursor = 0;
    uint32_t when = 0;
    CHECK(h_wait_cmd("AT+UART=115200\r\n", &cursor, 100, &when));
    CHECK_EQ(when, h_boot_base + 12);
    CHECK_EQ(h_uart_speed, 9600);
    CHECK(h_wait_keyboard_cmd(slot, &cursor, 2000, &when));
    CHECK_EQ(when, h_boot_base + 1857); // 57 ms UART change + 1800 ms RADIO_SETTLE_MS
    // RECORDED v0.8.6 factory slot-change sequence timing (+13 ms event, +36 ms OK).
    h_schedule_line_at(when + 13, "+EVENT:0008", -1);
    h_schedule_line_at(when + 36, "OK", -1);
    uint32_t connect_when = 0;
    CHECK(h_wait_cmd("AT+CONN\r\n", &cursor, 100, &connect_when));
    CHECK_EQ(connect_when, when + 36);
    h_schedule_line_at(connect_when + 50, "+EVENT:0004", slot);
    uint32_t guard = 0;
    while (!(bluetooth_is_connected() && snowfox_radio_connected_slot() == slot) && guard < 500) {
        h_step();
        ++guard;
    }
    CHECK(bluetooth_is_connected());
    CHECK_EQ(h_uart_speed, 115200);
    CHECK_EQ(h_sd_start_calls, 2);
    CHECK_EQ(h_sd_stop_calls, 1);
    CHECK_EQ(snowfox_radio_connected_slot(), slot);
    CHECK_EQ(link, LINK_CONNECTED);
    CHECK_EQ(action, RADIO_NO_ACTION);
    CHECK_EQ(addressing_slot, 0);
    CHECK_EQ(current_slot, slot);
    CHECK_EQ(selected_slot, slot);
    CHECK(h_finish_reconnect_sync(2000));
    CHECK_EQ(h_count_discover(), 0);
    CHECK_EQ(h_unaddressed_hid_frames, 0);
    return 0;
}


static int h_wait_connected(uint8_t slot, uint32_t max_ms) {
    uint32_t started = h_clock_ms;
    while (!(bluetooth_is_connected() && snowfox_radio_connected_slot() == slot)) {
        if (h_clock_ms - started > max_ms) {
            return 0;
        }
        h_step();
    }
    h_step(); // apply the profile in the next matrix_scan_kb()
    return bluetooth_is_connected() && snowfox_radio_connected_slot() == slot;
}

static int h_expect_hid(size_t index, uint8_t kind, const uint8_t *payload) {
    CHECK(index < h_tx_count);
    const h_tx_frame_t *f = &h_tx_log[index];
    size_t payload_len = kind == 1 ? 7 : kind == 2 ? 6 : kind == 3 ? 1 : 0;
    CHECK(payload_len != 0);
    CHECK_EQ(f->length, 8 + payload_len);
    CHECK_EQ(memcmp(f->bytes, "AT+HID=", 7), 0);
    CHECK_EQ(f->bytes[7], kind);
    for (size_t i = 0; i < payload_len; ++i) {
        CHECK_EQ(f->bytes[8 + i], payload[i]);
    }
    return 0;
}

static int h_expect_neutral_burst(size_t start) {
    static const uint8_t neutral_kb[7] = {0};
    static const uint8_t neutral_consumer[6] = {0};
    static const uint8_t neutral_system[1] = {0};
    CHECK(h_expect_hid(start + 0, 1, neutral_kb) == 0);
    CHECK(h_expect_hid(start + 1, 1, neutral_kb) == 0);
    CHECK(h_expect_hid(start + 2, 2, neutral_consumer) == 0);
    CHECK(h_expect_hid(start + 3, 2, neutral_consumer) == 0);
    CHECK(h_expect_hid(start + 4, 3, neutral_system) == 0);
    CHECK(h_expect_hid(start + 5, 3, neutral_system) == 0);
    return 0;
}

// Drive a normal factory slot change from the currently connected slot:
// neutral resync burst -> AT+DISCONN -> +EVENT:0008 -> AT+KEYBOARD=slot ->
// (+EVENT:0008, OK after ok_ms) -> AT+CONN -> +EVENT:0004 after connect_ms.
static int h_select_slot_factory(uint8_t slot, uint32_t ok_ms, uint32_t connect_ms) {
    snowfox_radio_slot_key(slot, true);
    h_advance(50);
    h_step();
    size_t cursor = h_tx_count;
    snowfox_radio_slot_key(slot, false);
    uint32_t t_disc = 0;
    CHECK(h_wait_cmd("AT+DISCONN\r\n", &cursor, 100, &t_disc));
    h_schedule_line_at(t_disc + 13, "+EVENT:0008", 0);
    uint32_t t_slot = 0;
    CHECK(h_wait_keyboard_cmd(slot, &cursor, 100, &t_slot));
    h_schedule_line_at(t_slot + 13, "+EVENT:0008", -1);
    h_schedule_line_at(t_slot + ok_ms, "OK", -1);
    uint32_t t_conn = 0;
    CHECK(h_wait_cmd("AT+CONN\r\n", &cursor, 700, &t_conn));
    h_schedule_line_at(t_conn + connect_ms, "+EVENT:0004", slot);
    CHECK(h_wait_connected(slot, 500) == 1);
    CHECK(h_finish_reconnect_sync(2000) == 1);
    h_step();
    return 0;
}

// Start a slot change from connected slot 1 and stop just after the firmware
// sends AT+KEYBOARD=slot; the caller scripts the slot reply.
static int h_begin_handoff(uint8_t slot, size_t *cursor_out, uint32_t *t_slot_out) {
    snowfox_radio_slot_key(slot, true);
    h_advance(50);
    h_step();
    size_t cursor = h_tx_count;
    snowfox_radio_slot_key(slot, false);
    uint32_t t_disc = 0;
    CHECK(h_wait_cmd("AT+DISCONN\r\n", &cursor, 100, &t_disc));
    h_schedule_line_at(t_disc + 13, "+EVENT:0008", 0);
    uint32_t t_slot = 0;
    CHECK(h_wait_keyboard_cmd(slot, &cursor, 100, &t_slot));
    *cursor_out = cursor;
    *t_slot_out = t_slot;
    return 0;
}

static void h_usb_attach(void) {
    h_reset_host_state(0);
    h_usb_data_connected = true;
}

static void h_usb_detach(void) {
    h_usb_data_connected = false;
}

// ---------------------------------------------------------------------------
// Scenarios
// ---------------------------------------------------------------------------

// RECORDED (SNOWFOX.md v0.8.6): +EVENT:0008 at +13 ms and OK at +36/37 ms after
// a slot command accept the handoff early instead of waiting the 650 ms settle.
// The two explicit switches replay the documented Fn+C (slot 3, 36 ms) and
// Fn+Z (slot 1, 37 ms) timing; connection time after AT+CONN is synthetic.
static int scenario_doc_v086_slot_handoff_timing(void) {
    // Profiles: USB Windows, slot 1 Mac, slot 2 Windows, slot 3 Mac.
    const uint8_t profiles = (2u << 0) | (1u << 2) | (2u << 4) | (1u << 6);
    CHECK(h_boot_connected(1, profiles, 1u << SNOWFOX_WINDOWS) == 0);
    CHECK_EQ(default_layer_state, (layer_state_t)(1u << SNOWFOX_MAC));
    h_tap_key(KC_A);
    h_step();
    CHECK_STR(h_host_text[1], "a");

    // Fn+C: slot 1 -> slot 3 with documented +13/+36 ms replies.
    snowfox_radio_slot_key(3, true);
    h_advance(100);
    h_step(); // flush the A release guard before marking the handoff window
    size_t marker = h_tx_count;
    size_t cursor = h_tx_count;
    snowfox_radio_slot_key(3, false);
    uint32_t t_disconn = 0;
    CHECK(h_wait_cmd("AT+DISCONN\r\n", &cursor, 100, &t_disconn));
    // Six neutral resync frames must precede the disconnect command on slot 1.
    CHECK_EQ(cursor - 1 - marker, 6);
    for (size_t i = marker; i + 1 < cursor; ++i) {
        const h_tx_frame_t *f = &h_tx_log[i];
        size_t off = 9; // first 8 bytes are "AT+HID=n"
        if (i == marker + 0 || i == marker + 1) {
            CHECK(f->length == 15 && memcmp(f->bytes, "AT+HID=", 7) == 0 && f->bytes[7] == 1);
            for (size_t j = 8; j < f->length; ++j) {
                CHECK_EQ(f->bytes[j], 0);
            }
        } else if (i == marker + 2 || i == marker + 3) {
            CHECK(f->length == 14 && memcmp(f->bytes, "AT+HID=", 7) == 0 && f->bytes[7] == 2);
            for (size_t j = 8; j < f->length; ++j) {
                CHECK_EQ(f->bytes[j], 0);
            }
        } else if (i == marker + 4 || i == marker + 5) {
            CHECK(f->length == 9 && memcmp(f->bytes, "AT+HID=", 7) == 0 && f->bytes[7] == 3);
            CHECK_EQ(f->bytes[8], 0);
        } else {
            CHECK(false);
        }
        (void)off;
    }
    h_schedule_line_at(t_disconn + 13, "+EVENT:0008", 0);
    uint32_t t_slot3 = 0;
    CHECK(h_wait_keyboard_cmd(3, &cursor, 100, &t_slot3));
    CHECK_EQ(t_slot3, t_disconn + 13);
    h_schedule_line_at(t_slot3 + 13, "+EVENT:0008", -1);
    h_schedule_line_at(t_slot3 + 36, "OK", -1);
    uint32_t t_conn3 = 0;
    CHECK(h_wait_cmd("AT+CONN\r\n", &cursor, 100, &t_conn3));
    CHECK_EQ(t_conn3, t_slot3 + 36); // early accept, far below 650 ms
    h_schedule_line_at(t_conn3 + 50, "+EVENT:0004", 3);
    uint32_t guard = 0;
    while (!(bluetooth_is_connected() && snowfox_radio_connected_slot() == 3) && guard < 500) {
        h_step();
        ++guard;
    }
    CHECK(bluetooth_is_connected());
    CHECK_EQ(snowfox_radio_connected_slot(), 3);
    CHECK_EQ(current_slot, 3);
    CHECK_EQ(selected_slot, 3);
    CHECK(h_finish_reconnect_sync(2000));
    h_step();
    CHECK_EQ(default_layer_state, (layer_state_t)(1u << SNOWFOX_MAC));
    CHECK_STR(h_host_text[3], ""); // slot 1's 'a' was not replayed
    h_tap_key(KC_B);
    h_step();
    CHECK_STR(h_host_text[3], "b");
    CHECK_STR(h_host_text[1], "a");

    // Fn+Z: slot 3 -> slot 1 with documented 37 ms OK timing.
    snowfox_radio_slot_key(1, true);
    h_advance(100);
    h_step();
    cursor = h_tx_count;
    snowfox_radio_slot_key(1, false);
    CHECK(h_wait_cmd("AT+DISCONN\r\n", &cursor, 100, &t_disconn));
    h_schedule_line_at(t_disconn + 13, "+EVENT:0008", 0);
    uint32_t t_slot1 = 0;
    CHECK(h_wait_keyboard_cmd(1, &cursor, 100, &t_slot1));
    h_schedule_line_at(t_slot1 + 13, "+EVENT:0008", -1);
    h_schedule_line_at(t_slot1 + 37, "OK", -1);
    uint32_t t_conn1 = 0;
    CHECK(h_wait_cmd("AT+CONN\r\n", &cursor, 100, &t_conn1));
    CHECK_EQ(t_conn1, t_slot1 + 37);
    h_schedule_line_at(t_conn1 + 50, "+EVENT:0004", 1);
    guard = 0;
    while (!(bluetooth_is_connected() && snowfox_radio_connected_slot() == 1) && guard < 500) {
        h_step();
        ++guard;
    }
    CHECK(bluetooth_is_connected());
    CHECK_EQ(snowfox_radio_connected_slot(), 1);
    CHECK(h_finish_reconnect_sync(2000));
    h_step();
    h_tap_key(KC_C);
    h_step();
    CHECK_STR(h_host_text[1], "ac");
    CHECK_STR(h_host_text[3], "b");
    CHECK_EQ(h_count_discover(), 0);
    CHECK_EQ(h_count_slot_cmds(), 3); // boot slot 1 + Fn+C slot 3 + Fn+Z slot 1
    return 0;
}


// SYNTHETIC: exact +KEYBOARD:n reply split across three RX reads settles the
// slot immediately; a tap during the unconfirmed transition is dropped by both
// the QMK host driver (NONE) and the radio guard (no replay on resync).
static int scenario_slot_reply_exact_keyboard_fragment(void) {
    const uint8_t profiles = (1u << 2) | (2u << 4);
    CHECK(h_boot_connected(1, profiles, 1u << SNOWFOX_WINDOWS) == 0);
    size_t cursor = 0;
    uint32_t t_slot = 0;
    CHECK(h_begin_handoff(2, &cursor, &t_slot) == 0);
    size_t hid_mark = h_tx_count;
    h_schedule_raw_at(t_slot + 5, "+KEYBO", -1);
    h_schedule_raw_at(t_slot + 6, "ARD:2", -1);
    h_schedule_raw_at(t_slot + 7, "\r\n", -1);
    h_advance(4); // t_slot + 4, unconfirmed transition
    CHECK_EQ(addressing_slot, 2);
    CHECK_EQ(bluetooth_is_connected(), false);
    CHECK_STR(snowfox_radio_status(), "Switching host");
    h_tap_key(KC_A); // QMK host driver is NONE: dropped; steps to t_slot + 6
    report_keyboard_t drop_report = {.mods = 0, .keys = {KC_A, 0, 0, 0, 0, 0}};
    bluetooth_send_keyboard(&drop_report); // radio guard: dropped, never queued
    CHECK_EQ(h_clock_ms, t_slot + 6);
    CHECK_EQ(addressing_slot, 2);
    CHECK_EQ(h_tx_count, hid_mark); // no HID frame during transition
    uint32_t t_conn = 0;
    CHECK(h_wait_cmd("AT+CONN\r\n", &cursor, 20, &t_conn));
    CHECK_EQ(t_conn, t_slot + 7); // complete line at +7 -> early accept
    h_schedule_line_at(t_conn + 40, "+EVENT:0004", 2);
    CHECK(h_wait_connected(2, 200) == 1);
    CHECK(h_finish_reconnect_sync(2000) == 1);
    h_step();
    CHECK_EQ(default_layer_state, (layer_state_t)(1u << SNOWFOX_WINDOWS));
    CHECK_STR(h_host_text[1], "");
    CHECK_STR(h_host_text[2], "");
    // The resync burst after reconnect was neutral only; A was not replayed.
    // Boot: 6 resync + 3 sync = 9; handoff release burst: 6; new link: 6 + 3 = 9.
    CHECK_EQ(h_count_prefix("AT+HID="), 24);
    h_tap_key(KC_B);
    h_step();
    CHECK_STR(h_host_text[2], "b");
    CHECK_STR(h_host_text[1], "");
    CHECK_EQ(h_count_slot_cmds(), 2);
    CHECK_EQ(h_count_discover(), 0);
    CHECK_EQ(h_unaddressed_hid_frames, 0);
    return 0;
}

// SYNTHETIC: bare OK acknowledges the slot but must wait the full 650 ms
// fallback; tap during fallback is dropped.
static int scenario_slot_reply_bare_ok_fallback(void) {
    CHECK(h_boot_connected(1, 0, 1u << SNOWFOX_WINDOWS) == 0);
    uint32_t conn_before = h_count_connect_cmds();
    size_t cursor = 0;
    uint32_t t_slot = 0;
    CHECK(h_begin_handoff(2, &cursor, &t_slot) == 0);
    h_schedule_line_at(t_slot + 10, "OK", -1);
    h_advance(300);
    CHECK_EQ(addressing_slot, 2);
    CHECK_EQ(slot_acknowledged, true);
    CHECK_EQ(slot_reply, SLOT_REPLY_OTHER);
    CHECK_EQ(bluetooth_is_connected(), false);
    h_tap_key(KC_A);
    h_advance(347); // tap consumed 2 ms; now t_slot + 649
    CHECK_EQ(h_clock_ms, t_slot + 649);
    CHECK_EQ(h_count_connect_cmds(), conn_before);
    uint32_t t_conn = 0;
    CHECK(h_wait_cmd("AT+CONN\r\n", &cursor, 5, &t_conn));
    CHECK_EQ(t_conn, t_slot + 650);
    h_schedule_line_at(t_conn + 30, "+EVENT:0004", 2);
    CHECK(h_wait_connected(2, 200) == 1);
    CHECK(h_finish_reconnect_sync(2000) == 1);
    h_step();
    CHECK_STR(h_host_text[2], "");
    h_tap_key(KC_C);
    h_step();
    CHECK_STR(h_host_text[2], "c");
    CHECK_STR(h_host_text[1], "");
    CHECK_EQ(h_count_slot_cmds(), 2);
    CHECK_EQ(h_count_discover(), 0);
    return 0;
}

// SYNTHETIC: OK before the +EVENT:0008 disconnect event is out of order and
// falls back to the 650 ms settle.
static int scenario_slot_reply_out_of_order_ok_then_event(void) {
    CHECK(h_boot_connected(1, 0, 1u << SNOWFOX_WINDOWS) == 0);
    uint32_t conn_before = h_count_connect_cmds();
    size_t cursor = 0;
    uint32_t t_slot = 0;
    CHECK(h_begin_handoff(2, &cursor, &t_slot) == 0);
    h_schedule_line_at(t_slot + 5, "OK", -1);
    h_schedule_line_at(t_slot + 15, "+EVENT:0008", -1);
    h_advance(30);
    CHECK_EQ(slot_acknowledged, true);
    CHECK_EQ(slot_reply, SLOT_REPLY_OTHER);
    CHECK_EQ(addressing_slot, 2);
    CHECK_EQ(h_count_connect_cmds(), conn_before);
    uint32_t t_conn = 0;
    CHECK(h_wait_cmd("AT+CONN\r\n", &cursor, 700, &t_conn));
    CHECK_EQ(t_conn, t_slot + 650);
    h_schedule_line_at(t_conn + 30, "+EVENT:0004", 2);
    CHECK(h_wait_connected(2, 200) == 1);
    CHECK(h_finish_reconnect_sync(2000) == 1);
    CHECK_EQ(h_count_slot_cmds(), 2);
    CHECK_EQ(h_count_discover(), 0);
    return 0;
}

// SYNTHETIC: duplicate OK on slot 2 and duplicate +EVENT:0008 on slot 3 both
// cancel the early sequence and use the 650 ms fallback without retrying.
static int scenario_slot_reply_duplicate_acks(void) {
    CHECK(h_boot_connected(1, 0, 1u << SNOWFOX_WINDOWS) == 0);
    size_t cursor = 0;
    uint32_t t_slot = 0;
    CHECK(h_begin_handoff(2, &cursor, &t_slot) == 0);
    h_schedule_line_at(t_slot + 5, "OK", -1);
    h_schedule_line_at(t_slot + 6, "OK", -1);
    uint32_t t_conn = 0;
    CHECK(h_wait_cmd("AT+CONN\r\n", &cursor, 700, &t_conn));
    CHECK_EQ(t_conn, t_slot + 650);
    h_schedule_line_at(t_conn + 30, "+EVENT:0004", 2);
    CHECK(h_wait_connected(2, 200) == 1);
    CHECK(h_finish_reconnect_sync(2000) == 1);
    h_step();

    CHECK(h_begin_handoff(3, &cursor, &t_slot) == 0);
    h_schedule_line_at(t_slot + 5, "+EVENT:0008", -1);
    h_schedule_line_at(t_slot + 12, "+EVENT:0008", -1);
    h_schedule_line_at(t_slot + 20, "OK", -1);
    t_conn = 0;
    CHECK(h_wait_cmd("AT+CONN\r\n", &cursor, 700, &t_conn));
    CHECK_EQ(t_conn, t_slot + 650);
    h_schedule_line_at(t_conn + 30, "+EVENT:0004", 3);
    CHECK(h_wait_connected(3, 200) == 1);
    CHECK(h_finish_reconnect_sync(2000) == 1);
    h_step();
    h_tap_key(KC_C);
    h_step();
    CHECK_STR(h_host_text[3], "c");
    CHECK_STR(h_host_text[2], "");
    CHECK_EQ(h_count_slot_cmds(), 3);
    CHECK_EQ(h_count_discover(), 0);
    return 0;
}

// SYNTHETIC: missing slot acknowledgement retries once at 650 ms, fails at
// 1300 ms with no pairing/connect, and recovers through a user retry whose
// AT+DISCONN OK clears handoff_failed before re-selecting the slot.
static int scenario_slot_reply_missing_ack_retry_and_recovery(void) {
    CHECK(h_boot_connected(1, 0, 1u << SNOWFOX_WINDOWS) == 0);
    uint32_t connects_before = h_count_connect_cmds();
    size_t cursor = 0;
    uint32_t t_slot = 0;
    CHECK(h_begin_handoff(2, &cursor, &t_slot) == 0);
    h_advance(649); // t_slot + 649
    CHECK_EQ(addressing_slot, 2);
    CHECK_EQ(slot_retried, false);
    CHECK_EQ(h_count_slot_cmds(), 2);
    uint32_t t_retry = 0;
    CHECK(h_wait_keyboard_cmd(2, &cursor, 5, &t_retry));
    CHECK_EQ(t_retry, t_slot + 650);
    CHECK_EQ(slot_retried, true);
    CHECK_EQ(h_count_slot_cmds(), 3);
    h_advance(649);
    CHECK_EQ(addressing_slot, 2);
    CHECK_EQ(handoff_failed, false);
    h_step(); // t_retry + 650 = t_slot + 1300
    CHECK_EQ(h_clock_ms, t_slot + 1300);
    CHECK_EQ(addressing_slot, 0);
    CHECK_EQ(handoff_failed, true);
    CHECK_EQ(action, RADIO_NO_ACTION);
    CHECK_STR(snowfox_radio_status(), "No radio confirmation");
    CHECK_EQ(snowfox_radio_light(false), RADIO_LIGHT_FAILED);
    CHECK_EQ(h_count_connect_cmds(), connects_before);
    CHECK_EQ(h_count_discover(), 0);
    size_t hid_mark = h_tx_count;
    h_tap_key(KC_C);
    h_step();
    CHECK_EQ(h_tx_count, hid_mark); // failed handoff drops input

    // User retry: handoff_failed forces an AT+DISCONN handshake first.
    size_t recover_cursor = h_tx_count;
    snowfox_radio_select(2, false);
    uint32_t t_disc = 0;
    CHECK(h_wait_cmd("AT+DISCONN\r\n", &recover_cursor, 100, &t_disc));
    CHECK_EQ(h_clock_ms, t_disc);
    h_schedule_line_at(t_disc + 20, "OK", -1);
    h_advance(649);
    CHECK_EQ(handoff_failed, true);
    CHECK_EQ(link, LINK_DISCONNECTING);
    uint32_t t_slot2 = 0;
    CHECK(h_wait_keyboard_cmd(2, &recover_cursor, 10, &t_slot2));
    CHECK_EQ(t_slot2, t_disc + 651); // settle tick + next service_action tick
    CHECK_EQ(handoff_failed, false);
    h_schedule_line_at(t_slot2 + 13, "+EVENT:0008", -1);
    h_schedule_line_at(t_slot2 + 36, "OK", -1);
    uint32_t t_conn = 0;
    CHECK(h_wait_cmd("AT+CONN\r\n", &recover_cursor, 100, &t_conn));
    CHECK_EQ(t_conn, t_slot2 + 36);
    h_schedule_line_at(t_conn + 50, "+EVENT:0004", 2);
    CHECK(h_wait_connected(2, 200) == 1);
    CHECK(h_finish_reconnect_sync(2000) == 1);
    h_step();
    h_tap_key(KC_D);
    h_step();
    CHECK_STR(h_host_text[2], "d");
    CHECK_STR(h_host_text[1], "");
    CHECK_EQ(h_count_disconnect(), 2); // initial handoff + recovery handshake
    CHECK_EQ(h_count_slot_cmds(), 4);  // boot + first + retry + recovery
    CHECK_EQ(h_count_connect_cmds(), 2); // boot + recovered handoff
    CHECK_EQ(h_count_discover(), 0);
    CHECK_EQ(h_unaddressed_hid_frames, 0);
    return 0;
}

// SYNTHETIC: a stale old-slot +KEYBOARD:1 while addressing slot 2 clears the
// acknowledgement, triggers exactly one retry, and never routes input to slot 1.
static int scenario_slot_reply_wrong_slot_stale_then_retry(void) {
    const uint8_t profiles = (1u << 2) | (2u << 4);
    CHECK(h_boot_connected(1, profiles, 1u << SNOWFOX_WINDOWS) == 0);
    size_t cursor = 0;
    uint32_t t_slot = 0;
    CHECK(h_begin_handoff(2, &cursor, &t_slot) == 0);
    h_schedule_line_at(t_slot + 10, "+KEYBOARD:1", -1);
    h_advance(100);
    CHECK_EQ(current_slot, 1);
    CHECK_EQ(slot_confirmed, false);
    CHECK_EQ(slot_acknowledged, false);
    CHECK_EQ(addressing_slot, 2);
    CHECK_STR(snowfox_radio_status(), "Switching host");
    h_tap_key(KC_A);
    h_step();
    CHECK_STR(h_host_text[1], "");
    CHECK_STR(h_host_text[2], "");
    uint32_t t_retry = 0;
    CHECK(h_wait_keyboard_cmd(2, &cursor, 600, &t_retry));
    CHECK_EQ(t_retry, t_slot + 650);
    h_schedule_raw_at(t_retry + 20, "+KEYBOARD:", -1);
    h_schedule_raw_at(t_retry + 21, "2\r\n", -1);
    uint32_t t_conn = 0;
    CHECK(h_wait_cmd("AT+CONN\r\n", &cursor, 100, &t_conn));
    CHECK_EQ(t_conn, t_retry + 21);
    h_schedule_line_at(t_conn + 40, "+EVENT:0004", 2);
    CHECK(h_wait_connected(2, 200) == 1);
    CHECK(h_finish_reconnect_sync(2000) == 1);
    h_step();
    CHECK_EQ(current_slot, 2);
    CHECK_EQ(selected_slot, 2);
    CHECK_EQ(default_layer_state, (layer_state_t)(1u << SNOWFOX_WINDOWS));
    CHECK_STR(h_host_text[1], "");
    h_tap_key(KC_B);
    h_step();
    CHECK_STR(h_host_text[2], "b");
    CHECK_STR(h_host_text[1], "");
    CHECK_EQ(h_count_slot_cmds(), 3); // boot slot 1 + slot 2 + retry
    CHECK_EQ(h_count_discover(), 0);
    CHECK_EQ(h_unaddressed_hid_frames, 0);
    return 0;
}

// SYNTHETIC: overlong RX lines truncate, reset slot_reply and fall back to the
// 650 ms settle; malformed slot/LED lines are ignored.
static int scenario_slot_reply_truncated_and_malformed(void) {
    CHECK(h_boot_connected(1, 0, 1u << SNOWFOX_WINDOWS) == 0);
    // Host LED page parsing while connected.
    h_feed_rx("+LEDPAGE:0002\r\n");
    h_step();
    CHECK_EQ(bluetooth_keyboard_leds(), 2);
    CHECK_EQ(host_keyboard_leds(), 2);
    h_feed_rx("+LEDPAGE:1FF\r\n+LEDPAGE:00000003\r\n+LEDPAGE:ZZ\r\n");
    h_advance(3);
    CHECK_EQ(bluetooth_keyboard_leds(), 2);
    h_feed_rx("+LEDPAGE:0003\r\n");
    h_step();
    CHECK_EQ(bluetooth_keyboard_leds(), 3);

    size_t cursor = 0;
    uint32_t t_slot = 0;
    CHECK(h_begin_handoff(2, &cursor, &t_slot) == 0);
    // Oversized line first: truncation resets slot_reply to OTHER even though
    // the ordered event+OK follows.
    char overlong[64];
    memset(overlong, '+', 40);
    overlong[40] = '\0';
    h_schedule_line_at(t_slot + 5, overlong, -1);
    h_schedule_line_at(t_slot + 10, "+EVENT:0008", -1);
    h_schedule_line_at(t_slot + 30, "OK", -1);
    uint32_t t_conn = 0;
    CHECK(h_wait_cmd("AT+CONN\r\n", &cursor, 700, &t_conn));
    CHECK_EQ(t_conn, t_slot + 650);
    h_schedule_line_at(t_conn + 30, "+EVENT:0004", 2);
    CHECK(h_wait_connected(2, 200) == 1);
    CHECK(h_finish_reconnect_sync(2000) == 1);
    h_step();
    CHECK_EQ(bluetooth_keyboard_leds(), 0); // cleared on link transition

    // Malformed lines during slot 3 handoff are harmless.
    CHECK(h_begin_handoff(3, &cursor, &t_slot) == 0);
    h_schedule_line_at(t_slot + 1, "+KEYBOARD:22", -1);
    h_schedule_line_at(t_slot + 2, "+KEYBOARD:4", -1);
    h_schedule_line_at(t_slot + 3, "+KEYBOARD:3x", -1);
    h_schedule_line_at(t_slot + 4, "+EVENT:ZZ", -1);
    h_schedule_line_at(t_slot + 20, "OK", -1);
    CHECK(h_wait_cmd("AT+CONN\r\n", &cursor, 700, &t_conn));
    CHECK_EQ(t_conn, t_slot + 650);
    h_schedule_line_at(t_conn + 30, "+EVENT:0004", 3);
    CHECK(h_wait_connected(3, 200) == 1);
    CHECK(h_finish_reconnect_sync(2000) == 1);
    h_step();
    CHECK_EQ(current_slot, 3);
    CHECK_EQ(selected_slot, 3);
    // 13 + 19 = 32 bytes fill RX_LIMIT_PER_SCAN; the valid line stays queued.
    h_feed_rx("+EVENT:0010\r\n+LEDPAGE:00000004\r\n+LEDPAGE:0004\r\n");
    h_step();
    CHECK_EQ(bluetooth_keyboard_leds(), 0);
    h_step();
    CHECK_EQ(bluetooth_keyboard_leds(), 4);
    CHECK_EQ(h_count_discover(), 0);
    CHECK_EQ(h_unaddressed_hid_frames, 0);
    return 0;
}


// SYNTHETIC: uart_send is all-or-nothing at the ChibiOS output-queue boundary.
// A 15-byte HID frame needs 15 free bytes, AT+CONN (9) needs 9, and a 15-byte
// slot command needs 15; blocked commands retry without emitting partial bytes.
static int scenario_uart_backpressure_all_or_nothing(void) {
    CHECK(h_boot_connected(1, 0, 1u << SNOWFOX_WINDOWS) == 0);
    h_step();

    // A: HID report with 14 bytes free (needs 15).
    size_t mark = h_tx_count;
    h_key_press(KC_A);
    h_uart_drain_per_tick = 0;
    h_uart_tx_used = H_UART_CAPACITY - 14;
    h_step();
    CHECK_EQ(h_tx_count, mark);
    CHECK_EQ(queue_size, 1);
    CHECK_EQ(h_uart_tx_used, H_UART_CAPACITY - 14);
    h_step();
    CHECK_EQ(h_tx_count, mark);
    h_uart_tx_used = 0;
    h_uart_drain_per_tick = H_UART_CAPACITY;
    h_step();
    CHECK_EQ(h_tx_count, mark + 1);
    static const uint8_t press_a[7] = {0, KC_A, 0, 0, 0, 0, 0};
    CHECK(h_expect_hid(mark, 1, press_a) == 0);
    CHECK_EQ(queue_size, 0);
    h_key_release(KC_A);
    h_step();
    h_advance(30); // release repeat guard
    static const uint8_t neutral_kb[7] = {0};
    CHECK(h_expect_hid(mark + 1, 1, neutral_kb) == 0);

    // B: AT+CONN blocked with 8 bytes free (needs 9).
    size_t cursor = 0;
    uint32_t t_slot = 0;
    CHECK(h_begin_handoff(2, &cursor, &t_slot) == 0);
    h_schedule_line_at(t_slot + 5, "+KEYBOARD:2", -1);
    h_advance(4); // t_slot + 4
    h_uart_drain_per_tick = 0;
    h_uart_tx_used = H_UART_CAPACITY - 8;
    size_t mark2 = h_tx_count;
    h_step(); // t_slot + 5: slot confirmed, AT+CONN send rejected (free 8 < 9)
    CHECK_EQ(current_slot, 2);
    CHECK_EQ(addressing_slot, 0);
    CHECK_EQ(action, RADIO_CONNECT);
    CHECK_EQ(link, LINK_IDLE);
    CHECK_EQ(h_tx_count, mark2);
    CHECK_EQ(h_uart_tx_used, H_UART_CAPACITY - 8);
    h_step(); // retried next tick, still rejected, no partial bytes
    CHECK_EQ(h_tx_count, mark2);
    CHECK_EQ(action, RADIO_CONNECT);
    h_uart_tx_used = H_UART_CAPACITY - 9; // exactly enough
    h_step();
    CHECK_EQ(h_tx_count, mark2 + 1);
    CHECK(h_frame_equals_cmd(&h_tx_log[mark2], "AT+CONN\r\n"));
    CHECK_EQ(h_uart_tx_used, H_UART_CAPACITY);
    CHECK_EQ(action, RADIO_NO_ACTION);
    CHECK_EQ(link, LINK_CONNECTING);
    uint32_t t_conn = h_clock_ms;
    h_uart_drain_per_tick = H_UART_CAPACITY;
    h_schedule_line_at(t_conn + 30, "+EVENT:0004", 2);
    CHECK(h_wait_connected(2, 200) == 1);
    CHECK(h_finish_reconnect_sync(2000) == 1);
    h_step();
    CHECK_STR(h_host_text[2], "");
    h_tap_key(KC_B);
    h_step();
    CHECK_STR(h_host_text[2], "b");

    // C: AT+KEYBOARD=3 blocked with 14 bytes free (needs 15).
    snowfox_radio_slot_key(3, true);
    h_advance(30);
    h_step();
    cursor = h_tx_count;
    snowfox_radio_slot_key(3, false);
    uint32_t t_disc = 0;
    CHECK(h_wait_cmd("AT+DISCONN\r\n", &cursor, 100, &t_disc));
    h_schedule_line_at(t_disc + 13, "+EVENT:0008", 0);
    h_advance(12); // t_disc + 12
    h_uart_drain_per_tick = 0;
    h_uart_tx_used = H_UART_CAPACITY - 14;
    size_t mark3 = h_tx_count;
    h_step(); // t_disc + 13: disconnect event, slot command rejected
    CHECK_EQ(link, LINK_IDLE);
    CHECK_EQ(addressing_slot, 0);
    CHECK_EQ(action, RADIO_CONNECT);
    CHECK_EQ(h_tx_count, mark3);
    CHECK_EQ(h_uart_tx_used, H_UART_CAPACITY - 14);
    h_step(); // retry rejected
    CHECK_EQ(h_tx_count, mark3);
    h_uart_tx_used = 0;
    h_uart_drain_per_tick = H_UART_CAPACITY;
    h_step(); // t_disc + 15: accepted once
    CHECK_EQ(h_tx_count, mark3 + 1);
    CHECK(h_frame_starts(&h_tx_log[mark3], "AT+KEYBOARD=3") && h_tx_log[mark3].length == 15);
    uint32_t t_slot3 = h_tx_log[mark3].time;
    CHECK_EQ(t_slot3, t_disc + 15);
    CHECK_EQ(addressing_slot, 3);
    h_schedule_line_at(t_slot3 + 13, "+EVENT:0008", -1);
    h_schedule_line_at(t_slot3 + 36, "OK", -1);
    uint32_t t_conn3 = 0;
    CHECK(h_wait_cmd("AT+CONN\r\n", &cursor, 100, &t_conn3));
    CHECK_EQ(t_conn3, t_slot3 + 36);
    h_schedule_line_at(t_conn3 + 30, "+EVENT:0004", 3);
    CHECK(h_wait_connected(3, 200) == 1);
    CHECK(h_finish_reconnect_sync(2000) == 1);
    h_step();
    h_tap_key(KC_C);
    h_step();
    CHECK_STR(h_host_text[3], "c");
    CHECK_STR(h_host_text[2], "b");
    CHECK_EQ(h_count_slot_cmds(), 3);
    CHECK_EQ(h_count_discover(), 0);
    CHECK_EQ(h_unaddressed_hid_frames, 0);
    return 0;
}

// SYNTHETIC: a 30-character macro burst with no task pass between reports.
// SYNTHETIC: a 30-character macro burst with no task pass between reports.
// QMK sends a whole macro inside one key event, so bluetooth_task() never runs
// between its reports. Every character must still reach the selected host.
static int scenario_macro_burst_reaches_host(void) {
    CHECK(h_boot_connected(1, 0, 1u << SNOWFOX_WINDOWS) == 0);
    h_advance(1000);
    const size_t mark = h_tx_count;
    const uint32_t started = h_clock_ms;
    static const char expected[] = "abcdefghijklmnopqrstuvwxyzabcd";
    for (const char *c = expected; *c; ++c) {
        add_key_to_report((uint8_t)(KC_A + (*c - 'a')));
        h_send_keyboard_now();
        del_key_from_report((uint8_t)(KC_A + (*c - 'a')));
        h_send_keyboard_now();
    }
    const uint32_t blocked = h_clock_ms - started;
    h_advance(200);
    CHECK_STR(h_host_text[1], expected);
    CHECK_EQ(h_unaddressed_hid_frames, 0);
    // Frames forced out during the burst are paced for the radio module.
    size_t paced = 0;
    for (size_t i = mark + 1; i < h_tx_count && h_tx_log[i].time <= started + blocked; ++i, ++paced) {
        CHECK(h_tx_log[i].time - h_tx_log[i - 1].time >= 4);
    }
    CHECK(paced >= 40);
    CHECK(blocked >= 4 * 40 && blocked <= 6 * 60);
    // The final state is neutral: nothing is left held on the host.
    static const uint8_t neutral[7] = {0};
    CHECK(h_expect_hid(h_tx_count - 1, 1, neutral) == 0);
    CHECK_EQ(queue_size, 0);
    CHECK_EQ(resync, false);
    return 0;
}

// SYNTHETIC: a macro with a delay (launcher shortcut, wait, then text). What
// comes before the delay must reach the host before the wait starts.
static int scenario_macro_delay_keeps_its_place(void) {
    CHECK(h_boot_connected(1, 0, 1u << SNOWFOX_WINDOWS) == 0);
    h_advance(1000);
    const size_t mark = h_tx_count;
    const uint32_t started = h_clock_ms;
    add_key_to_report(KC_A);
    h_send_keyboard_now();
    del_key_from_report(KC_A);
    h_send_keyboard_now();
    wait_ms(500);
    CHECK_EQ(h_tx_count, mark + 2);
    CHECK(h_tx_log[mark + 1].time <= started + 10);
    add_key_to_report(KC_B);
    h_send_keyboard_now();
    del_key_from_report(KC_B);
    h_send_keyboard_now();
    h_advance(100);
    CHECK_STR(h_host_text[1], "ab");
    return 0;
}

// SYNTHETIC: the same burst against a stalled UART.
// A stalled UART must not hang typing: the wait is bounded and the queue falls
// back to resynchronizing the neutral and latest state.
static int scenario_macro_burst_stalled_uart_is_bounded(void) {
    CHECK(h_boot_connected(1, 0, 1u << SNOWFOX_WINDOWS) == 0);
    h_advance(1000);
    h_uart_drain_per_tick = 0;
    h_uart_tx_used = H_UART_CAPACITY;
    const uint32_t started = h_clock_ms;
    for (int n = 0; n < 40; ++n) {
        add_key_to_report((uint8_t)(KC_A + n % 26));
        h_send_keyboard_now();
        del_key_from_report((uint8_t)(KC_A + n % 26));
        h_send_keyboard_now();
    }
    CHECK(h_clock_ms - started <= 12 * 11);
    h_uart_tx_used = 0;
    h_uart_drain_per_tick = H_UART_CAPACITY;
    h_advance(100);
    static const uint8_t neutral[7] = {0};
    CHECK(h_expect_hid(h_tx_count - 1, 1, neutral) == 0);
    CHECK_EQ(queue_size, 0);
    CHECK_EQ(resync, false);
    return 0;
}

// SYNTHETIC: the 8-entry report queue saturates on the 9th report: old queued
// frames are dropped, resync sends neutral then latest for every report kind,
// and no intermediate text is replayed after backpressure clears.
static int scenario_queue_saturation_resync_neutral_latest(void) {
    CHECK(h_boot_connected(1, 0, 1u << SNOWFOX_WINDOWS) == 0);
    h_step();
    size_t mark = h_tx_count;
    h_uart_drain_per_tick = 0;
    h_uart_tx_used = H_UART_CAPACITY; // TX blocked completely

    // Two non-keyboard latest states plus six monotonic keyboard reports fill 8.
    host_consumer_send(0x00CD);
    host_system_send(0x81);
    report_keyboard_t r = {0};
    for (int n = 0; n < 6; ++n) {
        r.keys[n] = (uint8_t)(KC_A + n);
        bluetooth_send_keyboard(&r);
        CHECK_EQ(queue_size, n + 3);
    }
    CHECK_EQ(queue_size, 8);
    CHECK_EQ(resync, false);
    // 9th report overflows: queue cleared, resync requested, latest updated.
    r.mods = MOD_LCTL;
    bluetooth_send_keyboard(&r);
    CHECK_EQ(queue_size, 0);
    CHECK_EQ(resync, true);
    CHECK_EQ(h_tx_count, mark); // nothing was sent while blocked

    h_uart_tx_used = 0;
    h_uart_drain_per_tick = H_UART_CAPACITY;
    h_step(); // resync builds neutral+latest for keyboard, consumer, system
    h_advance(5); // one frame per task tick
    CHECK_EQ(h_tx_count, mark + 6);
    static const uint8_t neutral_kb[7] = {0};
    const uint8_t latest_kb[7] = {MOD_LCTL, KC_A, KC_B, KC_C, KC_D, KC_E, KC_F};
    static const uint8_t neutral_consumer[6] = {0};
    const uint8_t latest_consumer[6] = {0xCD, 0x00, 0, 0, 0, 0};
    static const uint8_t neutral_system[1] = {0};
    const uint8_t latest_system[1] = {0x81};
    CHECK(h_expect_hid(mark + 0, 1, neutral_kb) == 0);
    CHECK(h_expect_hid(mark + 1, 1, latest_kb) == 0);
    CHECK(h_expect_hid(mark + 2, 2, neutral_consumer) == 0);
    CHECK(h_expect_hid(mark + 3, 2, latest_consumer) == 0);
    CHECK(h_expect_hid(mark + 4, 3, neutral_system) == 0);
    CHECK(h_expect_hid(mark + 5, 3, latest_system) == 0);
    // Consecutive ticks, one frame per task call.
    for (size_t i = mark + 1; i < mark + 6; ++i) {
        CHECK_EQ(h_tx_log[i].time, h_tx_log[i - 1].time + 1);
    }
    // The finished reconnect sync does not restart after overflow.
    h_advance(30);
    CHECK_EQ(h_tx_count, mark + 6);
    CHECK_EQ(queue_size, 0);
    CHECK_EQ(resync, false);
    CHECK_EQ(reconnect_sync_step, 4);
    CHECK_EQ(h_unaddressed_hid_frames, 0);
    CHECK_STR(h_host_text[1], ""); // ctrl+A..F does not type letters
    return 0;
}

// SYNTHETIC: keyboard (mods+6 keys), consumer (usage LE) and system (0x81)
// frames have exact payloads and lengths; zero reports repeat once 24 ms after
// submission; repeated state packets do not duplicate host text.
static int scenario_reports_keyboard_consumer_system_and_repeat(void) {
    CHECK(h_boot_connected(1, 0, 1u << SNOWFOX_WINDOWS) == 0);
    h_step();
    size_t mark = h_tx_count;

    // Shift + A press in one report, release both, release guard at +24 ms.
    h_sync_scan_before_key();
    h_mods = MOD_LSFT;
    add_key_to_report(KC_A);
    h_send_keyboard_now();
    h_step();
    uint32_t t_press = h_tx_log[mark].time;
    CHECK_EQ(h_clock_ms, t_press);
    h_sync_scan_before_key();
    del_key_from_report(KC_A);
    h_mods = 0;
    h_send_keyboard_now();
    uint32_t release_submit = h_clock_ms;
    CHECK_EQ(release_submit, t_press);
    h_step(); // release frame at release_submit + 1
    h_advance(22); // clock = release_submit + 23
    CHECK_EQ(h_tx_count, mark + 2);
    h_step(); // clock = release_submit + 24 -> guard frame
    CHECK_EQ(h_tx_count, mark + 3);
    const uint8_t shift_a[7] = {MOD_LSFT, KC_A, 0, 0, 0, 0, 0};
    static const uint8_t zero_kb[7] = {0};
    CHECK(h_expect_hid(mark + 0, 1, shift_a) == 0);
    CHECK(h_expect_hid(mark + 1, 1, zero_kb) == 0);
    CHECK(h_expect_hid(mark + 2, 1, zero_kb) == 0);
    CHECK_EQ(h_tx_log[mark + 1].time, release_submit + 1);
    CHECK_EQ(h_tx_log[mark + 2].time, release_submit + 24);
    CHECK_STR(h_host_text[1], "A"); // repeated neutral does not repeat text
    mark = h_tx_count;

    // Consumer play/pause 0x00CD, then release 0 and its +24 ms guard.
    host_consumer_send(0x00CD);
    h_step();
    uint32_t t_c1 = h_tx_log[mark].time;
    host_consumer_send(0);
    uint32_t consumer_submit = h_clock_ms;
    CHECK_EQ(consumer_submit, t_c1);
    h_step();
    h_advance(22);
    h_step();
    CHECK_EQ(h_tx_count, mark + 3);
    const uint8_t consumer_down[6] = {0xCD, 0x00, 0, 0, 0, 0};
    static const uint8_t zero_consumer[6] = {0};
    CHECK(h_expect_hid(mark + 0, 2, consumer_down) == 0);
    CHECK(h_expect_hid(mark + 1, 2, zero_consumer) == 0);
    CHECK(h_expect_hid(mark + 2, 2, zero_consumer) == 0);
    CHECK_EQ(h_tx_log[mark + 1].time, consumer_submit + 1);
    CHECK_EQ(h_tx_log[mark + 2].time, consumer_submit + 24);
    CHECK_EQ(h_host_last_consumer[1], 0);
    mark = h_tx_count;

    // System 0x81 and 0x82 both encode as 0x81; release 0 repeats once.
    host_system_send(0x81);
    h_step();
    host_system_send(0);
    uint32_t system_submit = h_clock_ms;
    h_step();
    h_advance(22);
    h_step();
    CHECK_EQ(h_tx_count, mark + 3);
    const uint8_t system_down[1] = {0x81};
    static const uint8_t zero_system[1] = {0};
    CHECK(h_expect_hid(mark + 0, 3, system_down) == 0);
    CHECK(h_expect_hid(mark + 1, 3, zero_system) == 0);
    CHECK(h_expect_hid(mark + 2, 3, zero_system) == 0);
    CHECK_EQ(h_tx_log[mark + 1].time, system_submit + 1);
    CHECK_EQ(h_tx_log[mark + 2].time, system_submit + 24);
    mark = h_tx_count;
    host_system_send(0x82);
    h_step();
    CHECK(h_expect_hid(mark, 3, system_down) == 0); // non-zero maps to 0x81
    host_system_send(0);
    h_step();
    h_advance(30);

    CHECK_STR(h_host_text[1], "A");
    CHECK_EQ(h_host_text_len[0], 0);
    CHECK_EQ(h_usb_kb_event_count, 0);
    CHECK_EQ(h_unaddressed_hid_frames, 0);
    CHECK_EQ(h_count_discover(), 0);
    return 0;
}


// SYNTHETIC: link drop while idle; tap during gap is dropped. On reconnect,
// the resync burst is neutral and the three reconnect state sends space at
// 100/200/450 ms. A modifier pressed before the first sync stays held without
// repeating text, is released before the second sync, and the release guard
// and remaining sync sends carry neutral state.
static int scenario_reconnect_sync_held_modifier_release(void) {
    CHECK(h_boot_connected(1, 0, 1u << SNOWFOX_WINDOWS) == 0);
    h_step();
    size_t mark = h_tx_count;

    // Radio drops the link (host Bluetooth off).
    h_schedule_line(0, "+EVENT:0008", 0);
    h_step(); // event processed at this tick
    uint32_t t_drop = h_clock_ms;
    CHECK_EQ(link, LINK_IDLE);
    CHECK_EQ(current_slot, 1);
    CHECK_EQ(selected_slot, 1);
    CHECK_EQ(user_paused, false);

    // Tap during the gap is not queued and never replayed after reconnect.
    h_tap_key(KC_B);
    CHECK_EQ(h_tx_count, mark);

    // Auto retry 3 s after the disconnect event.
    uint32_t t_conn = 0;
    CHECK(h_wait_cmd("AT+CONN\r\n", &mark, 3200, &t_conn));
    CHECK_EQ(t_conn, t_drop + 3000);
    CHECK_EQ(retry_delay, 6000);
    h_schedule_line_at(t_conn + 40, "+EVENT:0004", 1);
    uint32_t guard = 0;
    while (!bluetooth_is_connected() && guard < 200) {
        h_step();
        ++guard;
    }
    CHECK(bluetooth_is_connected());
    uint32_t t_link = h_clock_ms;
    CHECK_EQ(t_link, t_conn + 40);
    h_advance(5); // resync burst completes; step 0 -> 1 arms sync timer
    uint32_t t0 = h_clock_ms;
    CHECK_EQ(reconnect_sync_step, 1);
    CHECK_EQ(queue_size, 0);
    CHECK_EQ(h_tx_count, mark + 6);
    CHECK(h_expect_neutral_burst(mark) == 0);
    for (size_t i = mark + 1; i < mark + 6; ++i) {
        CHECK_EQ(h_tx_log[i].time, h_tx_log[i - 1].time + 1);
    }
    CHECK_STR(h_host_text[1], ""); // B from the gap not replayed

    // Shift held before the 100 ms sync deadline; stays held across first send.
    h_advance(9); // t0 + 9
    h_sync_scan_before_key();
    h_mods = MOD_LSFT;
    h_send_keyboard_now();
    h_step(); // t0 + 10: modifier state queued and sent
    CHECK_EQ(h_clock_ms, t0 + 10);
    const uint8_t shift_held[7] = {MOD_LSFT, 0, 0, 0, 0, 0, 0};
    static const uint8_t zero_kb[7] = {0};
    CHECK(h_expect_hid(mark + 6, 1, shift_held) == 0);
    h_advance(90); // t0 + 100: first reconnect sync resends live held modifier
    CHECK_EQ(h_clock_ms, t0 + 100);
    CHECK_EQ(h_tx_count, mark + 8);
    CHECK(h_expect_hid(mark + 7, 1, shift_held) == 0);
    CHECK_EQ(h_tx_log[mark + 7].time, t0 + 100);
    CHECK_EQ(reconnect_sync_step, 2);

    // Release Shift before the second sync send (t0 + 300).
    h_advance(20); // t0 + 120
    h_sync_scan_before_key();
    h_mods = 0;
    h_send_keyboard_now();
    uint32_t release_submit = h_clock_ms;
    CHECK_EQ(release_submit, t0 + 120);
    h_step(); // t0 + 121: release frame
    CHECK_EQ(h_tx_count, mark + 9);
    CHECK(h_expect_hid(mark + 8, 1, zero_kb) == 0);
    CHECK_EQ(h_tx_log[mark + 8].time, release_submit + 1);
    h_advance(22); // t0 + 143
    CHECK_EQ(h_tx_count, mark + 9);
    h_step(); // t0 + 144: release guard
    CHECK_EQ(h_tx_count, mark + 10);
    CHECK(h_expect_hid(mark + 9, 1, zero_kb) == 0);
    CHECK_EQ(h_tx_log[mark + 9].time, release_submit + 24);
    // The guard clears well before the next state send; no stuck modifier.
    h_advance(156); // t0 + 300
    CHECK_EQ(h_clock_ms, t0 + 300);
    CHECK_EQ(h_tx_count, mark + 11);
    CHECK(h_expect_hid(mark + 10, 1, zero_kb) == 0); // live released state
    CHECK_EQ(h_tx_log[mark + 10].time, t0 + 300);
    CHECK_EQ(reconnect_sync_step, 3);
    h_advance(450); // t0 + 750: final state send
    CHECK_EQ(h_clock_ms, t0 + 750);
    CHECK_EQ(h_tx_count, mark + 12);
    CHECK(h_expect_hid(mark + 11, 1, zero_kb) == 0);
    CHECK_EQ(h_tx_log[mark + 11].time, t0 + 750);
    CHECK_EQ(reconnect_sync_step, 4);
    h_advance(500);
    CHECK_EQ(h_tx_count, mark + 12); // bounded: exactly three sync sends
    CHECK_EQ(h_host_last_mods[1], 0);
    CHECK_STR(h_host_text[1], "");
    CHECK_EQ(h_host_text_len[0], 0);
    CHECK_EQ(h_unaddressed_hid_frames, 0);
    CHECK_EQ(h_count_discover(), 0);
    return 0;
}

// SYNTHETIC: a failed reconnect sync send (UART full) is retried with live
// state after queued reports and the release guard drain; the sync schedule
// restarts from the successful send and stays bounded to three sends.
static int scenario_reconnect_sync_backpressure(void) {
    CHECK(h_boot_connected(1, 0, 1u << SNOWFOX_WINDOWS) == 0);
    h_step();
    size_t mark = h_tx_count;
    h_schedule_line(0, "+EVENT:0008", 0);
    h_step();
    uint32_t t_conn = 0;
    CHECK(h_wait_cmd("AT+CONN\r\n", &mark, 3200, &t_conn));
    h_schedule_line_at(t_conn + 40, "+EVENT:0004", 1);
    uint32_t guard = 0;
    while (!bluetooth_is_connected() && guard < 200) {
        h_step();
        ++guard;
    }
    CHECK(bluetooth_is_connected());
    h_advance(5); // resync burst done, sync armed
    uint32_t t0 = h_clock_ms;
    CHECK_EQ(reconnect_sync_step, 1);
    CHECK_EQ(h_tx_count, mark + 6);
    size_t hid_mark = h_tx_count;

    // Block TX with 14 free bytes before the 100 ms sync deadline.
    h_uart_drain_per_tick = 0;
    h_uart_tx_used = H_UART_CAPACITY - 14;
    h_advance(100); // t0 + 100
    CHECK_EQ(h_clock_ms, t0 + 100);
    CHECK_EQ(reconnect_sync_step, 1); // failed send did not advance step
    CHECK_EQ(reconnect_sync_since, (uint16_t)t0);
    CHECK_EQ(h_tx_count, hid_mark);

    // While blocked, Shift press/release updates live latest and queues frames.
    h_sync_scan_before_key();
    h_mods = MOD_LSFT;
    h_send_keyboard_now();
    h_step(); // t0 + 101: blocked report stays queued
    CHECK_EQ(queue_size, 1);
    h_advance(4); // t0 + 105
    h_sync_scan_before_key();
    h_mods = 0;
    h_send_keyboard_now();
    uint32_t release_submit = h_clock_ms;
    CHECK_EQ(release_submit, t0 + 105);
    h_step(); // t0 + 106
    h_advance(14); // t0 + 120, still blocked
    CHECK_EQ(queue_size, 2);
    CHECK_EQ(h_tx_count, hid_mark);

    // Unblock: queued press/release drain, release guard fires, then the sync
    // send uses the live neutral state (not the earlier held modifier).
    h_uart_tx_used = 0;
    h_uart_drain_per_tick = H_UART_CAPACITY;
    h_step(); // t0 + 121: press frame
    CHECK_EQ(h_tx_count, hid_mark + 1);
    h_step(); // t0 + 122: release frame
    CHECK_EQ(h_tx_count, hid_mark + 2);
    h_advance(6); // t0 + 128
    CHECK_EQ(h_tx_count, hid_mark + 2);
    h_step(); // t0 + 129: release guard frame, then sync send
    CHECK_EQ(h_tx_count, hid_mark + 4);
    const uint8_t shift_held[7] = {MOD_LSFT, 0, 0, 0, 0, 0, 0};
    static const uint8_t zero_kb[7] = {0};
    CHECK(h_expect_hid(hid_mark + 0, 1, shift_held) == 0);
    CHECK(h_expect_hid(hid_mark + 1, 1, zero_kb) == 0);
    CHECK(h_expect_hid(hid_mark + 2, 1, zero_kb) == 0);
    CHECK(h_expect_hid(hid_mark + 3, 1, zero_kb) == 0);
    CHECK_EQ(h_tx_log[hid_mark + 2].time, release_submit + 24);
    CHECK_EQ(h_tx_log[hid_mark + 3].time, t0 + 129);
    CHECK_EQ(reconnect_sync_step, 2);
    CHECK_EQ(reconnect_sync_since, (uint16_t)(t0 + 129));
    // Subsequent sync sends are spaced 200 then 450 ms from the successful send.
    h_advance(200); // t0 + 329
    CHECK_EQ(h_tx_count, hid_mark + 5);
    CHECK(h_expect_hid(hid_mark + 4, 1, zero_kb) == 0);
    CHECK_EQ(h_tx_log[hid_mark + 4].time, t0 + 329);
    CHECK_EQ(reconnect_sync_step, 3);
    h_advance(450); // t0 + 779
    CHECK_EQ(h_tx_count, hid_mark + 6);
    CHECK(h_expect_hid(hid_mark + 5, 1, zero_kb) == 0);
    CHECK_EQ(h_tx_log[hid_mark + 5].time, t0 + 779);
    CHECK_EQ(reconnect_sync_step, 4);
    h_advance(500);
    CHECK_EQ(h_tx_count, hid_mark + 6);
    CHECK_STR(h_host_text[1], "");
    CHECK_STR(h_host_text[2], "");
    CHECK_STR(h_host_text[3], "");
    CHECK_EQ(h_unaddressed_hid_frames, 0);
    CHECK_EQ(h_count_discover(), 0);
    return 0;
}

// RECORDED behavior (SNOWFOX.md v0.8.3 retest): tap A while host Bluetooth is
// off produces nothing, then after reconnect B and Shift+C produce exactly
// "bC" on slot 1 with no repeats. Radio availability timing is synthetic.
static int scenario_doc_v083_reconnect_retest(void) {
    h_boot(1, false, (1u << 2), 1u << SNOWFOX_WINDOWS);
    size_t cursor = 0;
    uint32_t when = 0;
    CHECK(h_wait_cmd("AT+UART=115200\r\n", &cursor, 100, &when));
    CHECK(h_wait_keyboard_cmd(1, &cursor, 2000, &when));
    CHECK_EQ(when, 1857);
    h_schedule_line_at(when + 13, "+EVENT:0008", -1);
    h_schedule_line_at(when + 36, "OK", -1);
    uint32_t t_conn = 0;
    CHECK(h_wait_cmd("AT+CONN\r\n", &cursor, 100, &t_conn));
    CHECK_EQ(t_conn, when + 36);
    // Host Bluetooth is off: the connection attempt ends without a link.
    h_schedule_line_at(t_conn + 50, "+EVENT:0001", -1);
    h_advance(60); // failure processed, link IDLE, tap during gap
    CHECK_EQ(link, LINK_IDLE);
    size_t mark = h_tx_count;
    h_tap_key(KC_A); // no host: dropped, not queued
    h_step();
    CHECK_EQ(h_tx_count, mark); // no radio frames from the dropped tap

    // Auto retry 3 s after the failed attempt; this time the host answers.
    uint32_t t_retry = 0;
    CHECK(h_wait_cmd("AT+CONN\r\n", &cursor, 3200, &t_retry));
    CHECK_EQ(t_retry, t_conn + 50 + 3000);
    h_schedule_line_at(t_retry + 50, "+EVENT:0004", 1);
    CHECK(h_wait_connected(1, 300) == 1);
    CHECK(h_finish_reconnect_sync(2000) == 1);
    h_step();
    CHECK_EQ(default_layer_state, (layer_state_t)(1u << SNOWFOX_MAC));
    CHECK_STR(h_host_text[1], "");

    // B tap then Shift+C five seconds later; release guards settle.
    h_tap_key(KC_B);
    h_step();
    h_advance(50);
    h_sync_scan_before_key();
    h_mods = MOD_LSFT;
    add_key_to_report(KC_C);
    h_send_keyboard_now();
    h_step();
    h_sync_scan_before_key();
    del_key_from_report(KC_C);
    h_mods = 0;
    h_send_keyboard_now();
    h_step();
    h_advance(60);
    CHECK_STR(h_host_text[1], "bC");
    CHECK_STR(h_host_text[2], "");
    CHECK_STR(h_host_text[3], "");
    // No keyboard frame ever carried A (the tap while the host was off).
    for (size_t i = 0; i < h_tx_count; ++i) {
        const h_tx_frame_t *f = &h_tx_log[i];
        if (f->length == 15 && memcmp(f->bytes, "AT+HID=", 7) == 0 && f->bytes[7] == 1) {
            CHECK(f->bytes[9] != KC_A && f->bytes[10] != KC_A && f->bytes[11] != KC_A &&
                  f->bytes[12] != KC_A && f->bytes[13] != KC_A && f->bytes[14] != KC_A);
        }
    }
    CHECK_EQ(h_count_discover(), 0);
    CHECK_EQ(h_count_slot_cmds(), 1);
    CHECK_EQ(h_count_connect_cmds(), 2); // failed boot attempt + successful retry
    CHECK_EQ(h_unaddressed_hid_frames, 0);
    return 0;
}

// SYNTHETIC: manual disconnect releases held state with the six-frame neutral
// burst before AT+DISCONN, persists the paused selection, stays silent for
// 60 s, and drops input until reconnect.
static int scenario_manual_disconnect_and_release_order(void) {
    CHECK(h_boot_connected(1, 0, 1u << SNOWFOX_WINDOWS) == 0);
    h_step();
    CHECK_EQ(host_keyboard_leds(), 0);
    h_key_press(KC_A);
    h_step();
    CHECK_STR(h_host_text[1], "a");
    CHECK_EQ(h_host_down[1][KC_A], true);
    size_t mark = h_tx_count;
    snowfox_radio_toggle_link();
    CHECK_EQ(user_paused, true);
    CHECK_EQ(action, RADIO_DISCONNECT);
    CHECK_EQ(slot_reply, SLOT_REPLY_OTHER);
    CHECK_EQ(h_eeprom_kb, SNOWFOX_RADIO_SETTINGS | SNOWFOX_GAUGE_READY | SNOWFOX_PROFILE_READY | 1u | 4u);
    CHECK_STR(snowfox_radio_status(), "Disconnecting");
    CHECK_EQ(snowfox_radio_light(false), RADIO_LIGHT_CONNECTING);

    size_t cursor = mark;
    uint32_t t_disc = 0;
    CHECK(h_wait_cmd("AT+DISCONN\r\n", &cursor, 100, &t_disc));
    CHECK_EQ(cursor - 1 - mark, 6);
    CHECK(h_expect_neutral_burst(mark) == 0);
    CHECK_EQ(h_host_down[1][KC_A], false); // published release before disconnect
    CHECK_STR(h_host_text[1], "a");
    CHECK_EQ(action, RADIO_NO_ACTION);
    CHECK_EQ(link, LINK_DISCONNECTING);
    CHECK_STR(snowfox_radio_status(), "Disconnecting");
    CHECK_EQ(snowfox_radio_light(false), RADIO_LIGHT_CONNECTING);

    h_schedule_line_at(t_disc + 13, "+EVENT:0008", 0);
    uint32_t guard = 0;
    while (link != LINK_IDLE && guard < 100) {
        h_step();
        ++guard;
    }
    CHECK_EQ(link, LINK_IDLE);
    CHECK_EQ(h_clock_ms, t_disc + 13);
    CHECK_EQ(handoff_failed, false);
    CHECK_EQ(user_paused, true);
    CHECK_STR(snowfox_radio_status(), "Disconnected");
    CHECK_EQ(snowfox_radio_light(true), RADIO_LIGHT_DISCONNECTED);
    CHECK_EQ(snowfox_radio_light(false), RADIO_LIGHT_DISCONNECTED); // feedback window
    CHECK_EQ(bluetooth_keyboard_leds(), 0);
    CHECK_EQ(h_eeprom_kb, SNOWFOX_RADIO_SETTINGS | SNOWFOX_GAUGE_READY | SNOWFOX_PROFILE_READY | 1u | 4u);

    size_t quiet_mark = h_tx_count;
    h_tap_key(KC_C);
    h_step();
    CHECK_EQ(h_tx_count, quiet_mark); // paused drops input, no replay
    h_advance(60000);
    CHECK_EQ(h_tx_count, quiet_mark);
    CHECK_EQ(h_count_slot_cmds(), 1);
    CHECK_EQ(h_count_connect_cmds(), 1);
    CHECK_EQ(h_count_disconnect(), 1);
    CHECK_EQ(h_count_discover(), 0);
    CHECK_STR(snowfox_radio_status(), "Disconnected");
    CHECK_EQ(snowfox_radio_light(false), RADIO_LIGHT_OFF); // feedback expired
    CHECK_EQ(snowfox_radio_light(true), RADIO_LIGHT_DISCONNECTED);
    CHECK_STR(h_host_text[1], "a");
    CHECK_STR(h_host_text[2], "");
    CHECK_STR(h_host_text[3], "");
    CHECK_EQ(h_host_text_len[0], 0);
    CHECK_EQ(h_unaddressed_hid_frames, 0);
    return 0;
}

// SYNTHETIC: a saved paused selection survives restart with no radio traffic
// for 10 s; Fn+V-style toggle clears the pause bit and reconnects slot 1.
static int scenario_paused_restart_and_recovery(void) {
    h_boot(1, true, (1u << 2), 1u << SNOWFOX_WINDOWS); // slot 1 profile Mac
    size_t cursor = 0;
    uint32_t when = 0;
    CHECK(h_wait_cmd("AT+UART=115200\r\n", &cursor, 100, &when));
    CHECK_EQ(when, 12);
    h_advance(10000);
    CHECK_EQ(h_tx_count, 1); // only the startup UART rate command
    CHECK_EQ(user_paused, true);
    CHECK_EQ(link, LINK_IDLE);
    CHECK_EQ(action, RADIO_NO_ACTION);
    CHECK_EQ(selected_slot, 1);
    CHECK_EQ(current_slot, 0);
    CHECK_EQ(restore_selection, false);
    CHECK_STR(snowfox_radio_status(), "Disconnected");
    CHECK_EQ(snowfox_radio_light(false), RADIO_LIGHT_OFF);
    CHECK_EQ(snowfox_radio_light(true), RADIO_LIGHT_DISCONNECTED);
    size_t quiet_mark = h_tx_count;
    h_tap_key(KC_A);
    h_step();
    CHECK_EQ(h_tx_count, quiet_mark);

    uint32_t toggle_clock = h_clock_ms;
    snowfox_radio_toggle_link(); // paused -> snowfox_radio_connect()
    CHECK_EQ(user_paused, false);
    CHECK_EQ(action, RADIO_CONNECT);
    CHECK_EQ(h_eeprom_kb, SNOWFOX_RADIO_SETTINGS | SNOWFOX_GAUGE_READY | SNOWFOX_PROFILE_READY | 1u);
    cursor = h_tx_count;
    uint32_t t_slot = 0;
    CHECK(h_wait_keyboard_cmd(1, &cursor, 100, &t_slot));
    CHECK_EQ(t_slot, toggle_clock + 1);
    h_schedule_line_at(t_slot + 13, "+EVENT:0008", -1);
    h_schedule_line_at(t_slot + 36, "OK", -1);
    uint32_t t_conn = 0;
    CHECK(h_wait_cmd("AT+CONN\r\n", &cursor, 100, &t_conn));
    CHECK_EQ(t_conn, t_slot + 36);
    h_schedule_line_at(t_conn + 50, "+EVENT:0004", 1);
    CHECK(h_wait_connected(1, 200) == 1);
    CHECK(h_finish_reconnect_sync(2000) == 1);
    h_step();
    CHECK_EQ(default_layer_state, (layer_state_t)(1u << SNOWFOX_MAC));
    CHECK_STR(h_host_text[1], ""); // tap while paused was not replayed
    h_tap_key(KC_D);
    h_step();
    CHECK_STR(h_host_text[1], "d");
    CHECK_STR(h_host_text[2], "");
    CHECK_STR(h_host_text[3], "");
    CHECK_EQ(h_count_discover(), 0);
    CHECK_EQ(h_unaddressed_hid_frames, 0);
    return 0;
}


// SYNTHETIC: missing host. Each failed attempt backs off 3, 6, 12, 24, 48,
// 48, 48 s; taps during the outage are dropped and never replayed; no pairing
// command is ever emitted; the first tap after the host answers works.
static int scenario_missing_host_backoff_and_retry_cap(void) {
    h_boot(1, false, (1u << 2), 1u << SNOWFOX_WINDOWS);
    size_t cursor = 0;
    uint32_t when = 0;
    CHECK(h_wait_cmd("AT+UART=115200\r\n", &cursor, 100, &when));
    CHECK(h_wait_keyboard_cmd(1, &cursor, 2000, &when));
    CHECK_EQ(when, 1857);
    h_schedule_line_at(when + 13, "+EVENT:0008", -1);
    h_schedule_line_at(when + 36, "OK", -1);
    uint32_t t_conn = 0;
    CHECK(h_wait_cmd("AT+CONN\r\n", &cursor, 100, &t_conn));
    CHECK_EQ(t_conn, when + 36);
    h_schedule_line_at(t_conn + 50, "+EVENT:0001", -1);
    h_advance(50); // failure processed at t_conn + 50
    CHECK_EQ(link, LINK_IDLE);
    CHECK_STR(snowfox_radio_status(), "Connection failed");
    CHECK_EQ(snowfox_radio_light(false), RADIO_LIGHT_FAILED);
    uint32_t hid_mark = h_count_prefix("AT+HID=");
    h_tap_key(KC_A); // missing host: dropped
    h_step();
    CHECK_EQ(h_count_prefix("AT+HID="), hid_mark);
    uint32_t t_fail = t_conn + 50;
    const uint32_t expected_delays[] = {3000, 6000, 12000, 24000, 48000, 48000, 48000};
    for (size_t i = 0; i < sizeof(expected_delays) / sizeof(expected_delays[0]); ++i) {
        uint32_t t_next = 0;
        CHECK(h_wait_cmd("AT+CONN\r\n", &cursor, expected_delays[i] + 100, &t_next));
        CHECK_EQ(t_next, t_fail + expected_delays[i]);
        CHECK_EQ(link, LINK_CONNECTING);
        h_tap_key(KC_B); // taps during backoff are dropped too
        h_step();
        CHECK_EQ(h_count_prefix("AT+HID="), hid_mark);
        h_schedule_line_at(t_next + 50, "+EVENT:0001", -1);
        h_advance(50);
        t_fail = t_next + 50;
        CHECK_EQ(link, LINK_IDLE);
    }
    CHECK_EQ(h_count_connect_cmds(), 8); // initial + 7 retries
    CHECK_EQ(h_count_slot_cmds(), 1);
    CHECK_EQ(h_count_disconnect(), 0);
    CHECK_EQ(h_count_discover(), 0);

    // Host finally answers the next auto retry (48 s capped delay).
    uint32_t t_ok = 0;
    CHECK(h_wait_cmd("AT+CONN\r\n", &cursor, 48100, &t_ok));
    CHECK_EQ(t_ok, t_fail + 48000);
    h_schedule_line_at(t_ok + 50, "+EVENT:0004", 1);
    CHECK(h_wait_connected(1, 200) == 1);
    CHECK(h_finish_reconnect_sync(2000) == 1);
    h_step();
    CHECK_STR(h_host_text[1], "");
    h_tap_key(KC_C); // first tap on a ready link
    h_step();
    CHECK_STR(h_host_text[1], "c");
    CHECK(h_count_prefix("AT+HID=") > hid_mark);
    CHECK_EQ(h_count_discover(), 0);
    CHECK_EQ(h_unaddressed_hid_frames, 0);
    return 0;
}

// SYNTHETIC: a missing connection event times out after 12 s; retries then
// back off 3, 6, 12 s after each timeout and stay bounded.
static int scenario_connect_timeout_and_retry(void) {
    h_boot(1, false, 0, 1u << SNOWFOX_WINDOWS);
    size_t cursor = 0;
    uint32_t when = 0;
    CHECK(h_wait_cmd("AT+UART=115200\r\n", &cursor, 100, &when));
    CHECK(h_wait_keyboard_cmd(1, &cursor, 2000, &when));
    h_schedule_line_at(when + 13, "+EVENT:0008", -1);
    h_schedule_line_at(when + 36, "OK", -1);
    uint32_t t_conn = 0;
    CHECK(h_wait_cmd("AT+CONN\r\n", &cursor, 100, &t_conn));
    CHECK_EQ(t_conn, when + 36);
    h_advance(11999); // still connecting at 11999 ms
    CHECK_EQ(link, LINK_CONNECTING);
    CHECK_EQ(h_clock_ms, t_conn + 11999);
    h_step(); // 12000 ms timeout
    CHECK_EQ(h_clock_ms, t_conn + 12000);
    CHECK_EQ(link, LINK_IDLE);
    CHECK_STR(snowfox_radio_status(), "Connection failed");
    CHECK_EQ(snowfox_radio_light(false), RADIO_LIGHT_FAILED);
    CHECK_EQ(h_count_connect_cmds(), 1);
    const uint32_t expected_delays[] = {3000, 6000, 12000};
    uint32_t t_idle = t_conn + 12000;
    for (size_t i = 0; i < sizeof(expected_delays) / sizeof(expected_delays[0]); ++i) {
        uint32_t t_next = 0;
        CHECK(h_wait_cmd("AT+CONN\r\n", &cursor, expected_delays[i] + 100, &t_next));
        CHECK_EQ(t_next, t_idle + expected_delays[i]);
        uint32_t t_timed_out = t_next + 12000;
        h_advance(11999);
        CHECK_EQ(link, LINK_CONNECTING);
        h_step();
        CHECK_EQ(link, LINK_IDLE);
        CHECK_EQ(h_clock_ms, t_timed_out);
        t_idle = t_timed_out;
    }
    CHECK_EQ(h_count_connect_cmds(), 4);
    CHECK_EQ(h_count_slot_cmds(), 1);
    CHECK_EQ(h_count_disconnect(), 0);
    CHECK_EQ(h_count_discover(), 0);
    // Fourth attempt answers as a ready link.
    uint32_t t_ok = 0;
    CHECK(h_wait_cmd("AT+CONN\r\n", &cursor, 24100, &t_ok));
    CHECK_EQ(t_ok, t_idle + 24000);
    h_schedule_line_at(t_ok + 50, "+EVENT:0004", 1);
    CHECK(h_wait_connected(1, 200) == 1);
    CHECK(h_finish_reconnect_sync(2000) == 1);
    h_step();
    h_tap_key(KC_D);
    h_step();
    CHECK_STR(h_host_text[1], "d");
    CHECK_EQ(h_count_discover(), 0);
    CHECK_EQ(h_unaddressed_hid_frames, 0);
    return 0;
}

// SYNTHETIC: a key press resets an idle retry delay only after at least 3 s
// since the last failure (snowfox_radio_keypress).
static int scenario_keypress_resets_retry_delay(void) {
    h_boot(1, false, 0, 1u << SNOWFOX_WINDOWS);
    size_t cursor = 0;
    uint32_t when = 0;
    CHECK(h_wait_cmd("AT+UART=115200\r\n", &cursor, 100, &when));
    CHECK(h_wait_keyboard_cmd(1, &cursor, 2000, &when));
    h_schedule_line_at(when + 13, "+EVENT:0008", -1);
    h_schedule_line_at(when + 36, "OK", -1);
    uint32_t t_conn = 0;
    CHECK(h_wait_cmd("AT+CONN\r\n", &cursor, 100, &t_conn));
    h_schedule_line_at(t_conn + 50, "+EVENT:0001", -1);
    h_advance(50);
    uint32_t t_fail = t_conn + 50;
    CHECK_EQ(link, LINK_IDLE);
    uint32_t t_retry1 = 0;
    CHECK(h_wait_cmd("AT+CONN\r\n", &cursor, 3100, &t_retry1));
    CHECK_EQ(t_retry1, t_fail + 3000);
    CHECK_EQ(retry_delay, 6000); // doubled after this auto retry
    h_schedule_line_at(t_retry1 + 50, "+EVENT:0001", -1);
    h_advance(50);
    uint32_t t_fail2 = t_retry1 + 50;
    CHECK_EQ(link, LINK_IDLE);
    // At 2999 ms a keypress is too early: retry_delay stays 6000.
    h_advance(2999);
    CHECK_EQ(h_clock_ms, t_fail2 + 2999);
    snowfox_radio_keypress();
    CHECK_EQ(retry_delay, 6000);
    h_step(); // t_fail2 + 3000: elapsed 3000 < 6000, no retry
    CHECK_EQ(h_clock_ms, t_fail2 + 3000);
    CHECK_EQ(h_count_connect_cmds(), 2);
    // At 3000 ms and beyond a keypress resets to the 3 s minimum.
    snowfox_radio_keypress();
    CHECK_EQ(retry_delay, 3000);
    uint32_t t_retry2 = 0;
    CHECK(h_wait_cmd("AT+CONN\r\n", &cursor, 10, &t_retry2));
    CHECK_EQ(t_retry2, t_fail2 + 3001);
    CHECK_EQ(retry_delay, 6000);
    CHECK_EQ(h_count_discover(), 0);
    return 0;
}

// SYNTHETIC: manual disconnect with no radio confirmation resends once at
// 900 ms, fails at 2500 ms ("No radio confirmation"), and recovers through a
// connect retry whose AT+DISCONN OK settles 650 ms before reconnecting.
static int scenario_manual_disconnect_missing_ack_and_recovery(void) {
    CHECK(h_boot_connected(1, 0, 1u << SNOWFOX_WINDOWS) == 0);
    h_step();
    size_t mark = h_tx_count;
    snowfox_radio_toggle_link();
    CHECK_EQ(user_paused, true);
    uint32_t t_disc = 0;
    size_t cursor = mark;
    CHECK(h_wait_cmd("AT+DISCONN\r\n", &cursor, 100, &t_disc));
    CHECK_EQ(cursor - 1 - mark, 6);
    CHECK(h_expect_neutral_burst(mark) == 0);
    h_advance(899);
    CHECK_EQ(h_clock_ms, t_disc + 899);
    CHECK_EQ(h_count_disconnect(), 1);
    uint32_t t_retry_disc = 0;
    CHECK(h_wait_cmd("AT+DISCONN\r\n", &cursor, 5, &t_retry_disc));
    CHECK_EQ(t_retry_disc, t_disc + 900);
    CHECK_EQ(disconnect_retried, true);
    h_advance(1599); // t_disc + 2500 - 1
    CHECK_EQ(h_clock_ms, t_disc + 2499);
    CHECK_EQ(link, LINK_DISCONNECTING);
    CHECK_EQ(handoff_failed, false);
    h_step(); // 2500 ms timeout
    CHECK_EQ(h_clock_ms, t_disc + 2500);
    CHECK_EQ(link, LINK_IDLE);
    CHECK_EQ(handoff_failed, true);
    CHECK_EQ(action, RADIO_NO_ACTION);
    CHECK_EQ(user_paused, true);
    CHECK_STR(snowfox_radio_status(), "No radio confirmation");
    CHECK_EQ(snowfox_radio_light(false), RADIO_LIGHT_FAILED);
    CHECK_EQ(h_count_disconnect(), 2);
    CHECK_EQ(h_count_connect_cmds(), 1);
    size_t quiet = h_tx_count;
    h_tap_key(KC_A);
    h_step();
    CHECK_EQ(h_tx_count, quiet);

    // Recovery: connect while handoff_failed sends AT+DISCONN handshake first.
    snowfox_radio_connect();
    CHECK_EQ(handoff_failed, true);
    CHECK_EQ(user_paused, false);
    cursor = h_tx_count;
    uint32_t t_cmd = 0;
    CHECK(h_wait_cmd("AT+DISCONN\r\n", &cursor, 100, &t_cmd));
    CHECK_EQ(h_count_disconnect(), 3);
    h_schedule_line_at(t_cmd + 20, "OK", -1);
    h_advance(649);
    CHECK_EQ(handoff_failed, true);
    CHECK_EQ(link, LINK_DISCONNECTING);
    uint32_t t_conn = 0;
    CHECK(h_wait_cmd("AT+CONN\r\n", &cursor, 10, &t_conn));
    CHECK_EQ(t_conn, t_cmd + 651);
    CHECK_EQ(handoff_failed, false);
    CHECK_EQ(link, LINK_CONNECTING);
    h_schedule_line_at(t_conn + 50, "+EVENT:0004", 1);
    CHECK(h_wait_connected(1, 200) == 1);
    CHECK(h_finish_reconnect_sync(2000) == 1);
    h_step();
    h_tap_key(KC_E);
    h_step();
    CHECK_STR(h_host_text[1], "e");
    CHECK_EQ(h_eeprom_kb, SNOWFOX_RADIO_SETTINGS | SNOWFOX_GAUGE_READY | SNOWFOX_PROFILE_READY | 1u);
    CHECK_STR(snowfox_radio_status(), "Connected");
    CHECK_EQ(h_count_discover(), 0);
    CHECK_EQ(h_unaddressed_hid_frames, 0);
    return 0;
}

// SYNTHETIC: pairing-hold boundary. A 2999 ms hold selects normally without
// AT+DISCOVER; a 3000 ms hold starts one pairing session (after disconnect and
// the 650 ms slot settle). Events during START_PAIR are ignored except 0x02.
static int scenario_pairing_hold_boundary_and_no_accidental_pairing(void) {
    CHECK(h_boot_connected(1, 0, 1u << SNOWFOX_WINDOWS) == 0);
    h_step();
    uint32_t t0 = h_clock_ms;
    snowfox_radio_slot_key(2, true);
    h_advance(2999);
    CHECK_EQ(h_clock_ms, t0 + 2999);
    CHECK_EQ(held_slot, 2);
    CHECK_EQ(h_count_discover(), 0);
    snowfox_radio_slot_key(2, false); // 2999 ms hold: normal selection
    CHECK_EQ(held_slot, 0);
    CHECK_EQ(action, RADIO_CONNECT);
    CHECK_EQ(h_count_discover(), 0);
    size_t cursor = h_tx_count;
    uint32_t t_disc = 0;
    CHECK(h_wait_cmd("AT+DISCONN\r\n", &cursor, 100, &t_disc));
    h_schedule_line_at(t_disc + 13, "+EVENT:0008", 0);
    uint32_t t_slot2 = 0;
    CHECK(h_wait_keyboard_cmd(2, &cursor, 100, &t_slot2));
    h_schedule_line_at(t_slot2 + 13, "+EVENT:0008", -1);
    h_schedule_line_at(t_slot2 + 36, "OK", -1);
    uint32_t t_conn2 = 0;
    CHECK(h_wait_cmd("AT+CONN\r\n", &cursor, 100, &t_conn2));
    CHECK_EQ(t_conn2, t_slot2 + 36);
    h_schedule_line_at(t_conn2 + 50, "+EVENT:0004", 2);
    CHECK(h_wait_connected(2, 200) == 1);
    CHECK(h_finish_reconnect_sync(2000) == 1);
    h_step();
    CHECK_EQ(h_count_discover(), 0);
    CHECK_EQ(current_slot, 2);
    CHECK_EQ(selected_slot, 2);
    h_tap_key(KC_A);
    h_step();
    CHECK_STR(h_host_text[2], "a");

    // Hold slot 3 for exactly 3000 ms to pair.
    uint32_t t1 = h_clock_ms;
    snowfox_radio_slot_key(3, true);
    h_advance(2999);
    CHECK_EQ(h_clock_ms, t1 + 2999);
    CHECK_EQ(held_slot, 3);
    CHECK_EQ(action, RADIO_NO_ACTION);
    CHECK_EQ(h_count_discover(), 0);
    size_t pair_mark = h_tx_count;
    h_step(); // t1 + 3000: bluetooth_task starts pairing, then drains resync
    CHECK_EQ(h_clock_ms, t1 + 3000);
    CHECK_EQ(held_slot, 0);
    CHECK_EQ(action, RADIO_PAIR);
    CHECK_EQ(selected_slot, 3);
    CHECK_EQ(h_count_discover(), 0); // not sent before disconnect/selection
    // Release after the hold started must not duplicate the request.
    snowfox_radio_slot_key(3, false);
    CHECK_EQ(held_slot, 0);

    cursor = pair_mark;
    CHECK(h_wait_cmd("AT+DISCONN\r\n", &cursor, 100, &t_disc));
    // The first neutral resync frame is sent in the same task tick as the
    // pairing request; the next scan's host-driver change to NONE resets
    // reports and drains a fresh six-frame neutral burst before AT+DISCONN.
    CHECK_EQ(cursor - 1 - pair_mark, 7);
    static const uint8_t neutral_kb0[7] = {0};
    CHECK(h_expect_hid(pair_mark, 1, neutral_kb0) == 0);
    CHECK(h_expect_neutral_burst(pair_mark + 1) == 0);
    h_schedule_line_at(t_disc + 13, "+EVENT:0008", 0);
    uint32_t t_slot3 = 0;
    CHECK(h_wait_keyboard_cmd(3, &cursor, 100, &t_slot3));
    h_schedule_line_at(t_slot3 + 13, "+EVENT:0008", -1);
    h_schedule_line_at(t_slot3 + 36, "OK", -1);
    uint32_t t_discover = 0;
    // action == RADIO_PAIR uses the full 650 ms slot settle before AT+DISCOVER.
    CHECK(h_wait_cmd("AT+DISCOVER\r\n", &cursor, 700, &t_discover));
    CHECK_EQ(t_discover, t_slot3 + 650);
    CHECK_EQ(h_count_discover(), 1);
    CHECK_EQ(h_count_connect_cmds(), 2); // boot + slot 2 handoff only
    CHECK_EQ(link, LINK_START_PAIR);
    CHECK_EQ(action, RADIO_NO_ACTION);
    CHECK_STR(snowfox_radio_status(), "Starting pairing");

    // A reconnect event during START_PAIR is ignored; normal tap is dropped.
    size_t hid_mark = h_tx_count;
    h_feed_rx("+EVENT:0004\r\n");
    h_step();
    CHECK_EQ(link, LINK_START_PAIR);
    CHECK_EQ(bluetooth_is_connected(), false);
    h_tap_key(KC_B);
    h_step();
    CHECK_EQ(h_tx_count, hid_mark);
    // 0x02 starts pairing; unrelated events and 0x08 keep PAIRING.
    h_feed_rx("+EVENT:0002\r\n");
    h_step();
    CHECK_EQ(link, LINK_PAIRING);
    CHECK_STR(snowfox_radio_status(), "Pairing");
    CHECK_EQ(snowfox_radio_light(false), RADIO_LIGHT_PAIRING);
    h_feed_rx("+EVENT:0008\r\n+EVENT:0001\r\n+EVENT:0040\r\n");
    h_step();
    CHECK_EQ(link, LINK_PAIRING);
    // 0x04 completes the link (radio wire attribution becomes slot 3).
    h_schedule_line(0, "+EVENT:0004", 3);
    h_step();
    CHECK_EQ(link, LINK_CONNECTED);
    CHECK(bluetooth_is_connected());
    CHECK_EQ(current_slot, 3);
    CHECK_EQ(selected_slot, 3);
    CHECK(h_finish_reconnect_sync(2000) == 1);
    h_step();
    h_tap_key(KC_C);
    h_step();
    CHECK_STR(h_host_text[3], "c");
    CHECK_STR(h_host_text[2], "a");
    CHECK_STR(h_host_text[1], "");
    CHECK_EQ(h_count_discover(), 1);
    CHECK_EQ(h_unaddressed_hid_frames, 0);
    return 0;
}


// SYNTHETIC: pairing start timeout. AT+DISCOVER starts START_PAIR; no 0x02
// within 12 s sends AT+DISCONN and failed feedback, then OK settles to IDLE.
static int scenario_pair_start_timeout(void) {
    CHECK(h_boot_connected(1, (1u << 2), 1u << SNOWFOX_WINDOWS) == 0);
    h_step();
    // Invalid selections and releases without a press are ignored.
    uint32_t slot_before = h_count_slot_cmds();
    uint32_t disc_before = h_count_discover();
    snowfox_radio_select(0, true);
    snowfox_radio_select(4, true);
    snowfox_radio_slot_key(2, false);
    CHECK_EQ(action, RADIO_NO_ACTION);
    CHECK_EQ(selected_slot, 1);
    CHECK_EQ(h_count_slot_cmds(), slot_before);
    CHECK_EQ(h_count_discover(), disc_before);

    size_t mark = h_tx_count;
    size_t cursor = mark;
    snowfox_radio_select(1, true); // pair current slot 1
    CHECK_EQ(action, RADIO_PAIR);
    CHECK_EQ(selected_slot, 1);
    uint32_t t_discover = 0;
    CHECK(h_wait_cmd("AT+DISCOVER\r\n", &cursor, 50, &t_discover));
    CHECK_EQ(cursor - 1 - mark, 6); // neutral release burst before pairing start
    CHECK(h_expect_neutral_burst(mark) == 0);
    CHECK_EQ(link, LINK_START_PAIR);
    CHECK_EQ(action, RADIO_NO_ACTION);
    CHECK_STR(snowfox_radio_status(), "Starting pairing");
    CHECK_EQ(snowfox_radio_light(false), RADIO_LIGHT_CONNECTING);
    CHECK_EQ(h_count_discover(), 1);
    CHECK_EQ(h_count_connect_cmds(), 1); // boot only, no AT+CONN for pairing

    h_advance(11999);
    CHECK_EQ(h_clock_ms, t_discover + 11999);
    CHECK_EQ(link, LINK_START_PAIR);
    h_step(); // 12000 ms timeout
    CHECK_EQ(h_clock_ms, t_discover + 12000);
    CHECK_EQ(link, LINK_DISCONNECTING);
    CHECK_EQ(h_count_disconnect(), 1);
    uint32_t times[4];
    CHECK_EQ(h_collect_cmd_times("AT+DISCONN\r\n", times, 4), 1);
    uint32_t t_disc = times[0];
    CHECK_EQ(t_disc, t_discover + 12000);
    CHECK_STR(snowfox_radio_status(), "Disconnecting");
    CHECK_EQ(snowfox_radio_light(false), RADIO_LIGHT_CONNECTING);
    h_schedule_line_at(t_disc + 20, "OK", -1);
    h_advance(649);
    CHECK_EQ(link, LINK_DISCONNECTING);
    CHECK_EQ(handoff_failed, false);
    h_step(); // t_disc + 650 fallback settle for non-connected disconnect
    CHECK_EQ(h_clock_ms, t_disc + 650);
    CHECK_EQ(link, LINK_IDLE);
    CHECK_STR(snowfox_radio_status(), "Connection failed");
    CHECK_EQ(snowfox_radio_light(false), RADIO_LIGHT_FAILED);
    CHECK_EQ(h_count_discover(), 1);
    CHECK_EQ(h_count_disconnect(), 1);
    CHECK_EQ(h_count_connect_cmds(), 1);
    h_advance(1000);
    CHECK_EQ(h_count_discover(), 1);
    CHECK_EQ(h_count_connect_cmds(), 1);
    CHECK_EQ(h_unaddressed_hid_frames, 0);
    return 0;
}

// SYNTHETIC: pairing timeout. START_PAIR -> PAIRING ignores unrelated events
// and 0x08; AT+DISCONN and failed feedback occur at 60000 ms after 0x02.
static int scenario_pairing_timeout_60s(void) {
    CHECK(h_boot_connected(1, (1u << 2), 1u << SNOWFOX_WINDOWS) == 0);
    h_step();
    size_t cursor = h_tx_count;
    snowfox_radio_select(1, true);
    uint32_t t_discover = 0;
    CHECK(h_wait_cmd("AT+DISCOVER\r\n", &cursor, 50, &t_discover));
    CHECK_EQ(link, LINK_START_PAIR);
    h_schedule_line_at(t_discover + 100, "+EVENT:0002", 0);
    uint32_t guard = 0;
    while (link != LINK_PAIRING && guard < 200) {
        h_step();
        ++guard;
    }
    CHECK_EQ(link, LINK_PAIRING);
    uint32_t t_pair = h_clock_ms;
    CHECK_EQ(t_pair, t_discover + 100);
    CHECK_STR(snowfox_radio_status(), "Pairing");
    CHECK_EQ(snowfox_radio_light(false), RADIO_LIGHT_PAIRING);
    CHECK_EQ(h_count_discover(), 1);

    // Unrelated events do not leave pairing.
    h_schedule_line_at(t_pair + 500, "+EVENT:0001", -1);
    h_schedule_line_at(t_pair + 501, "+EVENT:0008", -1);
    h_schedule_line_at(t_pair + 502, "+EVENT:0040", -1);
    h_advance(503);
    CHECK_EQ(link, LINK_PAIRING);
    CHECK_EQ(action, RADIO_NO_ACTION);
    CHECK_STR(snowfox_radio_status(), "Pairing");
    CHECK_EQ(h_count_disconnect(), 0);
    h_advance(59999 - 503); // t_pair + 59999
    CHECK_EQ(h_clock_ms, t_pair + 59999);
    CHECK_EQ(link, LINK_PAIRING);
    h_step(); // 60000 ms pairing timeout
    CHECK_EQ(h_clock_ms, t_pair + 60000);
    CHECK_EQ(h_count_disconnect(), 1);
    uint32_t disc_times[4];
    CHECK_EQ(h_collect_cmd_times("AT+DISCONN\r\n", disc_times, 4), 1);
    uint32_t t_disc = disc_times[0];
    CHECK_EQ(t_disc, t_pair + 60000);
    CHECK_EQ(link, LINK_DISCONNECTING);
    h_schedule_line_at(t_disc + 20, "OK", -1);
    h_advance(650);
    CHECK_EQ(h_clock_ms, t_disc + 650);
    CHECK_EQ(link, LINK_IDLE);
    CHECK_EQ(handoff_failed, false);
    CHECK_STR(snowfox_radio_status(), "Connection failed");
    CHECK_EQ(snowfox_radio_light(false), RADIO_LIGHT_FAILED);
    CHECK_EQ(h_count_discover(), 1);
    CHECK_EQ(h_count_disconnect(), 1);
    h_advance(1000);
    CHECK_EQ(h_count_discover(), 1);
    CHECK_EQ(h_unaddressed_hid_frames, 0);
    return 0;
}

// SYNTHETIC: per-host profiles (USB fixed Mac, slot 1 Mac, slot 2 Windows,
// slot 3 Remember), host LED pages, profile sync before the next key on USB
// arrival/departure while a link stays connected, and manual profile select
// persisted only on USB.
static int scenario_profiles_and_usb_priority_handoff(void) {
    const uint8_t profiles = (1u << 0) | (1u << 2) | (2u << 4) | (0u << 6);
    CHECK(h_boot_connected(1, profiles, 1u << SNOWFOX_WINDOWS) == 0);
    CHECK_EQ(default_layer_state, (layer_state_t)(1u << SNOWFOX_MAC));
    CHECK_EQ(snowfox_host_profile_get(0), 1);
    CHECK_EQ(snowfox_host_profile_get(1), 1);
    CHECK_EQ(snowfox_host_profile_get(2), 2);
    CHECK_EQ(snowfox_host_profile_get(3), 0);
    h_step();
    h_feed_rx("+LEDPAGE:0002\r\n");
    h_step();
    CHECK_EQ(bluetooth_keyboard_leds(), 2);
    CHECK_EQ(host_keyboard_leds(), 2);
    h_usb_led_page = 5;
    CHECK_EQ(host_keyboard_leds(), 2); // still the Bluetooth host
    h_tap_key(KC_A);
    h_step();
    CHECK_STR(h_host_text[1], "a");

    CHECK(h_select_slot_factory(2, 36, 50) == 0);
    CHECK_EQ(default_layer_state, (layer_state_t)(1u << SNOWFOX_WINDOWS));
    CHECK_EQ(bluetooth_keyboard_leds(), 0); // cleared on link transition
    h_feed_rx("+LEDPAGE:0004\r\n");
    h_step();
    CHECK_EQ(host_keyboard_leds(), 4);
    h_tap_key(KC_B);
    h_step();
    CHECK_STR(h_host_text[2], "b");
    CHECK_STR(h_host_text[1], "a");

    CHECK(h_select_slot_factory(3, 36, 50) == 0);
    // Slot 3 uses Remember (keep current layout = Windows from slot 2).
    CHECK_EQ(default_layer_state, (layer_state_t)(1u << SNOWFOX_WINDOWS));
    h_tap_key(KC_C);
    h_step();
    CHECK_STR(h_host_text[3], "c");
    CHECK_STR(h_host_text[1], "a");
    CHECK_STR(h_host_text[2], "b");

    // USB arrives in Auto while slot 3 is connected: next key is already
    // routed to USB with the USB Mac profile before the handoff scan resolves.
    size_t burst_mark = h_tx_count;
    h_usb_attach();
    h_tap_key(KC_D);
    CHECK_EQ(default_layer_state, (layer_state_t)(1u << SNOWFOX_MAC));
    CHECK_EQ(bluetooth_is_connected(), false);
    CHECK_EQ(snowfox_radio_connected_slot(), 0);
    CHECK_STR(snowfox_radio_status(), "Connected; USB priority");
    CHECK_STR(h_host_text[0], "d");
    CHECK_STR(h_host_text[3], "c");
    CHECK_EQ(host_keyboard_leds(), 5); // USB host LED page
    h_advance(6); // neutral release resync to the still-connected slot 3
    CHECK_EQ(h_tx_count, burst_mark + 6);
    CHECK(h_expect_neutral_burst(burst_mark) == 0);
    CHECK_STR(h_host_text[3], "c"); // no D replay to Bluetooth

    // Manual profile select is persistent on USB only.
    uint32_t writes_before = h_eeconfig_default_writes;
    snowfox_profile_select(SNOWFOX_WINDOWS);
    CHECK_EQ(default_layer_state, (layer_state_t)(1u << SNOWFOX_WINDOWS));
    CHECK_EQ(h_eeprom_default_layer, (layer_state_t)(1u << SNOWFOX_WINDOWS));
    snowfox_profile_select(SNOWFOX_MAC);
    CHECK_EQ(default_layer_state, (layer_state_t)(1u << SNOWFOX_MAC));
    CHECK_EQ(h_eeprom_default_layer, (layer_state_t)(1u << SNOWFOX_MAC));
    CHECK_EQ(h_eeconfig_default_writes, writes_before + 2);

    // USB departs: first key goes to slot 3 (Remember keeps current Mac),
    // and the old USB host receives neutral releases through the old driver.
    h_usb_detach();
    h_tap_key(KC_E);
    CHECK_EQ(default_layer_state, (layer_state_t)(1u << SNOWFOX_MAC));
    CHECK_EQ(bluetooth_is_connected(), true);
    CHECK_EQ(snowfox_radio_connected_slot(), 3);
    CHECK_STR(snowfox_radio_status(), "Connected");
    CHECK_STR(h_host_text[3], "ce");
    CHECK_STR(h_host_text[0], "d"); // E did not go to USB
    CHECK_STR(h_host_text[1], "a");
    CHECK_STR(h_host_text[2], "b");
    h_advance(30);
    CHECK_EQ(h_count_discover(), 0);
    CHECK_EQ(h_unaddressed_hid_frames, 0);
    return 0;
}

// SYNTHETIC: explicit Bluetooth output ignores USB data priority; AUTO restores
// USB priority cleanly, releasing the Bluetooth host with neutral frames.
static int scenario_explicit_bluetooth_over_usb(void) {
    const uint8_t profiles = (2u << 0) | (1u << 2); // USB Windows, slot 1 Mac
    CHECK(h_boot_connected(1, profiles, 1u << SNOWFOX_MAC) == 0);
    CHECK_EQ(default_layer_state, (layer_state_t)(1u << SNOWFOX_MAC));
    h_tap_key(KC_A);
    h_step();
    CHECK_STR(h_host_text[1], "a");

    h_usb_attach();
    h_step();
    CHECK_EQ(default_layer_state, (layer_state_t)(1u << SNOWFOX_WINDOWS));
    CHECK_EQ(bluetooth_is_connected(), false);
    CHECK_STR(snowfox_radio_status(), "Connected; USB priority");
    h_tap_key(KC_B);
    h_step();
    CHECK_STR(h_host_text[0], "b");
    CHECK_STR(h_host_text[1], "a");

    // Explicit Bluetooth output over a still-attached USB data host.
    h_raw_host = CONNECTION_HOST_BLUETOOTH;
    h_step();
    CHECK_EQ(default_layer_state, (layer_state_t)(1u << SNOWFOX_MAC));
    CHECK_EQ(bluetooth_is_connected(), true);
    CHECK_EQ(snowfox_radio_connected_slot(), 1);
    CHECK_STR(snowfox_radio_status(), "Connected");
    CHECK_EQ(snowfox_radio_usb_suspended(), false);
    CHECK_EQ(host_can_send_nkro(), false); // BT stays 6KRO
    h_tap_key(KC_C);
    h_step();
    CHECK_STR(h_host_text[1], "ac");
    CHECK_STR(h_host_text[0], "b");

    // Back to Auto with USB attached: USB wins again and BT gets neutral only.
    size_t mark = h_tx_count;
    h_raw_host = CONNECTION_HOST_AUTO;
    h_step();
    CHECK_EQ(default_layer_state, (layer_state_t)(1u << SNOWFOX_WINDOWS));
    CHECK_EQ(bluetooth_is_connected(), false);
    CHECK_STR(snowfox_radio_status(), "Connected; USB priority");
    h_advance(6);
    CHECK_EQ(h_tx_count, mark + 6);
    CHECK(h_expect_neutral_burst(mark) == 0);
    h_tap_key(KC_D);
    h_step();
    CHECK_STR(h_host_text[0], "bd");
    CHECK_STR(h_host_text[1], "ac");
    h_advance(30);
    CHECK_EQ(h_unexpected_bt_nkro, 0);
    CHECK_EQ(h_count_discover(), 0);
    CHECK_EQ(h_unaddressed_hid_frames, 0);
    return 0;
}

// SYNTHETIC: rapid host reversal. Selecting back to slot 1 before AT+DISCONN
// keeps the link with neutral resync only; selecting Mac again while slot 2 is
// still being addressed ignores the stale +KEYBOARD:2 early-settle and ends on
// slot 1 with the Mac profile; transition taps are dropped and never replayed.
static int scenario_rapid_mac_windows_mac_cluster(void) {
    const uint8_t profiles = (1u << 2) | (2u << 4) | (1u << 6);
    CHECK(h_boot_connected(1, profiles, 1u << SNOWFOX_WINDOWS) == 0);
    h_step();
    h_tap_key(KC_A);
    h_advance(30);
    CHECK_STR(h_host_text[1], "a");
    CHECK_EQ(default_layer_state, (layer_state_t)(1u << SNOWFOX_MAC));

    // Reversal during the release resync window: no disconnect is sent.
    snowfox_radio_slot_key(2, true);
    h_advance(30);
    h_step();
    snowfox_radio_slot_key(2, false); // select slot 2
    h_advance(2);
    CHECK_EQ(action, RADIO_CONNECT);
    CHECK_EQ(link, LINK_CONNECTED);
    CHECK_EQ(selected_slot, 2);
    CHECK_EQ(current_slot, 1);
    snowfox_radio_slot_key(1, true);
    snowfox_radio_slot_key(1, false); // immediately reverse to slot 1
    CHECK_EQ(selected_slot, 1);
    uint32_t guard = 0;
    while (action != RADIO_NO_ACTION && guard < 100) {
        h_step();
        ++guard;
    }
    CHECK_EQ(action, RADIO_NO_ACTION);
    CHECK_EQ(link, LINK_CONNECTED);
    CHECK_EQ(h_count_disconnect(), 0);
    CHECK_EQ(h_count_slot_cmds(), 1);
    CHECK(bluetooth_is_connected());
    CHECK_EQ(default_layer_state, (layer_state_t)(1u << SNOWFOX_MAC));
    h_step();
    h_tap_key(KC_E);
    h_advance(30);
    CHECK_STR(h_host_text[1], "ae");
    CHECK_STR(h_host_text[2], "");
    CHECK_STR(h_host_text[3], "");

    // Mac -> Windows -> Mac inside one slot-2 handshake: selecting slot 1 while
    // slot 2 is addressed makes the stale +KEYBOARD:2 reply fall back 650 ms
    // and issue a fresh slot-1 command; no connect happens on slot 2.
    snowfox_radio_slot_key(2, true);
    h_advance(30);
    h_step();
    size_t cursor = h_tx_count;
    snowfox_radio_slot_key(2, false);
    uint32_t t_disc = 0;
    CHECK(h_wait_cmd("AT+DISCONN\r\n", &cursor, 100, &t_disc));
    h_schedule_line_at(t_disc + 13, "+EVENT:0008", 0);
    uint32_t t_slot2 = 0;
    CHECK(h_wait_keyboard_cmd(2, &cursor, 100, &t_slot2));
    h_schedule_line_at(t_slot2 + 10, "+KEYBOARD:2", -1);
    h_advance(4); // t_slot2 + 4
    snowfox_radio_slot_key(1, true);
    snowfox_radio_slot_key(1, false); // reverse to Mac at t_slot2 + 4
    CHECK_EQ(selected_slot, 1);
    CHECK_EQ(addressing_slot, 2);
    uint32_t connects_before = h_count_connect_cmds();
    h_tap_key(KC_F); // unconfirmed transition tap dropped
    h_advance(50);
    CHECK_EQ(h_tx_count, cursor); // no new radio frame, no connect
    CHECK_EQ(h_count_connect_cmds(), connects_before);
    CHECK_STR(h_host_text[1], "ae");
    CHECK_STR(h_host_text[2], "");
    CHECK_STR(h_host_text[3], "");
    uint32_t t_slot1 = 0;
    CHECK(h_wait_keyboard_cmd(1, &cursor, 700, &t_slot1));
    CHECK_EQ(t_slot1, t_slot2 + 650); // stale slot-2 ack did not settle early
    CHECK_EQ(current_slot, 2); // confirmed radio slot during the fallback wait
    h_schedule_line_at(t_slot1 + 13, "+EVENT:0008", -1);
    h_schedule_line_at(t_slot1 + 36, "OK", -1);
    uint32_t t_conn = 0;
    CHECK(h_wait_cmd("AT+CONN\r\n", &cursor, 100, &t_conn));
    CHECK_EQ(t_conn, t_slot1 + 36);
    h_schedule_line_at(t_conn + 50, "+EVENT:0004", 1);
    CHECK(h_wait_connected(1, 200) == 1);
    CHECK(h_finish_reconnect_sync(2000) == 1);
    h_step();
    CHECK_EQ(default_layer_state, (layer_state_t)(1u << SNOWFOX_MAC));
    CHECK_STR(h_host_text[1], "ae");
    CHECK_STR(h_host_text[2], "");
    CHECK_STR(h_host_text[3], "");
    h_tap_key(KC_G);
    h_advance(30);
    CHECK_STR(h_host_text[1], "aeg");
    CHECK_STR(h_host_text[2], "");
    CHECK_STR(h_host_text[3], "");
    CHECK_EQ(h_count_slot_cmds(), 3); // boot 1, slot2 rapid, slot1
    CHECK_EQ(h_count_connect_cmds(), 2); // boot, final slot1
    CHECK_EQ(h_count_disconnect(), 1);
    CHECK_EQ(h_count_discover(), 0);
    CHECK_EQ(h_unaddressed_hid_frames, 0);
    return 0;
}


// SYNTHETIC: USB data arrives during a slot switch in Auto. The radio handoff
// finishes in the background, USB keeps typing priority and its profile, the
// connected Bluetooth link receives only neutral resync frames, and the first
// tap after USB departure goes to slot 2 with the Windows profile and no replay.
static int scenario_usb_arrival_during_switch(void) {
    const uint8_t profiles = (1u << 0) | (1u << 2) | (2u << 4); // USB Mac, 1 Mac, 2 Win
    CHECK(h_boot_connected(1, profiles, 1u << SNOWFOX_WINDOWS) == 0);
    h_step();
    h_tap_key(KC_A);
    h_advance(30);
    CHECK_STR(h_host_text[1], "a");
    CHECK_EQ(default_layer_state, (layer_state_t)(1u << SNOWFOX_MAC));

    snowfox_radio_slot_key(2, true);
    h_advance(30);
    h_step();
    size_t cursor = h_tx_count;
    snowfox_radio_slot_key(2, false);
    uint32_t t_disc = 0;
    CHECK(h_wait_cmd("AT+DISCONN\r\n", &cursor, 100, &t_disc));
    h_schedule_line_at(t_disc + 13, "+EVENT:0008", 0);
    uint32_t t_slot2 = 0;
    CHECK(h_wait_keyboard_cmd(2, &cursor, 100, &t_slot2));
    h_usb_attach(); // arrives while the slot 2 selection is unconfirmed
    h_schedule_line_at(t_slot2 + 13, "+EVENT:0008", -1);
    h_schedule_line_at(t_slot2 + 36, "OK", -1);
    uint32_t t_conn = 0;
    CHECK(h_wait_cmd("AT+CONN\r\n", &cursor, 100, &t_conn));
    CHECK_EQ(t_conn, t_slot2 + 36);
    CHECK_EQ(default_layer_state, (layer_state_t)(1u << SNOWFOX_MAC)); // USB profile
    h_tap_key(KC_B); // goes to USB while slot 2 connects in background
    CHECK_STR(h_host_text[0], "b");
    CHECK_STR(h_host_text[1], "a");

    size_t burst_mark = h_tx_count;
    h_schedule_line_at(t_conn + 50, "+EVENT:0004", 2);
    uint32_t guard = 0;
    while (link != LINK_CONNECTED && guard < 100) {
        h_step();
        ++guard;
    }
    CHECK_EQ(link, LINK_CONNECTED);
    CHECK_EQ(h_clock_ms, t_conn + 50);
    CHECK_EQ(current_slot, 2);
    CHECK_EQ(selected_slot, 2);
    CHECK_EQ(bluetooth_is_connected(), false);
    CHECK_EQ(snowfox_radio_connected_slot(), 0);
    CHECK_STR(snowfox_radio_status(), "Connected; USB priority");
    CHECK_EQ(default_layer_state, (layer_state_t)(1u << SNOWFOX_MAC)); // USB still wins
    h_advance(5); // six neutral resync frames reach the background link
    CHECK_EQ(h_tx_count, burst_mark + 6);
    CHECK(h_expect_neutral_burst(burst_mark) == 0);
    CHECK_STR(h_host_text[2], "");
    h_advance(200); // no reconnect sync while USB has priority
    CHECK_EQ(h_tx_count, burst_mark + 6);
    h_tap_key(KC_C);
    h_step();
    CHECK_STR(h_host_text[0], "bc");
    CHECK_STR(h_host_text[2], "");

    // USB departs: the next key uses slot 2's Windows profile; USB gets no C/D.
    h_usb_detach();
    h_tap_key(KC_D);
    CHECK_EQ(default_layer_state, (layer_state_t)(1u << SNOWFOX_WINDOWS));
    CHECK_EQ(bluetooth_is_connected(), true);
    CHECK_EQ(snowfox_radio_connected_slot(), 2);
    CHECK_STR(snowfox_radio_status(), "Connected");
    CHECK_STR(h_host_text[2], "d");
    CHECK_STR(h_host_text[0], "bc");
    CHECK_STR(h_host_text[1], "a");
    h_advance(30);
    CHECK_STR(h_host_text[2], "d");
    CHECK_EQ(h_count_slot_cmds(), 2);
    CHECK_EQ(h_count_connect_cmds(), 2);
    CHECK_EQ(h_count_disconnect(), 1);
    CHECK_EQ(h_count_discover(), 0);
    CHECK_EQ(h_unaddressed_hid_frames, 0);
    return 0;
}

// SYNTHETIC: with USB data attached at boot in Auto, saved slot 1 selection
// waits (only the UART startup command is sent); USB types with its profile.
// Unplugging triggers the saved slot handoff; transition taps are dropped.
static int scenario_usb_priority_boot_and_departure_restore(void) {
    h_boot(1, false, (2u << 0) | (1u << 2), 1u << SNOWFOX_MAC); // USB Win, slot1 Mac
    h_usb_attach();
    size_t cursor = 0;
    uint32_t when = 0;
    CHECK(h_wait_cmd("AT+UART=115200\r\n", &cursor, 100, &when));
    CHECK_EQ(when, 12);
    h_advance(3000);
    CHECK_EQ(h_tx_count, 1); // no slot/connect commands while USB data is active
    CHECK_EQ(restore_selection, true);
    CHECK_EQ(selected_slot, 1);
    CHECK_EQ(current_slot, 0);
    CHECK_EQ(link, LINK_IDLE);
    CHECK_STR(snowfox_radio_status(), "Ready");
    CHECK_EQ(default_layer_state, (layer_state_t)(1u << SNOWFOX_WINDOWS)); // USB profile
    CHECK_EQ(active_host, 0); // profiles USB
    h_tap_key(KC_U);
    h_step();
    CHECK_STR(h_host_text[0], "u");
    CHECK_STR(h_host_text[1], "");

    // Unplug: restore_selection triggers slot 1 handshake.
    h_usb_detach();
    uint32_t t_slot = 0;
    CHECK(h_wait_keyboard_cmd(1, &cursor, 100, &t_slot));
    CHECK_EQ(t_slot, h_clock_ms);
    h_schedule_line_at(t_slot + 13, "+EVENT:0008", -1);
    h_schedule_line_at(t_slot + 36, "OK", -1);
    uint32_t t_conn = 0;
    CHECK(h_wait_cmd("AT+CONN\r\n", &cursor, 100, &t_conn));
    CHECK_EQ(t_conn, t_slot + 36);
    CHECK_EQ(default_layer_state, (layer_state_t)(1u << SNOWFOX_WINDOWS));
    h_tap_key(KC_X); // during CONNECTING: dropped
    h_advance(30);
    CHECK_STR(h_host_text[1], "");
    CHECK_STR(h_host_text[0], "u");
    h_schedule_line_at(t_conn + 50, "+EVENT:0004", 1);
    uint32_t guard = 0;
    while (!bluetooth_is_connected() && guard < 100) {
        h_step();
        ++guard;
    }
    CHECK(bluetooth_is_connected());
    CHECK(h_finish_reconnect_sync(2000) == 1);
    h_step();
    CHECK_EQ(default_layer_state, (layer_state_t)(1u << SNOWFOX_MAC));
    CHECK_STR(h_host_text[1], ""); // X not replayed
    h_tap_key(KC_T);
    h_advance(30);
    CHECK_STR(h_host_text[1], "t");
    CHECK_STR(h_host_text[0], "u");
    CHECK_EQ(h_count_slot_cmds(), 1);
    CHECK_EQ(h_count_connect_cmds(), 1);
    CHECK_EQ(h_count_disconnect(), 0);
    CHECK_EQ(h_count_discover(), 0);
    CHECK_EQ(h_unaddressed_hid_frames, 0);
    return 0;
}

// SYNTHETIC: USB departure during an explicit slot 2 switch while USB data was
// attached. A tap during the unconfirmed transition is dropped; the first tap
// on the ready link goes to slot 2 with the Windows profile.
static int scenario_usb_departure_during_switch(void) {
    h_boot(1, false, (2u << 0) | (1u << 2) | (2u << 4), 1u << SNOWFOX_WINDOWS);
    h_usb_attach();
    size_t cursor = 0;
    uint32_t when = 0;
    CHECK(h_wait_cmd("AT+UART=115200\r\n", &cursor, 100, &when));
    h_advance(1900); // past 57 ms UART change + 1800 ms power-on settle
    CHECK_EQ(phase, RADIO_READY);
    CHECK_EQ(default_layer_state, (layer_state_t)(1u << SNOWFOX_WINDOWS));
    snowfox_radio_select(2, false); // explicit VIA/key slot change while on USB
    uint32_t t_slot2 = 0;
    CHECK(h_wait_keyboard_cmd(2, &cursor, 100, &t_slot2));
    CHECK_EQ(link, LINK_IDLE);
    CHECK_EQ(addressing_slot, 2);
    CHECK_EQ(action, RADIO_CONNECT);
    h_usb_detach(); // unplug while slot 2 selection is still unconfirmed
    size_t quiet = h_tx_count;
    h_tap_key(KC_Q); // dropped by inactive host / radio guard
    h_advance(2);
    CHECK_EQ(h_tx_count, quiet);
    CHECK_EQ(addressing_slot, 2);
    CHECK_STR(h_host_text[0], "");
    CHECK_STR(h_host_text[2], "");
    h_schedule_line_at(t_slot2 + 13, "+EVENT:0008", -1);
    h_schedule_line_at(t_slot2 + 36, "OK", -1);
    uint32_t t_conn = 0;
    CHECK(h_wait_cmd("AT+CONN\r\n", &cursor, 100, &t_conn));
    CHECK_EQ(t_conn, t_slot2 + 36);
    h_schedule_line_at(t_conn + 50, "+EVENT:0004", 2);
    CHECK(h_wait_connected(2, 200) == 1);
    CHECK(h_finish_reconnect_sync(2000) == 1);
    h_step();
    CHECK_EQ(default_layer_state, (layer_state_t)(1u << SNOWFOX_WINDOWS));
    CHECK_STR(h_host_text[2], "");
    h_tap_key(KC_W);
    h_advance(30);
    CHECK_STR(h_host_text[2], "w");
    CHECK_STR(h_host_text[0], "");
    CHECK_STR(h_host_text[1], "");
    CHECK_EQ(h_count_slot_cmds(), 1);
    CHECK_EQ(h_count_connect_cmds(), 1);
    CHECK_EQ(h_count_discover(), 0);
    CHECK_EQ(h_unaddressed_hid_frames, 0);
    return 0;
}

// SYNTHETIC: 32-bit timer rollover across the 650 ms slot settle. Boot starts
// 2304 ms before wrap; the bare OK fallback starts before wrap and AT+CONN is
// sent exactly 650 ms later after the counter crossed zero.
static int scenario_rollover_32bit_settle_and_connect(void) {
    h_next_boot_clock = 0xFFFFF700u;
    h_boot(1, false, (1u << 2), 1u << SNOWFOX_WINDOWS);
    size_t cursor = 0;
    uint32_t when = 0;
    CHECK(h_wait_cmd("AT+UART=115200\r\n", &cursor, 100, &when));
    CHECK_EQ(when, h_boot_base + 12);
    CHECK(h_wait_keyboard_cmd(1, &cursor, 3000, &when));
    uint32_t t_slot = when;
    CHECK_EQ(t_slot, (uint32_t)(h_boot_base + 1857));
    CHECK(t_slot > h_boot_base);
    CHECK(t_slot > 0xFFFF0000u); // slot command is 447 ms before the wrap
    // Wire->ready phase_since at 57 and the 1800 ms settle land at base + 1857.
    CHECK_EQ((uint32_t)(t_slot - h_boot_base), 1857);
    h_schedule_line_at(t_slot + 10, "OK", -1);
    uint32_t t_conn = 0;
    CHECK(h_wait_cmd("AT+CONN\r\n", &cursor, 700, &t_conn));
    CHECK_EQ(t_conn, (uint32_t)(t_slot + 650));
    CHECK(t_conn < t_slot); // bare OK settle crossed the 32-bit wrap
    CHECK_EQ(t_conn, 203u);
    CHECK_EQ(h_clock_ms, t_conn);
    h_schedule_line_at(t_conn + 50, "+EVENT:0004", 1);
    CHECK(h_wait_connected(1, 200) == 1);
    CHECK(h_finish_reconnect_sync(2000) == 1);
    h_step();
    h_tap_key(KC_A);
    h_step();
    CHECK_STR(h_host_text[1], "a");
    CHECK_EQ(h_count_slot_cmds(), 1);
    CHECK_EQ(h_count_connect_cmds(), 1);
    CHECK_EQ(h_count_discover(), 0);
    CHECK_EQ(h_unaddressed_hid_frames, 0);
    return 0;
}

// SYNTHETIC: 32-bit timer rollover across boot, resync, reconnect sync and the
// connected feedback window. Boot starts 2048 ms before wrap; the first sync
// send lands exactly at 0 after the wrap, followed by +200 and +450 ms.
static int scenario_rollover_32bit_boot_and_feedback(void) {
    h_next_boot_clock = 0xFFFFF800u;
    CHECK(h_boot_connected(1, (1u << 2), 1u << SNOWFOX_WINDOWS) == 0);
    uint32_t sync_times[8];
    size_t sync_count = 0;
    for (size_t i = 0; i < h_tx_count; ++i) {
        const h_tx_frame_t *f = &h_tx_log[i];
        if (f->length == 15 && memcmp(f->bytes, "AT+HID=", 7) == 0 && f->bytes[7] == 1) {
            // Connected sync sends are single keyboard state frames with zero keys.
            if (f->bytes[9] == 0 && f->bytes[10] == 0 && f->bytes[11] == 0 && f->bytes[12] == 0 &&
                f->bytes[13] == 0 && f->bytes[14] == 0 && f->time != (uint32_t)(h_boot_base + 1857) &&
                sync_count < 8) {
                // Collect all zero-keyboard frames; the last three are the sync sends.
                sync_times[sync_count++] = f->time;
            }
        }
    }
    CHECK(sync_count >= 3);
    uint32_t last_sync_times[3] = {sync_times[sync_count - 3], sync_times[sync_count - 2], sync_times[sync_count - 1]};
    CHECK_EQ(last_sync_times[0], 0u); // T0 (2^32-100) + 100 = wrap to 0
    CHECK_EQ(last_sync_times[1], 200u);
    CHECK_EQ(last_sync_times[2], 650u);
    // Connect event at 2^32-105; feedback lasts 1600 ms across the wrap.
    uint32_t connect_tick = (uint32_t)(h_boot_base + 1943);
    uint32_t expiry = connect_tick + 1600;
    CHECK_EQ(expiry, 1495u);
    CHECK_EQ(snowfox_radio_light(false), RADIO_LIGHT_CONNECTED);
    uint32_t target = expiry - 1;
    CHECK((int32_t)(target - h_clock_ms) > 0);
    h_advance(target - h_clock_ms);
    CHECK_EQ(h_clock_ms, expiry - 1);
    CHECK_EQ(snowfox_radio_light(false), RADIO_LIGHT_CONNECTED);
    h_step();
    CHECK_EQ(h_clock_ms, expiry);
    CHECK_EQ(snowfox_radio_light(false), RADIO_LIGHT_OFF);
    CHECK_EQ(snowfox_radio_light(true), RADIO_LIGHT_CONNECTED);
    h_tap_key(KC_A);
    h_step();
    CHECK_STR(h_host_text[1], "a");
    CHECK_EQ(default_layer_state, (layer_state_t)(1u << SNOWFOX_MAC));
    CHECK_EQ(h_count_discover(), 0);
    CHECK_EQ(h_unaddressed_hid_frames, 0);
    return 0;
}

// SYNTHETIC: 16-bit timer rollover for pairing-hold timing, reconnect state
// resends (low word T0 at 0xFFC0, sends at +100/+200/+450 across wrap) and
// the 24 ms release guard.
static int scenario_rollover_16bit_hold_sync_wrap(void) {
    CHECK(h_boot_connected(1, (1u << 2), 1u << SNOWFOX_WINDOWS) == 0);
    h_step();
    // Advance to low16 0xFF00; 2999 ms hold crosses 16-bit wrap without pairing.
    while ((uint16_t)h_clock_ms != 0xFF00) {
        h_step();
    }
    snowfox_radio_slot_key(2, true);
    h_advance(2999);
    CHECK_EQ((uint16_t)h_clock_ms, 0x0AB7);
    CHECK_EQ(held_slot, 2);
    CHECK_EQ(action, RADIO_NO_ACTION);
    CHECK_EQ(h_count_discover(), 0);
    snowfox_radio_slot_key(2, false); // 2999 ms: normal slot selection
    CHECK_EQ(held_slot, 0);
    CHECK_EQ(action, RADIO_CONNECT);
    CHECK_EQ(selected_slot, 2);
    CHECK_EQ(h_count_discover(), 0);
    // Complete the slot 2 handoff.
    size_t cursor = h_tx_count;
    uint32_t t_disc = 0;
    CHECK(h_wait_cmd("AT+DISCONN\r\n", &cursor, 100, &t_disc));
    h_schedule_line_at(t_disc + 13, "+EVENT:0008", 0);
    uint32_t t_slot2 = 0;
    CHECK(h_wait_keyboard_cmd(2, &cursor, 100, &t_slot2));
    h_schedule_line_at(t_slot2 + 13, "+EVENT:0008", -1);
    h_schedule_line_at(t_slot2 + 36, "OK", -1);
    uint32_t t_conn2 = 0;
    CHECK(h_wait_cmd("AT+CONN\r\n", &cursor, 100, &t_conn2));
    CHECK_EQ(t_conn2, t_slot2 + 36);
    h_schedule_line_at(t_conn2 + 50, "+EVENT:0004", 2);
    CHECK(h_wait_connected(2, 200) == 1);
    CHECK(h_finish_reconnect_sync(2000) == 1);
    h_step();
    CHECK_EQ(current_slot, 2);
    CHECK_EQ(selected_slot, 2);
    CHECK_EQ(h_count_discover(), 0);

    // Position so the link drop's resync armed time T0 has low16 == 0xFFC0.
    // Drop event D -> retry AT+CONN at D+3000 -> connect event D+3040 ->
    // six resync ticks D+3040..D+3045 -> T0 = D+3045.
    uint16_t target_drop_low = (uint16_t)(0xFFC0u - 3045u);
    uint16_t target_before_low = (uint16_t)(target_drop_low - 1u);
    while ((uint16_t)h_clock_ms != target_before_low) {
        h_step();
    }
    h_schedule_line(0, "+EVENT:0008", 0);
    h_step(); // drop event tick D
    uint32_t t_drop = h_clock_ms;
    CHECK_EQ((uint16_t)t_drop, target_drop_low);
    CHECK_EQ(link, LINK_IDLE);
    uint32_t t_conn = 0;
    CHECK(h_wait_cmd("AT+CONN\r\n", &cursor, 3200, &t_conn));
    CHECK_EQ(t_conn, t_drop + 3000);
    h_schedule_line_at(t_conn + 40, "+EVENT:0004", 2);
    uint32_t guard = 0;
    while (!bluetooth_is_connected() && guard < 200) {
        h_step();
        ++guard;
    }
    CHECK(bluetooth_is_connected());
    h_advance(5);
    uint32_t t0 = h_clock_ms;
    CHECK_EQ((uint16_t)t0, 0xFFC0u);
    CHECK_EQ(reconnect_sync_step, 1);
    CHECK_EQ(reconnect_sync_since, 0xFFC0u);
    size_t sync_mark = h_tx_count;
    h_advance(100);
    CHECK_EQ(h_clock_ms, t0 + 100);
    CHECK_EQ((uint16_t)h_clock_ms, 0x0024u);
    CHECK_EQ(h_tx_count, sync_mark + 1);
    CHECK_EQ(reconnect_sync_step, 2);
    h_advance(200);
    CHECK_EQ(h_clock_ms, t0 + 300);
    CHECK_EQ((uint16_t)h_clock_ms, 0x00ECu);
    CHECK_EQ(h_tx_count, sync_mark + 2);
    CHECK_EQ(reconnect_sync_step, 3);
    h_advance(450);
    CHECK_EQ(h_clock_ms, t0 + 750);
    CHECK_EQ((uint16_t)h_clock_ms, 0x02AEu);
    CHECK_EQ(h_tx_count, sync_mark + 3);
    CHECK_EQ(reconnect_sync_step, 4);
    CHECK(h_expect_hid(sync_mark + 0, 1, (const uint8_t[7]){0}) == 0);
    CHECK(h_expect_hid(sync_mark + 1, 1, (const uint8_t[7]){0}) == 0);
    CHECK(h_expect_hid(sync_mark + 2, 1, (const uint8_t[7]){0}) == 0);

    // Release guard 24 ms across the 16-bit wrap.
    while ((uint16_t)h_clock_ms != 0xFFE8u) {
        h_step();
    }
    h_sync_scan_before_key();
    h_mods = MOD_LSFT;
    add_key_to_report(KC_A);
    h_send_keyboard_now();
    h_step(); // press frame at low16 0xFFE9
    CHECK_EQ((uint16_t)h_clock_ms, 0xFFE9u);
    h_sync_scan_before_key();
    del_key_from_report(KC_A);
    h_mods = 0;
    h_send_keyboard_now();
    uint32_t release_submit = h_clock_ms;
    h_step(); // release frame at low16 0xFFEA
    size_t guard_mark = h_tx_count;
    h_advance(22);
    CHECK_EQ((uint16_t)h_clock_ms, 0x0000u);
    CHECK_EQ(h_tx_count, guard_mark);
    h_step(); // clock = release_submit + 24 -> guard frame
    CHECK_EQ(h_clock_ms, release_submit + 24);
    CHECK_EQ((uint16_t)h_clock_ms, 0x0001u);
    CHECK_EQ(h_tx_count, guard_mark + 1);
    CHECK(h_expect_hid(guard_mark, 1, (const uint8_t[7]){0}) == 0);
    CHECK_STR(h_host_text[2], "A"); // Shift+A across the wrap; release guard follows
    CHECK_STR(h_host_text[1], "");
    CHECK_EQ(h_unaddressed_hid_frames, 0);
    return 0;
}

// Connected to Bluetooth slot 1 while the wired computer is awake, then it
// sleeps: Auto reconnects the Bluetooth route behind the sleeping computer.
static int h_sleeping_pc_with_bluetooth(void) {
    CHECK(h_boot_connected(1, 0, 1u << SNOWFOX_WINDOWS) == 0);
    h_usb_power_present = true;
    h_usb_attach();
    USB_DRIVER.state = USB_ACTIVE;
    h_advance(500);
    h_usb_detach();
    USB_DRIVER.state = USB_SUSPENDED;
    USB_DRIVER.status = 2u;
    h_advance(1000);
    CHECK_EQ(bluetooth_is_connected(), true);
    h_reset_host_state(1);
    h_host_text_len[1] = 0;
    h_host_text[1][0] = '\0';
    return 0;
}

// The wake key goes through the board hook first, then into the report.
static void h_wake_tap(uint8_t keycode) {
    snowfox_radio_keypress();
    h_tap_key(keycode);
}

// RECORDED: after the cable is pulled the board reads VBUS present and the bus
// suspended, exactly like a sleeping computer. Every key must still reach the
// Bluetooth host, or letters vanish at the start of words.
static int scenario_unplugged_looks_asleep_loses_no_key(void) {
    CHECK(h_sleeping_pc_with_bluetooth() == 0);
    const uint32_t wakes = h_wake_calls;
    static const uint8_t word[] = {KC_T, KC_H, KC_E, KC_Q, KC_B};
    for (size_t i = 0; i < sizeof(word); ++i) {
        USB_DRIVER.state = USB_SUSPENDED;
        h_advance(100);
        h_wake_tap(word[i]);
        CHECK_EQ(bluetooth_is_connected(), true);
        h_advance(100);
    }
    CHECK_STR(h_host_text[1], "theqb");
    CHECK_EQ(h_wake_calls, wakes); // a linked keyboard never signals a resume
    return 0;
}

// Board model, from the key recorder: with the cable out VBUS still reads
// present, the driver reads active or suspended and can flip between them, the
// frame number stops apart from stray jumps, and a resume signal leaves the
// driver active.
enum h_cable_state { H_CABLE_IN, H_CABLE_OUT_ACTIVE, H_CABLE_OUT_SUSPENDED, H_CABLE_OUT_FLICKER };
static enum h_cable_state h_cable;

static void h_cable_tick(void) {
    if (!h_board_cable) {
        return;
    }
    if (h_cable == H_CABLE_IN) {
        h_lpc_usb.INFO = (h_lpc_usb.INFO + 1) & 0x7FF;
        return;
    }
    if (h_clock_ms % 97 == 0) {
        h_lpc_usb.INFO = (h_lpc_usb.INFO + 1 + h_clock_ms % 613) & 0x7FF;
    }
    if (h_cable == H_CABLE_OUT_FLICKER && h_clock_ms % 150 == 0) {
        USB_DRIVER.state = USB_DRIVER.state == USB_ACTIVE ? USB_SUSPENDED : USB_ACTIVE;
    }
}

static void h_plug(enum h_cable_state cable) {
    h_cable          = cable;
    h_usb_data_connected = cable == H_CABLE_IN; // only then does the computer hear
    USB_DRIVER.state = cable == H_CABLE_OUT_SUSPENDED ? USB_SUSPENDED : USB_ACTIVE;
    h_advance(500);
}

// A sentence with rolled keys, short pauses and a long one.
static int h_type_all(int slot) {
    static const uint8_t keys[] = {KC_T, KC_H, KC_E, KC_Q, KC_U, KC_I, KC_C, KC_K, KC_B, KC_F, KC_J, KC_Z};
    h_reset_host_state(slot);
    h_host_text_len[slot] = 0;
    h_host_text[slot][0]  = '\0';
    for (size_t i = 0; i < sizeof(keys); ++i) {
        h_advance(i % 4 ? 60 : 1200);
        snowfox_radio_keypress();
        h_tap_key(keys[i]);
    }
    h_advance(200);
    CHECK_STR(h_host_text[slot], "thequickbfjz");
    return 0;
}

static int h_unplug_cycles(enum h_cable_state out) {
    CHECK(h_boot_connected(1, 0, 1u << SNOWFOX_WINDOWS) == 0);
    h_board_cable       = true;
    h_usb_power_present = true; // never reads absent on this board
    USB_DRIVER.status   = 2u;
    for (int cycle = 0; cycle < 3; ++cycle) {
        h_plug(H_CABLE_IN);
        CHECK(h_type_all(0) == 0);
        h_plug(out);
        CHECK(h_type_all(1) == 0);
    }
    return 0;
}

// RECORDED: cable out as the key recorder saw it (active).
static int scenario_board_unplug_reads_active(void) { return h_unplug_cycles(H_CABLE_OUT_ACTIVE); }
// RECORDED: cable out as the key recorder saw it (suspended).
static int scenario_board_unplug_reads_suspended(void) { return h_unplug_cycles(H_CABLE_OUT_SUSPENDED); }
// RECORDED: cable out as the key recorder saw it (flickers).
static int scenario_board_unplug_flickers(void) { return h_unplug_cycles(H_CABLE_OUT_FLICKER); }

// SYNTHETIC: a macro presses a key and then pauses, inside one key event.
static int scenario_macro_pause_after_first_key(void) {
    CHECK(h_boot_connected(1, 0, 1u << SNOWFOX_WINDOWS) == 0);
    h_advance(200);
    const size_t mark = h_tx_count;
    h_key_press(KC_A);
    snowfox_radio_flush();
    CHECK_EQ(h_tx_count, mark + 1);
    return 0;
}

// SYNTHETIC: USB suspend detection and the 250 ms wake rate limit across a
// 16-bit timer wrap; status bit 2 is required; explicit BT or no VBUS disables.
static int scenario_suspend_wake_and_keypress(void) {
    h_boot(0, false, 0, 1u << SNOWFOX_WINDOWS);
    h_raw_host = CONNECTION_HOST_USB;
    h_usb_power_present = true;
    USB_DRIVER.state = USB_SUSPENDED;
    USB_DRIVER.status = 2u;
    size_t cursor = 0;
    uint32_t when = 0;
    CHECK(h_wait_cmd("AT+UART=115200\r\n", &cursor, 100, &when));
    h_advance(60);
    CHECK_EQ(snowfox_radio_usb_suspended(), true);
    uint32_t base_wake = h_wake_calls;
    snowfox_radio_keypress();
    CHECK_EQ(h_wake_calls, base_wake + 1);
    snowfox_radio_keypress(); // same ms: rate limited
    CHECK_EQ(h_wake_calls, base_wake + 1);
    h_advance(249);
    snowfox_radio_keypress();
    CHECK_EQ(h_wake_calls, base_wake + 1);
    h_advance(1);
    snowfox_radio_keypress();
    CHECK_EQ(h_wake_calls, base_wake + 2);

    // Status bit 2 absent: suspended state still true, but no wake call.
    USB_DRIVER.status = 0;
    h_advance(300);
    snowfox_radio_keypress();
    CHECK_EQ(h_wake_calls, base_wake + 2);
    USB_DRIVER.status = 2u;

    // Explicit Bluetooth or missing VBUS disables suspend handling.
    h_raw_host = CONNECTION_HOST_BLUETOOTH;
    h_advance(300);
    CHECK_EQ(snowfox_radio_usb_suspended(), false);
    snowfox_radio_keypress();
    CHECK_EQ(h_wake_calls, base_wake + 2);
    h_raw_host = CONNECTION_HOST_USB;
    h_usb_power_present = false;
    CHECK_EQ(snowfox_radio_usb_suspended(), false);
    snowfox_radio_keypress();
    CHECK_EQ(h_wake_calls, base_wake + 2);
    h_usb_power_present = true;
    CHECK_EQ(snowfox_radio_usb_suspended(), true);

    // Position low16 near wrap and verify the 250 ms wake guard across it.
    while ((uint16_t)h_clock_ms != 0xFF20u) {
        h_step();
    }
    h_advance(300); // ensure elapsed >= 250 before establishing last_wake
    while ((uint16_t)h_clock_ms != 0xFF20u) {
        h_step();
    }
    base_wake = h_wake_calls;
    snowfox_radio_keypress();
    CHECK_EQ(h_wake_calls, base_wake + 1);
    h_advance(249);
    CHECK_EQ((uint16_t)h_clock_ms, 0x0019u);
    snowfox_radio_keypress();
    CHECK_EQ(h_wake_calls, base_wake + 1);
    h_advance(1);
    CHECK_EQ((uint16_t)h_clock_ms, 0x001Au);
    snowfox_radio_keypress();
    CHECK_EQ(h_wake_calls, base_wake + 2);
    CHECK_EQ(h_wake_times[base_wake + 1], h_clock_ms);
    return 0;
}

// SYNTHETIC: real matrix.c scan path with fake GPIO: pin setup preserves
// alternate functions, 9-column masks fit matrix_row_t, pressed columns pay
// the 12x120 cycle recovery wait, and release returns to zero.
static int scenario_matrix_scan_gpio(void) {
    h_reset_harness();
    matrix_init_custom();
    const pin_t rows[MATRIX_ROWS] = MATRIX_ROW_PINS;
    const pin_t cols[MATRIX_COLS] = MATRIX_COL_PINS;
    for (int i = 0; i < MATRIX_ROWS; ++i) {
        uint32_t alt = (rows[i] == A0) ? MODE_FUNC_ALT1 : 0u;
        CHECK_EQ(h_pin_mode[rows[i]], alt | PAL_MODE_INPUT_PULLUP);
    }
    for (int i = 0; i < MATRIX_COLS; ++i) {
        uint32_t alt = (cols[i] >= A11 && cols[i] <= A14) ? MODE_FUNC_ALT1 : 0u;
        CHECK_EQ(h_pin_mode[cols[i]], alt | PAL_MODE_OUTPUT_PUSHPULL);
        CHECK_EQ(h_pin_high[cols[i]], true);
    }
    matrix_row_t current[MATRIX_ROWS] = {0};
    CHECK_EQ(matrix_scan_custom(current), false);
    for (int r = 0; r < MATRIX_ROWS; ++r) {
        CHECK_EQ(current[r], 0);
    }
    CHECK_EQ(h_wait_cpuclock_96, 9u);
    CHECK_EQ(h_wait_cpuclock_120, 0u);
    CHECK_EQ(h_bad_wait_cpuclock, false);

    // Physical A (row 2 col 1), B (row 3 col 6) and K (row 2 col 8).
    h_pressed[2][1] = true;
    h_pressed[3][6] = true;
    h_pressed[2][8] = true;
    uint32_t c96 = h_wait_cpuclock_96;
    uint32_t c120 = h_wait_cpuclock_120;
    CHECK_EQ(matrix_scan_custom(current), true);
    CHECK_EQ(current[2], (matrix_row_t)((1u << 1) | (1u << 8)));
    CHECK_EQ(current[3], (matrix_row_t)(1u << 6));
    CHECK_EQ(current[0], 0);
    CHECK_EQ(current[7], 0);
    CHECK_EQ(h_wait_cpuclock_96 - c96, 9u);
    CHECK_EQ(h_wait_cpuclock_120 - c120, 36u); // 3 pressed columns * 12 waits

    // Unchanged scan reports false but still pays recovery for pressed columns.
    c96 = h_wait_cpuclock_96;
    c120 = h_wait_cpuclock_120;
    CHECK_EQ(matrix_scan_custom(current), false);
    CHECK_EQ(h_wait_cpuclock_96 - c96, 9u);
    CHECK_EQ(h_wait_cpuclock_120 - c120, 36u);

    h_pressed[2][1] = false;
    h_pressed[3][6] = false;
    h_pressed[2][8] = false;
    c96 = h_wait_cpuclock_96;
    c120 = h_wait_cpuclock_120;
    CHECK_EQ(matrix_scan_custom(current), true);
    for (int r = 0; r < MATRIX_ROWS; ++r) {
        CHECK_EQ(current[r], 0);
    }
    CHECK_EQ(h_wait_cpuclock_96 - c96, 9u);
    CHECK_EQ(h_wait_cpuclock_120 - c120, 0u);
    CHECK_EQ(h_bad_wait_cpuclock, false);
    return 0;
}


static bool h_kb_keys_has(uint8_t keycode) {
    for (int i = 0; i < KEYBOARD_REPORT_KEYS; ++i) {
        if (keyboard_report->keys[i] == keycode) {
            return true;
        }
    }
    return false;
}

static bool h_nkro_has(uint8_t keycode) {
    if ((keycode >> 3) >= NKRO_REPORT_BITS) {
        return false;
    }
    return (nkro_report->bits[keycode >> 3] & (1u << (keycode & 7))) != 0;
}


// SYNTHETIC: BT stays 6KRO with the USB NKRO setting enabled (six-key cap);
// USB uses 6KRO or NKRO by setting, forces 6KRO in boot protocol, and never
// routes NKRO to the radio driver.
static int scenario_bt_6kro_and_usb_rollover(void) {
    CHECK(h_boot_connected(1, (1u << 2), 1u << SNOWFOX_WINDOWS) == 0);
    h_step();
    keymap_config.nkro = true; // saved USB rollover preference
    CHECK_EQ(host_can_send_nkro(), false); // BT stays 6KRO
    h_sync_scan_before_key();
    for (int i = 0; i < 7; ++i) {
        add_key_to_report((uint8_t)(KC_A + i)); // 7 keys, G must be dropped
    }
    h_send_keyboard_now();
    h_step();
    CHECK_EQ(h_unexpected_bt_nkro, 0);
    CHECK_EQ(keyboard_report->keys[0], KC_A);
    CHECK_EQ(keyboard_report->keys[5], KC_F);
    CHECK(!h_kb_keys_has((uint8_t)(KC_A + 6))); // 6KRO bound
    CHECK_EQ(h_tx_count > 0, true);
    const uint8_t six_a_f[7] = {0, KC_A, KC_B, KC_C, KC_D, KC_E, KC_F};
    CHECK(h_expect_hid(h_tx_count - 1, 1, six_a_f) == 0);
    CHECK_STR(h_host_text[1], "abcdef");

    // Release A and add G: released slot is reused, no duplicate/stale key.
    del_key_from_report(KC_A);
    add_key_to_report((uint8_t)(KC_A + 6));
    h_send_keyboard_now();
    h_step();
    CHECK(!h_kb_keys_has(KC_A));
    CHECK(h_kb_keys_has((uint8_t)(KC_A + 6)));
    const uint8_t g_b_f[7] = {0, KC_G, KC_B, KC_C, KC_D, KC_E, KC_F};
    CHECK(h_expect_hid(h_tx_count - 1, 1, g_b_f) == 0);
    CHECK_STR(h_host_text[1], "abcdefg");
    // A 7th held key while full is ignored by add_key_byte.
    add_key_to_report(KC_H);
    h_send_keyboard_now();
    h_step();
    CHECK(!h_kb_keys_has(KC_H));
    CHECK_STR(h_host_text[1], "abcdefg");
    CHECK_EQ(h_unexpected_bt_nkro, 0);

    // USB report protocol 6KRO.
    keymap_config.nkro = false;
    h_usb_attach();
    h_step();
    CHECK_EQ(h_active_host, CONNECTION_HOST_USB);
    CHECK(host_can_send_nkro());
    CHECK(!h_kb_keys_has(KC_A)); // clear_keyboard on driver switch
    CHECK(!h_nkro_has(KC_A));
    h_sync_scan_before_key();
    for (int i = 0; i < 7; ++i) {
        add_key_to_report((uint8_t)(KC_A + i));
    }
    h_send_keyboard_now();
    h_step();
    CHECK(h_usb_kb_event_count >= 1);
    h_usb_kb_event_t *last = &h_usb_kb_events[h_usb_kb_event_count - 1];
    CHECK_EQ(last->nkro, false);
    CHECK_EQ(last->key_count, 6);
    CHECK_EQ(last->keys6[0], KC_A);
    CHECK_EQ(last->keys6[5], KC_F);
    CHECK_STR(h_host_text[0], "abcdef");

    // Clear both buffers, then USB NKRO holds all seven keys.
    clear_keys_from_report();
    h_send_keyboard_now();
    h_step();
    CHECK_EQ(h_usb_kb_events[h_usb_kb_event_count - 1].key_count, 0);
    keymap_config.nkro = true;
    h_sync_scan_before_key();
    for (int i = 0; i < 7; ++i) {
        add_key_to_report((uint8_t)(KC_A + i));
    }
    h_send_keyboard_now();
    h_step();
    last = &h_usb_kb_events[h_usb_kb_event_count - 1];
    CHECK_EQ(last->nkro, true);
    CHECK_EQ(last->key_count, 7);
    for (int i = 0; i < 7; ++i) {
        CHECK(h_nkro_has((uint8_t)(KC_A + i)));
    }
    CHECK_EQ(keyboard_report->keys[0], 0); // NKRO uses the bitmap buffer
    CHECK_STR(h_host_text[0], "abcdefabcdefg");

    // USB boot protocol still forces 6KRO even with NKRO enabled.
    h_usb_protocol = USB_PROTOCOL_BOOT;
    CHECK_EQ(host_can_send_nkro(), false);
    clear_keys_from_report();
    h_send_keyboard_now();
    h_step();
    size_t nkro_events_before = 0;
    for (size_t i = 0; i < h_usb_kb_event_count; ++i) {
        if (h_usb_kb_events[i].nkro) {
            ++nkro_events_before;
        }
    }
    h_sync_scan_before_key();
    for (int i = 0; i < 7; ++i) {
        add_key_to_report((uint8_t)(KC_A + i));
    }
    h_send_keyboard_now();
    h_step();
    last = &h_usb_kb_events[h_usb_kb_event_count - 1];
    CHECK_EQ(last->nkro, false);
    CHECK_EQ(last->key_count, 6);
    size_t nkro_events_after = 0;
    for (size_t i = 0; i < h_usb_kb_event_count; ++i) {
        if (h_usb_kb_events[i].nkro) {
            ++nkro_events_after;
        }
    }
    CHECK_EQ(nkro_events_after, nkro_events_before);
    CHECK_EQ(h_unexpected_bt_nkro, 0);
    CHECK_EQ(h_count_discover(), 0);
    CHECK_EQ(h_unaddressed_hid_frames, 0);
    return 0;
}

// RECORDED (SNOWFOX.md v0.7.8 -> v0.7.9 report-level regression): a key
// pressed in 6KRO and released after the report format changes must be removed
// from both buffers; clear_keys_from_report() must also clear both. After
// returning to Bluetooth 6KRO, tapping B sends only B (never A+B or A).
static int scenario_doc_v078_v079_stale_report_release(void) {
    CHECK(h_boot_connected(1, (1u << 2), 1u << SNOWFOX_WINDOWS) == 0);
    h_step();
    keymap_config.nkro = true;
    h_usb_attach();
    h_step();
    CHECK_EQ(h_active_host, CONNECTION_HOST_USB);
    CHECK(host_can_send_nkro());

    // Regression: release dispatched while NKRO is active.
    add_key_byte(keyboard_report, KC_A);
    add_key_bit(nkro_report, KC_A);
    del_key_from_report(KC_A);
    CHECK(!h_kb_keys_has(KC_A));
    CHECK(!h_nkro_has(KC_A));
    // Regression: clear_keys_from_report() while NKRO is active leaves none.
    add_key_byte(keyboard_report, KC_B);
    add_key_bit(nkro_report, KC_B);
    clear_keys_from_report();
    CHECK(!h_kb_keys_has(KC_B));
    CHECK(!h_nkro_has(KC_B));
    // Inverse NKRO press -> 6KRO release clears the NKRO bit too.
    add_key_to_report(KC_C);
    CHECK(!h_kb_keys_has(KC_C));
    CHECK(h_nkro_has(KC_C));
    keymap_config.nkro = false;
    del_key_from_report(KC_C);
    CHECK(!h_kb_keys_has(KC_C));
    CHECK(!h_nkro_has(KC_C));
    clear_keys_from_report();

    // Return to Bluetooth 6KRO with no stale A; tap B -> only "b".
    keymap_config.nkro = true; // USB preference does not enable BT NKRO
    h_usb_detach();
    h_step();
    CHECK_EQ(h_active_host, CONNECTION_HOST_BLUETOOTH);
    CHECK_EQ(bluetooth_is_connected(), true);
    CHECK_EQ(host_can_send_nkro(), false);
    CHECK(!h_kb_keys_has(KC_A));
    CHECK(!h_nkro_has(KC_A));
    CHECK_STR(h_host_text[1], "");
    h_tap_key(KC_B);
    h_step();
    h_advance(30);
    CHECK_STR(h_host_text[1], "b");
    CHECK_STR(h_host_text[0], "");
    for (size_t i = 0; i < h_tx_count; ++i) {
        const h_tx_frame_t *f = &h_tx_log[i];
        if (f->length == 15 && memcmp(f->bytes, "AT+HID=", 7) == 0 && f->bytes[7] == 1) {
            CHECK(f->bytes[9] != KC_A && f->bytes[10] != KC_A && f->bytes[11] != KC_A &&
                  f->bytes[12] != KC_A && f->bytes[13] != KC_A && f->bytes[14] != KC_A);
        }
    }
    CHECK_EQ(h_unexpected_bt_nkro, 0);
    CHECK_EQ(h_unaddressed_hid_frames, 0);
    return 0;
}

// SYNTHETIC (Phase 08 regression; formerly the Phase 06 KNOWN FAILURE): a late
// stale +KEYBOARD:1 after slot 3 is confirmed sets current_slot=1 while
// selected_slot stays 3. service_link() must arm the same release-then-
// disconnect-then-reselect path a manual retry uses, automatically and without
// pairing or cross-host replay. Input during the recovery window is dropped and
// a six-frame neutral release burst precedes AT+DISCONN so no key sticks on the
// old host. Reverting the service_link recovery makes this scenario fail (no
// automatic AT+DISCONN), so the original defect stays detectable.
static int scenario_known_stale_slot_after_handoff(void) {
    CHECK(h_boot_connected(1, (1u << 2) | (1u << 6), 1u << SNOWFOX_WINDOWS) == 0);
    h_step();
    CHECK(h_select_slot_factory(3, 36, 50) == 0);
    CHECK_EQ(default_layer_state, (layer_state_t)(1u << SNOWFOX_MAC));
    h_tap_key(KC_A);
    h_advance(30);
    CHECK_STR(h_host_text[3], "a");
    CHECK_STR(h_host_text[1], "");

    uint32_t disconnects_before = h_count_disconnect();
    uint32_t slot_cmds_before = h_count_slot_cmds();
    uint32_t connects_before = h_count_connect_cmds();
    size_t marker = h_tx_count;
    h_feed_rx("+KEYBOARD:1\r\n"); // late stale old-slot event
    h_step();
    // The mismatch is detected and recovery is armed with no user gesture.
    CHECK_EQ(current_slot, 1);
    CHECK_EQ(selected_slot, 3);
    CHECK_EQ(action, RADIO_CONNECT);
    CHECK_EQ(addressing_slot, 0);
    CHECK_EQ(selected_link(), false);
    CHECK_EQ(bluetooth_is_connected(), false);
    CHECK_STR(snowfox_radio_status(), "Switching host");
    // Input is dropped safely; the stale event must not type on slot 1/3.
    h_tap_key(KC_B);
    CHECK_STR(h_host_text[3], "a");
    CHECK_STR(h_host_text[1], "");

    // Automatic release-then-disconnect: the neutral burst precedes the single
    // AT+DISCONN, exactly as a manual retry releases the old host first.
    size_t cursor = h_tx_count;
    uint32_t t_disc = 0;
    CHECK(h_wait_cmd("AT+DISCONN\r\n", &cursor, 100, &t_disc));
    CHECK_EQ(cursor - 1 - marker, 6);
    CHECK(h_expect_neutral_burst(marker) == 0);
    h_schedule_line_at(t_disc + 13, "+EVENT:0008", 0);
    uint32_t t_slot3 = 0;
    CHECK(h_wait_keyboard_cmd(3, &cursor, 100, &t_slot3));
    h_schedule_line_at(t_slot3 + 13, "+EVENT:0008", -1);
    h_schedule_line_at(t_slot3 + 36, "OK", -1);
    uint32_t t_conn = 0;
    CHECK(h_wait_cmd("AT+CONN\r\n", &cursor, 100, &t_conn));
    h_schedule_line_at(t_conn + 50, "+EVENT:0004", 3);
    CHECK(h_wait_connected(3, 200) == 1);
    CHECK(h_finish_reconnect_sync(2000) == 1);
    h_step();
    CHECK_EQ(current_slot, 3);
    CHECK_EQ(selected_slot, 3);
    CHECK_EQ(link, LINK_CONNECTED);
    CHECK_EQ(action, RADIO_NO_ACTION);
    CHECK(bluetooth_is_connected());
    h_tap_key(KC_C);
    h_advance(30);
    CHECK_STR(h_host_text[3], "ac");
    CHECK_STR(h_host_text[1], "");

    // Exactly one automatic disconnect/reselect; no pairing, no stray connect.
    CHECK_EQ(h_count_disconnect() - disconnects_before, 1);
    CHECK_EQ(h_count_slot_cmds() - slot_cmds_before, 1);
    CHECK_EQ(h_count_connect_cmds() - connects_before, 1);
    CHECK_EQ(h_count_discover(), 0);
    CHECK_EQ(h_unaddressed_hid_frames, 0);
    return 0;
}

// SYNTHETIC: VIA host-profile EEPROM writes preserve other preference bits,
// reject invalid inputs and failed readback, apply live to the active host,
// and manual profile selection persists only while USB is active.
static int scenario_host_profiles_persistence(void) {
    h_boot_connected(1, 0x21, 1u << SNOWFOX_WINDOWS); // USB Mac, slot1 Remember, slot2 Windows
    h_step();
    CHECK_EQ(host_profiles, 0x21);
    CHECK_EQ(active_host, 1); // profiles.c host index for slot 1
    CHECK_EQ(snowfox_host_profile_get(0), 1);
    CHECK_EQ(snowfox_host_profile_get(1), 0);
    CHECK_EQ(snowfox_host_profile_get(2), 2);
    CHECK_EQ(h_eeprom_user, SNOWFOX_VIA_SETTINGS | 0x21);
    CHECK_EQ(default_layer_state, (layer_state_t)(1u << SNOWFOX_WINDOWS));

    // Setting slot 1 to Mac updates EEPROM and applies live to active host.
    CHECK_EQ(snowfox_host_profile_set(1, 1), true);
    CHECK_EQ(host_profiles, 0x25);
    CHECK_EQ(h_eeprom_user, SNOWFOX_VIA_SETTINGS | 0x25);
    CHECK_EQ(default_layer_state, (layer_state_t)(1u << SNOWFOX_MAC));
    CHECK_EQ(h_eeconfig_default_writes, 0);
    // Invalid host or preference rejected without writes.
    uint32_t writes = h_eeconfig_user_writes;
    CHECK_EQ(snowfox_host_profile_set(4, 1), false);
    CHECK_EQ(snowfox_host_profile_set(0, 3), false);
    CHECK_EQ(host_profiles, 0x25);
    CHECK_EQ(h_eeconfig_user_writes, writes);

    // Failed EEPROM readback reverts the call and keeps old profiles.
    h_eeprom_user_write_fail = true;
    CHECK_EQ(snowfox_host_profile_set(2, 1), false);
    CHECK_EQ(host_profiles, 0x25);
    CHECK_EQ(h_eeprom_user, SNOWFOX_VIA_SETTINGS | 0x25);
    CHECK_EQ(h_eeconfig_user_writes, writes + 1);
    h_eeprom_user_write_fail = false;
    CHECK_EQ(snowfox_host_profile_set(2, 1), true); // slot 2 Windows -> Mac
    CHECK_EQ(host_profiles, 0x15);
    CHECK_EQ(h_eeprom_user, SNOWFOX_VIA_SETTINGS | 0x15);
    CHECK_EQ(default_layer_state, (layer_state_t)(1u << SNOWFOX_MAC));

    // On USB, active host is profiles USB_PROFILE (0); fixed Mac applies.
    h_usb_attach();
    h_step();
    CHECK_EQ(active_host, 0);
    CHECK_EQ(default_layer_state, (layer_state_t)(1u << SNOWFOX_MAC));
    CHECK_EQ(h_eeprom_default_layer, (layer_state_t)(1u << SNOWFOX_WINDOWS));
    // Changing USB preference to Remember re-applies the saved default layer.
    CHECK_EQ(snowfox_host_profile_set(0, 0), true);
    CHECK_EQ(host_profiles, 0x14);
    CHECK_EQ(default_layer_state, (layer_state_t)(1u << SNOWFOX_WINDOWS));
    // Manual profile select persists on USB.
    uint32_t default_writes = h_eeconfig_default_writes;
    snowfox_profile_select(SNOWFOX_MAC);
    CHECK_EQ(default_layer_state, (layer_state_t)(1u << SNOWFOX_MAC));
    CHECK_EQ(h_eeprom_default_layer, (layer_state_t)(1u << SNOWFOX_MAC));
    CHECK_EQ(h_eeconfig_default_writes, default_writes + 1);
    // On Bluetooth, manual profile select is temporary.
    h_usb_detach();
    h_step();
    CHECK_EQ(active_host, 1);
    CHECK_EQ(default_layer_state, (layer_state_t)(1u << SNOWFOX_MAC));
    snowfox_profile_select(SNOWFOX_WINDOWS);
    CHECK_EQ(default_layer_state, (layer_state_t)(1u << SNOWFOX_WINDOWS));
    CHECK_EQ(h_eeprom_default_layer, (layer_state_t)(1u << SNOWFOX_MAC));
    CHECK_EQ(h_eeconfig_default_writes, default_writes + 1);
    CHECK_EQ(h_count_discover(), 0);
    CHECK_EQ(h_unaddressed_hid_frames, 0);
    return 0;
}

typedef struct {
    const char *name;
    int (*func)(void);
    bool expected_pass;
} h_scenario_t;

// SYNTHETIC: The radio may drain and disconnect while a host misses releases.
static int scenario_storage_fault_radio_requires_confirmation(void) {
    CHECK(h_boot_connected(1, 0, 1u << SNOWFOX_WINDOWS) == 0);
    h_mods = MOD_LSFT;
    h_key_press(KC_A);
    h_step();
    host_consumer_send(0xcd);
    h_step();
    host_system_send(0x82);
    h_step();
    CHECK_EQ(h_host_last_mods[1], MOD_LSFT);
    CHECK(h_host_down[1][KC_A]);
    CHECK_EQ(h_host_last_consumer[1], 0xcd);
    CHECK_EQ(h_host_last_system[1], 0x81);

    h_key_press(KC_B); // Stale input queued before the fault.
    size_t start = h_tx_count;
    uint32_t writes = h_eeconfig_kb_writes;
    h_storage_fault = true;
    h_drop_report_delivery = true;
    h_uart_tx_used = H_UART_CAPACITY;
    CHECK(!snowfox_radio_recovery_task());
    CHECK_EQ(h_tx_count, start);
    h_uart_drain_per_tick = H_UART_CAPACITY;
    for (unsigned tick = 0; tick < 8; ++tick) {
        h_step();
        CHECK(!snowfox_radio_recovery_task());
    }
    CHECK(h_expect_neutral_burst(start) == 0);
    CHECK_EQ(h_tx_count, start + 7);
    CHECK(h_frame_equals_cmd(&h_tx_log[start + 6], "AT+DISCONN\r\n"));
    // A real UART event still leaves delivery uncertain. This fixture avoids
    // its usual implicit host key clear on a simulated link tear-down.
    h_feed_rx("+EVENT:0008\r\n");
    h_advance(40);
    CHECK(snowfox_radio_recovery_task());
    CHECK(!h_pin_high[RADIO_RESET]);
    CHECK(snowfox_radio_recovery_needs_confirmation());
    CHECK_EQ(h_host_last_mods[1], MOD_LSFT);
    CHECK(h_host_down[1][KC_A]);
    CHECK_EQ(h_host_last_consumer[1], 0xcd);
    CHECK_EQ(h_host_last_system[1], 0x81);
    CHECK_EQ(h_eeconfig_kb_writes, writes);
    CHECK_EQ(h_tx_count, start + 7);
    return 0;
}

// SYNTHETIC: UART stays full throughout the recovery wait.
static int scenario_storage_fault_radio_stall(void) {
    CHECK(h_boot_connected(1, 0, 1u << SNOWFOX_WINDOWS) == 0);
    h_key_press(KC_A);
    h_step();
    h_storage_fault = true;
    h_uart_tx_used = H_UART_CAPACITY;
    h_uart_drain_per_tick = 0;
    const size_t start = h_tx_count;
    const uint32_t writes = h_eeconfig_kb_writes;
    CHECK(!snowfox_radio_recovery_task());
    h_advance(119);
    CHECK(!snowfox_radio_recovery_task());
    h_step();
    CHECK(snowfox_radio_recovery_task());
    CHECK(snowfox_radio_recovery_needs_confirmation());
    CHECK(!h_pin_high[RADIO_RESET]);
    CHECK_EQ(h_tx_count, start);
    CHECK_EQ(h_eeconfig_kb_writes, writes);
    return 0;
}

static const h_scenario_t h_scenarios[] = {
    {"doc_v086_slot_handoff_timing", scenario_doc_v086_slot_handoff_timing, true},
    {"slot_reply_exact_keyboard_fragment", scenario_slot_reply_exact_keyboard_fragment, true},
    {"slot_reply_bare_ok_fallback", scenario_slot_reply_bare_ok_fallback, true},
    {"slot_reply_out_of_order_ok_then_event", scenario_slot_reply_out_of_order_ok_then_event, true},
    {"slot_reply_duplicate_acks", scenario_slot_reply_duplicate_acks, true},
    {"slot_reply_missing_ack_retry_and_recovery", scenario_slot_reply_missing_ack_retry_and_recovery, true},
    {"slot_reply_wrong_slot_stale_then_retry", scenario_slot_reply_wrong_slot_stale_then_retry, true},
    {"slot_reply_truncated_and_malformed", scenario_slot_reply_truncated_and_malformed, true},
    {"uart_backpressure_all_or_nothing", scenario_uart_backpressure_all_or_nothing, true},
    {"queue_saturation_resync_neutral_latest", scenario_queue_saturation_resync_neutral_latest, true},
    {"macro_burst_reaches_host", scenario_macro_burst_reaches_host, true},
    {"macro_delay_keeps_its_place", scenario_macro_delay_keeps_its_place, true},
    {"macro_burst_stalled_uart_is_bounded", scenario_macro_burst_stalled_uart_is_bounded, true},
    {"reports_keyboard_consumer_system_and_repeat", scenario_reports_keyboard_consumer_system_and_repeat, true},
    {"reconnect_sync_held_modifier_release", scenario_reconnect_sync_held_modifier_release, true},
    {"reconnect_sync_backpressure", scenario_reconnect_sync_backpressure, true},
    {"doc_v083_reconnect_retest", scenario_doc_v083_reconnect_retest, true},
    {"manual_disconnect_and_release_order", scenario_manual_disconnect_and_release_order, true},
    {"paused_restart_and_recovery", scenario_paused_restart_and_recovery, true},
    {"missing_host_backoff_and_retry_cap", scenario_missing_host_backoff_and_retry_cap, true},
    {"connect_timeout_and_retry", scenario_connect_timeout_and_retry, true},
    {"keypress_resets_retry_delay", scenario_keypress_resets_retry_delay, true},
    {"manual_disconnect_missing_ack_and_recovery", scenario_manual_disconnect_missing_ack_and_recovery, true},
    {"pairing_hold_boundary_and_no_accidental_pairing", scenario_pairing_hold_boundary_and_no_accidental_pairing, true},
    {"pair_start_timeout", scenario_pair_start_timeout, true},
    {"pairing_timeout_60s", scenario_pairing_timeout_60s, true},
    {"profiles_and_usb_priority_handoff", scenario_profiles_and_usb_priority_handoff, true},
    {"explicit_bluetooth_over_usb", scenario_explicit_bluetooth_over_usb, true},
    {"rapid_mac_windows_mac_cluster", scenario_rapid_mac_windows_mac_cluster, true},
    {"usb_arrival_during_switch", scenario_usb_arrival_during_switch, true},
    {"usb_priority_boot_and_departure_restore", scenario_usb_priority_boot_and_departure_restore, true},
    {"usb_departure_during_switch", scenario_usb_departure_during_switch, true},
    {"rollover_32bit_settle_and_connect", scenario_rollover_32bit_settle_and_connect, true},
    {"rollover_32bit_boot_and_feedback", scenario_rollover_32bit_boot_and_feedback, true},
    {"rollover_16bit_hold_sync_wrap", scenario_rollover_16bit_hold_sync_wrap, true},
    {"suspend_wake_and_keypress", scenario_suspend_wake_and_keypress, true},
    {"macro_pause_after_first_key", scenario_macro_pause_after_first_key, true},
    {"board_unplug_reads_active", scenario_board_unplug_reads_active, true},
    {"board_unplug_reads_suspended", scenario_board_unplug_reads_suspended, true},
    {"board_unplug_flickers", scenario_board_unplug_flickers, true},
    {"unplugged_looks_asleep_loses_no_key", scenario_unplugged_looks_asleep_loses_no_key, true},
    {"matrix_scan_gpio", scenario_matrix_scan_gpio, true},
    {"bt_6kro_and_usb_rollover", scenario_bt_6kro_and_usb_rollover, true},
    {"doc_v078_v079_stale_report_release", scenario_doc_v078_v079_stale_report_release, true},
    {"host_profiles_persistence", scenario_host_profiles_persistence, true},
    {"known_stale_slot_after_handoff", scenario_known_stale_slot_after_handoff, true},
    {"storage_fault_radio_requires_confirmation", scenario_storage_fault_radio_requires_confirmation, true},
    {"storage_fault_radio_stall", scenario_storage_fault_radio_stall, true},
};

static const size_t h_scenario_count = sizeof(h_scenarios) / sizeof(h_scenarios[0]);

int main(int argc, char **argv) {
    if (argc == 3 && strcmp(argv[1], "--run") == 0) {
        for (size_t i = 0; i < h_scenario_count; ++i) {
            if (strcmp(argv[2], h_scenarios[i].name) == 0) {
                h_scenario_name = h_scenarios[i].name;
                int rc = h_scenarios[i].func();
                printf("scenario %s: %s\n", h_scenario_name, rc == 0 ? "PASS" : "FAIL");
                if (rc != 0) {
                    h_dump_tx("final");
                }
                fflush(stdout);
                return rc == 0 ? 0 : 1;
            }
        }
        fprintf(stderr, "unknown scenario: %s\n", argv[2]);
        return 2;
    }
    if (argc != 1) {
        fprintf(stderr, "usage: %s [--run <scenario>]\n", argv[0]);
        return 2;
    }
    int overall = 0;
    for (size_t i = 0; i < h_scenario_count; ++i) {
        const h_scenario_t *sc = &h_scenarios[i];
        fflush(stdout);
        pid_t pid = fork();
        if (pid < 0) {
            fprintf(stderr, "fork failed: %s\n", strerror(errno));
            return 2;
        }
        if (pid == 0) {
            h_scenario_name = sc->name;
            int rc = sc->func();
            if (rc != 0 && sc->expected_pass) {
                h_dump_tx("final");
            }
            fflush(stdout);
            _exit(rc == 0 ? 0 : 1);
        }
        int status = 0;
        if (waitpid(pid, &status, 0) < 0) {
            fprintf(stderr, "waitpid failed: %s\n", strerror(errno));
            return 2;
        }
        bool child_ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
        if (sc->expected_pass) {
            if (child_ok) {
                printf("PASS %s\n", sc->name);
            } else {
                printf("FAIL %s\n", sc->name);
                overall = 1;
            }
        } else {
            if (child_ok) {
                printf("UNEXPECTED-PASS %s (known-failure reproducer now passes; update classification)\n", sc->name);
                overall = 1;
            } else {
                printf("KNOWN-FAIL %s (reproducible; excluded from pass gate)\n", sc->name);
            }
        }
        fflush(stdout);
    }
    printf("handoff replay suite: %s (%zu scenarios)\n", overall == 0 ? "PASS" : "FAIL", h_scenario_count);
    return overall;
}

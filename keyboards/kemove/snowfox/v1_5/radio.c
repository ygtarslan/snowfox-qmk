// SPDX-License-Identifier: GPL-2.0-or-later
#include "quantum.h"
#include "bluetooth.h"
#include "connection.h"
#include "host.h"
#include "radio.h"
#include "snowfox.h"
#include "usb_main.h"
#include "usb_util.h"

enum {
    RADIO_RESET = A23,
    RADIO_RX = B26,
    RADIO_TX = B27,
    STARTUP_MS = 12,
    RATE_CHANGE_MS = 45,
    RADIO_SETTLE_MS = 1800,
    SLOT_SETTLE_MS = 650,
    DISCONNECT_RETRY_MS = 900,
    DISCONNECT_TIMEOUT_MS = 2500,
    PAIR_HOLD_MS = 3000,
    LINK_TIMEOUT_MS = 12000,
    PAIR_TIMEOUT_MS = 60000,
    RETRY_MIN_MS = 3000,
    RETRY_MAX_MS = 48000,
    FEEDBACK_MS = 1600,
    RELEASE_REPEAT_MS = 24,
    REPORT_QUEUE_SIZE = 8,
    BURST_PACE_MS = 4,   // Minimum spacing of frames forced out of a full queue.
    BURST_STALL_MS = 12, // Longest wait for the UART before resynchronizing.
    RX_LIMIT_PER_SCAN = 32,
};


_Static_assert(PAIR_HOLD_MS == SNOWFOX_PAIR_HOLD_MS, "The pairing hold cue must match the pairing hold");

enum phase { RADIO_STARTUP, RADIO_SWITCH_RATE, RADIO_READY };
enum link_state { LINK_IDLE, LINK_CONNECTING, LINK_START_PAIR, LINK_PAIRING, LINK_CONNECTED, LINK_DISCONNECTING };
enum radio_action { RADIO_NO_ACTION, RADIO_CONNECT, RADIO_PAIR, RADIO_DISCONNECT };
enum slot_reply { SLOT_REPLY_OTHER, SLOT_REPLY_EXPECT_DISCONNECT, SLOT_REPLY_EXPECT_OK, SLOT_REPLY_DISCONNECT_OK };
enum report_kind { KEYBOARD, CONSUMER, SYSTEM, REPORT_KINDS };

typedef struct {
    uint8_t kind;
    uint8_t data[1 + KEYBOARD_REPORT_KEYS];
} radio_report_t;

static const SerialConfig boot_uart = {.speed = 9600};
static const SerialConfig report_uart = {.speed = 115200};
static enum phase phase;
static enum link_state link;
static enum radio_action action;
static enum slot_reply slot_reply;
static uint32_t phase_since;
static uint32_t link_since;
static uint32_t retry_since;
static uint16_t retry_delay = RETRY_MIN_MS;
static uint8_t current_slot;
static uint8_t selected_slot;
static uint8_t addressing_slot;
static uint8_t host_leds;
static uint8_t held_slot;
static bool slot_acknowledged;
static bool slot_confirmed;
static bool slot_retried;
static bool disconnect_acknowledged;
static bool disconnect_needs_event;
static bool disconnect_retried;
static bool user_paused;
static bool handoff_failed;
static bool restore_selection;
static bool manual_host_switch;
static uint32_t slot_since;
static uint32_t feedback_since;
static uint16_t slot_pressed_at;
static snowfox_radio_light_t feedback;
// Lighting metadata only: whether the attempt in progress, and the feedback it
// produced, came from the radio's own reconnect logic rather than a user request.
static bool automatic_attempt;
static bool feedback_automatic;

static char rx[32];
static uint8_t rx_size;
static bool rx_truncated;

static radio_report_t queue[REPORT_QUEUE_SIZE];
static radio_report_t latest[REPORT_KINDS];
static uint8_t queue_head;
static uint8_t queue_size;
static bool resync;
// Reports submitted since the last task pass: two or more mean QMK is replaying
// a macro inside one key event.
static bool burst_open;
static bool burst_stalled;
static uint16_t report_sent_at;
static uint8_t repeat_pending;
static uint16_t repeat_since[REPORT_KINDS];
static uint8_t reconnect_sync_step;
static uint16_t reconnect_sync_since;

#ifdef EEPROM_DRIVER_FAULT_RECOVERY
#    include "drivers/eeprom/eeprom_fault.h"
// The radio cannot confirm delivery to the host. Remember that it may
// own input even if it subsequently reports idle or USB becomes active.
static uint8_t last_radio_report_slot;
static bool radio_may_hold_input;
#endif

static bool wireless_allowed(void) {
    connection_host_t host = connection_get_host_raw();
    return host == CONNECTION_HOST_BLUETOOTH ||
           (host == CONNECTION_HOST_AUTO && !usb_connected_state());
}

static bool selected_link(void) {
    return phase == RADIO_READY && link == LINK_CONNECTED && action == RADIO_NO_ACTION && !addressing_slot &&
           (!selected_slot || selected_slot == current_slot) && !user_paused && !handoff_failed;
}

static void show_feedback(snowfox_radio_light_t signal) {
    feedback = signal;
    feedback_automatic = automatic_attempt;
    feedback_since = timer_read32();
}

static void save_selection(void) {
    const uint32_t settings = eeconfig_read_kb();
#ifdef VIA_ENABLE
    // Keep an interrupted keymap migration journal intact until VIA can resume it.
    if (!snowfox_settings_valid(settings)) {
        return;
    }
#endif
    const uint32_t preferences = settings & (SNOWFOX_SETTINGS_BITS & ~SNOWFOX_RADIO_SELECTION_BITS);
    eeconfig_update_kb(SNOWFOX_RADIO_SETTINGS | preferences | selected_slot | (user_paused ? 4u : 0u));
}

static bool uart_send(const uint8_t *packet, uint8_t length) {
    // All-or-nothing UART enqueue. A partial AT/HID packet breaks framing.
    chSysLock();
    bool accepted = oqGetEmptyI(&SD1.oqueue) >= length;
    if (accepted) {
        sdWriteI(&SD1, packet, length);
    }
    chSysUnlock();
    return accepted;
}

#define SEND_COMMAND(command) uart_send((const uint8_t *)(command), sizeof(command) - 1)

static void reset_reports(void) {
    queue_head = 0;
    queue_size = 0;
    repeat_pending = 0;
    reconnect_sync_step = 0;
    for (uint8_t i = 0; i < REPORT_KINDS; ++i) {
        latest[i] = (radio_report_t){.kind = i};
    }
    resync = link == LINK_CONNECTED;
}

static bool send_radio_report(const radio_report_t *report) {
    static const uint8_t payload_size[] = {7, 6, 1};
    uint8_t frame[15] = {'A', 'T', '+', 'H', 'I', 'D', '=', report->kind + 1};
    memcpy(frame + 8, report->data, payload_size[report->kind]);
    return uart_send(frame, 8 + payload_size[report->kind]);
}

static bool send_queue_head(void) {
    if (!queue_size || !send_radio_report(&queue[queue_head])) {
        return false;
    }
    queue_head = (queue_head + 1) % REPORT_QUEUE_SIZE;
    --queue_size;
    report_sent_at = timer_read();
    return true;
}

// QMK replays a whole macro inside one key event, so bluetooth_task() cannot
// drain the queue meanwhile. Send the oldest report here, paced for the module.
static bool send_paced(void) {
    for (uint8_t waited = 0; waited <= BURST_STALL_MS; ++waited) {
        if (timer_elapsed(report_sent_at) >= BURST_PACE_MS && send_queue_head()) {
            return true;
        }
        wait_ms(1);
    }
    return false;
}

static void queue_report(radio_report_t report) {
    // Once a resync is pending it replaces the queue, so waiting is pointless.
    if (queue_size == REPORT_QUEUE_SIZE && (resync || !send_paced())) {
        queue_head = 0;
        queue_size = 0;
        resync = true;
        return;
    }
    queue[(queue_head + queue_size) % REPORT_QUEUE_SIZE] = report;
    ++queue_size;
}

static void service_reports(void) {
    if (resync) {
        resync = false;
        queue_head = 0;
        queue_size = 0;
        for (uint8_t i = 0; i < REPORT_KINDS; ++i) {
            queue_report((radio_report_t){.kind = i});
            queue_report(latest[i]);
        }
    }

    for (uint8_t kind = 0; kind < REPORT_KINDS; ++kind) {
        if ((repeat_pending & (1u << kind)) && timer_elapsed(repeat_since[kind]) >= RELEASE_REPEAT_MS) {
            repeat_pending &= ~(1u << kind);
            queue_report(latest[kind]);
        }
    }

    send_queue_head();
}

static void service_reconnect_sync(void) {
    // The host may start receiving HID reports after the module announces the link.
    // Resend the live state with spacing, so a held key stays held and a tap stays released.
    static const uint16_t intervals[] = {100, 200, 450};
    if (!bluetooth_is_connected()) {
        reconnect_sync_step = 0;
        return;
    }
    if (!reconnect_sync_step) {
        reconnect_sync_step = 1;
        reconnect_sync_since = timer_read();
        return;
    }
    if (reconnect_sync_step <= ARRAY_SIZE(intervals) &&
        timer_elapsed(reconnect_sync_since) >= intervals[reconnect_sync_step - 1] &&
        send_radio_report(&latest[KEYBOARD])) {
        ++reconnect_sync_step;
        reconnect_sync_since = timer_read();
    }
}

static void change_link(enum link_state next) {
    if (link == next) {
        return;
    }
    enum link_state previous = link;
    link = next;
    link_since = timer_read32();
    if (action != RADIO_CONNECT && !addressing_slot && (next == LINK_CONNECTED || next == LINK_IDLE)) {
        manual_host_switch = false;
    }
    if (next == LINK_CONNECTED || previous == LINK_CONNECTED) {
        host_leds = 0;
        reset_reports();
    }
    if (next == LINK_CONNECTED) {
        retry_delay = RETRY_MIN_MS;
        if (selected_link()) {
            show_feedback(RADIO_LIGHT_CONNECTED);
        }
    } else if (next == LINK_IDLE) {
        retry_since = link_since;
    }
}

static int hex_digit(char input) {
    if (input >= '0' && input <= '9') {
        return input - '0';
    }
    if ((input | 0x20) >= 'a' && (input | 0x20) <= 'f') {
        return (input | 0x20) - 'a' + 10;
    }
    return -1;
}

static int hex_field(const char *text) {
    int value = 0;
    uint8_t digits = 0;
    // The factory radio can zero-pad byte values to four hexadecimal digits.
    for (; *text; ++text) {
        int digit = hex_digit(*text);
        if (digit < 0 || ++digits > 4 || value > 0x0F) {
            return -1;
        }
        value = value * 16 + digit;
    }
    return digits ? value : -1;
}

static void radio_line(const char *line) {
    const bool ok = !strcmp(line, "OK");
    if (slot_reply == SLOT_REPLY_EXPECT_DISCONNECT) {
        slot_reply = !strncmp(line, "+EVENT:", 7) && hex_field(line + 7) == 0x08 ? SLOT_REPLY_EXPECT_OK : SLOT_REPLY_OTHER;
    } else if (slot_reply != SLOT_REPLY_OTHER) {
        slot_reply = slot_reply == SLOT_REPLY_EXPECT_OK && ok ? SLOT_REPLY_DISCONNECT_OK : SLOT_REPLY_OTHER;
    }

    if (ok) {
        if (addressing_slot) {
            slot_acknowledged = true;
        }
        if (link == LINK_DISCONNECTING) {
            disconnect_acknowledged = true;
        }
    } else if (!strncmp(line, "+KEYBOARD:", 10)) {
        uint8_t slot = line[10] - '0';
        if (slot >= 1 && slot <= 3 && !line[11]) {
            current_slot = slot;
            if (addressing_slot) {
                slot_confirmed = slot == addressing_slot;
                slot_acknowledged = slot_confirmed;
            }
        }
    } else if (!strncmp(line, "+LEDPAGE:", 9)) {
        int value = hex_field(line + 9);
        if (value >= 0) {
            host_leds = value;
        }
    } else if (!strncmp(line, "+EVENT:", 7)) {
        int event = hex_field(line + 7);
        if (event < 0) {
            return;
        }
        if (link == LINK_DISCONNECTING) {
            if (event == 0x04) {
                // Paging may have completed just as we sent the disconnect command.
                disconnect_needs_event = true;
            }
            if (event == 0x08 || event == 0x01) {
                handoff_failed = false;
                change_link(LINK_IDLE);
                if (user_paused) {
                    show_feedback(RADIO_LIGHT_DISCONNECTED);
                }
            }
            return;
        }

        // A slot selection can briefly reconnect its old bond before discovery starts.
        if (link == LINK_START_PAIR && event != 0x02) {
            return;
        }
        switch (event) {
            case 0x01: // Module ready or a connection attempt ended.
            case 0x08: // Disconnected.
                if (link != LINK_PAIRING) {
                    if (link == LINK_CONNECTING && !addressing_slot && action == RADIO_NO_ACTION) {
                        show_feedback(RADIO_LIGHT_FAILED);
                    }
                    change_link(LINK_IDLE);
                }
                break;
            case 0x02:
                change_link(LINK_PAIRING);
                break;
            case 0x04:
                if (link != LINK_CONNECTING && action == RADIO_NO_ACTION && !addressing_slot) {
                    automatic_attempt = true; // the module reconnected on its own
                }
                if (!addressing_slot || slot_acknowledged) {
                    // The module can confirm a reconnect without reporting the earlier drop.
                    reconnect_sync_step = 0;
                    change_link(LINK_CONNECTED);
                }
                break;
            case 0x40:
                if (link != LINK_PAIRING) {
                    if (link != LINK_CONNECTING && action == RADIO_NO_ACTION && !addressing_slot) {
                        automatic_attempt = true; // unsolicited paging
                    }
                    change_link(LINK_CONNECTING);
                }
                break;
        }
    }
}

static void drain_radio_rx(void) {
    for (uint8_t count = 0; count < RX_LIMIT_PER_SCAN; ++count) {
        msg_t value = sdGetTimeout(&SD1, TIME_IMMEDIATE);
        if (value < 0) {
            break;
        }
        if (value == '\r' || value == '\n') {
            if (rx_size && !rx_truncated) {
                rx[rx_size] = '\0';
                radio_line(rx);
            } else if (rx_truncated) {
                slot_reply = SLOT_REPLY_OTHER;
            }
            rx_size = 0;
            rx_truncated = false;
        } else if (rx_size + 1 < sizeof(rx)) {
            rx[rx_size++] = value;
        } else {
            rx_truncated = true;
        }
    }
}

static void fail_handoff(void) {
    action = RADIO_NO_ACTION;
    manual_host_switch = false;
    handoff_failed = true;
    if (link != LINK_CONNECTED) {
        change_link(LINK_IDLE);
    }
    show_feedback(RADIO_LIGHT_FAILED);
}

static bool start_disconnect(void) {
    if (!SEND_COMMAND("AT+DISCONN\r\n")) {
        return false;
    }
    disconnect_needs_event = link == LINK_CONNECTED;
    disconnect_acknowledged = false;
    disconnect_retried = false;
    change_link(LINK_DISCONNECTING);
    return true;
}

static bool send_slot_command(uint8_t slot) {
    uint8_t command[] = "AT+KEYBOARD=1\r\n";
    command[12] = '0' + slot;
    if (!uart_send(command, sizeof(command) - 1)) {
        return false;
    }
    addressing_slot = slot;
    slot_acknowledged = false;
    slot_confirmed = false;
    slot_reply = SLOT_REPLY_OTHER;
    slot_since = timer_read32();
    return true;
}

static void service_action(void) {
    if (action == RADIO_DISCONNECT) {
        if (link == LINK_IDLE && !handoff_failed) {
            action = RADIO_NO_ACTION;
            show_feedback(RADIO_LIGHT_DISCONNECTED);
        } else if (start_disconnect()) {
            action = RADIO_NO_ACTION;
        }
        return;
    }

    if (handoff_failed || (current_slot != selected_slot && link != LINK_IDLE) ||
        (action == RADIO_CONNECT && (link == LINK_START_PAIR || link == LINK_PAIRING))) {
        start_disconnect();
        return;
    }

    if (current_slot != selected_slot) {
        if (send_slot_command(selected_slot)) {
            slot_retried = false;
            if (action == RADIO_CONNECT && !rx_size && !rx_truncated) {
                slot_reply = SLOT_REPLY_EXPECT_DISCONNECT;
            }
        }
        return;
    }

    if (action == RADIO_PAIR) {
        if (SEND_COMMAND("AT+DISCOVER\r\n")) {
            action = RADIO_NO_ACTION;
            change_link(LINK_START_PAIR);
        }
        return;
    }

    if (link == LINK_CONNECTED || link == LINK_CONNECTING) {
        action = RADIO_NO_ACTION;
        if (selected_link()) {
            manual_host_switch = false;
            show_feedback(RADIO_LIGHT_CONNECTED);
        }
    } else if (SEND_COMMAND("AT+CONN\r\n")) {
        action = RADIO_NO_ACTION;
        retry_delay = RETRY_MIN_MS;
        change_link(LINK_CONNECTING);
    }
}

static void service_link(void) {
    if (timer_elapsed32(phase_since) < RADIO_SETTLE_MS) {
        return;
    }
    if (link == LINK_DISCONNECTING) {
        const uint32_t elapsed = timer_elapsed32(link_since);
        if (!disconnect_needs_event && disconnect_acknowledged && elapsed >= SLOT_SETTLE_MS) {
            handoff_failed = false;
            change_link(LINK_IDLE);
            if (user_paused) {
                show_feedback(RADIO_LIGHT_DISCONNECTED);
            }
        } else if (elapsed >= DISCONNECT_TIMEOUT_MS) {
            fail_handoff();
        } else if (!disconnect_retried && elapsed >= DISCONNECT_RETRY_MS && SEND_COMMAND("AT+DISCONN\r\n")) {
            disconnect_retried = true;
        }
        return;
    }

    if (addressing_slot) {
        // The factory radio replies with a disconnect event followed by OK on a slot change.
        // Accept that sequence only on the first attempt for the current connect request.
        const bool ready = slot_confirmed || (slot_reply == SLOT_REPLY_DISCONNECT_OK && link == LINK_IDLE);
        const bool settle_early = ready && action == RADIO_CONNECT && addressing_slot == selected_slot;
        if (!settle_early && timer_elapsed32(slot_since) < SLOT_SETTLE_MS) {
            return;
        }
        if (!slot_acknowledged) {
            // Retry the same selection to preserve the ordering of later user requests.
            if (!slot_retried && send_slot_command(addressing_slot)) {
                slot_retried = true;
                return;
            }
            addressing_slot = 0;
            fail_handoff();
            return;
        }
        current_slot = addressing_slot;
        addressing_slot = 0;
        slot_reply = SLOT_REPLY_OTHER;
    }

    if (restore_selection && wireless_allowed()) {
        restore_selection = false;
        if (current_slot != selected_slot) {
            automatic_attempt = true; // saved selection restored without a key
            action = RADIO_CONNECT;
        }
    }

    // A late stale +KEYBOARD:n can leave current_slot on the previous host while
    // the selected slot stays confirmed, dropping input until a user retry. Arm
    // the same release-then-disconnect-then-reselect path a manual retry uses.
    // Return so service_reports drains the neutral release burst before the
    // disconnect; never pair, retry blindly or replay across hosts.
    if (action == RADIO_NO_ACTION && selected_slot && current_slot != selected_slot &&
        link == LINK_CONNECTED && !addressing_slot && !user_paused && !handoff_failed) {
        automatic_attempt = true;
        reset_reports();
        action = RADIO_CONNECT;
        return;
    }

    if (action != RADIO_NO_ACTION) {
        service_action();
        return;
    }

    if (user_paused || handoff_failed) {
        if (link != LINK_IDLE) {
            start_disconnect();
        }
        return;
    }

    const uint32_t elapsed = timer_elapsed32(link_since);
    if ((link == LINK_START_PAIR && elapsed >= LINK_TIMEOUT_MS) ||
        (link == LINK_PAIRING && elapsed >= PAIR_TIMEOUT_MS)) {
        if (start_disconnect()) {
            show_feedback(RADIO_LIGHT_FAILED);
        }
        return;
    }
    if (link == LINK_CONNECTING && elapsed >= LINK_TIMEOUT_MS) {
        change_link(LINK_IDLE);
        show_feedback(RADIO_LIGHT_FAILED);
    }

    if (link == LINK_IDLE && wireless_allowed() && !restore_selection &&
        (!selected_slot || selected_slot == current_slot) &&
        timer_elapsed32(retry_since) >= retry_delay && SEND_COMMAND("AT+CONN\r\n")) {
        automatic_attempt = true;
        change_link(LINK_CONNECTING);
        retry_delay = MIN(RETRY_MAX_MS, retry_delay * 2u);
    }
}

void bluetooth_init(void) {
    const uint32_t saved = eeconfig_read_kb();
    if (snowfox_settings_valid(saved)) {
        selected_slot = saved & 3u;
        user_paused = (saved & 4u) != 0;
        restore_selection = selected_slot && !user_paused;
    }
    palSetLineMode(RADIO_RX, MODE_FUNC_ALT2 | MODE_AD_DIGITAL);
    palSetLineMode(RADIO_TX, MODE_FUNC_ALT2 | MODE_AD_DIGITAL);
    sdStart(&SD1, &boot_uart);
    palSetLine(RADIO_RESET);
    phase_since = timer_read32();
    retry_since = phase_since;
    reset_reports();
}

void bluetooth_task(void) {
#ifdef EEPROM_DRIVER_FAULT_RECOVERY
    if (eeprom_driver_faulted()) return;
#endif
    if (held_slot && timer_elapsed(slot_pressed_at) >= PAIR_HOLD_MS) {
        snowfox_radio_select(held_slot, true);
        held_slot = 0;
    }
#ifdef EEPROM_DRIVER_FAULT_RECOVERY
    if (eeprom_driver_faulted()) return;
#endif
    drain_radio_rx();
    burst_open = burst_stalled = false;

    if (phase == RADIO_STARTUP) {
        if (timer_elapsed32(phase_since) >= STARTUP_MS && SEND_COMMAND("AT+UART=115200\r\n")) {
            phase = RADIO_SWITCH_RATE;
            phase_since = timer_read32();
        }
        return;
    }
    if (phase == RADIO_SWITCH_RATE) {
        if (timer_elapsed32(phase_since) < RATE_CHANGE_MS) {
            return;
        }
        sdStop(&SD1);
        sdStart(&SD1, &report_uart);
        rx_size = 0;
        rx_truncated = false;
        phase = RADIO_READY;
        phase_since = timer_read32();
    }

    if (link == LINK_CONNECTED) {
        service_reports();
        if (queue_size || repeat_pending || resync) {
            return;
        }
        service_reconnect_sync();
    }
    service_link();
}

bool bluetooth_is_connected(void) {
    return selected_link() && wireless_allowed();
}

uint8_t snowfox_radio_connected_slot(void) {
    return bluetooth_is_connected() ? current_slot : 0;
}

uint8_t bluetooth_keyboard_leds(void) {
    return host_leds;
}

void snowfox_radio_flush(void) {
    while (!resync && queue_size && send_paced()) {
    }
}

static void submit_radio_report(radio_report_t report, bool repeat) {
#ifdef EEPROM_DRIVER_FAULT_RECOVERY
    if (eeprom_driver_faulted()) return;
#endif
    if (!bluetooth_is_connected()) {
        return;
    }
#ifdef EEPROM_DRIVER_FAULT_RECOVERY
    last_radio_report_slot = current_slot;
    radio_may_hold_input = true;
#endif
    latest[report.kind] = report;
    queue_report(report);
    // Empty the queue inside a burst, so a macro delay cannot hold back the
    // keys typed before it. A stalled UART is left to the task.
    while (burst_open && !burst_stalled && !resync && queue_size) {
        burst_stalled = !send_paced();
    }
    burst_open = true;
    repeat_pending &= ~(1u << report.kind);
    if (repeat) {
        repeat_pending |= 1u << report.kind;
        repeat_since[report.kind] = timer_read();
    }
}

#ifdef EEPROM_DRIVER_FAULT_RECOVERY
bool snowfox_radio_recovery_needs_confirmation(void) {
    return radio_may_hold_input;
}

bool snowfox_radio_recovery_task(void) {
    enum { RADIO_DRAIN_LIMIT_MS = 120, RADIO_DISCONNECT_GRACE_MS = 40 };
    static bool started, disconnect_sent, stopped;
    static uint32_t started_at, disconnected_at;

    if (stopped) return true;
    if (!started) {
        started = true;
        started_at = timer_read32();
        reset_reports();
    }

    if (disconnect_sent) {
        if (timer_elapsed32(disconnected_at) < RADIO_DISCONNECT_GRACE_MS) return false;
    } else {
        drain_radio_rx();
        if (last_radio_report_slot && current_slot == last_radio_report_slot &&
            selected_link() && timer_elapsed32(started_at) < RADIO_DRAIN_LIMIT_MS) {
            service_reports();
            if (!queue_size && !resync && SEND_COMMAND("AT+DISCONN\r\n")) {
                disconnect_sent = true;
                disconnected_at = timer_read32();
            }
            return false;
        }
    }

    // Keep Bluetooth off throughout the wired confirmation. Neither a UART
    // drain nor a disconnect event clears the need for host confirmation.
    palClearLine(RADIO_RESET);
    stopped = true;
    return true;
}
#endif

void bluetooth_send_keyboard(report_keyboard_t *keyboard) {
    radio_report_t report = {.kind = KEYBOARD, .data = {keyboard->mods}};
    memcpy(report.data + 1, keyboard->keys, KEYBOARD_REPORT_KEYS);

    const uint8_t *previous = latest[KEYBOARD].data;
    bool released = previous[0] & ~report.data[0];
    for (uint8_t i = 1; i < sizeof(report.data) && !released; ++i) {
        released = previous[i] && !memchr(keyboard->keys, previous[i], KEYBOARD_REPORT_KEYS);
    }
    submit_radio_report(report, released);
}

void bluetooth_send_consumer(uint16_t usage) {
    submit_radio_report((radio_report_t){.kind = CONSUMER, .data = {usage & 0xFF, usage >> 8}}, usage == 0);
}

void bluetooth_send_system(uint16_t usage) {
    submit_radio_report((radio_report_t){.kind = SYSTEM, .data = {usage ? 0x81 : 0}}, usage == 0);
}

void host_disconnect_active_driver_kb(connection_host_t host) {
    if (host == CONNECTION_HOST_BLUETOOTH && link == LINK_CONNECTED) {
        reset_reports();
    }
}

void snowfox_radio_select(uint8_t slot, bool pair) {
    if (slot < 1 || slot > 3) {
        return;
    }
    held_slot = 0;
    automatic_attempt = false; // a user request owns the attempt from here, even mid-retry
    if (selected_link() && slot == current_slot && !pair) {
        selected_slot = slot;
        save_selection();
        show_feedback(RADIO_LIGHT_CONNECTED);
        return;
    }
    reset_reports();
    slot_reply = SLOT_REPLY_OTHER;
    manual_host_switch = !pair && (slot != current_slot || addressing_slot);
    selected_slot = slot;
    user_paused = false;
    restore_selection = false;
    action = pair ? RADIO_PAIR : RADIO_CONNECT;
    save_selection();
}

void snowfox_radio_connect(void) {
    snowfox_radio_select(snowfox_radio_slot(), false);
}

void snowfox_radio_disconnect(void) {
    automatic_attempt = false;
    reset_reports();
    slot_reply = SLOT_REPLY_OTHER;
    manual_host_switch = false;
    held_slot = 0;
    user_paused = true;
    restore_selection = false;
    action = RADIO_DISCONNECT;
    save_selection();
}

void snowfox_radio_toggle_link(void) {
    if (!user_paused && !handoff_failed && (link != LINK_IDLE || action != RADIO_NO_ACTION || addressing_slot)) {
        snowfox_radio_disconnect();
    } else {
        snowfox_radio_connect();
    }
}

void snowfox_radio_slot_key(uint8_t slot, bool pressed) {
    if (pressed) {
        held_slot = slot;
        slot_pressed_at = timer_read();
    } else if (held_slot == slot) {
        snowfox_radio_select(slot, timer_elapsed(slot_pressed_at) >= PAIR_HOLD_MS);
        held_slot = 0;
    }
}

uint8_t snowfox_radio_slot(void) {
    if (selected_slot) {
        return selected_slot;
    }
    return current_slot ? current_slot : 1;
}

const char *snowfox_radio_status(void) {
    if (phase != RADIO_READY) {
        return "Starting";
    }
    if (link == LINK_DISCONNECTING || action == RADIO_DISCONNECT) {
        return "Disconnecting";
    }
    if (handoff_failed) {
        return "No radio confirmation";
    }
    if (user_paused) {
        return "Disconnected";
    }
    if (addressing_slot || action == RADIO_CONNECT) {
        return "Switching host";
    }
    if (action == RADIO_PAIR) {
        return "Starting pairing";
    }
    switch (link) {
        case LINK_START_PAIR: return "Starting pairing";
        case LINK_PAIRING: return "Pairing";
        case LINK_CONNECTING: return "Connecting";
        case LINK_CONNECTED:
            if (!selected_link()) {
                return "Switching host";
            }
            return wireless_allowed() ? "Connected" : "Connected; USB priority";
        default: return feedback == RADIO_LIGHT_FAILED ? "Connection failed" : "Ready";
    }
}

static snowfox_radio_light_t progress_light(void) {
    if (phase == RADIO_READY && !handoff_failed) {
        if (link == LINK_PAIRING && !user_paused && action == RADIO_NO_ACTION) {
            return RADIO_LIGHT_PAIRING;
        }
        if (action != RADIO_NO_ACTION || addressing_slot || link == LINK_CONNECTING || link == LINK_START_PAIR || link == LINK_DISCONNECTING) {
            return RADIO_LIGHT_CONNECTING;
        }
    }
    return RADIO_LIGHT_OFF;
}

static bool feedback_active(void) {
    return timer_elapsed32(feedback_since) < FEEDBACK_MS && feedback != RADIO_LIGHT_OFF;
}

bool snowfox_radio_light_automatic(void) {
    // Provenance of what snowfox_radio_light() reports without Fn: progress
    // first, then feedback. The Fn-held status is never automatic.
    if (progress_light() != RADIO_LIGHT_OFF) {
        return automatic_attempt;
    }
    return feedback_active() && feedback_automatic;
}

snowfox_radio_light_t snowfox_radio_light(bool show_selected) {
    const snowfox_radio_light_t progress = progress_light();
    if (progress != RADIO_LIGHT_OFF) {
        return progress;
    }
    if (feedback_active()) {
        return feedback;
    }
    if (!show_selected) {
        return RADIO_LIGHT_OFF;
    }
    if (handoff_failed) {
        return RADIO_LIGHT_FAILED;
    }
    return selected_link() ? RADIO_LIGHT_CONNECTED : RADIO_LIGHT_DISCONNECTED;
}

void snowfox_radio_keypress(void) {
    if (snowfox_radio_usb_suspended() && (USB_DRIVER.status & 2u)) {
        static uint16_t last_wake;
        if (!last_wake || timer_elapsed(last_wake) >= 250) {
            last_wake = timer_read();
            usbWakeupHost(&USB_DRIVER);
        }
    }
    if (wireless_allowed() && !user_paused && !handoff_failed && link == LINK_IDLE && timer_elapsed32(retry_since) >= RETRY_MIN_MS) {
        retry_delay = RETRY_MIN_MS;
    }
}

// An unplugged board can read VBUS present and suspended, like a sleeping
// computer. A linked keyboard must keep typing, so the link wins.
bool snowfox_radio_usb_suspended(void) {
    return snowfox_usb_power_present() && USB_DRIVER.state == USB_SUSPENDED &&
           connection_get_host_raw() != CONNECTION_HOST_BLUETOOTH && !bluetooth_is_connected();
}

bool snowfox_radio_switching_host(void) {
    return manual_host_switch && wireless_allowed();
}

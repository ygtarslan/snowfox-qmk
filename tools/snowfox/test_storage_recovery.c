// SPDX-License-Identifier: GPL-2.0-or-later
/* The EEPROM driver and fault recovery: real eeprom.c and storage_recovery.c
 * with a scripted ROM entry point, USB endpoint, matrix and radio. Offline
 * simulation; each scenario runs in a forked child. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
extern pid_t fork(void);
extern void _exit(int status);

#define EEPROM_DRIVER_FAULT_RECOVERY 1
#define BLUETOOTH_ENABLE 1
#define EEPROM_SIZE 1984

static void fake_iap(unsigned int *arguments, unsigned int *result);
#define SNOWFOX_IAP_ENTRY ((iap_fn_t)fake_iap)

#include "quantum.h"
#include "../../keyboards/kemove/snowfox/v1_5/eeprom.c"
#include "../../keyboards/kemove/snowfox/v1_5/storage_recovery.c"

static uint8_t  cells[4096];
static unsigned iap_reads, iap_writes, fail_reads, fail_writes;
static unsigned jumps, sends, radio_calls;
static uint8_t  sent_ids[8];
static uint32_t now;
static bool     usb_active = true, radio_stopped = true, radio_unconfirmed;
static uint16_t epoch = 1, completed, pending_sends;
static matrix_row_t pressed[MATRIX_ROWS];
static int failures;

#define CHECK(c) ((c) ? 0 : (++failures, fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c)))

// The ROM call passes RAM addresses in 32-bit words. eeprom.c only passes stack
// buffers, so the upper half of the host pointer is that of this stack.
static void *host_pointer(uint32_t low) {
    volatile char here = 0;
    return (void *)(((uintptr_t)&here & ~(uintptr_t)0xFFFFFFFFu) | low);
}

static void fake_iap(unsigned int *arguments, unsigned int *result) {
    const uint32_t offset = arguments[1], length = arguments[3];
    result[0] = 0;
    if (arguments[0] == IAP_READ_EEPROM) {
        ++iap_reads;
        if (fail_reads) {
            --fail_reads;
            result[0] = 1;
            return;
        }
        memcpy(host_pointer(arguments[2]), cells + offset, length);
    } else {
        ++iap_writes;
        if (fail_writes) {
            --fail_writes;
            result[0] = 1;
            return;
        }
        memcpy(cells + offset, host_pointer(arguments[2]), length);
    }
}

uint32_t timer_read32(void) { return now; }
uint32_t timer_elapsed32(uint32_t since) { return now - since; }
void wait_ms(uint32_t ms) { now += ms; }
void bootloader_jump(void) { ++jumps; }
usb_hid_protocol_t usb_device_state_get_protocol(void) { return USB_PROTOCOL_REPORT; }
usb_endpoint_in_t usb_endpoints_in[USB_ENDPOINT_IN_COUNT];
usb_in_progress_t usb_endpoint_in_progress(usb_endpoint_in_t *endpoint) {
    (void)endpoint;
    if (pending_sends) { // the host takes one report per poll
        --pending_sends;
        ++completed;
    }
    return (usb_in_progress_t){.epoch = epoch, .completed = completed, .active = usb_active};
}
bool usb_endpoint_in_try_send_tracked(usb_endpoint_in_t *endpoint, const uint8_t *data, size_t size, usb_in_progress_t before) {
    (void)endpoint;
    (void)before;
    CHECK(size >= 1);
    for (size_t i = 1; i < size; ++i) CHECK(data[i] == 0); // only releases
    if (sends < sizeof(sent_ids)) sent_ids[sends] = data[0];
    ++sends;
    ++pending_sends;
    return true;
}
void usb_event_queue_task(void) {}
bool snowfox_radio_recovery_task(void) { ++radio_calls; return radio_stopped; }
bool snowfox_radio_recovery_needs_confirmation(void) { return radio_unconfirmed; }
bool matrix_scan_custom(matrix_row_t keys[]) {
    memcpy(keys, pressed, sizeof(pressed));
    return false;
}

static unsigned feeds;
void snowfox_watchdog_feed(void) { ++feeds; }

static void run_recovery(uint32_t ms) {
    for (const uint32_t end = now + ms; now < end && !jumps;) eeprom_driver_recovery_task();
}

static void scenario_round_trip(void) {
    memset(cells, 0xFF, sizeof(cells));
    eeprom_driver_startup_complete();
    uint8_t written[100], read[100];
    for (size_t i = 0; i < sizeof(written); ++i) written[i] = (uint8_t)i;
    eeprom_write_block(written, (void *)40, sizeof(written));
    eeprom_read_block(read, (void *)40, sizeof(read));
    CHECK(!memcmp(read, written, sizeof(read)));
    CHECK(cells[2048 + 40] == 0 && cells[2048 + 39] == 0xFF); // settings region only
    eeprom_driver_erase();
    CHECK(snowfox_eeprom_settings_erased());
    const unsigned writes = iap_writes;
    eeprom_driver_erase();
    CHECK(iap_writes == writes); // already erased pages are not rewritten
}

// Long writes and the recovery loop must not trip the watchdog.
static void scenario_watchdog_fed(void) {
    memset(cells, 0, sizeof(cells));
    eeprom_driver_startup_complete();
    uint8_t read[64];
    eeprom_read_block(read, (void *)0, sizeof(read));
    CHECK(feeds == 0); // reads are quick and must not hide a stuck loop
    eeprom_driver_erase();
    CHECK(feeds == EEPROM_SIZE / 64);
    feeds = 0;
    fail_writes = 1;
    eeprom_write_block(read, (void *)0, 1);
    feeds = 0;
    run_recovery(100);
    CHECK(feeds > 0);
}

static void scenario_write_fault_discards_reads(void) {
    memset(cells, 0, sizeof(cells));
    eeprom_driver_startup_complete();
    fail_writes = 1;
    uint8_t value = 0x5A, read = 0;
    eeprom_write_block(&value, (void *)0, 1);
    CHECK(eeprom_driver_faulted());
    eeprom_read_block(&read, (void *)0, 1);
    CHECK(read == 0xFF); // unknown, never a stale or partial value
}

static void scenario_read_retry_and_fault(void) {
    memset(cells, 0xFF, sizeof(cells));
    eeprom_driver_startup_complete();
    fail_reads = 1;
    CHECK(snowfox_eeprom_settings_erased()); // one failure is retried
    CHECK(!eeprom_driver_faulted());
    fail_reads = 2;
    CHECK(!snowfox_eeprom_settings_erased()); // a failed read is never "erased"
    CHECK(eeprom_driver_faulted() && !jumps); // running: recovery, not reset
    const unsigned reads = iap_reads;
    CHECK(!snowfox_eeprom_settings_erased());
    CHECK(iap_reads == reads); // the fault latches: no further ROM calls
}

static void scenario_startup_fault_enters_loader(void) {
    memset(cells, 0xFF, sizeof(cells));
    fail_reads = 2;
    CHECK(!snowfox_eeprom_settings_erased());
    CHECK(jumps == 1);
}

static void scenario_clean_usb_release(void) {
    eeprom_driver_startup_complete();
    eeprom_driver_usb_report(); // the host has seen a report on this session
    fail_reads = 2;
    CHECK(!snowfox_eeprom_settings_erased());
    run_recovery(100);
    CHECK(jumps == 1 && sends == 4);
    CHECK(sent_ids[0] == REPORT_ID_KEYBOARD && sent_ids[1] == REPORT_ID_NKRO &&
          sent_ids[2] == REPORT_ID_CONSUMER && sent_ids[3] == REPORT_ID_SYSTEM);
    CHECK(radio_calls > 0);
}

static void scenario_unconfirmed_radio_needs_chord(void) {
    radio_unconfirmed = true;
    eeprom_driver_startup_complete();
    eeprom_driver_usb_report();
    pressed[0] = 1u << 0;
    pressed[3] = 1u << 6; // Esc + B already held: no all-up seen yet
    run_recovery(3000);
    CHECK(!jumps); // Bluetooth may hold a key: wait for the wired chord
    memset(pressed, 0, sizeof(pressed));
    run_recovery(50);
    pressed[0] = 1u << 0;
    pressed[3] = 1u << 6;
    run_recovery(1990);
    CHECK(!jumps);
    run_recovery(50);
    CHECK(jumps == 1);
}

static void scenario_new_usb_session_needs_chord(void) {
    eeprom_driver_startup_complete();
    eeprom_driver_usb_report();
    ++epoch; // the computer re-enumerated after the last report
    run_recovery(3000);
    CHECK(!jumps);
    pressed[0] = 1u << 0;
    pressed[3] = 1u << 6;
    pressed[1] = 1u << 0; // an extra key spoils the chord
    run_recovery(50);
    memset(pressed, 0, sizeof(pressed));
    run_recovery(50);
    pressed[0] = 1u << 0;
    pressed[3] = 1u << 6;
    run_recovery(2100);
    CHECK(jumps == 1);
}

int main(void) {
    static const struct {
        const char *name;
        void (*run)(void);
    } scenarios[] = {
        {"round_trip", scenario_round_trip},
        {"watchdog_fed", scenario_watchdog_fed},
        {"write_fault_discards_reads", scenario_write_fault_discards_reads},
        {"read_retry_and_fault", scenario_read_retry_and_fault},
        {"startup_fault_enters_loader", scenario_startup_fault_enters_loader},
        {"clean_usb_release", scenario_clean_usb_release},
        {"unconfirmed_radio_needs_chord", scenario_unconfirmed_radio_needs_chord},
        {"new_usb_session_needs_chord", scenario_new_usb_session_needs_chord},
    };
    int failed = 0;
    for (size_t i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); ++i) {
        fflush(stdout);
        const pid_t child = fork();
        if (child == 0) {
            scenarios[i].run();
            fflush(stdout);
            _exit(failures != 0);
        }
        int status = 0;
        waitpid(child, &status, 0);
        const bool passed = WIFEXITED(status) && !WEXITSTATUS(status);
        printf("  %s %s\n", passed ? "PASS" : "FAIL", scenarios[i].name);
        failed += !passed;
    }
    if (failed) {
        printf("Snowfox storage recovery checks failed: %d\n", failed);
        return 1;
    }
    puts("Snowfox storage recovery checks passed.");
    return 0;
}

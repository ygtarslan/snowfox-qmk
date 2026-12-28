// SPDX-License-Identifier: GPL-2.0-or-later
/* Native host test for the Snowfox USB report metadata (Phase 10.1) and
 * bounded report-data capacity (Phase 10.2) optimizations.
 *
 * Real production code compiled into this translation unit:
 *   - tmk_core/protocol/chibios/usb_report_handling.c
 *   - tmk_core/protocol/chibios/usb_driver.c
 *
 * The production USB report handlers and endpoint driver are exercised with
 * host stubs for ChibiOS locks/timers, buffers queues, USB endpoint setup and
 * send_report (in test_usb_report_handling.d/ plus the perimeter functions
 * below). The test-owned endpoint table mirrors the Snowfox VIA shape (shared
 * keyboard/NKRO/System/Consumer endpoint plus Raw HID) with the production
 * report storage descriptors, report-pointer arrays and callbacks.
 *
 * Coverage: report update/retrieval, reset, idle rates and idle polling,
 * shared keyboard/System/Consumer/NKRO IDs, Raw HID, GET_REPORT/GET_IDLE/
 * SET_IDLE callbacks, endpoint init/configure/suspend/resume/stop and TX
 * completion, distinct mutable state per report, guarded report objects,
 * zero/one/valid-max/31/32/33/64/65-byte bounds, unsupported IDs, boot-protocol
 * length, corrupted-length clamping, the 32-byte Snowfox capacity and the
 * original 64-byte full-size control selected by -DUSB_REPORT_TEST_CAPACITY=64.
 *
 * This is an offline simulation with host stubs, not a hardware observation.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "config.h"

#ifndef USB_REPORT_METADATA_CONST
#    error "test_usb_report_handling expects the Snowfox USB metadata opt-in"
#endif

#ifndef USB_FS_REPORT_DATA_CAPACITY
#    error "test_usb_report_handling expects a configured USB report capacity"
#endif

// The normal native test uses the board's 32-byte opt-in. Passing
// -DUSB_REPORT_TEST_CAPACITY=64 exercises the historical full-size control.
#if defined(USB_REPORT_TEST_CAPACITY)
#    undef USB_FS_REPORT_DATA_CAPACITY
#    define USB_FS_REPORT_DATA_CAPACITY USB_REPORT_TEST_CAPACITY
#else
#    define USB_REPORT_TEST_CAPACITY USB_FS_REPORT_DATA_CAPACITY
#endif

#if (USB_FS_REPORT_DATA_CAPACITY != 32) && (USB_FS_REPORT_DATA_CAPACITY != 64)
#    error "test_usb_report_handling expects 32 or 64 byte report capacity"
#endif

#define SHARED_EP_ENABLE 1
#define KEYBOARD_SHARED_EP 1
#define EXTRAKEY_ENABLE 1
#define NKRO_ENABLE 1
#define RAW_ENABLE 1
#define USB_IN_TRACKED_TRANSFERS 1

#include "../../tmk_core/protocol/chibios/usb_driver.c"
#include "../../tmk_core/protocol/chibios/usb_report_handling.c"

// ---------------------------------------------------------------------------
// Stub state and production objects
// ---------------------------------------------------------------------------

static uint32_t h_clock_ms;
static uint32_t h_init_ep_calls;
static bool     h_dbg_failed;

static uint32_t h_sent_count;
static usb_endpoint_in_lut_t h_last_sent_endpoint;
static uint8_t  h_last_sent_data[64];
static size_t   h_last_sent_size;

static uint8_t h_shared_buffer[BQ_BUFFER_SIZE(SHARED_IN_CAPACITY, EPSIZE_ALIGN(SHARED_EPSIZE))];
static uint8_t h_raw_buffer[BQ_BUFFER_SIZE(RAW_IN_CAPACITY, EPSIZE_ALIGN(RAW_EPSIZE))];

USBDriver USBD1;

// Guarded report objects catch writes past data[]. The production storage
// descriptors point at these mutable objects; the guards surround each object.
typedef struct {
    uint8_t        before[16];
    usb_fs_report_t report;
    uint8_t        after[16];
} guarded_report_t;

static guarded_report_t guarded_keyboard;
static guarded_report_t guarded_system;
static guarded_report_t guarded_consumer;
static guarded_report_t guarded_nkro;
static guarded_report_t guarded_raw;

#define report_keyboard (guarded_keyboard.report)
#define report_system   (guarded_system.report)
#define report_consumer (guarded_consumer.report)
#define report_nkro     (guarded_nkro.report)
#define report_raw      (guarded_raw.report)

// Production metadata shape: the array entries are const pointers to mutable
// reports (USB_REPORT_METADATA_CONST qualifies USB_REPORT_PTR_CONST).
static usb_fs_report_t *const h_shared_reports[REPORT_ID_COUNT + 1] = {
    [REPORT_ID_KEYBOARD] = &report_keyboard,
    [REPORT_ID_SYSTEM] = &report_system,
    [REPORT_ID_CONSUMER] = &report_consumer,
    [REPORT_ID_NKRO] = &report_nkro,
};
static usb_fs_report_t *const h_raw_reports[1] = {&report_raw};

static const usb_report_storage_t h_shared_storage = {
    .reports = h_shared_reports,
    .get_report = &usb_shared_get_report,
    .set_report = &usb_shared_set_report,
    .reset_report = &usb_shared_reset_report,
    .set_idle = &usb_shared_set_idle_rate,
    .get_idle = &usb_shared_get_idle_rate,
    .idle_timer_elasped = &usb_shared_idle_timer_elapsed,
};
static const usb_report_storage_t h_raw_storage = {
    .reports = h_raw_reports,
    .get_report = &usb_get_report,
    .set_report = &usb_set_report,
    .reset_report = &usb_reset_report,
    .set_idle = &usb_set_idle_rate,
    .get_idle = &usb_get_idle_rate,
    .idle_timer_elasped = &usb_idle_timer_elapsed,
};

const usb_endpoint_in_lut_t usb_endpoint_interface_lut[TOTAL_INTERFACES] = {
    [SHARED_INTERFACE] = USB_ENDPOINT_IN_SHARED,
    [RAW_INTERFACE] = USB_ENDPOINT_IN_RAW,
    [UNMAPPED_INTERFACE] = USB_ENDPOINT_IN_COUNT,
};

usb_endpoint_in_t usb_endpoints_in[USB_ENDPOINT_IN_COUNT] = {
    [USB_ENDPOINT_IN_SHARED] = {
        .ep_config = {.ep_mode = USB_EP_MODE_TYPE_INTR, .in_cb = usb_endpoint_in_tx_complete_cb, .in_maxsize = SHARED_EPSIZE},
        .config = {.usbp = &USBD1, .ep = SHARED_IN_EPNUM, .buffer_capacity = SHARED_IN_CAPACITY, .buffer_size = EPSIZE_ALIGN(SHARED_EPSIZE), .buffer = h_shared_buffer},
        .report_storage = &h_shared_storage,
    },
    [USB_ENDPOINT_IN_RAW] = {
        .ep_config = {.ep_mode = USB_EP_MODE_TYPE_INTR, .in_cb = usb_endpoint_in_tx_complete_cb, .in_maxsize = RAW_EPSIZE},
        .config = {.usbp = &USBD1, .ep = RAW_IN_EPNUM, .buffer_capacity = RAW_IN_CAPACITY, .buffer_size = EPSIZE_ALIGN(RAW_EPSIZE), .buffer = h_raw_buffer},
        .report_storage = &h_raw_storage,
    },
};

_Static_assert(sizeof(((usb_fs_report_t *)0)->data) == USB_FS_REPORT_DATA_CAPACITY,
               "usb_fs_report_t.data capacity must match the configured capacity");
_Static_assert(KEYBOARD_REPORT_SIZE == 9, "shared-endpoint keyboard report remains 9 bytes");
_Static_assert(sizeof(report_keyboard_t) <= USB_FS_REPORT_DATA_CAPACITY, "keyboard report fits");
_Static_assert(sizeof(report_nkro_t) <= USB_FS_REPORT_DATA_CAPACITY, "NKRO report fits");
_Static_assert(sizeof(report_extra_t) <= USB_FS_REPORT_DATA_CAPACITY, "System/Consumer report fits");
_Static_assert(RAW_EPSIZE <= USB_FS_REPORT_DATA_CAPACITY, "Raw HID report fits");
_Static_assert(sizeof(report_keyboard_t) == 9, "keyboard report struct size");
_Static_assert(sizeof(report_nkro_t) == 32, "NKRO report size");
_Static_assert(sizeof(report_extra_t) == 3, "System/Consumer report size");
_Static_assert(RAW_EPSIZE == 32, "Raw HID report size");
_Static_assert(REPORT_ID_KEYBOARD == 1, "legacy keyboard report ID");
_Static_assert(REPORT_ID_SYSTEM == 3, "legacy system report ID");
_Static_assert(REPORT_ID_CONSUMER == 4, "legacy consumer report ID");
_Static_assert(REPORT_ID_NKRO == 6, "legacy NKRO report ID");
_Static_assert(REPORT_ID_COUNT == 8, "legacy shared report ID count");

// ---------------------------------------------------------------------------
// ChibiOS/HAL/perimeter stubs
// ---------------------------------------------------------------------------

static void h_fail_msg(const char *message) {
    fprintf(stderr, "usb report handling stub failure: %s\n", message);
    h_dbg_failed = true;
}

void osalSysLock(void) {}
void osalSysUnlock(void) {}
void osalSysLockFromISR(void) {}
void osalSysUnlockFromISR(void) {}
void osalOsRescheduleS(void) {}
void osalDbgCheck(bool condition) {
    if (!condition) {
        h_fail_msg("osalDbgCheck");
    }
}
void osalDbgAssert(bool condition, const char *message) {
    if (!condition) {
        h_fail_msg(message);
    }
}

systime_t chVTGetSystemTimeX(void) {
    return h_clock_ms;
}
uint32_t chTimeI2MS(systime_t ticks) {
    return ticks;
}
systime_t chVTTimeElapsedSinceX(systime_t start) {
    return (systime_t)(h_clock_ms - start);
}

void usbInitEndpointI(USBDriver *usbp, usbep_t ep, const USBEndpointConfig *epcp) {
    if (ep <= USB_MAX_ENDPOINTS) {
        usbp->epc[ep] = epcp;
    }
    h_init_ep_calls++;
}
void usbStartReceiveI(USBDriver *usbp, usbep_t ep, uint8_t *buf, size_t n) {
    (void)usbp;
    (void)ep;
    (void)buf;
    (void)n;
}
// What the controller actually holds: LPC copies the report into USB SRAM when
// the transfer starts, so later queue writes cannot change it.
static uint8_t h_wire[64];
static size_t  h_wire_size;

void usbStartTransmitI(USBDriver *usbp, usbep_t ep, const uint8_t *buf, size_t n) {
    usbp->transmitting |= (uint16_t)(1U << ep);
    usbp->epc[ep]->in_state->txsize = n;
    h_wire_size = n <= sizeof(h_wire) ? n : sizeof(h_wire);
    memcpy(h_wire, buf, h_wire_size);
}

void ibqObjectInit(input_buffers_queue_t *ibqp, bool suspended, uint8_t *bp, size_t size, size_t n, bqnotify_t infy, void *link) {
    ibqp->suspended = suspended;
    ibqp->buffers = bp;
    ibqp->bsize = size;
    ibqp->bn = n;
    ibqp->notify = infy;
    ibqp->link = link;
    ibqp->head = 0;
    ibqp->count = 0;
}
void ibqResetI(input_buffers_queue_t *ibqp) {
    ibqp->head = 0;
    ibqp->count = 0;
}
uint8_t *ibqGetEmptyBufferI(input_buffers_queue_t *ibqp) {
    (void)ibqp;
    return NULL;
}
void ibqPostFullBufferI(input_buffers_queue_t *ibqp, size_t size) {
    (void)ibqp;
    (void)size;
}
size_t ibqReadTimeout(input_buffers_queue_t *ibqp, uint8_t *bp, size_t n, sysinterval_t timeout) {
    (void)ibqp;
    (void)bp;
    (void)n;
    (void)timeout;
    return 0;
}

void obqObjectInit(output_buffers_queue_t *obqp, bool suspended, uint8_t *bp, size_t size, size_t n, bqnotify_t onfy, void *link) {
    obqp->suspended = suspended;
    obqp->buffers = bp;
    obqp->bsize = size + sizeof(size_t);
    obqp->bn = n;
    obqp->notify = onfy;
    obqp->link = link;
    obqp->head = 0;
    obqp->count = 0;
    obqp->ptr = NULL;
    obqp->top = NULL;
}
void obqResetI(output_buffers_queue_t *obqp) {
    obqp->head = 0;
    obqp->count = 0;
    obqp->ptr = NULL;
    obqp->top = NULL;
}
uint8_t *obqGetFullBufferI(output_buffers_queue_t *obqp, size_t *sizep) {
    if (obqp->count == 0) {
        return NULL;
    }
    size_t index = obqp->head;
    *sizep = obqp->slot_len[index];
    return obqp->slot_data[index];
}
void obqReleaseEmptyBufferI(output_buffers_queue_t *obqp) {
    obqp->head = (obqp->head + 1) % HAL_BUFFERS_TEST_SLOTS;
    obqp->count--;
}
msg_t obqGetEmptyBufferTimeoutS(output_buffers_queue_t *obqp, sysinterval_t timeout) {
    (void)timeout;
    if (obqp->suspended || obqp->count >= HAL_BUFFERS_TEST_SLOTS) return -1;
    const size_t index = (obqp->head + obqp->count) % HAL_BUFFERS_TEST_SLOTS;
    obqp->ptr = obqp->slot_data[index];
    return 0;
}
void obqPostFullBufferS(output_buffers_queue_t *obqp, size_t n) {
    const size_t index = (obqp->head + obqp->count) % HAL_BUFFERS_TEST_SLOTS;
    obqp->slot_len[index] = n;
    obqp->count++;
    obqp->ptr = NULL;
    obqp->notify(obqp);
}
size_t obqWriteTimeout(output_buffers_queue_t *obqp, const uint8_t *bp, size_t n, sysinterval_t timeout) {
    (void)timeout;
    if (obqp->count >= HAL_BUFFERS_TEST_SLOTS || n > HAL_BUFFERS_TEST_BYTES) {
        return 0;
    }
    size_t index = (obqp->head + obqp->count) % HAL_BUFFERS_TEST_SLOTS;
    memcpy(obqp->slot_data[index], bp, n);
    obqp->slot_len[index] = n;
    obqp->count++;
    return n;
}
msg_t obqPutTimeout(output_buffers_queue_t *obqp, uint8_t b, sysinterval_t timeout) {
    (void)obqp;
    (void)b;
    (void)timeout;
    return 0;
}
void obqFlush(output_buffers_queue_t *obqp) {
    (void)obqp;
}
void bqSuspendI(output_buffers_queue_t *obqp) {
    obqp->suspended = true;
}
void bqResumeX(output_buffers_queue_t *obqp) {
    obqp->suspended = false;
}

bool send_report(usb_endpoint_in_lut_t endpoint, void *report, size_t size) {
    h_sent_count++;
    h_last_sent_endpoint = endpoint;
    h_last_sent_size = size;
    if (size > sizeof(h_last_sent_data)) {
        size = sizeof(h_last_sent_data);
    }
    memcpy(h_last_sent_data, report, size);
    return true;
}

// ---------------------------------------------------------------------------
// Test helpers
// ---------------------------------------------------------------------------

static int h_failures;

static void check_impl(bool condition, const char *expression, int line) {
    if (!condition) {
        fprintf(stderr, "FAIL line %d: %s\n", line, expression);
        h_failures++;
    }
}
#define CHECK(condition) check_impl((condition), #condition, __LINE__)

static void set_clock(uint32_t ms) {
    h_clock_ms = ms;
}

static void clear_sent(void) {
    h_sent_count = 0;
    h_last_sent_endpoint = 0;
    h_last_sent_size = 0;
    memset(h_last_sent_data, 0, sizeof(h_last_sent_data));
}

#define GUARD_BEFORE 0xA5u
#define GUARD_AFTER 0x5Au

static void guard_fill(guarded_report_t *guarded) {
    memset(guarded->before, GUARD_BEFORE, sizeof(guarded->before));
    memset(guarded->after, GUARD_AFTER, sizeof(guarded->after));
}

static bool guard_intact(const guarded_report_t *guarded) {
    for (size_t i = 0; i < sizeof(guarded->before); i++) {
        if (guarded->before[i] != GUARD_BEFORE) {
            return false;
        }
    }
    for (size_t i = 0; i < sizeof(guarded->after); i++) {
        if (guarded->after[i] != GUARD_AFTER) {
            return false;
        }
    }
    return true;
}

static void guards_fill_all(void) {
    guard_fill(&guarded_keyboard);
    guard_fill(&guarded_system);
    guard_fill(&guarded_consumer);
    guard_fill(&guarded_nkro);
    guard_fill(&guarded_raw);
}

static bool guards_intact(void) {
    return guard_intact(&guarded_keyboard) && guard_intact(&guarded_system)
        && guard_intact(&guarded_consumer) && guard_intact(&guarded_nkro)
        && guard_intact(&guarded_raw);
}

static void snapshot_reports(usb_fs_report_t snap[5]) {
    memcpy(&snap[0], &report_keyboard, sizeof(report_keyboard));
    memcpy(&snap[1], &report_system, sizeof(report_system));
    memcpy(&snap[2], &report_consumer, sizeof(report_consumer));
    memcpy(&snap[3], &report_nkro, sizeof(report_nkro));
    memcpy(&snap[4], &report_raw, sizeof(report_raw));
}

static bool reports_match_snapshot(const usb_fs_report_t snap[5]) {
    return memcmp(&snap[0], &report_keyboard, sizeof(report_keyboard)) == 0
        && memcmp(&snap[1], &report_system, sizeof(report_system)) == 0
        && memcmp(&snap[2], &report_consumer, sizeof(report_consumer)) == 0
        && memcmp(&snap[3], &report_nkro, sizeof(report_nkro)) == 0
        && memcmp(&snap[4], &report_raw, sizeof(report_raw)) == 0;
}

static void init_reports(void) {
    guards_fill_all();
    memset(&report_keyboard, 0, sizeof(report_keyboard));
    memset(&report_system, 0, sizeof(report_system));
    memset(&report_consumer, 0, sizeof(report_consumer));
    memset(&report_nkro, 0, sizeof(report_nkro));
    memset(&report_raw, 0, sizeof(report_raw));

    report_keyboard.data[0] = REPORT_ID_KEYBOARD;
    report_keyboard.length = sizeof(report_keyboard_t);
    report_system.data[0] = REPORT_ID_SYSTEM;
    report_system.length = sizeof(report_extra_t);
    report_consumer.data[0] = REPORT_ID_CONSUMER;
    report_consumer.length = sizeof(report_extra_t);
    report_nkro.data[0] = REPORT_ID_NKRO;
    report_nkro.length = sizeof(report_nkro_t);
    report_raw.data[0] = 0;
    report_raw.length = RAW_EPSIZE;
}

static void setup_endpoints(void) {
    h_clock_ms = 0;
    h_init_ep_calls = 0;
    clear_sent();
    memset(&USBD1, 0, sizeof(USBD1));
    init_reports();
    for (int i = 0; i < USB_ENDPOINT_IN_COUNT; i++) {
        usb_endpoint_in_init(&usb_endpoints_in[i]);
    }
    USBD1.state = USB_READY;
    for (int i = 0; i < USB_ENDPOINT_IN_COUNT; i++) {
        usb_endpoint_in_start(&usb_endpoints_in[i]);
    }
    USBD1.state = USB_ACTIVE;
    for (int i = 0; i < USB_ENDPOINT_IN_COUNT; i++) {
        usb_endpoint_in_configure_cb(&usb_endpoints_in[i]);
    }
}

static void set_setup_packet(uint8_t request_type, uint8_t request, uint8_t value_low, uint8_t value_high, uint16_t index, uint16_t length) {
    usb_control_request_t request_data;
    memset(&request_data, 0, sizeof(request_data));
    request_data.bmRequestType = request_type;
    request_data.bRequest = request;
    request_data.wValue.lbyte = value_low;
    request_data.wValue.hbyte = value_high;
    request_data.wIndex = index;
    request_data.wLength = length;
    memset(USBD1.setup, 0, sizeof(USBD1.setup));
    memcpy(USBD1.setup, &request_data, sizeof(request_data) < sizeof(USBD1.setup) ? sizeof(request_data) : sizeof(USBD1.setup));
}

static void push_shared_tx(const uint8_t *data, size_t length) {
    usb_endpoint_in_t *endpoint = &usb_endpoints_in[USB_ENDPOINT_IN_SHARED];
    CHECK(obqWriteTimeout(&endpoint->obqueue, data, length, 0) == length);
    USBD1.epc[endpoint->config.ep]->in_state->txsize = length;
    usb_endpoint_in_tx_complete_cb(&USBD1, endpoint->config.ep);
}

static void push_raw_tx(const uint8_t *data, size_t length) {
    usb_endpoint_in_t *endpoint = &usb_endpoints_in[USB_ENDPOINT_IN_RAW];
    CHECK(obqWriteTimeout(&endpoint->obqueue, data, length, 0) == length);
    USBD1.epc[endpoint->config.ep]->in_state->txsize = length;
    usb_endpoint_in_tx_complete_cb(&USBD1, endpoint->config.ep);
}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

static void test_layout_and_initialization(void) {
    setup_endpoints();
    CHECK(!h_dbg_failed);

    CHECK(usb_endpoints_in[USB_ENDPOINT_IN_SHARED].report_storage == &h_shared_storage);
    CHECK(usb_endpoints_in[USB_ENDPOINT_IN_RAW].report_storage == &h_raw_storage);
    CHECK(usb_endpoint_interface_lut[SHARED_INTERFACE] == USB_ENDPOINT_IN_SHARED);
    CHECK(usb_endpoint_interface_lut[RAW_INTERFACE] == USB_ENDPOINT_IN_RAW);

    CHECK(usb_endpoints_in[USB_ENDPOINT_IN_SHARED].ep_config.in_state == &usb_endpoints_in[USB_ENDPOINT_IN_SHARED].ep_in_state);
    CHECK(usb_endpoints_in[USB_ENDPOINT_IN_SHARED].ep_config.in_cb == usb_endpoint_in_tx_complete_cb);
    CHECK(usb_endpoints_in[USB_ENDPOINT_IN_RAW].ep_config.in_state == &usb_endpoints_in[USB_ENDPOINT_IN_RAW].ep_in_state);
    CHECK(usb_endpoints_in[USB_ENDPOINT_IN_RAW].ep_config.in_cb == usb_endpoint_in_tx_complete_cb);
    CHECK(usb_endpoints_in[USB_ENDPOINT_IN_SHARED].config.buffer_capacity == SHARED_IN_CAPACITY);
    CHECK(usb_endpoints_in[USB_ENDPOINT_IN_RAW].config.buffer_capacity == RAW_IN_CAPACITY);
    CHECK(usb_endpoints_in[USB_ENDPOINT_IN_SHARED].config.buffer_size == EPSIZE_ALIGN(SHARED_EPSIZE));
    CHECK(usb_endpoints_in[USB_ENDPOINT_IN_RAW].config.buffer_size == EPSIZE_ALIGN(RAW_EPSIZE));
    CHECK(usb_endpoints_in[USB_ENDPOINT_IN_SHARED].config.ep == SHARED_IN_EPNUM);
    CHECK(usb_endpoints_in[USB_ENDPOINT_IN_RAW].config.ep == RAW_IN_EPNUM);
    CHECK(USBD1.in_params[SHARED_IN_EPNUM - 1] == &usb_endpoints_in[USB_ENDPOINT_IN_SHARED]);
    CHECK(USBD1.in_params[RAW_IN_EPNUM - 1] == &usb_endpoints_in[USB_ENDPOINT_IN_RAW]);
    CHECK(USBD1.epc[SHARED_IN_EPNUM] == &usb_endpoints_in[USB_ENDPOINT_IN_SHARED].ep_config);
    CHECK(USBD1.epc[RAW_IN_EPNUM] == &usb_endpoints_in[USB_ENDPOINT_IN_RAW].ep_config);
    CHECK(h_init_ep_calls == USB_ENDPOINT_IN_COUNT);

    CHECK(usb_endpoints_in[USB_ENDPOINT_IN_SHARED].obqueue.link == &usb_endpoints_in[USB_ENDPOINT_IN_SHARED]);
    CHECK(usb_endpoints_in[USB_ENDPOINT_IN_RAW].obqueue.link == &usb_endpoints_in[USB_ENDPOINT_IN_RAW]);
    CHECK(usb_endpoints_in[USB_ENDPOINT_IN_SHARED].obqueue.bn == SHARED_IN_CAPACITY);
    CHECK(usb_endpoints_in[USB_ENDPOINT_IN_RAW].obqueue.bn == RAW_IN_CAPACITY);
    CHECK(usb_endpoint_in_is_inactive(&usb_endpoints_in[USB_ENDPOINT_IN_SHARED]));
    CHECK(usb_endpoint_in_is_inactive(&usb_endpoints_in[USB_ENDPOINT_IN_RAW]));

    CHECK(report_keyboard.data[0] == REPORT_ID_KEYBOARD && report_keyboard.length == 9);
    CHECK(report_system.data[0] == REPORT_ID_SYSTEM && report_system.length == 3);
    CHECK(report_consumer.data[0] == REPORT_ID_CONSUMER && report_consumer.length == 3);
    CHECK(report_nkro.data[0] == REPORT_ID_NKRO && report_nkro.length == 32);
    CHECK(report_raw.data[0] == 0 && report_raw.length == RAW_EPSIZE);
    CHECK(h_shared_reports[0] == NULL && h_shared_reports[2] == NULL && h_shared_reports[5] == NULL && h_shared_reports[7] == NULL && h_shared_reports[8] == NULL);
    CHECK(h_shared_reports[REPORT_ID_KEYBOARD] == &report_keyboard);
    CHECK(h_shared_reports[REPORT_ID_SYSTEM] == &report_system);
    CHECK(h_shared_reports[REPORT_ID_CONSUMER] == &report_consumer);
    CHECK(h_shared_reports[REPORT_ID_NKRO] == &report_nkro);
    CHECK(h_raw_reports[0] == &report_raw);
    CHECK(usb_endpoints_in[USB_ENDPOINT_IN_SHARED].report_storage->get_report == usb_shared_get_report);
    CHECK(usb_endpoints_in[USB_ENDPOINT_IN_SHARED].report_storage->set_report == usb_shared_set_report);
    CHECK(usb_endpoints_in[USB_ENDPOINT_IN_SHARED].report_storage->reset_report == usb_shared_reset_report);
    CHECK(usb_endpoints_in[USB_ENDPOINT_IN_RAW].report_storage->get_report == usb_get_report);
    CHECK(usb_endpoints_in[USB_ENDPOINT_IN_RAW].report_storage->set_report == usb_set_report);
    CHECK(usb_endpoints_in[USB_ENDPOINT_IN_RAW].report_storage->reset_report == usb_reset_report);
    CHECK(sizeof(report_raw.data) == USB_FS_REPORT_DATA_CAPACITY);
    CHECK(guards_intact());
}

static void test_shared_reports_keep_distinct_state(void) {
    setup_endpoints();
    set_clock(100);

    uint8_t keyboard_payload[9] = {REPORT_ID_KEYBOARD, 0x02, 0x00, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09};
    usb_shared_set_report(h_shared_reports, keyboard_payload, sizeof(keyboard_payload));
    CHECK(report_keyboard.length == sizeof(keyboard_payload));
    CHECK(report_keyboard.last_report == 100);
    CHECK(memcmp(report_keyboard.data, keyboard_payload, sizeof(keyboard_payload)) == 0);
    CHECK(report_system.last_report == 0 && report_consumer.last_report == 0 && report_nkro.last_report == 0);
    CHECK(report_system.data[0] == REPORT_ID_SYSTEM && report_system.length == 3);
    CHECK(report_nkro.data[0] == REPORT_ID_NKRO && report_nkro.length == 32);

    set_clock(140);
    uint8_t system_payload[3] = {REPORT_ID_SYSTEM, 0x81, 0x00};
    usb_shared_set_report(h_shared_reports, system_payload, sizeof(system_payload));
    CHECK(report_system.last_report == 140 && report_system.length == 3);
    CHECK(memcmp(report_system.data, system_payload, sizeof(system_payload)) == 0);
    CHECK(report_keyboard.last_report == 100 && memcmp(report_keyboard.data, keyboard_payload, sizeof(keyboard_payload)) == 0);
    CHECK(report_consumer.last_report == 0 && report_nkro.last_report == 0);

    set_clock(180);
    uint8_t consumer_payload[3] = {REPORT_ID_CONSUMER, 0xE9, 0x00};
    usb_shared_set_report(h_shared_reports, consumer_payload, sizeof(consumer_payload));
    CHECK(report_consumer.last_report == 180 && report_consumer.length == 3);
    CHECK(memcmp(report_consumer.data, consumer_payload, sizeof(consumer_payload)) == 0);
    CHECK(report_system.last_report == 140 && report_keyboard.last_report == 100);

    set_clock(220);
    uint8_t nkro_payload[32];
    for (int i = 0; i < (int)sizeof(nkro_payload); i++) {
        nkro_payload[i] = (uint8_t)(i == 0 ? REPORT_ID_NKRO : (0x80 + i));
    }
    usb_shared_set_report(h_shared_reports, nkro_payload, sizeof(nkro_payload));
    CHECK(report_nkro.last_report == 220 && report_nkro.length == 32);
    CHECK(memcmp(report_nkro.data, nkro_payload, sizeof(nkro_payload)) == 0);
    CHECK(report_consumer.last_report == 180 && report_system.last_report == 140 && report_keyboard.last_report == 100);

    // Missing shared slots and invalid report IDs are ignored without state changes.
    uint8_t missing_payload[3] = {2, 0xAA, 0xBB};
    uint8_t too_high_payload[3] = {9, 0xAA, 0xBB};
    usb_shared_set_report(h_shared_reports, missing_payload, sizeof(missing_payload));
    usb_shared_set_report(h_shared_reports, too_high_payload, sizeof(too_high_payload));
    CHECK(report_keyboard.last_report == 100 && report_system.last_report == 140);
    CHECK(report_consumer.last_report == 180 && report_nkro.last_report == 220);
    CHECK(report_raw.last_report == 0);

    // Retrieval copies the requested report into the caller's guarded scratch.
    guarded_report_t scratch;
    guard_fill(&scratch);
    memset(&scratch.report, 0x5A, sizeof(scratch.report));
    usb_shared_get_report(h_shared_reports, REPORT_ID_KEYBOARD, &scratch.report);
    CHECK(scratch.report.length == sizeof(keyboard_payload));
    CHECK(memcmp(scratch.report.data, keyboard_payload, sizeof(keyboard_payload)) == 0);
    CHECK(guard_intact(&scratch));
    guard_fill(&scratch);
    memset(&scratch.report, 0x5A, sizeof(scratch.report));
    usb_shared_get_report(h_shared_reports, REPORT_ID_NKRO, &scratch.report);
    CHECK(scratch.report.length == sizeof(nkro_payload));
    CHECK(memcmp(scratch.report.data, nkro_payload, sizeof(nkro_payload)) == 0);
    CHECK(guard_intact(&scratch));
    guard_fill(&scratch);
    memset(&scratch.report, 0x5A, sizeof(scratch.report));
    size_t sentinel_length;
    memset(&sentinel_length, 0x5A, sizeof(sentinel_length));
    usb_shared_get_report(h_shared_reports, 2, &scratch.report);
    CHECK(scratch.report.length == sentinel_length);
    CHECK(scratch.report.data[0] == 0x5A);
    CHECK(guard_intact(&scratch));

    // Idle state lives per report entry and is reset with that endpoint only.
    set_clock(300);
    usb_shared_set_idle_rate(h_shared_reports, REPORT_ID_KEYBOARD, 4);
    usb_shared_set_idle_rate(h_shared_reports, REPORT_ID_SYSTEM, 8);
    CHECK(report_keyboard.idle_rate == 16 && report_system.idle_rate == 32);
    CHECK(report_consumer.idle_rate == 0 && report_nkro.idle_rate == 0 && report_raw.idle_rate == 0);

    usb_shared_reset_report(h_shared_reports);
    CHECK(report_keyboard.idle_rate == 0 && report_keyboard.last_report == 0);
    CHECK(report_system.idle_rate == 0 && report_system.last_report == 0);
    CHECK(report_consumer.idle_rate == 0 && report_consumer.last_report == 0);
    CHECK(report_nkro.idle_rate == 0 && report_nkro.last_report == 0);
    CHECK(report_keyboard.length == sizeof(keyboard_payload));
    CHECK(report_nkro.length == sizeof(nkro_payload));
    for (size_t i = 0; i < sizeof(keyboard_payload); i++) {
        CHECK(report_keyboard.data[i] == 0);
    }
    for (size_t i = 0; i < sizeof(nkro_payload); i++) {
        CHECK(report_nkro.data[i] == 0);
    }
    CHECK(report_raw.data[0] == 0 && report_raw.length == RAW_EPSIZE);
    CHECK(guards_intact());
}

// The host takes the transfer in flight: HAL clears the busy bit, then calls back.
static void host_polls_shared(uint8_t *received) {
    const usbep_t ep = usb_endpoints_in[USB_ENDPOINT_IN_SHARED].config.ep;
    memcpy(received, h_wire, h_wire_size);
    USBD1.transmitting &= (uint16_t)~(1U << ep);
    usb_endpoint_in_tx_complete_cb(&USBD1, ep);
}

// A send timeout resets the queue while one report is still in the controller.
// Its late completion must not release the newest report unsent (stuck key).
static void test_timeout_does_not_lose_newest_report(void) {
    setup_endpoints();
    usb_endpoint_in_t *endpoint = &usb_endpoints_in[USB_ENDPOINT_IN_SHARED];
    const usbep_t      ep       = endpoint->config.ep;
    uint8_t press[9] = {REPORT_ID_KEYBOARD, 0, 0, 0x04};
    uint8_t release[9] = {REPORT_ID_KEYBOARD};

    CHECK(usb_endpoint_in_send(endpoint, press, sizeof(press), 100, false));
    endpoint->obqueue.notify(&endpoint->obqueue); // press is now in flight
    for (int i = 1; i < HAL_BUFFERS_TEST_SLOTS; ++i) {
        press[3] = (uint8_t)(0x04 + i);
        CHECK(usb_endpoint_in_send(endpoint, press, sizeof(press), 100, false));
    }
    // The host stops polling, the queue is full and the release times out.
    CHECK(usb_endpoint_in_send(endpoint, release, sizeof(release), 100, false));
    CHECK(usbGetTransmitStatusI(&USBD1, ep));

    uint8_t received[9];
    host_polls_shared(received); // the old press finally arrives
    CHECK(received[3] == 0x04);
    CHECK(usbGetTransmitStatusI(&USBD1, ep)); // the release was started
    host_polls_shared(received);
    CHECK(memcmp(received, release, sizeof(release)) == 0);
    CHECK(obqIsEmptyI(&endpoint->obqueue));
    CHECK(report_keyboard.data[3] == 0); // GET_REPORT shows the released state

    // Configure and suspend cancel the transfer, so no completion is skipped.
    for (int reset = 0; reset < 2; ++reset) {
        CHECK(usb_endpoint_in_send(endpoint, press, sizeof(press), 100, false));
        endpoint->obqueue.notify(&endpoint->obqueue);
        for (int i = 1; i < HAL_BUFFERS_TEST_SLOTS; ++i) {
            CHECK(usb_endpoint_in_send(endpoint, press, sizeof(press), 100, false));
        }
        CHECK(usb_endpoint_in_send(endpoint, release, sizeof(release), 100, false));
        USBD1.transmitting = 0;
        if (reset) {
            usb_endpoint_in_suspend_cb(endpoint);
            usb_endpoint_in_wakeup_cb(endpoint);
        } else {
            usb_endpoint_in_configure_cb(endpoint);
        }
        CHECK(usb_endpoint_in_send(endpoint, release, sizeof(release), 100, false));
        endpoint->obqueue.notify(&endpoint->obqueue);
        host_polls_shared(received);
        CHECK(obqIsEmptyI(&endpoint->obqueue));
    }
    CHECK(guards_intact());
}

static void test_transmit_completion_and_raw_reports(void) {
    setup_endpoints();
    set_clock(500);

    uint8_t keyboard_payload[9] = {REPORT_ID_KEYBOARD, 0x01, 0x00, 0x1E, 0x1F, 0x20, 0x21, 0x22, 0x23};
    push_shared_tx(keyboard_payload, sizeof(keyboard_payload));
    CHECK(report_keyboard.last_report == 500);
    CHECK(report_keyboard.length == sizeof(keyboard_payload));
    CHECK(memcmp(report_keyboard.data, keyboard_payload, sizeof(keyboard_payload)) == 0);
    CHECK(report_system.last_report == 0 && report_nkro.last_report == 0);

    set_clock(560);
    uint8_t nkro_payload[32];
    for (int i = 0; i < (int)sizeof(nkro_payload); i++) {
        nkro_payload[i] = (uint8_t)(i == 0 ? REPORT_ID_NKRO : i);
    }
    push_shared_tx(nkro_payload, sizeof(nkro_payload));
    CHECK(report_nkro.last_report == 560);
    CHECK(report_nkro.length == sizeof(nkro_payload));
    CHECK(memcmp(report_nkro.data, nkro_payload, sizeof(nkro_payload)) == 0);
    CHECK(report_keyboard.last_report == 500 && memcmp(report_keyboard.data, keyboard_payload, sizeof(keyboard_payload)) == 0);

    // Transmit completion for a report ID with no storage entry is a no-op.
    uint8_t missing_payload[3] = {2, 0x11, 0x22};
    push_shared_tx(missing_payload, sizeof(missing_payload));
    CHECK(report_keyboard.last_report == 500 && report_nkro.last_report == 560);
    CHECK(report_system.last_report == 0 && report_consumer.last_report == 0);

    set_clock(620);
    uint8_t raw_payload[32];
    for (int i = 0; i < (int)sizeof(raw_payload); i++) {
        raw_payload[i] = (uint8_t)(0xA0 + i);
    }
    push_raw_tx(raw_payload, sizeof(raw_payload));
    CHECK(report_raw.last_report == 620);
    CHECK(report_raw.length == sizeof(raw_payload));
    CHECK(memcmp(report_raw.data, raw_payload, sizeof(raw_payload)) == 0);
    CHECK(report_keyboard.last_report == 500 && report_nkro.last_report == 560);

    uint8_t raw_update[32];
    memcpy(raw_update, raw_payload, sizeof(raw_update));
    raw_update[0] = 0x55;
    set_clock(650);
    usb_set_report(h_raw_reports, raw_update, sizeof(raw_update));
    CHECK(report_raw.last_report == 650 && report_raw.length == sizeof(raw_update));
    CHECK(memcmp(report_raw.data, raw_update, sizeof(raw_update)) == 0);

    guarded_report_t fetched;
    guard_fill(&fetched);
    memset(&fetched.report, 0, sizeof(fetched.report));
    usb_get_report(h_raw_reports, 0, &fetched.report);
    CHECK(fetched.report.length == sizeof(raw_update));
    CHECK(memcmp(fetched.report.data, raw_update, sizeof(raw_update)) == 0);
    CHECK(guard_intact(&fetched));

    usb_reset_report(h_raw_reports);
    CHECK(report_raw.idle_rate == 0 && report_raw.last_report == 0);
    CHECK(report_raw.length == sizeof(raw_update));
    for (size_t i = 0; i < sizeof(raw_update); i++) {
        CHECK(report_raw.data[i] == 0);
    }
    CHECK(report_keyboard.last_report == 500 && report_nkro.last_report == 560);

    // Boot protocol sends an 8-byte keyboard report without a report ID.
    // Modifier byte 0 maps to report slot 0 (unused), so cached state stays.
    uint8_t boot_zero_mods[8] = {0x00, 0x00, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09};
    usb_fs_report_t snap[5];
    snapshot_reports(snap);
    push_shared_tx(boot_zero_mods, sizeof(boot_zero_mods));
    CHECK(reports_match_snapshot(snap));
    CHECK(guards_intact());

    // Oversized transfer lengths from a stress queue are rejected without
    // corrupting cached reports or adjacent guard bytes.
    uint8_t oversized[64];
    memset(oversized, 0, sizeof(oversized));
    oversized[0] = REPORT_ID_KEYBOARD;
    for (int i = 1; i < (int)sizeof(oversized); i++) {
        oversized[i] = (uint8_t)(i ^ 0x3C);
    }
    if (USB_FS_REPORT_DATA_CAPACITY < 64) {
        snapshot_reports(snap);
        push_shared_tx(oversized, 33);
        push_shared_tx(oversized, 64);
        push_raw_tx(oversized, 33);
        push_raw_tx(oversized, 64);
        CHECK(reports_match_snapshot(snap));
        CHECK(guards_intact());
    } else {
        set_clock(500);
        snapshot_reports(snap);
        push_shared_tx(oversized, 64);
        CHECK(report_keyboard.last_report == 500);
        CHECK(report_keyboard.length == 64);
        CHECK(memcmp(report_keyboard.data, oversized, 64) == 0);
        CHECK(guard_intact(&guarded_keyboard));
        CHECK(guard_intact(&guarded_raw));
        // Restore the keyboard report after the full-size control write.
        init_reports();
    }
}

static void test_tracked_terminal_transfer(void) {
    setup_endpoints();
    usb_endpoint_in_t *ep = &usb_endpoints_in[USB_ENDPOINT_IN_SHARED];
    const uint8_t held[9] = {REPORT_ID_KEYBOARD, 0x02, 0, 4};
    const uint8_t neutral[32] = {REPORT_ID_NKRO};
    usb_in_progress_t before = usb_endpoint_in_progress(ep);
    CHECK(usb_endpoint_in_try_send_tracked(ep, held, sizeof(held), before));
    CHECK(usb_endpoint_in_progress(ep).completed == before.completed);
    CHECK(!usb_endpoint_in_try_send_tracked(ep, neutral, sizeof(neutral), before));

    USBD1.transmitting = 0;
    usb_endpoint_in_tx_complete_cb(&USBD1, ep->config.ep);
    CHECK(!memcmp(report_keyboard.data, held, sizeof(held)));
    CHECK(!usb_endpoint_in_try_send_tracked(ep, neutral, sizeof(neutral), before));
    before = usb_endpoint_in_progress(ep);
    CHECK(usb_endpoint_in_try_send_tracked(ep, neutral, sizeof(neutral), before));
    USBD1.transmitting = 0;
    usb_endpoint_in_tx_complete_cb(&USBD1, ep->config.ep);
    CHECK(usb_endpoint_in_progress(ep).completed == (uint16_t)(before.completed + 1));
    CHECK(!memcmp(report_nkro.data, neutral, sizeof(neutral)));

    before = usb_endpoint_in_progress(ep);
    CHECK(usb_endpoint_in_try_send_tracked(ep, neutral, sizeof(neutral), before));
    usb_endpoint_in_suspend_cb(ep);
    USBD1.state = USB_SUSPENDED;
    USBD1.transmitting = 0;
    CHECK(usb_endpoint_in_progress(ep).completed == before.completed);
    CHECK(usb_endpoint_in_progress(ep).epoch != before.epoch);
    USBD1.state = USB_ACTIVE;
    usb_endpoint_in_configure_cb(ep);
    CHECK(!usb_endpoint_in_try_send_tracked(ep, neutral, sizeof(neutral), before));
    CHECK(usb_endpoint_in_try_send_tracked(ep, neutral, sizeof(neutral), usb_endpoint_in_progress(ep)));
}

static void test_callbacks_shared_and_raw(void) {
    setup_endpoints();
    set_clock(700);

    uint8_t keyboard_payload[9] = {REPORT_ID_KEYBOARD, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00};
    usb_shared_set_report(h_shared_reports, keyboard_payload, sizeof(keyboard_payload));
    uint8_t consumer_payload[3] = {REPORT_ID_CONSUMER, 0xCD, 0x00};
    usb_shared_set_report(h_shared_reports, consumer_payload, sizeof(consumer_payload));

    set_setup_packet(0, 0, REPORT_ID_KEYBOARD, 0, SHARED_INTERFACE, 9);
    CHECK(usb_get_report_cb(&USBD1));
    CHECK(USBD1.ep0n == sizeof(keyboard_payload));
    CHECK(USBD1.ep0next != NULL && memcmp(USBD1.ep0next, keyboard_payload, sizeof(keyboard_payload)) == 0);

    set_setup_packet(0, 0, REPORT_ID_CONSUMER, 0, SHARED_INTERFACE, 3);
    CHECK(usb_get_report_cb(&USBD1));
    CHECK(USBD1.ep0n == sizeof(consumer_payload));
    CHECK(USBD1.ep0next != NULL && memcmp(USBD1.ep0next, consumer_payload, sizeof(consumer_payload)) == 0);

    set_setup_packet(0, 0, 0, 0, RAW_INTERFACE, 32);
    CHECK(usb_get_report_cb(&USBD1));
    CHECK(USBD1.ep0n == RAW_EPSIZE && USBD1.ep0next != NULL);
    CHECK(memcmp(USBD1.ep0next, report_raw.data, RAW_EPSIZE) == 0);

    set_setup_packet(0, 0, REPORT_ID_KEYBOARD, 0, TOTAL_INTERFACES, 9);
    CHECK(!usb_get_report_cb(&USBD1));
    set_setup_packet(0, 0, 9, 0, SHARED_INTERFACE, 9);
    CHECK(!usb_get_report_cb(&USBD1));

    // SET_IDLE / GET_IDLE through the shared and Raw HID descriptors.
    set_setup_packet(0, 0, REPORT_ID_SYSTEM, 5, SHARED_INTERFACE, 0);
    CHECK(usb_set_idle_cb(&USBD1));
    CHECK(report_system.idle_rate == 20);
    CHECK(report_keyboard.idle_rate == 0 && report_consumer.idle_rate == 0 && report_raw.idle_rate == 0);
    CHECK(USBD1.ep0n == 0 && USBD1.ep0next == NULL);

    set_setup_packet(0, 0, REPORT_ID_SYSTEM, 0, SHARED_INTERFACE, 1);
    CHECK(usb_get_idle_cb(&USBD1));
    CHECK(USBD1.ep0n == 1 && USBD1.ep0next != NULL && USBD1.ep0next[0] == 5);

    // Shared SET_IDLE report_id 0 is deliberately rejected by the handler.
    set_setup_packet(0, 0, 0, 9, SHARED_INTERFACE, 0);
    CHECK(usb_set_idle_cb(&USBD1));
    CHECK(report_keyboard.idle_rate == 0 && report_system.idle_rate == 20);

    set_setup_packet(0, 0, 0, 7, RAW_INTERFACE, 0);
    CHECK(usb_set_idle_cb(&USBD1));
    CHECK(report_raw.idle_rate == 28);
    set_setup_packet(0, 0, 0, 0, RAW_INTERFACE, 1);
    CHECK(usb_get_idle_cb(&USBD1));
    CHECK(USBD1.ep0n == 1 && USBD1.ep0next != NULL && USBD1.ep0next[0] == 7);

    set_setup_packet(0, 0, 0, 0, TOTAL_INTERFACES, 0);
    CHECK(!usb_set_idle_cb(&USBD1));
    set_setup_packet(0, 0, 0, 0, TOTAL_INTERFACES, 1);
    CHECK(!usb_get_idle_cb(&USBD1));

    // GET_REPORT clamps a corrupted oversized cached length to the capacity
    // instead of overflowing the ISR scratch report.
    uint8_t cached_prefix[USB_FS_REPORT_DATA_CAPACITY];
    memcpy(cached_prefix, report_keyboard.data, sizeof(cached_prefix));
    report_keyboard.length = USB_FS_REPORT_DATA_CAPACITY + 32;
    set_setup_packet(0, 0, REPORT_ID_KEYBOARD, 0, SHARED_INTERFACE, 9);
    CHECK(usb_get_report_cb(&USBD1));
    CHECK(USBD1.ep0n == USB_FS_REPORT_DATA_CAPACITY);
    CHECK(USBD1.ep0next != NULL
          && memcmp(USBD1.ep0next, cached_prefix, sizeof(cached_prefix)) == 0);
    CHECK(guards_intact());
}

static void expect_get_report_rejected(uint8_t report_id, uint16_t interface) {
    set_setup_packet(0, 0, report_id, 0, interface, USB_FS_REPORT_DATA_CAPACITY);
    USBD1.ep0next = NULL;
    USBD1.ep0n = SIZE_MAX;
    CHECK(!usb_get_report_cb(&USBD1));
    CHECK(USBD1.ep0next == NULL && USBD1.ep0n == SIZE_MAX);
}

static void expect_get_report(uint8_t report_id, uint16_t interface, const uint8_t *payload, size_t length) {
    set_setup_packet(0, 0, report_id, 0, interface, length);
    USBD1.ep0next = NULL;
    USBD1.ep0n = SIZE_MAX;
    CHECK(usb_get_report_cb(&USBD1));
    CHECK(USBD1.ep0n == length && USBD1.ep0next != NULL
          && memcmp(USBD1.ep0next, payload, length) == 0);
}

static void test_get_report_rejects_undeclared_ids(void) {
    setup_endpoints();

    // Run before any successful GET_REPORT in this process, while the
    // callback's static scratch still has its initial zero length.
    usb_fs_report_t snap[5];
    snapshot_reports(snap);
    expect_get_report_rejected(2, SHARED_INTERFACE);
    CHECK(reports_match_snapshot(snap));
    CHECK(guards_intact());

    static const uint8_t keyboard[9] = {REPORT_ID_KEYBOARD, 0x02, 0, 0x04};
    static const uint8_t system[3] = {REPORT_ID_SYSTEM, 0x81, 0};
    static const uint8_t consumer[3] = {REPORT_ID_CONSUMER, 0xCD, 0};
    static const uint8_t nkro[32] = {REPORT_ID_NKRO, 0x01, 0x10, [31] = 0x42};
    static const uint8_t unused_ids[] = {0, 2, 5, 7, 8};
    usb_shared_set_report(h_shared_reports, keyboard, sizeof(keyboard));
    usb_shared_set_report(h_shared_reports, system, sizeof(system));
    usb_shared_set_report(h_shared_reports, consumer, sizeof(consumer));
    usb_shared_set_report(h_shared_reports, nkro, sizeof(nkro));
    snapshot_reports(snap);

    for (size_t i = 0; i < sizeof(unused_ids); i++) {
        expect_get_report(REPORT_ID_KEYBOARD, SHARED_INTERFACE, keyboard, sizeof(keyboard));
        expect_get_report_rejected(unused_ids[i], SHARED_INTERFACE);
        expect_get_report(REPORT_ID_NKRO, SHARED_INTERFACE, nkro, sizeof(nkro));
        expect_get_report_rejected(unused_ids[i], SHARED_INTERFACE);
        CHECK(reports_match_snapshot(snap));
        CHECK(guards_intact());
    }

    expect_get_report_rejected(REPORT_ID_COUNT + 1, SHARED_INTERFACE);
    expect_get_report_rejected(UINT8_MAX, SHARED_INTERFACE);
    expect_get_report_rejected(REPORT_ID_KEYBOARD, TOTAL_INTERFACES);
    expect_get_report_rejected(REPORT_ID_KEYBOARD, UNMAPPED_INTERFACE);
    expect_get_report(REPORT_ID_SYSTEM, SHARED_INTERFACE, system, sizeof(system));
    expect_get_report(REPORT_ID_CONSUMER, SHARED_INTERFACE, consumer, sizeof(consumer));

    // Raw HID uses ID 0. Its non-shared getter historically ignores other
    // in-range IDs, independently of the shared endpoint's ID validation.
    expect_get_report(0, RAW_INTERFACE, report_raw.data, report_raw.length);
    expect_get_report(REPORT_ID_KEYBOARD, RAW_INTERFACE, report_raw.data, report_raw.length);
    expect_get_report_rejected(REPORT_ID_COUNT + 1, RAW_INTERFACE);
    CHECK(reports_match_snapshot(snap));
    CHECK(guards_intact());

    // A present report with zero cached bytes is a successful lookup.
    report_raw.length = 0;
    snapshot_reports(snap);
    expect_get_report(0, RAW_INTERFACE, report_raw.data, 0);
    CHECK(reports_match_snapshot(snap));
    CHECK(guards_intact());
}

static void test_idle_rates_and_polling(void) {
    setup_endpoints();
    set_clock(1000);

    CHECK(!usb_shared_idle_timer_elapsed(h_shared_reports, REPORT_ID_KEYBOARD));
    CHECK(!usb_idle_timer_elapsed(h_raw_reports, 0));

    usb_shared_set_idle_rate(h_shared_reports, REPORT_ID_KEYBOARD, 1);
    CHECK(report_keyboard.idle_rate == 4);
    CHECK(usb_shared_get_idle_rate(h_shared_reports, REPORT_ID_KEYBOARD) == 1);
    CHECK(usb_shared_get_idle_rate(h_shared_reports, REPORT_ID_SYSTEM) == 0);
    usb_shared_set_idle_rate(h_shared_reports, REPORT_ID_SYSTEM, 2);
    CHECK(report_system.idle_rate == 8 && report_keyboard.idle_rate == 4);

    uint8_t keyboard_payload[9] = {REPORT_ID_KEYBOARD, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00};
    usb_shared_set_report(h_shared_reports, keyboard_payload, sizeof(keyboard_payload));
    uint8_t system_payload[3] = {REPORT_ID_SYSTEM, 0x81, 0x00};
    usb_shared_set_report(h_shared_reports, system_payload, sizeof(system_payload));
    CHECK(report_keyboard.last_report == 1000 && report_system.last_report == 1000);

    set_clock(1003);
    CHECK(!usb_shared_idle_timer_elapsed(h_shared_reports, REPORT_ID_KEYBOARD));
    CHECK(!usb_shared_idle_timer_elapsed(h_shared_reports, REPORT_ID_SYSTEM));
    set_clock(1004);
    CHECK(usb_shared_idle_timer_elapsed(h_shared_reports, REPORT_ID_KEYBOARD));
    CHECK(!usb_shared_idle_timer_elapsed(h_shared_reports, REPORT_ID_SYSTEM));
    set_clock(1008);
    CHECK(usb_shared_idle_timer_elapsed(h_shared_reports, REPORT_ID_SYSTEM));

    set_clock(1004);
    clear_sent();
    usb_idle_task();
    CHECK(h_sent_count == 1);
    CHECK(h_last_sent_endpoint == USB_ENDPOINT_IN_SHARED);
    CHECK(h_last_sent_size == sizeof(keyboard_payload));
    CHECK(memcmp(h_last_sent_data, keyboard_payload, sizeof(keyboard_payload)) == 0);

    // Raw HID idle polling uses report ID 0 on its own endpoint.
    usb_set_idle_rate(h_raw_reports, 0, 1);
    CHECK(report_raw.idle_rate == 4);
    uint8_t raw_payload[32];
    for (int i = 0; i < (int)sizeof(raw_payload); i++) {
        raw_payload[i] = (uint8_t)i;
    }
    usb_set_report(h_raw_reports, raw_payload, sizeof(raw_payload));
    set_clock(1008);
    clear_sent();
    usb_idle_task();
    CHECK(h_sent_count >= 1);
    CHECK(h_last_sent_endpoint == USB_ENDPOINT_IN_RAW);
    CHECK(h_last_sent_size == sizeof(raw_payload));
    CHECK(memcmp(h_last_sent_data, raw_payload, sizeof(raw_payload)) == 0);

    // An active/busy endpoint is not polled by the idle task.
    usb_set_idle_rate(h_raw_reports, 0, 0);
    usb_shared_set_idle_rate(h_shared_reports, REPORT_ID_SYSTEM, 0);
    USBD1.transmitting = (uint16_t)(1U << SHARED_IN_EPNUM);
    clear_sent();
    usb_idle_task();
    CHECK(h_sent_count == 0);
    USBD1.transmitting = 0;

    // Clear the remaining idle rate; a subsequent task scan finds none.
    usb_shared_set_idle_rate(h_shared_reports, REPORT_ID_KEYBOARD, 0);
    CHECK(report_keyboard.idle_rate == 0);
    clear_sent();
    usb_idle_task();
    CHECK(h_sent_count == 0);
    CHECK(guards_intact());

    // Retransmit the largest report at full capacity on the Raw endpoint.
    usb_set_idle_rate(h_raw_reports, 0, 1);
    uint8_t max_raw[USB_FS_REPORT_DATA_CAPACITY];
    for (size_t i = 0; i < sizeof(max_raw); i++) {
        max_raw[i] = (uint8_t)(0x40 + i);
    }
    set_clock(1000);
    usb_set_report(h_raw_reports, max_raw, sizeof(max_raw));
    set_clock(1004);
    clear_sent();
    usb_idle_task();
    CHECK(h_sent_count >= 1);
    CHECK(h_last_sent_endpoint == USB_ENDPOINT_IN_RAW);
    CHECK(h_last_sent_size == sizeof(max_raw));
    CHECK(memcmp(h_last_sent_data, max_raw, sizeof(max_raw)) == 0);
    CHECK(guards_intact());
}

static void test_suspend_resume_configure_stop(void) {
    setup_endpoints();
    set_clock(2000);

    uint8_t keyboard_payload[9] = {REPORT_ID_KEYBOARD, 0x02, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00};
    uint8_t raw_payload[32];
    for (int i = 0; i < (int)sizeof(raw_payload); i++) {
        raw_payload[i] = (uint8_t)(0x10 + i);
    }
    usb_shared_set_report(h_shared_reports, keyboard_payload, sizeof(keyboard_payload));
    usb_shared_set_idle_rate(h_shared_reports, REPORT_ID_KEYBOARD, 3);
    usb_set_report(h_raw_reports, raw_payload, sizeof(raw_payload));
    usb_set_idle_rate(h_raw_reports, 0, 2);
    CHECK(report_keyboard.last_report == 2000 && report_keyboard.idle_rate == 12);
    CHECK(report_raw.last_report == 2000 && report_raw.idle_rate == 8);

    // Suspend resets only the endpoint passed in, as the USB event loop calls
    // each endpoint's suspend callback.
    usb_endpoint_in_suspend_cb(&usb_endpoints_in[USB_ENDPOINT_IN_SHARED]);
    CHECK(usb_endpoints_in[USB_ENDPOINT_IN_SHARED].obqueue.suspended);
    CHECK(report_keyboard.last_report == 0 && report_keyboard.idle_rate == 0);
    CHECK(report_nkro.last_report == 0 && report_system.last_report == 0);
    for (size_t i = 0; i < sizeof(keyboard_payload); i++) {
        CHECK(report_keyboard.data[i] == 0);
    }
    CHECK(report_raw.length == sizeof(raw_payload));
    CHECK(report_raw.last_report == 2000 && report_raw.idle_rate == 8);
    CHECK(memcmp(report_raw.data, raw_payload, sizeof(raw_payload)) == 0);

    usb_endpoint_in_suspend_cb(&usb_endpoints_in[USB_ENDPOINT_IN_RAW]);
    CHECK(usb_endpoints_in[USB_ENDPOINT_IN_RAW].obqueue.suspended);
    CHECK(report_raw.last_report == 0 && report_raw.idle_rate == 0);
    for (size_t i = 0; i < sizeof(raw_payload); i++) {
        CHECK(report_raw.data[i] == 0);
    }

    usb_endpoint_in_wakeup_cb(&usb_endpoints_in[USB_ENDPOINT_IN_SHARED]);
    usb_endpoint_in_wakeup_cb(&usb_endpoints_in[USB_ENDPOINT_IN_RAW]);
    CHECK(!usb_endpoints_in[USB_ENDPOINT_IN_SHARED].obqueue.suspended);
    CHECK(!usb_endpoints_in[USB_ENDPOINT_IN_RAW].obqueue.suspended);

    USBD1.epc[SHARED_IN_EPNUM] = NULL;
    USBD1.epc[RAW_IN_EPNUM] = NULL;
    h_init_ep_calls = 0;
    usb_endpoint_in_configure_cb(&usb_endpoints_in[USB_ENDPOINT_IN_SHARED]);
    usb_endpoint_in_configure_cb(&usb_endpoints_in[USB_ENDPOINT_IN_RAW]);
    CHECK(h_init_ep_calls == 2);
    CHECK(USBD1.epc[SHARED_IN_EPNUM] == &usb_endpoints_in[USB_ENDPOINT_IN_SHARED].ep_config);
    CHECK(USBD1.epc[RAW_IN_EPNUM] == &usb_endpoints_in[USB_ENDPOINT_IN_RAW].ep_config);

    // Stop clears the endpoint parameter binding and resets its report storage.
    usb_shared_set_report(h_shared_reports, keyboard_payload, sizeof(keyboard_payload));
    usb_set_report(h_raw_reports, raw_payload, sizeof(raw_payload));
    usb_endpoint_in_stop(&usb_endpoints_in[USB_ENDPOINT_IN_SHARED]);
    CHECK(USBD1.in_params[SHARED_IN_EPNUM - 1] == NULL);
    CHECK(usb_endpoints_in[USB_ENDPOINT_IN_SHARED].obqueue.suspended);
    CHECK(report_keyboard.last_report == 0 && report_keyboard.idle_rate == 0);
    CHECK(report_keyboard.data[0] == 0);
    CHECK(report_raw.last_report == 2000 && report_raw.length == sizeof(raw_payload));
    CHECK(memcmp(report_raw.data, raw_payload, sizeof(raw_payload)) == 0);
    CHECK(guards_intact());
}

static void test_bounds_lengths_and_invalid_inputs(void) {
    setup_endpoints();
    uint8_t payload[96];
    for (size_t i = 0; i < sizeof(payload); i++) {
        payload[i] = (uint8_t)(i * 7 + 3);
    }
    const size_t lengths[] = {0, 1, 31, 32, 33, 64, 65};

    // Nonshared Raw report copy path: accepted lengths update cached state;
    // zero, oversized and NULL inputs leave it untouched.
    for (size_t index = 0; index < sizeof(lengths) / sizeof(lengths[0]); index++) {
        const size_t length = lengths[index];
        const uint32_t now = 3000U + (uint32_t)index;
        set_clock(now);
        usb_fs_report_t snap[5];
        snapshot_reports(snap);
        usb_set_report(h_raw_reports, length == 0 ? NULL : payload, length);
        if (length == 0) {
            usb_set_report(h_raw_reports, payload, 0);
        }
        const bool accepted = length > 0 && length <= USB_FS_REPORT_DATA_CAPACITY;
        if (accepted) {
            CHECK(report_raw.last_report == now);
            CHECK(report_raw.length == length);
            CHECK(memcmp(report_raw.data, payload, length) == 0);
            memcpy(&snap[4], &report_raw, sizeof(report_raw));
        }
        CHECK(reports_match_snapshot(snap));
        CHECK(guards_intact());
    }
    usb_fs_report_t snap[5];
    snapshot_reports(snap);
    usb_set_report(h_raw_reports, NULL, 4);
    CHECK(reports_match_snapshot(snap));
    CHECK(guards_intact());

    // Shared report copy path: zero length is rejected before data[0] ID
    // access, oversized lengths preserve all cached reports, and valid
    // lengths update only the addressed report.
    uint8_t shared_payload[96];
    memcpy(shared_payload, payload, sizeof(shared_payload));
    shared_payload[0] = REPORT_ID_NKRO;
    for (size_t index = 0; index < sizeof(lengths) / sizeof(lengths[0]); index++) {
        const size_t length = lengths[index];
        const uint32_t now = 4000U + (uint32_t)index;
        set_clock(now);
        snapshot_reports(snap);
        usb_shared_set_report(h_shared_reports, length == 0 ? NULL : shared_payload, length);
        if (length == 0) {
            usb_shared_set_report(h_shared_reports, shared_payload, 0);
        }
        const bool accepted = length > 0 && length <= USB_FS_REPORT_DATA_CAPACITY;
        if (accepted) {
            CHECK(report_nkro.last_report == now);
            CHECK(report_nkro.length == length);
            CHECK(memcmp(report_nkro.data, shared_payload, length) == 0);
            memcpy(&snap[3], &report_nkro, sizeof(report_nkro));
        }
        CHECK(reports_match_snapshot(snap));
        CHECK(guards_intact());
    }

    // Unsupported IDs and NULL report arrays are ignored without changes.
    const uint8_t bad_ids[] = {0, 2, 5, 7, 8, 9, 255};
    for (size_t index = 0; index < sizeof(bad_ids) / sizeof(bad_ids[0]); index++) {
        uint8_t bad_payload[3] = {bad_ids[index], 0xAA, 0xBB};
        snapshot_reports(snap);
        usb_shared_set_report(h_shared_reports, bad_payload, sizeof(bad_payload));
        CHECK(reports_match_snapshot(snap));
        CHECK(guards_intact());
        guarded_report_t scratch;
        guard_fill(&scratch);
        memset(&scratch.report, 0x5A, sizeof(scratch.report));
        usb_shared_get_report(h_shared_reports, bad_ids[index], &scratch.report);
        CHECK(scratch.report.length == (size_t)0x5A5A5A5A5A5A5A5AULL
              || scratch.report.length == (size_t)0x5A5A5A5AULL);
        CHECK(guard_intact(&scratch));
        (void)usb_shared_get_idle_rate(h_shared_reports, bad_ids[index]);
        usb_shared_set_idle_rate(h_shared_reports, bad_ids[index], 5);
        CHECK(reports_match_snapshot(snap));
    }
    usb_set_report(NULL, shared_payload, 3);
    usb_shared_set_report(NULL, shared_payload, 3);
    usb_get_report(NULL, 0, &report_raw);
    usb_shared_get_report(h_shared_reports, REPORT_ID_KEYBOARD, NULL);
    usb_reset_report(NULL);
    usb_shared_reset_report(NULL);
    CHECK(guards_intact());

    // Retrieval clamps a corrupted oversized cached length instead of
    // overflowing the caller's scratch object.
    usb_shared_set_report(h_shared_reports, shared_payload, 32);
    snapshot_reports(snap);
    report_nkro.length = USB_FS_REPORT_DATA_CAPACITY + 32;
    uint8_t expected_prefix[USB_FS_REPORT_DATA_CAPACITY];
    memcpy(expected_prefix, report_nkro.data, sizeof(expected_prefix));
    guarded_report_t fetched;
    guard_fill(&fetched);
    memset(&fetched.report, 0x5A, sizeof(fetched.report));
    usb_shared_get_report(h_shared_reports, REPORT_ID_NKRO, &fetched.report);
    CHECK(fetched.report.length == USB_FS_REPORT_DATA_CAPACITY);
    CHECK(memcmp(fetched.report.data, expected_prefix, sizeof(expected_prefix)) == 0);
    CHECK(guard_intact(&fetched));
    CHECK(guards_intact());

    report_raw.length = USB_FS_REPORT_DATA_CAPACITY + 32;
    memcpy(expected_prefix, report_raw.data, sizeof(expected_prefix));
    guard_fill(&fetched);
    memset(&fetched.report, 0x5A, sizeof(fetched.report));
    usb_get_report(h_raw_reports, 0, &fetched.report);
    CHECK(fetched.report.length == USB_FS_REPORT_DATA_CAPACITY);
    CHECK(memcmp(fetched.report.data, expected_prefix, sizeof(expected_prefix)) == 0);
    CHECK(guard_intact(&fetched));
    CHECK(guards_intact());

    // Reset clamps a corrupted length before zeroing.
    report_raw.length = USB_FS_REPORT_DATA_CAPACITY + 32;
    usb_reset_report(h_raw_reports);
    CHECK(report_raw.length == USB_FS_REPORT_DATA_CAPACITY);
    CHECK(report_raw.idle_rate == 0 && report_raw.last_report == 0);
    for (size_t i = 0; i < USB_FS_REPORT_DATA_CAPACITY; i++) {
        CHECK(report_raw.data[i] == 0);
    }
    CHECK(guards_intact());
}

static void test_report_capacity_and_legacy_ids(void) {
    setup_endpoints();
    set_clock(3000);

    uint8_t pattern[USB_FS_REPORT_DATA_CAPACITY];
    for (size_t i = 0; i < sizeof(pattern); i++) {
        pattern[i] = (uint8_t)(i ^ 0xA5);
    }
    usb_set_report(h_raw_reports, pattern, sizeof(pattern));
    CHECK(report_raw.length == USB_FS_REPORT_DATA_CAPACITY);
    CHECK(memcmp(report_raw.data, pattern, sizeof(pattern)) == 0);
    CHECK(report_raw.last_report == 3000);
    guarded_report_t fetched;
    guard_fill(&fetched);
    memset(&fetched.report, 0, sizeof(fetched.report));
    usb_get_report(h_raw_reports, 0, &fetched.report);
    CHECK(fetched.report.length == USB_FS_REPORT_DATA_CAPACITY);
    CHECK(memcmp(fetched.report.data, pattern, sizeof(pattern)) == 0);
    CHECK(guard_intact(&fetched));
    usb_reset_report(h_raw_reports);
    CHECK(report_raw.length == USB_FS_REPORT_DATA_CAPACITY);
    for (size_t i = 0; i < sizeof(pattern); i++) {
        CHECK(report_raw.data[i] == 0);
    }
    CHECK(guards_intact());

    // The full-size 64-byte control still accepts 64 bytes; the 32-byte
    // Snowfox build rejects it and preserves the previous valid report.
    uint8_t sixty_four[64];
    for (int i = 0; i < 64; i++) {
        sixty_four[i] = (uint8_t)(i ^ 0x5A);
    }
    usb_fs_report_t snap[5];
    snapshot_reports(snap);
    set_clock(3100);
    usb_set_report(h_raw_reports, sixty_four, sizeof(sixty_four));
    if (USB_FS_REPORT_DATA_CAPACITY == 64) {
        CHECK(report_raw.length == 64);
        CHECK(report_raw.last_report == 3100);
        CHECK(memcmp(report_raw.data, sixty_four, 64) == 0);
    } else {
        CHECK(reports_match_snapshot(snap));
    }
    CHECK(guards_intact());

    // Legacy shared-endpoint IDs and report sizes relied on by existing
    // default/VIA keymaps remain unchanged.
    init_reports();
    CHECK(h_shared_reports[REPORT_ID_KEYBOARD] != NULL && report_keyboard.length == 9);
    CHECK(h_shared_reports[REPORT_ID_SYSTEM] != NULL && report_system.length == 3);
    CHECK(h_shared_reports[REPORT_ID_CONSUMER] != NULL && report_consumer.length == 3);
    CHECK(h_shared_reports[REPORT_ID_NKRO] != NULL && report_nkro.length == 32);
    CHECK(report_keyboard.data[0] == REPORT_ID_KEYBOARD);
    CHECK(report_system.data[0] == REPORT_ID_SYSTEM);
    CHECK(report_consumer.data[0] == REPORT_ID_CONSUMER);
    CHECK(report_nkro.data[0] == REPORT_ID_NKRO);
    CHECK(guards_intact());
}

int main(void) {
    test_layout_and_initialization();
    test_shared_reports_keep_distinct_state();
    test_transmit_completion_and_raw_reports();
    test_tracked_terminal_transfer();
    test_timeout_does_not_lose_newest_report();
    test_get_report_rejects_undeclared_ids();
    test_callbacks_shared_and_raw();
    test_idle_rates_and_polling();
    test_suspend_resume_configure_stop();
    test_bounds_lengths_and_invalid_inputs();
    test_report_capacity_and_legacy_ids();

    CHECK(guards_intact());
    if (h_dbg_failed) {
        fprintf(stderr, "stub debug assertion failed\n");
        h_failures++;
    }
    if (h_failures != 0) {
        fprintf(stderr, "USB report handling checks failed: %d failure(s)\n", h_failures);
        return 1;
    }
    printf("Snowfox USB report handling checks passed.\n");
    return 0;
}

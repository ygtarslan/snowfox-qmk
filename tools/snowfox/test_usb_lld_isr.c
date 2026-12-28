// SPDX-License-Identifier: GPL-2.0-or-later
/* Runs the real LPC11Uxx USB interrupt handler (with the Snowfox dependency
 * patch) against plain-memory registers. Offline simulation only. */
#include <stdio.h>
#include <string.h>
#include "hal.h"

fake_usb_t    fake_usb;
fake_syscon_t fake_syscon;

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpointer-to-int-cast"
#pragma GCC diagnostic ignored "-Wint-to-pointer-cast"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wunused-function"
#include "../../lib/chibios-contrib/os/hal/ports/LPC/LLD/USB/hal_usb_lld.c"
#pragma GCC diagnostic pop

static int      failures;
static unsigned setup_calls[5], in_calls[5], out_calls[5];

#define CHECK(c) ((c) ? 0 : (++failures, fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c)))

void usbObjectInit(USBDriver *usbp) { memset(usbp, 0, sizeof(*usbp)); }
void _usb_reset(USBDriver *usbp) {
    for (int i = 0; i <= USB_MAX_ENDPOINTS; ++i) usbp->epc[i] = NULL;
}
void _usb_suspend(USBDriver *usbp) { (void)usbp; }
void _usb_wakeup(USBDriver *usbp) { (void)usbp; }
void _usb_ep0setup(USBDriver *usbp, usbep_t ep) { (void)usbp; (void)ep; }
void _usb_ep0in(USBDriver *usbp, usbep_t ep) { (void)usbp; (void)ep; }
void _usb_ep0out(USBDriver *usbp, usbep_t ep) { (void)usbp; (void)ep; }
void _usb_isr_invoke_sof_cb(USBDriver *usbp) { (void)usbp; }
void _usb_isr_invoke_setup_cb(USBDriver *usbp, usbep_t ep) { (void)usbp; ++setup_calls[ep]; }
void _usb_isr_invoke_in_cb(USBDriver *usbp, usbep_t ep) { (void)usbp; ++in_calls[ep]; }
void _usb_isr_invoke_out_cb(USBDriver *usbp, usbep_t ep) { (void)usbp; ++out_calls[ep]; }

static USBInEndpointState  in_state;
static USBOutEndpointState out_state;
// Raw HID shape: an interrupt endpoint with an OUT side and no setup callback.
static const USBEndpointConfig raw_config = {.in_maxsize = 32, .out_maxsize = 32, .in_state = &in_state, .out_state = &out_state};
static const USBEndpointConfig control_config = {.in_state = &in_state, .out_state = &out_state};

static void prepare(uint32_t pending, uint32_t enabled, uint32_t device_status) {
    memset(setup_calls, 0, sizeof(setup_calls));
    memset(in_calls, 0, sizeof(in_calls));
    memset(out_calls, 0, sizeof(out_calls));
    memset(&in_state, 0, sizeof(in_state));
    memset(&out_state, 0, sizeof(out_state));
    memset(&fake_usb, 0, sizeof(fake_usb));
    memset(&USBD1, 0, sizeof(USBD1));
    USBD1.epc[0] = &control_config;
    USBD1.epc[1] = &raw_config;
    fake_usb.INTSTAT    = pending;
    fake_usb.INTEN      = enabled;
    fake_usb.DEVCMDSTAT = device_status;
}

int main(void) {
    // A SETUP that arrives while another endpoint is being serviced belongs to
    // endpoint zero. It must not call that endpoint's missing setup callback.
    prepare(USB_INT_EP(2), USB_INT_EP(0) | USB_INT_EP(2), USB_DEVCMDSTAT_SETUP);
    usb_irq_handler();
    CHECK(setup_calls[1] == 0 && out_calls[1] == 1);

    prepare(USB_INT_EP(0), USB_INT_EP(0), USB_DEVCMDSTAT_SETUP);
    usb_irq_handler();
    CHECK(setup_calls[0] == 1);

    // INTSTAT is write-one-to-clear: acknowledge only what was handled.
    prepare(USB_INT_EP(3) | USB_INT_EP(5), USB_INT_EP(3), 0);
    usb_irq_handler();
    CHECK(fake_usb.INTSTAT == USB_INT_EP(3));
    CHECK(in_calls[1] == 1);

    // A bus reset removes the endpoints; stale endpoint flags must be dropped.
    prepare(USB_INT_DEV_INT | USB_INT_EP(2) | USB_INT_EP(3), USB_INT_DEV_INT | USB_INT_EP(2) | USB_INT_EP(3),
            USB_DEVCMDSTAT_DRES_C);
    usb_irq_handler();
    CHECK(in_calls[1] == 0 && out_calls[1] == 0);

    if (failures) {
        printf("LPC USB interrupt checks failed: %d\n", failures);
        return 1;
    }
    printf("Snowfox LPC USB interrupt checks passed.\n");
    return 0;
}

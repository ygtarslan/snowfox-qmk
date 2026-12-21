// SPDX-License-Identifier: GPL-2.0-or-later
// Minimal host-side ChibiOS USB HAL perimeter for the Phase 10.1 native
// harness. Shapes match the LPC USBv1 driver fields used by production
// tmk_core/protocol/chibios/usb_driver.c and usb_report_handling.c.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct USBDriver;

typedef uint8_t usbep_t;
typedef void (*usbepcallback_t)(struct USBDriver *usbp, usbep_t ep);
typedef bool (*usbreqhandler_t)(struct USBDriver *usbp);

#define USB_MAX_ENDPOINTS 4

typedef struct {
    size_t txsize;
} USBInEndpointState;

typedef struct {
    size_t rxsize;
} USBOutEndpointState;

typedef struct {
    uint32_t         ep_mode;
    usbepcallback_t  setup_cb;
    usbepcallback_t  in_cb;
    usbepcallback_t  out_cb;
    uint16_t         in_maxsize;
    uint16_t         out_maxsize;
    USBInEndpointState  *in_state;
    USBOutEndpointState *out_state;
    uint16_t         ep_buffers;
    uint8_t         *setup_buf;
} USBEndpointConfig;

typedef enum {
    USB_UNINIT    = 0,
    USB_STOP      = 1,
    USB_READY     = 2,
    USB_SELECTED  = 3,
    USB_ACTIVE    = 4,
    USB_SUSPENDED = 5
} usbstate_t;

typedef struct {
    uint32_t dummy;
} USBConfig;

typedef struct USBDriver USBDriver;

struct USBDriver {
    usbstate_t                state;
    const USBConfig          *config;
    uint16_t                  transmitting;
    uint16_t                  receiving;
    const USBEndpointConfig  *epc[USB_MAX_ENDPOINTS + 1];
    void                     *in_params[USB_MAX_ENDPOINTS];
    void                     *out_params[USB_MAX_ENDPOINTS];
    uint8_t                  *ep0next;
    size_t                    ep0n;
    void                     *ep0endcb;
    uint8_t                   setup[8];
    uint16_t                  status;
    uint8_t                   address;
    uint8_t                   configuration;
    usbstate_t                saved_state;
};

#define USB_EP_MODE_TYPE_CTRL 0x0000U
#define USB_EP_MODE_TYPE_ISOC 0x0001U
#define USB_EP_MODE_TYPE_BULK 0x0002U
#define USB_EP_MODE_TYPE_INTR 0x0003U

#define usb_lld_endpoint_fields 2, NULL

#define usbGetDriverStateI(usbp) ((usbp)->state)
#define usbGetTransmitStatusI(usbp, ep) (((usbp)->transmitting & (uint16_t)(1U << (unsigned)(ep))) != 0U)
#define usbGetReceiveStatusI(usbp, ep) (((usbp)->receiving & (uint16_t)(1U << (unsigned)(ep))) != 0U)
#define usbGetReceiveTransactionSizeX(usbp, ep) ((void)(usbp), (void)(ep), (size_t)0)
#define usbSetupTransfer(usbp, buf, n, endcb)          \
    do {                                               \
        (usbp)->ep0next  = (uint8_t *)(buf);           \
        (usbp)->ep0n     = (n);                        \
        (usbp)->ep0endcb = (void *)(endcb);            \
    } while (0)

extern USBDriver USBD1;

void usbInitEndpointI(USBDriver *usbp, usbep_t ep, const USBEndpointConfig *epcp);
void usbStartReceiveI(USBDriver *usbp, usbep_t ep, uint8_t *buf, size_t n);
void usbStartTransmitI(USBDriver *usbp, usbep_t ep, const uint8_t *buf, size_t n);

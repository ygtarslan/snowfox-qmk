// SPDX-License-Identifier: GPL-2.0-or-later
// Fake HAL perimeter for the LPC11Uxx USB low level driver: plain memory
// registers and the handful of ChibiOS names the driver refers to.
#pragma once

#include <stddef.h>
#include <stdint.h>

#define TRUE 1
#define FALSE 0
#define HAL_USE_USB TRUE
#define USB_USE_WAIT FALSE
#define LPC_USB_USE_USB1 TRUE
#define LPC_MAINCLK_FREQUENCY 48000000U
#define LPC_USB_IRQ_VECTOR usb_irq_handler
#define LPC_USB_USB1_IRQ_PRIORITY 3
#define USB_IRQn 22

#define OSAL_IRQ_HANDLER(name) void name(void)
#define OSAL_IRQ_PROLOGUE()
#define OSAL_IRQ_EPILOGUE()
#define osalSysLockFromISR()
#define osalSysUnlockFromISR()
#define osalDbgAssert(condition, message) ((void)0)
#define nvicEnableVector(n, p) ((void)0)
#define nvicDisableVector(n) ((void)0)

typedef uint8_t usbep_t;
typedef int usbstate_t;
typedef int usbep0state_t;
typedef int usbepstatus_t;
typedef struct USBDriver USBDriver;
typedef void (*usbcallback_t)(USBDriver *usbp);
typedef void (*usbepcallback_t)(USBDriver *usbp, usbep_t ep);
typedef void (*usbeventcb_t)(USBDriver *usbp, int event);
typedef const void *(*usbgetdescriptor_t)(USBDriver *usbp, uint8_t type, uint8_t index, uint16_t lang);
typedef int (*usbreqhandler_t)(USBDriver *usbp);

enum { USB_STOP, USB_READY };
enum { EP_STATUS_DISABLED, EP_STATUS_STALLED, EP_STATUS_ACTIVE };
#define USB_EP0_STATUS_STAGE_SW 0
#define USB_LATE_SET_ADDRESS 1
#define USB_SET_ADDRESS_ACK_SW 0
#define USB_EP_MODE_TYPE 3u
#define USB_EP_MODE_TYPE_CTRL 0u
#define USB_EP_MODE_TYPE_ISOC 1u
#define USB_EP_MODE_TYPE_BULK 2u
#define USB_EP_MODE_TYPE_INTR 3u

typedef struct {
    uint32_t DEVCMDSTAT, INFO, EPLISTSTART, DATABUFSTART, LPM, EPSKIP, EPINUSE;
    uint32_t EPBUFCFG, INTSTAT, INTEN, INTSETSTAT, INTROUTING, EPTOGGLE;
} fake_usb_t;
typedef struct {
    uint32_t SYSAHBCLKCTRL, PDRUNCFG, USBPLLCLKSEL, USBPLLCLKUEN, USBPLLCTRL;
    uint32_t SYSPLLCTRL, USBPLLSTAT, USBCLKSEL, USBCLKDIV;
} fake_syscon_t;
extern fake_usb_t fake_usb;
extern fake_syscon_t fake_syscon;
#define LPC_USB (&fake_usb)
#define LPC_SYSCON (&fake_syscon)

#define USB_DEVCMDSTAT_DEVADDR_MASK 0x7Fu
#define USB_DEVCMDSTAT_DEV_EN (1u << 7)
#define USB_DEVCMDSTAT_SETUP (1u << 8)
#define USB_DEVCMDSTAT_INTONNAK_CO (1u << 14)
#define USB_DEVCMDSTAT_DCON (1u << 16)
#define USB_DEVCMDSTAT_DSUP (1u << 17)
#define USB_DEVCMDSTAT_DSUS_C (1u << 25)
#define USB_DEVCMDSTAT_DRES_C (1u << 26)
#define USB_INFO_FRAME_NR_MASK 0x7FFu
#define USB_INFO_FRAME_NR_POS 0
#define USB_EPLISTSTART_MASK 0xFFFFFF00u
#define USB_DATABUFSTART_MASK 0xFFC00000u
#define USB_INT_EPn_INT 1u
#define USB_INT_EP(n) (1u << (n))
#define USB_INT_EP_ALL_INT 0x3FFu
#define USB_INT_FRAME_INT (1u << 30)
#define USB_INT_DEV_INT (1u << 31)
#define SYSCON_SYSAHBCLKCTRL_USB (1u << 14)
#define SYSCON_SYSAHBCLKCTRL_USBRAM (1u << 27)
#define SYSCON_SYSAHBCLKCTRL_RAM0 (1u << 2)
#define SYSCON_PDRUNCFG_USBPLL_PD (1u << 8)
#define SYSCON_PDRUNCFG_USBPAD_PD (1u << 10)
#define SYSCON_USBPLLCLKSEL_SYSOSC 1u
#define SYSCON_USBPLLCLKUEN_ENA 1u
#define SYSCON_USBCLKSEL_USBPLLOUT 0u

#include "../../../lib/chibios-contrib/os/hal/ports/LPC/LLD/USB/hal_usb_lld.h"

void usbObjectInit(USBDriver *usbp);
void _usb_reset(USBDriver *usbp);
void _usb_suspend(USBDriver *usbp);
void _usb_wakeup(USBDriver *usbp);
void _usb_ep0setup(USBDriver *usbp, usbep_t ep);
void _usb_ep0in(USBDriver *usbp, usbep_t ep);
void _usb_ep0out(USBDriver *usbp, usbep_t ep);
void _usb_isr_invoke_sof_cb(USBDriver *usbp);
void _usb_isr_invoke_setup_cb(USBDriver *usbp, usbep_t ep);
void _usb_isr_invoke_in_cb(USBDriver *usbp, usbep_t ep);
void _usb_isr_invoke_out_cb(USBDriver *usbp, usbep_t ep);

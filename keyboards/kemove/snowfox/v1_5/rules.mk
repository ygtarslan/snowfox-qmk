ARMV = 6
MCU_FAMILY = LPC
MCU_SERIES = LPC11Uxx
MCU_STARTUP = lpc11uxx
MCU_LDSCRIPT = snowfox_app
BOARD = LPC11U35_GENERIC
USE_FPU = no

# Link-time optimisation keeps every feature within the 56 KiB application
# region. Interrupt and fault handlers are checked in the built image.
LTO_ENABLE = yes
# The image checkers inspect these objects' symbols (USB metadata, LED layout).
%/default_keyboard.o %/usb_descriptor.o %/usb_driver.o %/usb_endpoints.o %/usb_main.o %/usb_report_handling.o: NOLTO_CFLAGS += -fno-lto

CUSTOM_MATRIX = lite
EEPROM_DRIVER = custom
OPT_DEFS += -DEEPROM_DRIVER_FAULT_RECOVERY -DUSB_IN_TRACKED_TRANSFERS
SRC += matrix.c eeprom.c storage_recovery.c battery.c profiles.c watchdog.c usb_link.c

# Report a press at once and settle each key on its own. A release still waits
# for 5 ms of quiet.
DEBOUNCE_TYPE = asym_eager_defer_pk

SRC += $(if $(filter yes,$(RGB_MATRIX_ENABLE)),sled1734x.c indicators.c)
OPT_DEFS += $(if $(filter yes,$(RGB_MATRIX_ENABLE)),-DHAL_USE_SPI=TRUE)

SRC += $(if $(filter yes,$(BLUETOOTH_ENABLE)),radio.c)
OPT_DEFS += $(if $(filter yes,$(BLUETOOTH_ENABLE)),-DHAL_USE_SERIAL=TRUE -DSERIAL_BUFFERS_SIZE=48)
SRC += $(if $(filter yes,$(VIA_ENABLE)),via_board.c fn_presets.c)

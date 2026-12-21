ARMV = 6
MCU_FAMILY = LPC
MCU_SERIES = LPC11Uxx
MCU_STARTUP = lpc11uxx
MCU_LDSCRIPT = snowfox_app
BOARD = LPC11U35_GENERIC
USE_FPU = no

CUSTOM_MATRIX = lite
EEPROM_DRIVER = custom
OPT_DEFS += -DEEPROM_DRIVER_FAULT_RECOVERY -DUSB_IN_TRACKED_TRANSFERS
SRC += matrix.c eeprom.c storage_recovery.c battery.c profiles.c

SRC += $(if $(filter yes,$(RGB_MATRIX_ENABLE)),sled1734x.c indicators.c)
OPT_DEFS += $(if $(filter yes,$(RGB_MATRIX_ENABLE)),-DHAL_USE_SPI=TRUE)

SRC += $(if $(filter yes,$(BLUETOOTH_ENABLE)),radio.c)
OPT_DEFS += $(if $(filter yes,$(BLUETOOTH_ENABLE)),-DHAL_USE_SERIAL=TRUE -DSERIAL_BUFFERS_SIZE=48)
SRC += $(if $(filter yes,$(VIA_ENABLE)),via_board.c fn_presets.c)

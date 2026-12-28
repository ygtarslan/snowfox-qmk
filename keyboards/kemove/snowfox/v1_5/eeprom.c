// SPDX-License-Identifier: GPL-2.0-or-later
#include <hal.h>
#include <string.h>

#include "eeprom_driver.h"
#include "eeprom_fault.h"
#include "bootloader.h"
#include "util.h"
#include "watchdog.h"
#include "eeprom_writes.h"

enum {
    EEPROM_BASE = 2048,
    EEPROM_PAGE_BYTES = 64,
    IAP_WRITE_EEPROM = 61,
    IAP_READ_EEPROM = 62,
};

_Static_assert(EEPROM_SIZE % EEPROM_PAGE_BYTES == 0, "Settings must occupy whole EEPROM pages");
_Static_assert(EEPROM_BASE + EEPROM_SIZE <= 4096 - 64, "Settings must stay out of reserved EEPROM");

typedef void (*iap_fn_t)(uint32_t *, uint32_t *);
#ifndef SNOWFOX_IAP_ENTRY // Host tests substitute the ROM entry point.
#    define SNOWFOX_IAP_ENTRY ((iap_fn_t)0x1FFF1FF1u)
#endif

uint16_t    snowfox_eeprom_writes;
static bool eeprom_fault;
static bool startup_complete;

bool eeprom_driver_faulted(void) {
    return eeprom_fault;
}

void eeprom_driver_startup_complete(void) {
    startup_complete = true;
}

static bool eeprom_transfer_once(uint32_t command, size_t offset, void *ram, size_t length) {
    uint32_t arguments[5] = {command, EEPROM_BASE + offset, (uintptr_t)ram, length, CPU_CLOCK / 1000u};
    uint32_t result[4] = {0};

    // A factory reset or a VIA reset writes for seconds. Reads stay unfed so a
    // loop that only reads settings cannot hide from the watchdog.
    if (command == IAP_WRITE_EEPROM) {
        snowfox_watchdog_feed();
        ++snowfox_eeprom_writes;
    }

    const uint32_t interrupt_state = __get_PRIMASK();
    __disable_irq();
    SNOWFOX_IAP_ENTRY(arguments, result);
    __set_PRIMASK(interrupt_state);

    return result[0] == 0;
}

static bool eeprom_transfer(uint32_t command, size_t offset, void *ram, size_t length) {
    if (eeprom_fault) {
        return false;
    }
    if (eeprom_transfer_once(command, offset, ram, length)) {
        return true;
    }
    if (command == IAP_READ_EEPROM && eeprom_transfer_once(command, offset, ram, length)) {
        return true;
    }

    eeprom_fault = true;
    if (!startup_complete) {
        // Stop initialization before an unknown byte can select VIA/QMK reset.
        // The board's bootloader request uses retained RAM, never EEPROM.
        bootloader_jump();
    }
    return false;
}

void eeprom_driver_init(void) {}

void eeprom_driver_erase(void) {
    _Alignas(4) uint8_t erased[EEPROM_PAGE_BYTES];
    _Alignas(4) uint8_t previous[EEPROM_PAGE_BYTES];
    memset(erased, 0xFF, sizeof(erased));

    for (size_t offset = 0; offset < EEPROM_SIZE; offset += EEPROM_PAGE_BYTES) {
        if (!eeprom_transfer(IAP_READ_EEPROM, offset, previous, sizeof(previous))) {
            return;
        }
        if (memcmp(previous, erased, sizeof(erased)) == 0) {
            continue;
        }
        if (!eeprom_transfer(IAP_WRITE_EEPROM, offset, erased, sizeof(erased))) {
            return;
        }
    }
}

// True only when the whole settings region reads as erased (0xFF) and every
// IAP read succeeds. eeprom_read_block() masks a failed read as 0xFF, so this
// checked variant is required to tell virgin storage apart from a read error.
// Read-only; used once on the invalid-signature boot path to identify fresh
// storage before any preset is installed.
bool snowfox_eeprom_settings_erased(void) {
    _Alignas(4) uint8_t page[EEPROM_PAGE_BYTES];
    for (size_t offset = 0; offset < EEPROM_SIZE; offset += EEPROM_PAGE_BYTES) {
        if (!eeprom_transfer(IAP_READ_EEPROM, offset, page, sizeof(page))) {
            return false;
        }
        for (size_t i = 0; i < sizeof(page); ++i) {
            if (page[i] != 0xFF) {
                return false;
            }
        }
    }
    return true;
}

void eeprom_read_block(void *destination, const void *address, size_t length) {
    uint8_t *output = destination;
    size_t offset = (uintptr_t)address;
    _Alignas(4) uint8_t scratch[EEPROM_PAGE_BYTES];
    memset(output, 0xFF, length);

    while (length && offset < EEPROM_SIZE) {
        size_t count = MIN(length, EEPROM_PAGE_BYTES - offset % EEPROM_PAGE_BYTES);
        if (!eeprom_transfer(IAP_READ_EEPROM, offset, scratch, count)) {
            // Discard the prefix if a later page failed.
            memset(destination, 0xFF, (size_t)(output - (uint8_t *)destination) + length);
            return;
        }
        memcpy(output, scratch, count);
        offset += count;
        output += count;
        length -= count;
    }
}

void eeprom_write_block(const void *source, void *address, size_t length) {
    const uint8_t *input = source;
    size_t offset = (uintptr_t)address;
    _Alignas(4) uint8_t scratch[EEPROM_PAGE_BYTES];

    while (length && offset < EEPROM_SIZE) {
        size_t count = MIN(length, EEPROM_PAGE_BYTES - offset % EEPROM_PAGE_BYTES);
        memcpy(scratch, input, count);
        if (!eeprom_transfer(IAP_WRITE_EEPROM, offset, scratch, count)) {
            return;
        }
        offset += count;
        input += count;
        length -= count;
    }
}

// SPDX-License-Identifier: GPL-2.0-or-later
#include <hal.h>
#include <string.h>

#include "eeprom_driver.h"
#include "util.h"

enum {
    EEPROM_BASE = 2048,
    EEPROM_PAGE_BYTES = 64,
    IAP_WRITE_EEPROM = 61,
    IAP_READ_EEPROM = 62,
};

_Static_assert(EEPROM_SIZE % EEPROM_PAGE_BYTES == 0, "Settings must occupy whole EEPROM pages");
_Static_assert(EEPROM_BASE + EEPROM_SIZE <= 4096 - 64, "Settings must stay out of reserved EEPROM");

typedef void (*iap_fn_t)(uint32_t *, uint32_t *);

static bool eeprom_transfer(uint32_t command, size_t offset, void *ram, size_t length) {
    uint32_t arguments[5] = {command, EEPROM_BASE + offset, (uintptr_t)ram, length, CPU_CLOCK / 1000u};
    uint32_t result[4] = {0};

    const uint32_t interrupt_state = __get_PRIMASK();
    __disable_irq();
    ((iap_fn_t)0x1FFF1FF1u)(arguments, result);
    __set_PRIMASK(interrupt_state);

    return result[0] == 0;
}

void eeprom_driver_init(void) {}

void eeprom_driver_erase(void) {
    _Alignas(4) uint8_t erased[EEPROM_PAGE_BYTES];
    _Alignas(4) uint8_t previous[EEPROM_PAGE_BYTES];
    memset(erased, 0xFF, sizeof(erased));

    for (size_t offset = 0; offset < EEPROM_SIZE; offset += EEPROM_PAGE_BYTES) {
        if (eeprom_transfer(IAP_READ_EEPROM, offset, previous, sizeof(previous)) &&
            memcmp(previous, erased, sizeof(erased)) == 0) {
            continue;
        }
        if (!eeprom_transfer(IAP_WRITE_EEPROM, offset, erased, sizeof(erased))) {
            return;
        }
    }
}

void eeprom_read_block(void *destination, const void *address, size_t length) {
    uint8_t *output = destination;
    size_t offset = (uintptr_t)address;
    _Alignas(4) uint8_t scratch[EEPROM_PAGE_BYTES];
    memset(output, 0xFF, length);

    while (length && offset < EEPROM_SIZE) {
        size_t count = MIN(length, EEPROM_PAGE_BYTES - offset % EEPROM_PAGE_BYTES);
        if (!eeprom_transfer(IAP_READ_EEPROM, offset, scratch, count)) {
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

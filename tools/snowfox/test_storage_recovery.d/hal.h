// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stddef.h>
#include <stdint.h>
#define CPU_CLOCK 48000000u
static inline uint32_t __get_PRIMASK(void) { return 0; }
static inline void __set_PRIMASK(uint32_t value) { (void)value; }
static inline void __disable_irq(void) {}
void eeprom_read_block(void *destination, const void *address, size_t length);
void eeprom_write_block(const void *source, void *address, size_t length);

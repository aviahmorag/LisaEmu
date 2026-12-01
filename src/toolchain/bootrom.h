/*
 * Boot ROM generator: the one ROM the emulator runs (see bootrom.c).
 */

#ifndef BOOTROM_H
#define BOOTROM_H

#include <stdint.h>

#define ROM_SIZE    (16 * 1024)
#define ROM_BASE    0x00FE0000

/* Fill rom[0..ROM_SIZE) with the boot ROM. */
void bootrom_generate(uint8_t *rom);

#endif /* BOOTROM_H */

/*
 * LisaEm — Floppy Disk Controller
 *
 * The Lisa's floppy controller is a 6504 with its own ROM. The 68000 never
 * touches the drive: it shares 1 KB of RAM with the 6504, visible at the odd
 * bytes of $FCC000-$FCC7FF, writes a command's parameters there and then a
 * "go byte" ($8x) into cell 0. The 6504 clears the go byte once it has taken
 * the command. Disk events raise FDIR (level 1, readable on VIA2 PB4).
 * Protocol per SOURCE-SONYASM.TEXT / SOURCE-SONY.TEXT.
 *
 * Only an empty drive is modeled: there is no medium support yet, so the
 * controller reports "no disk" and never signals an insertion.
 */

#ifndef FLOPPY_H
#define FLOPPY_H

#include <stdint.h>
#include <stdbool.h>

/* Offset of the shared RAM within the I/O space ($FC0000). */
#define FDC_IO_BASE       0xC000
#define FDC_RAM_SIZE      1024
/* Byte span of the shared RAM inside the I/O space block at $FCC000. */
#define FDC_IO_SIZE       (FDC_RAM_SIZE * 2)

/* Shared-RAM cells (68000 address = $FCC001 + 2 * cell). */
#define FDC_GOBYTE        0x00
#define FDC_FUNCTION      0x01  /* RWTS function, or the mask for $85-$87 */
#define FDC_DRIVE         0x02  /* $80 = the Sony drive */
#define FDC_STATUS        0x08  /* Error code of the last command, 0 = ok */
#define FDC_DRIVE_TYPE    0x0A  /* 0 Twiggy, 1 single-sided Sony, 2 double */
#define FDC_ROM_ID        0x18  /* Also identifies the I/O board ($FCC031) */
#define FDC_DISK_IN       0x20  /* Nonzero while a disk is in the drive */
#define FDC_INT_STATUS    0x2F
#define FDC_PRAM          0xC0  /* 64 bytes of parameter memory */
#define FDC_PRAM_SIZE     64

#define FDC_GO_HANDSHAKE  0x80
#define FDC_GO_RWTS       0x81
#define FDC_GO_SEEK       0x83
#define FDC_GO_CALL       0x84
#define FDC_GO_CLR_STATUS 0x85
#define FDC_GO_SET_MASK   0x86
#define FDC_GO_CLR_MASK   0x87
#define FDC_GO_WAIT       0x88
#define FDC_GO_HALT       0x89

#define FDC_RWTS_MAX_FUNCTION 9

#define FDC_ERR_BAD_COMMAND   0x01
#define FDC_ERR_BAD_DRIVE     0x02
#define FDC_ERR_NO_DISK       0x07

#define FDC_DRIVE_SONY        0x80
#define FDC_TYPE_SONY_SINGLE  1

/* Interrupt status/mask bits. Bits 4-6 are the Sony drive's events and
 * bit 7 their summary; bits 0-3 are the same for the absent second drive. */
#define FDC_INT_SONY_RWTS     0x40
#define FDC_INT_SONY_ANY      0x80
#define FDC_INT_OTHER_ANY     0x08

/* Lisa 2/5: Sony drive on the original I/O board (slow VIA timers). */
#define FDC_ROM_ID_LISA_2_5   0xA8

typedef struct {
    uint8_t ram[FDC_RAM_SIZE];
    uint8_t int_mask;
    bool    halted;   /* Go bytes $88/$89 park the 6504 until the next reset */
} fdc_t;

void    fdc_init(fdc_t *fdc, uint8_t rom_id);
/* offset is relative to $FCC000 and below FDC_IO_SIZE. */
uint8_t fdc_read(const fdc_t *fdc, uint32_t offset);
void    fdc_write(fdc_t *fdc, uint32_t offset, uint8_t val);
bool    fdc_fdir(const fdc_t *fdc);
/* DSKDIAG (VIA1 PB6): high while the 6504 is running its command loop. */
bool    fdc_diag(const fdc_t *fdc);

#endif /* FLOPPY_H */

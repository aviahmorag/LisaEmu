/*
 * LisaEm — Floppy Disk Controller (see floppy.h)
 */

#include "floppy.h"
#include <stdio.h>
#include <string.h>

void fdc_init(fdc_t *fdc, uint8_t rom_id) {
    memset(fdc, 0, sizeof(*fdc));
    fdc->ram[FDC_ROM_ID] = rom_id;
    fdc->ram[FDC_DRIVE_TYPE] = FDC_TYPE_SONY_SINGLE;
}

/* Each drive's summary bit follows its three event bits. */
static void update_int_summary(fdc_t *fdc) {
    uint8_t s = fdc->ram[FDC_INT_STATUS] & 0x77;
    if (s & 0x70) s |= FDC_INT_SONY_ANY;
    if (s & 0x07) s |= FDC_INT_OTHER_ANY;
    fdc->ram[FDC_INT_STATUS] = s;
}

static uint8_t run_rwts(fdc_t *fdc) {
    if (fdc->ram[FDC_FUNCTION] > FDC_RWTS_MAX_FUNCTION) return FDC_ERR_BAD_COMMAND;
    if (fdc->ram[FDC_DRIVE] != FDC_DRIVE_SONY) return FDC_ERR_BAD_DRIVE;
    return FDC_ERR_NO_DISK;
}

static void run_command(fdc_t *fdc, uint8_t go) {
    uint8_t mask = fdc->ram[FDC_FUNCTION];
    uint8_t status = 0;

    switch (go) {
    case FDC_GO_HANDSHAKE:
    case FDC_GO_SEEK:      /* No medium, so a head move has no visible effect. */
        break;
    case FDC_GO_RWTS:
        status = run_rwts(fdc);
        /* RWTS always ends with a completion event, even when it fails. */
        if (fdc->ram[FDC_DRIVE] == FDC_DRIVE_SONY)
            fdc->ram[FDC_INT_STATUS] |= FDC_INT_SONY_RWTS;
        break;
    case FDC_GO_CLR_STATUS:
        fdc->ram[FDC_INT_STATUS] &= (uint8_t)~mask;
        break;
    case FDC_GO_SET_MASK:
        fdc->int_mask |= mask;
        break;
    case FDC_GO_CLR_MASK:
        fdc->int_mask &= (uint8_t)~mask;
        fdc->ram[FDC_INT_STATUS] &= (uint8_t)~mask;
        break;
    case FDC_GO_WAIT:
    case FDC_GO_HALT:
        fdc->halted = true;
        break;
    case FDC_GO_CALL:
        fprintf(stderr, "FDC: go byte $84 (run 6504 code) is not emulated\n");
        status = FDC_ERR_BAD_COMMAND;
        break;
    default:
        status = FDC_ERR_BAD_COMMAND;
        break;
    }

    update_int_summary(fdc);
    fdc->ram[FDC_STATUS] = status;
    fdc->ram[FDC_GOBYTE] = 0;
}

uint8_t fdc_read(const fdc_t *fdc, uint32_t offset) {
    /* The RAM sits on the low data byte only; even addresses float. */
    if (!(offset & 1) || offset >= FDC_IO_SIZE) return 0xFF;
    return fdc->ram[offset >> 1];
}

void fdc_write(fdc_t *fdc, uint32_t offset, uint8_t val) {
    if (!(offset & 1) || offset >= FDC_IO_SIZE) return;
    uint32_t cell = offset >> 1;
    fdc->ram[cell] = val;
    /* A parked 6504 no longer polls the go byte, so it stays set. */
    if (cell == FDC_GOBYTE && val != 0 && !fdc->halted)
        run_command(fdc, val);
}

bool fdc_fdir(const fdc_t *fdc) {
    return (fdc->ram[FDC_INT_STATUS] & fdc->int_mask) != 0;
}

bool fdc_diag(const fdc_t *fdc) {
    return !fdc->halted;
}

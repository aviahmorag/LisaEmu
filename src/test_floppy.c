/* Tests for the floppy controller's shared-memory protocol, using the byte
 * offsets and command sequences of Apple's Sony driver
 * (SOURCE-SONYASM.TEXT: INITDISK, ISDISKIN, START_RWTS, INTERRUPT). */
#include "floppy.h"
#include <stdio.h>

static int failures = 0;

#define CHECK(cond, ...) do { \
    if (!(cond)) { printf("  FAIL: "); printf(__VA_ARGS__); printf("\n"); failures++; } \
} while (0)

/* Offsets from $FCC000, as the driver's equates name them. */
enum {
    DISKCMD = 0x01, DISKPARM = 0x03, DISKDRIV = 0x05, DISKERR = 0x11,
    DISKROMID = 0x31, DISKIN = 0x41, DISKSTAT = 0x5F, PMEM = 0x181,
};

static void command(fdc_t *fdc, uint8_t go, uint8_t parm) {
    fdc_write(fdc, DISKPARM, parm);
    fdc_write(fdc, DISKCMD, go);
}

static void test_power_up(void) {
    fdc_t fdc;
    fdc_init(&fdc, FDC_ROM_ID_LISA_2_5);
    CHECK(fdc_read(&fdc, DISKROMID) == 0xA8, "ROM id must read back at $FCC031");
    CHECK(fdc_read(&fdc, DISKCMD) == 0, "go byte must be clear at power-up");
    CHECK(fdc_read(&fdc, DISKIN) == 0, "the drive must report empty");
    CHECK(fdc_read(&fdc, 0x30) == 0xFF, "even addresses are not connected");
    CHECK(fdc_diag(&fdc), "DSKDIAG must be high on a healthy controller");
    CHECK(!fdc_fdir(&fdc), "FDIR must be idle at power-up");
}

static void test_driver_init(void) {
    fdc_t fdc;
    fdc_init(&fdc, FDC_ROM_ID_LISA_2_5);
    command(&fdc, FDC_GO_CLR_STATUS, 0xFF);
    CHECK(fdc_read(&fdc, DISKCMD) == 0, "controller must take the clear-status command");
    CHECK(fdc_read(&fdc, DISKERR) == 0, "clear-status must not report an error");
    command(&fdc, FDC_GO_SET_MASK, 0x80);
    CHECK(fdc_read(&fdc, DISKCMD) == 0, "controller must take the enable command");
    CHECK(fdc_read(&fdc, DISKERR) == 0, "enable must not report an error");
    CHECK(!fdc_fdir(&fdc), "enabling interrupts alone must not raise FDIR");
}

static void test_rwts_empty_drive(void) {
    fdc_t fdc;
    fdc_init(&fdc, FDC_ROM_ID_LISA_2_5);
    fdc_write(&fdc, DISKDRIV, FDC_DRIVE_SONY);
    command(&fdc, FDC_GO_RWTS, 0);
    CHECK(fdc_read(&fdc, DISKERR) == FDC_ERR_NO_DISK, "read of an empty drive must fail with no-disk");
    CHECK(fdc_read(&fdc, DISKSTAT) == (FDC_INT_SONY_RWTS | FDC_INT_SONY_ANY),
          "RWTS completion must be latched, got $%02X", fdc_read(&fdc, DISKSTAT));
    CHECK(!fdc_fdir(&fdc), "a masked event must not raise FDIR");

    command(&fdc, FDC_GO_SET_MASK, 0x80);
    CHECK(fdc_fdir(&fdc), "unmasking a latched event must raise FDIR");

    /* The driver acknowledges by clearing exactly the bits it read. */
    command(&fdc, FDC_GO_CLR_STATUS, fdc_read(&fdc, DISKSTAT));
    CHECK(fdc_read(&fdc, DISKSTAT) == 0, "acknowledged events must clear");
    CHECK(!fdc_fdir(&fdc), "FDIR must drop once the events are acknowledged");

    fdc_write(&fdc, DISKDRIV, FDC_DRIVE_SONY);
    command(&fdc, FDC_GO_RWTS, 0);
    CHECK(fdc_fdir(&fdc), "an unmasked completion must raise FDIR at once");
    command(&fdc, FDC_GO_CLR_MASK, 0x80);
    CHECK(!fdc_fdir(&fdc), "clearing the mask must drop FDIR");
}

static void test_bad_commands(void) {
    fdc_t fdc;
    fdc_init(&fdc, FDC_ROM_ID_LISA_2_5);
    fdc_write(&fdc, DISKDRIV, 0x00);
    command(&fdc, FDC_GO_RWTS, 0);
    CHECK(fdc_read(&fdc, DISKERR) == FDC_ERR_BAD_DRIVE, "only drive $80 exists");
    CHECK(fdc_read(&fdc, DISKSTAT) == 0, "a missing drive has no events");

    fdc_write(&fdc, DISKDRIV, FDC_DRIVE_SONY);
    command(&fdc, FDC_GO_RWTS, FDC_RWTS_MAX_FUNCTION + 1);
    CHECK(fdc_read(&fdc, DISKERR) == FDC_ERR_BAD_COMMAND, "unknown RWTS function must be rejected");

    command(&fdc, 0x8F, 0);
    CHECK(fdc_read(&fdc, DISKERR) == FDC_ERR_BAD_COMMAND, "unknown go byte must be rejected");
    CHECK(fdc_read(&fdc, DISKCMD) == 0, "a rejected go byte is still consumed");

    command(&fdc, FDC_GO_HANDSHAKE, 0);
    CHECK(fdc_read(&fdc, DISKERR) == 0, "a good command must clear the previous error");
}

static void test_halt(void) {
    fdc_t fdc;
    fdc_init(&fdc, FDC_ROM_ID_LISA_2_5);
    command(&fdc, FDC_GO_HALT, 0);
    CHECK(!fdc_diag(&fdc), "DSKDIAG must drop once the controller is parked");
    command(&fdc, FDC_GO_HANDSHAKE, 0);
    CHECK(fdc_read(&fdc, DISKCMD) == FDC_GO_HANDSHAKE, "a parked controller must not take commands");
}

static void test_parameter_memory(void) {
    fdc_t fdc;
    fdc_init(&fdc, FDC_ROM_ID_LISA_2_5);
    for (int i = 0; i < FDC_PRAM_SIZE; i++)
        fdc_write(&fdc, PMEM + 2 * i, (uint8_t)(i ^ 0x5A));
    for (int i = 0; i < FDC_PRAM_SIZE; i++)
        CHECK(fdc_read(&fdc, PMEM + 2 * i) == (uint8_t)(i ^ 0x5A), "parameter memory byte %d lost", i);
    CHECK(fdc_read(&fdc, DISKCMD) == 0, "parameter memory writes must not look like commands");
    fdc_write(&fdc, FDC_IO_SIZE + 1, 0x81);
    CHECK(fdc_read(&fdc, FDC_IO_SIZE + 1) == 0xFF, "accesses past the shared RAM must be ignored");
}

int main(void) {
    test_power_up();
    test_driver_init();
    test_rwts_empty_drive();
    test_bad_commands();
    test_halt();
    test_parameter_memory();
    if (failures) {
        printf("%d FAILED\n", failures);
        return 1;
    }
    printf("Floppy controller tests passed\n");
    return 0;
}

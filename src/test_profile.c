/* Tests for the ProFile protocol model and the VIA behavior Apple's driver
 * (SOURCE-PROFILEASM.TEXT) depends on. Each handshake below mirrors what
 * PROF_INIT / PROFASM put on the wires. */
#include "profile.h"
#include "via6522.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TEST_BLOCKS 64

static int failures = 0;

#define CHECK(cond, ...) do { \
    if (!(cond)) { printf("  FAIL: "); printf(__VA_ARGS__); printf("\n"); failures++; } \
} while (0)

static uint8_t *make_image(void) {
    uint8_t *img = malloc(TEST_BLOCKS * PROFILE_SECTOR_SIZE);
    if (!img) { perror("malloc"); exit(1); }
    for (int b = 0; b < TEST_BLOCKS; b++)
        for (int i = 0; i < PROFILE_SECTOR_SIZE; i++)
            img[b * PROFILE_SECTOR_SIZE + i] = (uint8_t)(b * 7 + i);
    return img;
}

/* Assert CMD, read the response, reply, release CMD. */
static uint8_t handshake(profile_t *p, uint8_t reply) {
    profile_set_cmd(p, true, 0x00);
    CHECK(profile_bsy(p), "BSY must assert when CMD is asserted");
    uint8_t response = profile_bus(p);
    profile_set_cmd(p, false, reply);
    return response;
}

static void send_command(profile_t *p, uint8_t cmd, uint32_t block) {
    profile_strobe_write(p, cmd);
    profile_strobe_write(p, (uint8_t)(block >> 16));
    profile_strobe_write(p, (uint8_t)(block >> 8));
    profile_strobe_write(p, (uint8_t)block);
    profile_strobe_write(p, 0x0A);
    profile_strobe_write(p, 0x03);
}

static void wait_seek(profile_t *p) {
    CHECK(profile_bsy(p), "BSY must stay asserted while the drive works");
    profile_tick(p, PROFILE_SEEK_CYCLES - 1);
    CHECK(profile_bsy(p), "BSY released too early");
    profile_tick(p, 1);
    CHECK(!profile_bsy(p), "BSY must release once the drive is done");
}

/* Full read cycle; out gets the 4 status bytes then the 532-byte block. */
static void read_block(profile_t *p, uint32_t block, uint8_t *out) {
    CHECK(handshake(p, PROFILE_REPLY_GO) == PROFILE_RSP_COMMAND, "expected $01");
    CHECK(!profile_bsy(p), "BSY must release after the $55 reply");
    send_command(p, PROFILE_CMD_READ, block);
    CHECK(handshake(p, PROFILE_REPLY_GO) == PROFILE_RSP_READ, "expected $02");
    wait_seek(p);
    for (int i = 0; i < PROFILE_STATUS_SIZE + PROFILE_SECTOR_SIZE; i++)
        out[i] = profile_strobe_read(p);
}

static void test_read_block(void) {
    printf("test_read_block\n");
    uint8_t *img = make_image();
    profile_t p;
    profile_init(&p);
    profile_mount(&p, img, TEST_BLOCKS * PROFILE_SECTOR_SIZE);
    CHECK(!profile_bsy(&p), "idle drive must not be busy");

    uint8_t out[PROFILE_STATUS_SIZE + PROFILE_SECTOR_SIZE];
    read_block(&p, 5, out);
    CHECK(out[0] == 0 && out[1] == 0 && out[2] == 0 && out[3] == 0, "status must be clean");
    CHECK(memcmp(out + PROFILE_STATUS_SIZE, img + 5 * PROFILE_SECTOR_SIZE,
                 PROFILE_SECTOR_SIZE) == 0, "block 5 must come back tag-first, unmodified");

    /* The drive must be ready for another cycle straight away. */
    read_block(&p, 63, out);
    CHECK(memcmp(out + PROFILE_STATUS_SIZE, img + 63 * PROFILE_SECTOR_SIZE,
                 PROFILE_SECTOR_SIZE) == 0, "last block must read back");
    free(img);
}

static uint32_t hook_blocks[4];
static int hook_calls;

static void record_read(uint32_t block) {
    if (hook_calls < 4) hook_blocks[hook_calls] = block;
    hook_calls++;
}

/* The read observer (LISA_DISKTRACE) sees each block read from the image,
 * not the identity pseudo-block, and changes nothing. */
static void test_read_hook(void) {
    printf("test_read_hook\n");
    uint8_t *img = make_image();
    profile_t p;
    profile_init(&p);
    profile_mount(&p, img, TEST_BLOCKS * PROFILE_SECTOR_SIZE);
    uint8_t out[PROFILE_STATUS_SIZE + PROFILE_SECTOR_SIZE];

    hook_calls = 0;
    profile_read_hook = record_read;
    read_block(&p, 7, out);
    read_block(&p, PROFILE_SPARE_TABLE_BLOCK, out);
    read_block(&p, 12, out);
    profile_read_hook = NULL;
    read_block(&p, 9, out);
    CHECK(hook_calls == 2 && hook_blocks[0] == 7 && hook_blocks[1] == 12,
          "hook saw %d reads (%u, %u), expected blocks 7 and 12", hook_calls, hook_blocks[0], hook_blocks[1]);
    CHECK(memcmp(out + PROFILE_STATUS_SIZE, img + 9 * PROFILE_SECTOR_SIZE, PROFILE_SECTOR_SIZE) == 0,
          "reads must be unchanged by the observer");
    free(img);
}

static void test_spare_table(void) {
    printf("test_spare_table\n");
    uint8_t *img = make_image();
    profile_t p;
    profile_init(&p);
    profile_mount(&p, img, TEST_BLOCKS * PROFILE_SECTOR_SIZE);

    uint8_t out[PROFILE_STATUS_SIZE + PROFILE_SECTOR_SIZE];
    read_block(&p, PROFILE_SPARE_TABLE_BLOCK, out);
    const uint8_t *table = out + PROFILE_STATUS_SIZE;
    CHECK(memcmp(table, "PROFILE", 7) == 0, "device name must lead the table, with no tag");
    CHECK(table[14] == 0, "byte 14 nonzero would make the driver treat us as a Widget");
    uint32_t blocks = ((uint32_t)table[18] << 16) | ((uint32_t)table[19] << 8) | table[20];
    CHECK(blocks == TEST_BLOCKS, "block count %u, expected %d", blocks, TEST_BLOCKS);
    CHECK(table[21] == 0x02 && table[22] == 0x14, "block size must be 532");
    free(img);
}

static void test_write_block(void) {
    printf("test_write_block\n");
    uint8_t *img = make_image();
    profile_t p;
    profile_init(&p);
    profile_mount(&p, img, TEST_BLOCKS * PROFILE_SECTOR_SIZE);

    uint8_t block[PROFILE_SECTOR_SIZE];
    for (int i = 0; i < PROFILE_SECTOR_SIZE; i++) block[i] = (uint8_t)(0xA5 ^ i);

    CHECK(handshake(&p, PROFILE_REPLY_GO) == PROFILE_RSP_COMMAND, "expected $01");
    send_command(&p, PROFILE_CMD_WRITE, 9);
    CHECK(handshake(&p, PROFILE_REPLY_GO) == PROFILE_RSP_WRITE, "expected $03");
    CHECK(!profile_bsy(&p), "drive must be ready for the block right away");
    for (int i = 0; i < PROFILE_SECTOR_SIZE; i++) profile_strobe_write(&p, block[i]);
    CHECK(memcmp(img + 9 * PROFILE_SECTOR_SIZE, block, PROFILE_SECTOR_SIZE) != 0,
          "nothing may reach the disk before the commit handshake");
    CHECK(handshake(&p, PROFILE_REPLY_GO) == PROFILE_RSP_COMMIT, "expected $06");
    wait_seek(&p);
    for (int i = 0; i < PROFILE_STATUS_SIZE; i++)
        CHECK(profile_strobe_read(&p) == 0, "write status byte %d must be clean", i);
    CHECK(memcmp(img + 9 * PROFILE_SECTOR_SIZE, block, PROFILE_SECTOR_SIZE) == 0,
          "block 9 must hold the written bytes");
    free(img);
}

static void test_declined_and_bad_commands(void) {
    printf("test_declined_and_bad_commands\n");
    uint8_t *img = make_image();
    profile_t p;
    profile_init(&p);
    profile_mount(&p, img, TEST_BLOCKS * PROFILE_SECTOR_SIZE);

    /* PROF_INIT answers an unexpected response with $AA; the drive goes idle. */
    CHECK(handshake(&p, 0xAA) == PROFILE_RSP_COMMAND, "expected $01");
    CHECK(!profile_bsy(&p), "BSY must release after a declined handshake");
    CHECK(handshake(&p, PROFILE_REPLY_GO) == PROFILE_RSP_COMMAND, "declined cycle must restart at $01");

    /* State S30 sends a lone $FF as an illegal command. */
    profile_strobe_write(&p, 0xFF);
    CHECK(handshake(&p, PROFILE_REPLY_GO) == PROFILE_RSP_REJECT, "short command must be rejected");
    CHECK(handshake(&p, PROFILE_REPLY_GO) == PROFILE_RSP_COMMAND, "drive must be idle after a reject");

    /* Reading past the end fails loudly in the status bytes, not with zeros. */
    send_command(&p, PROFILE_CMD_READ, TEST_BLOCKS);
    CHECK(handshake(&p, PROFILE_REPLY_GO) == PROFILE_RSP_READ, "expected $02");
    profile_tick(&p, PROFILE_SEEK_CYCLES);
    CHECK(profile_strobe_read(&p) & 0x01, "out-of-range read must report failure");
    free(img);
}

static void test_no_drive(void) {
    printf("test_no_drive\n");
    profile_t p;
    profile_init(&p);
    profile_set_cmd(&p, true, 0x00);
    CHECK(!profile_bsy(&p), "an absent drive never asserts BSY");
    CHECK(profile_bus(&p) == 0xFF, "an absent drive leaves the bus floating high");
}

static void test_via_ca1_edge_select(void) {
    printf("test_via_ca1_edge_select\n");
    via6522_t via;
    via_init(&via);
    via_reset(&via);

    /* PCR bit 0 clear: flag on the falling edge only (driver state S1). */
    via_write(&via, VIA_PCR, 0x6A);
    via_set_ca1(&via, false);
    CHECK(via.ifr & VIA_IRQ_CA1, "falling edge must flag when PCR bit 0 is clear");
    via_write(&via, VIA_IFR, VIA_IRQ_CA1);
    via_set_ca1(&via, true);
    CHECK(!(via.ifr & VIA_IRQ_CA1), "rising edge must not flag when PCR bit 0 is clear");

    /* PCR bit 0 set: flag on the rising edge only (driver routine RESPOND). */
    via_write(&via, VIA_PCR, 0x6B);
    via_set_ca1(&via, false);
    CHECK(!(via.ifr & VIA_IRQ_CA1), "falling edge must not flag when PCR bit 0 is set");
    via_set_ca1(&via, true);
    CHECK(via.ifr & VIA_IRQ_CA1, "rising edge must flag when PCR bit 0 is set");
}

static void test_via_timer2(void) {
    printf("test_via_timer2\n");
    via6522_t via;
    via_init(&via);
    via_reset(&via);

    /* The driver's disconnect timer: MOVE.B #$FF,T2CH. */
    via_write(&via, VIA_T2CL, 0x00);
    via_write(&via, VIA_T2CH, 0xFF);
    via_tick(&via, 0xFEFF);
    CHECK(!(via.ifr & VIA_IRQ_T2), "T2 loaded with $FF00 must not expire early");
    via_tick(&via, 2);
    CHECK(via.ifr & VIA_IRQ_T2, "T2 must expire once it counts through zero");

    /* The driver kills T2 by zeroing it, then clears the flag at once. */
    via_write(&via, VIA_T2CL, 0x00);
    via_write(&via, VIA_T2CH, 0x00);
    CHECK(via.ifr & VIA_IRQ_T2, "a zeroed T2 must expire before the next instruction");
    via_write(&via, VIA_IFR, VIA_IRQ_T2);
    via_tick(&via, 1000);
    CHECK(!(via.ifr & VIA_IRQ_T2), "a killed T2 must not fire again");
}

int main(void) {
    test_read_block();
    test_read_hook();
    test_spare_table();
    test_write_block();
    test_declined_and_bad_commands();
    test_no_drive();
    test_via_ca1_edge_select();
    test_via_timer2();
    if (failures) {
        printf("%d FAILED\n", failures);
        return 1;
    }
    printf("ProFile/VIA tests passed\n");
    return 0;
}

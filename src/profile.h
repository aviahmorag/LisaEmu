/*
 * LisaEm — ProFile Hard Disk Emulation
 *
 * Signal-level model of the ProFile parallel protocol, as driven by Apple's
 * driver (SOURCE-PROFILEASM.TEXT). The host owns CMD, R/W, DEN, the data
 * strobe and (when writing) the data bus; the drive owns BSY and the bus
 * when the host reads.
 *
 * One command cycle:
 *   1. Host asserts CMD. Drive pulls BSY low and puts a response byte on the
 *      bus saying what it is ready for ($01 command, $02 read, $03 write,
 *      $04 write-verify, $06 commit the write).
 *   2. Host drives its reply on the bus and releases CMD. $55 means go
 *      ahead; anything else aborts the cycle. Drive releases BSY once it has
 *      done the work the reply approved.
 *   3. Strobed bytes then flow: 6 command bytes in, or 4 status bytes plus a
 *      532-byte block out, or a 532-byte block in.
 */

#ifndef PROFILE_H
#define PROFILE_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define PROFILE_DATA_SIZE    512
#define PROFILE_TAG_SIZE     20
#define PROFILE_SECTOR_SIZE  (PROFILE_DATA_SIZE + PROFILE_TAG_SIZE)
#define PROFILE_BLOCK_SIZE   (PROFILE_TAG_SIZE + PROFILE_DATA_SIZE)
#define PROFILE_STATUS_SIZE  4
#define PROFILE_CMD_SIZE     6

#define PROFILE_CMD_READ          0x00
#define PROFILE_CMD_WRITE         0x01
#define PROFILE_CMD_WRITE_VERIFY  0x02

#define PROFILE_RSP_COMMAND       0x01
#define PROFILE_RSP_READ          0x02
#define PROFILE_RSP_WRITE         0x03
#define PROFILE_RSP_WRITE_VERIFY  0x04
#define PROFILE_RSP_COMMIT        0x06
#define PROFILE_RSP_REJECT        0x00

#define PROFILE_REPLY_GO          0x55

/* Pseudo-block that returns the drive's identity and spare table. */
#define PROFILE_SPARE_TABLE_BLOCK 0xFFFFFF

/* CPU cycles BSY stays low while the drive reads or writes the platter. */
#define PROFILE_SEEK_CYCLES       5000

typedef enum {
    PPHASE_IDLE,        /* Nothing in progress */
    PPHASE_RECV_CMD,    /* Taking strobed command bytes from the host */
    PPHASE_SEND,        /* Host strobes out status (+ block) bytes */
    PPHASE_RECV_DATA,   /* Taking a strobed 532-byte block from the host */
} profile_phase_t;

typedef struct {
    /* Disk image: 532-byte blocks, 20-byte tag then 512 data bytes */
    uint8_t *data;
    size_t data_size;
    bool mounted;

    profile_phase_t phase;
    bool handshaking;       /* CMD is asserted and a response byte is on the bus */
    uint8_t response;
    bool cmd_line;          /* true = host is asserting CMD */
    bool busy;              /* true = drive is asserting BSY */
    int busy_cycles;        /* >0: BSY releases when this runs out */

    uint8_t command[PROFILE_CMD_SIZE];
    int cmd_index;
    uint32_t block_num;

    /* Status then block, in the order the host strobes them out */
    uint8_t out_buf[PROFILE_STATUS_SIZE + PROFILE_SECTOR_SIZE];
    int out_len;
    int out_index;

    uint8_t in_buf[PROFILE_SECTOR_SIZE];
    int in_index;

    /* Legacy scaffold (P120): set when a block transfer finishes. The real
     * drive signals only through BSY; lisa.c consumes this outside
     * faithful-hardware mode. */
    bool completion_pending;
} profile_t;

void profile_init(profile_t *p);
void profile_mount(profile_t *p, uint8_t *data, size_t size);

/* Host changed CMD. host_bus is what the host drives on the data bus, which
 * the drive samples as the reply when CMD is released. */
void profile_set_cmd(profile_t *p, bool asserted, uint8_t host_bus);

/* Host strobed a byte out to the drive. */
void profile_strobe_write(profile_t *p, uint8_t val);

/* Host strobed a byte in from the drive. */
uint8_t profile_strobe_read(profile_t *p);

/* What the drive is driving on the bus right now; no strobe, no advance. */
uint8_t profile_bus(const profile_t *p);

/* Advance drive time. */
void profile_tick(profile_t *p, int cpu_cycles);

/* True while the drive asserts BSY (the wire is low). */
bool profile_bsy(const profile_t *p);

bool profile_check_irq(profile_t *p);

/* Diagnostic observer: called with each block number the host reads. */
extern void (*profile_read_hook)(uint32_t block);

#endif /* PROFILE_H */

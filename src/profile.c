/*
 * LisaEm — ProFile Hard Disk Emulation
 *
 * See profile.h for the protocol. Anything the host does that the protocol
 * does not allow is reported on stderr rather than tolerated silently.
 */

#include "profile.h"
#include <string.h>
#include <stdio.h>

#define PROFILE_LOG_BUDGET 40

static void protocol_error(const profile_t *p, const char *what, unsigned val) {
    static int budget = PROFILE_LOG_BUDGET;
    if (budget <= 0) return;
    budget--;
    fprintf(stderr, "ProFile PROTOCOL ERROR: %s (value=$%02X phase=%d "
            "handshaking=%d cmd_index=%d in_index=%d out_index=%d/%d)\n",
            what, val, p->phase, p->handshaking, p->cmd_index, p->in_index,
            p->out_index, p->out_len);
}

void profile_init(profile_t *p) {
    memset(p, 0, sizeof(profile_t));
    p->phase = PPHASE_IDLE;
}

void profile_mount(profile_t *p, uint8_t *data, size_t size) {
    profile_init(p);
    p->data = data;
    p->data_size = size;
    p->mounted = true;
}

static uint32_t profile_block_count(const profile_t *p) {
    return (uint32_t)(p->data_size / PROFILE_SECTOR_SIZE);
}

/* The drive's identity block. The host reads it with no tag in front. */
static void profile_fill_spare_table(const profile_t *p, uint8_t *buf) {
    uint32_t blocks = profile_block_count(p);
    memset(buf, 0, PROFILE_SECTOR_SIZE);
    memcpy(buf, "PROFILE      ", 13);
    /* Device number: $000000 is the 5 MB drive, $000010 the larger one.
     * Byte 14 stays 0 — nonzero there means Widget to Apple's driver. */
    buf[15] = (blocks > 9728) ? 0x10 : 0x00;
    buf[16] = 0x03;                 /* firmware 3.98 */
    buf[17] = 0x98;
    buf[18] = (uint8_t)(blocks >> 16);
    buf[19] = (uint8_t)(blocks >> 8);
    buf[20] = (uint8_t)blocks;
    buf[21] = 0x02;                 /* 532 bytes per block */
    buf[22] = 0x14;
    buf[23] = 32;                   /* spares available; none used, none bad */
    buf[26] = 0xFF;                 /* end of (empty) spare list */
    buf[27] = 0xFF;
    buf[28] = 0xFF;
}

static bool profile_block_in_range(const profile_t *p, uint32_t block) {
    return block < profile_block_count(p);
}

void (*profile_read_hook)(uint32_t block);

/* Queue status + block for the host to strobe out. */
static void profile_do_read(profile_t *p) {
    uint8_t *status = p->out_buf;
    uint8_t *sector = p->out_buf + PROFILE_STATUS_SIZE;
    memset(p->out_buf, 0, sizeof(p->out_buf));
    p->out_len = PROFILE_STATUS_SIZE + PROFILE_SECTOR_SIZE;
    p->out_index = 0;

    if (p->block_num == PROFILE_SPARE_TABLE_BLOCK) {
        profile_fill_spare_table(p, sector);
    } else if (profile_block_in_range(p, p->block_num)) {
        if (profile_read_hook) profile_read_hook(p->block_num);
        memcpy(sector, p->data + (size_t)p->block_num * PROFILE_SECTOR_SIZE,
               PROFILE_SECTOR_SIZE);
    } else {
        protocol_error(p, "read of block beyond end of disk", p->block_num & 0xFF);
        fprintf(stderr, "ProFile: block $%06X, disk has $%06X\n",
                p->block_num, profile_block_count(p));
        status[0] = 0x01;           /* operation failed */
    }
}

/* Commit the received block and queue the status bytes. */
static void profile_do_write(profile_t *p) {
    memset(p->out_buf, 0, sizeof(p->out_buf));
    p->out_len = PROFILE_STATUS_SIZE;
    p->out_index = 0;

    if (profile_block_in_range(p, p->block_num)) {
        memcpy(p->data + (size_t)p->block_num * PROFILE_SECTOR_SIZE,
               p->in_buf, PROFILE_SECTOR_SIZE);
        p->completion_pending = true;
    } else {
        protocol_error(p, "write of block beyond end of disk", p->block_num & 0xFF);
        fprintf(stderr, "ProFile: block $%06X, disk has $%06X\n",
                p->block_num, profile_block_count(p));
        p->out_buf[0] = 0x01;       /* operation failed */
    }
}

static uint8_t profile_command_response(const profile_t *p) {
    if (p->cmd_index != PROFILE_CMD_SIZE) return PROFILE_RSP_REJECT;
    switch (p->command[0]) {
        case PROFILE_CMD_READ:         return PROFILE_RSP_READ;
        case PROFILE_CMD_WRITE:        return PROFILE_RSP_WRITE;
        case PROFILE_CMD_WRITE_VERIFY: return PROFILE_RSP_WRITE_VERIFY;
        default:                       return PROFILE_RSP_REJECT;
    }
}

/* Host asserted CMD: say what we are ready to do next. */
static void profile_cmd_asserted(profile_t *p) {
    switch (p->phase) {
        case PPHASE_RECV_CMD:
            p->response = profile_command_response(p);
            if (p->response == PROFILE_RSP_REJECT)
                protocol_error(p, "incomplete or unknown command", p->command[0]);
            break;
        case PPHASE_RECV_DATA:
            if (p->in_index == PROFILE_SECTOR_SIZE) {
                p->response = PROFILE_RSP_COMMIT;
            } else {
                protocol_error(p, "CMD asserted before a full block was written",
                               (unsigned)p->in_index & 0xFF);
                p->phase = PPHASE_IDLE;
                p->response = PROFILE_RSP_COMMAND;
            }
            break;
        case PPHASE_IDLE:
        case PPHASE_SEND:
            /* Starting a new cycle; unread bytes of the last one are dropped. */
            p->phase = PPHASE_IDLE;
            p->response = PROFILE_RSP_COMMAND;
            break;
    }
    p->handshaking = true;
    p->busy = true;
    p->busy_cycles = 0;
}

/* Host released CMD with its reply on the bus. */
static void profile_cmd_released(profile_t *p, uint8_t reply) {
    if (!p->handshaking) return;
    p->handshaking = false;
    p->busy = false;

    if (reply != PROFILE_REPLY_GO) {
        /* Apple's driver deliberately declines a response it did not expect. */
        p->phase = PPHASE_IDLE;
        return;
    }

    switch (p->response) {
        case PROFILE_RSP_COMMAND:
            p->phase = PPHASE_RECV_CMD;
            p->cmd_index = 0;
            break;

        case PROFILE_RSP_READ:
            p->block_num = ((uint32_t)p->command[1] << 16) |
                           ((uint32_t)p->command[2] << 8) | p->command[3];
            profile_do_read(p);
            p->phase = PPHASE_SEND;
            p->busy = true;
            p->busy_cycles = PROFILE_SEEK_CYCLES;
            break;

        case PROFILE_RSP_WRITE:
        case PROFILE_RSP_WRITE_VERIFY:
            p->block_num = ((uint32_t)p->command[1] << 16) |
                           ((uint32_t)p->command[2] << 8) | p->command[3];
            p->phase = PPHASE_RECV_DATA;
            p->in_index = 0;
            break;

        case PROFILE_RSP_COMMIT:
            profile_do_write(p);
            p->phase = PPHASE_SEND;
            p->busy = true;
            p->busy_cycles = PROFILE_SEEK_CYCLES;
            break;

        default:
            p->phase = PPHASE_IDLE;
            break;
    }
}

void profile_set_cmd(profile_t *p, bool asserted, uint8_t host_bus) {
    if (!p->mounted || asserted == p->cmd_line) return;
    p->cmd_line = asserted;
    if (asserted)
        profile_cmd_asserted(p);
    else
        profile_cmd_released(p, host_bus);
}

void profile_strobe_write(profile_t *p, uint8_t val) {
    if (!p->mounted) return;
    if (p->handshaking || p->busy) {
        protocol_error(p, "byte strobed out while drive is busy", val);
        return;
    }

    switch (p->phase) {
        case PPHASE_RECV_CMD:
            if (p->cmd_index < PROFILE_CMD_SIZE)
                p->command[p->cmd_index++] = val;
            else
                protocol_error(p, "more than 6 command bytes", val);
            break;

        case PPHASE_RECV_DATA:
            if (p->in_index < PROFILE_SECTOR_SIZE)
                p->in_buf[p->in_index++] = val;
            else
                protocol_error(p, "more than 532 block bytes written", val);
            break;

        case PPHASE_SEND:
            protocol_error(p, "byte strobed out while drive is sending", val);
            break;

        case PPHASE_IDLE:
            /* The port doubles as the Lisa's general parallel port, so bytes
             * outside a command cycle are not ours. */
            break;
    }
}

uint8_t profile_bus(const profile_t *p) {
    if (!p->mounted) return 0xFF;
    if (p->handshaking) return p->response;
    if (p->phase == PPHASE_SEND && !p->busy && p->out_index < p->out_len)
        return p->out_buf[p->out_index];
    return 0xFF;
}

uint8_t profile_strobe_read(profile_t *p) {
    if (!p->mounted) return 0xFF;
    uint8_t val = profile_bus(p);
    if (p->handshaking) return val;

    if (p->phase != PPHASE_SEND || p->busy) {
        protocol_error(p, "byte strobed in with nothing to send", 0);
        return val;
    }
    if (p->out_index >= p->out_len) {
        protocol_error(p, "read past end of status/block", 0);
        return val;
    }
    p->out_index++;
    if (p->out_index == p->out_len && p->out_len > PROFILE_STATUS_SIZE)
        p->completion_pending = true;
    return val;
}

void profile_tick(profile_t *p, int cpu_cycles) {
    if (p->busy_cycles <= 0) return;
    p->busy_cycles -= cpu_cycles;
    if (p->busy_cycles <= 0) {
        p->busy_cycles = 0;
        if (!p->handshaking) p->busy = false;
    }
}

bool profile_bsy(const profile_t *p) {
    return p->busy;
}

bool profile_check_irq(profile_t *p) {
    if (p->completion_pending) {
        p->completion_pending = false;
        return true;
    }
    return false;
}

/*
 * LisaEm - Apple Lisa Emulator
 * Main machine integration
 */

#include "lisa.h"
/* Xcode sees the sources through a flat directory of symlinks. */
#if __has_include("toolchain/bootrom.h")
#include "toolchain/bootrom.h"
#else
#include "bootrom.h"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Forward declarations for internal callbacks */
static uint8_t  mem_read8_cb(uint32_t addr);
static uint16_t mem_read16_cb(uint32_t addr);
static uint32_t mem_read32_cb(uint32_t addr);
static void     mem_write8_cb(uint32_t addr, uint8_t val);
static void     mem_write16_cb(uint32_t addr, uint16_t val);
static void     mem_write32_cb(uint32_t addr, uint32_t val);
static uint8_t  io_read_cb(uint32_t addr);
static void     io_write_cb(uint32_t addr, uint8_t val);

/* Global pointer for CPU memory callbacks (68000 uses function pointers) */
static lisa_t *g_lisa = NULL;


/* ========================================================================
 * COPS queue management
 * ======================================================================== */

static void cops_queue_init(cops_queue_t *q) {
    q->head = q->tail = q->count = 0;
}

static void cops_enqueue(cops_queue_t *q, uint8_t byte) {
    if (q->count >= COPS_QUEUE_SIZE) return;
    q->queue[q->tail] = byte;
    q->tail = (q->tail + 1) % COPS_QUEUE_SIZE;
    q->count++;

    /* Trigger VIA2 CA1 interrupt when COPS has data */
    if (g_lisa) {
        via_trigger_ca1(&g_lisa->via2);
    }
}

static uint8_t cops_dequeue(cops_queue_t *q) {
    if (q->count == 0) return 0;
    uint8_t val = q->queue[q->head];
    q->head = (q->head + 1) % COPS_QUEUE_SIZE;
    q->count--;
    return val;
}

/* ========================================================================
 * Memory callback bridge (CPU -> Memory system)
 * ======================================================================== */

/* The MMU picks its register set from the CPU's S bit on every bus cycle. */
static lisa_mem_t *cpu_mem(void) {
    lisa_mem_set_supervisor(&g_lisa->mem, (g_lisa->cpu.sr & SR_SUPERVISOR) != 0);
    return &g_lisa->mem;
}

static void mem_bus_fault_cb(uint32_t addr, bool write) {
    m68k_bus_error(&g_lisa->cpu, addr, write);
}

static uint8_t mem_read8_cb(uint32_t addr) {
    return lisa_mem_read8(cpu_mem(), addr);
}

static uint16_t mem_read16_cb(uint32_t addr) {
    return lisa_mem_read16(cpu_mem(), addr);
}

static uint32_t mem_read32_cb(uint32_t addr) {
    return lisa_mem_read32(cpu_mem(), addr);
}

static void mem_write8_cb(uint32_t addr, uint8_t val) {
    lisa_mem_write8(cpu_mem(), addr, val);
}

static void mem_write16_cb(uint32_t addr, uint16_t val) {
    lisa_mem_write16(cpu_mem(), addr, val);
}

static void mem_write32_cb(uint32_t addr, uint32_t val) {
    lisa_mem_write32(cpu_mem(), addr, val);
}

/* ========================================================================
 * I/O space handler
 * ======================================================================== */

/* The retrace signal stays active for the vertical blanking interval;
 * roughly a tenth of the frame. */
#define VRETRACE_ACTIVE_CYCLES (LISA_CYCLES_PER_FRAME / 10)

static void vretrace_latch_set(lisa_t *lisa) {
    lisa->mem.vretrace_irq = true;
    lisa->irq_vretrace = 1;
    m68k_set_irq(&lisa->cpu, lisa->irq_via2 ? 2 : 1);
}

/* $E018 (VTIRDIS) resets and disables the retrace interrupt; $E01A
 * (VTIRENB) re-enables it. Any access, read or write, triggers the latch.
 * The latch is level-sensitive: re-enabling while the retrace is still in
 * progress sets it again at once. LisaBug's startup check depends on this
 * (an instantly-clearing bit makes it halt). */
static void vretrace_latch_access(lisa_t *lisa, uint32_t offset) {
    if (offset <= 0xE019) {
        lisa->mem.vretrace_enabled = false;
        lisa->mem.vretrace_irq = false;
        lisa->irq_vretrace = 0;
        int level = 0;
        if (lisa->irq_via1 || lisa->irq_floppy) level = 1;
        if (lisa->irq_via2) level = 2;
        m68k_set_irq(&lisa->cpu, level);
    } else {
        lisa->mem.vretrace_enabled = true;
        if ((uint32_t)lisa->cpu.total_cycles - lisa->vretrace_start_cycle < VRETRACE_ACTIVE_CYCLES)
            vretrace_latch_set(lisa);
    }
}

/* Parameter memory as the boot sees it at power-up (source-PMEM.TEXT
 * pMemRec): a ProFile on the parallel port is the only configured device.
 * A packed device entry (source-CDCONFIGASM.TEXT pack_pm) is
 * [slot:4][chan:3][idsize:1] [dev:5][nExtWords:2][idHiBit:1] [driverID]. */
static const uint8_t default_pram[FDC_PRAM_SIZE] = {
    0x00, 0x04,  /* [0-1]   version = 4 (cd_pm_version) */
    0x00, 0x01,  /* [2-3]   timestamp */
    0x27,        /* [4]     bootVol=2, normCont=7 */
    0x33,        /* [5]     dimCont=3, beepVol=3 */
    0xE3,        /* [6]     mouseOn=1, extMem=1, scaleMouse=1, pad=0, doubleClick=3 */
    0x33,        /* [7]     fadeDelay=3, beginRepeat=3 */
    0x30,        /* [8]     subRepeat=3, pad=0 */
    0x01,        /* [9]     cdCount=1 (one CDD entry follows) */
    0xAE,        /* [10]    CDD[0].byte0 = slot=cd_paraport=10, chan=emptychan=7, idsize=0 */
    0xF8,        /* [11]    CDD[0].byte1 = dev=emptydev=31, nExt=0, idHi=0 */
    0x22,        /* [12]    CDD[0].byte2 = driverID=34 (ProFile) */
    0xF0,        /* [13]    terminator: pm_slot=15 */
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* [14-29] */
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* [30-45] */
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,     /* [46-59] */
    0x00, 0x00,  /* [60-61] mem_loss */
    /* [62-63] checksum: XOR of all 32 big-endian words must = 0.
     * Words: 0004 0001 2733 E333 3001 AEF8 22F0 0000..0000 ????
     * 0x0004 ^ 0x0001 ^ 0x2733 ^ 0xE333 ^ 0x3001 ^ 0xAEF8 ^ 0x22F0 = 0x780C
     * so checksum word = 0x780C. */
    0x78, 0x0C,
};

/* The 6504's RAM also holds parameter memory, which survives power-off on
 * a real machine; seed it with a valid configuration. */
static void fdc_power_up(lisa_t *lisa) {
    /* Apple's SYSTEM.CDD numbers the ProFile driver 35 (34 is the 2-Port
     * Card); patch the ID and redo the XOR checksum. */
    enum { PM_DRIVER_ID = 12, PM_CHECKSUM = 62, APPLE_PROFILE_ID = 35 };
    uint8_t pm[FDC_PRAM_SIZE];
    memcpy(pm, default_pram, sizeof pm);
    pm[PM_DRIVER_ID] = APPLE_PROFILE_ID;
    uint8_t hi = 0, lo = 0;
    for (int i = 0; i < PM_CHECKSUM; i += 2) { hi ^= pm[i]; lo ^= pm[i + 1]; }
    pm[PM_CHECKSUM] = hi;
    pm[PM_CHECKSUM + 1] = lo;

    fdc_init(&lisa->fdc, FDC_ROM_ID_LISA_2_5);
    memcpy(&lisa->fdc.ram[FDC_PRAM], pm, sizeof pm);
    lisa->irq_floppy = 0;
}

/* FDIR shares interrupt level 1 with VIA1 and the retrace latch. */
static void fdc_sync_irq(lisa_t *lisa) {
    lisa->irq_floppy = fdc_fdir(&lisa->fdc) ? 1 : 0;
    int level = 0;
    if (lisa->irq_vretrace || lisa->irq_via1 || lisa->irq_floppy) level = 1;
    if (lisa->irq_via2) level = 2;
    m68k_set_irq(&lisa->cpu, level);
}

static uint8_t io_read_cb(uint32_t offset) {
    lisa_t *lisa = g_lisa;

    /* VIA1 ($FCD800): register select is CPU A3-A6, so the stride is 8. */
    if (offset >= 0xD800 && offset < 0xDC00)
        return via_read(&lisa->via1, (offset >> 3) & 0xF);

    /* VIA2 ($FCDC00): stride 2. */
    if (offset >= 0xDC00 && offset < 0xE000)
        return via_read(&lisa->via2, (offset >> 1) & 0xF);

    if (offset >= 0xE018 && offset <= 0xE01B) {
        vretrace_latch_access(lisa, offset);
        return 0xFF;
    }

    if (offset >= FDC_IO_BASE && offset < FDC_IO_BASE + FDC_IO_SIZE)
        return fdc_read(&lisa->fdc, offset - FDC_IO_BASE);

    /* Status register ($FCF800): bit 6 normal video, bit 5 CSYNC, bit 2 the
     * latched retrace interrupt (active low), bits 1-0 no memory errors. */
    if (offset >= 0xF800 && offset < 0xF900) {
        uint8_t status = 0x80 | 0x40 | 0x02 | 0x01;
        if (lisa->total_frames & 1) status |= 0x20;
        /* LIBHW's Level1 handler loops on bit 2 until its VertReset write lands. */
        if (!lisa->mem.vretrace_irq) status |= 0x04;
        return status;
    }

    if (offset == 0xD01C)
        return lisa->mem.contrast;

    if (offset < 0x2000)
        return 0;

    return 0xFF;
}

static void io_write_cb(uint32_t offset, uint8_t val) {
    lisa_t *lisa = g_lisa;

    if (offset >= 0xD800 && offset < 0xDC00) {
        via_write(&lisa->via1, (offset >> 3) & 0xF, val);
        return;
    }

    if (offset >= 0xDC00 && offset < 0xE000) {
        via_write(&lisa->via2, (offset >> 1) & 0xF, val);
        return;
    }

    if (offset >= 0xE018 && offset <= 0xE01B) {
        vretrace_latch_access(lisa, offset);
        return;
    }

    if (offset >= FDC_IO_BASE && offset < FDC_IO_BASE + FDC_IO_SIZE) {
        fdc_write(&lisa->fdc, offset - FDC_IO_BASE, val);
        fdc_sync_irq(lisa);
        return;
    }

    /* Video page latch: the value is the screen's 32 KB page number. */
    if (offset >= 0xE800 && offset < 0xE900) {
        uint32_t addr = (uint32_t)val * 0x8000;
        if (addr + 0x8000 > LISA_RAM_SIZE) {
            fprintf(stderr, "VIDEO-LATCH: page $%02X is outside RAM; display unchanged\n", val);
            return;
        }
        lisa->mem.video_addr = addr;
        return;
    }
}


/* ========================================================================
 * VIA callbacks
 * ======================================================================== */

/* VIA1 port B carries the ProFile control lines:
 *   Bit 0: OCD, input  — low when a drive is cabled up
 *   Bit 1: BSY, input  — low while the drive is busy; also wired to CA1
 *   Bit 2: DEN, output — low enables the port's data drivers
 *   Bit 3: R/W, output — high when the host reads
 *   Bit 4: CMD, output — low asserts
 * Polarities per SOURCE-PROFILEASM.TEXT (PROF_INIT, WAIT_BUSY, S1). */
#define PROF_PB_OCD  0x01
#define PROF_PB_BSY  0x02
#define PROF_PB_DEN  0x04
#define PROF_PB_CMD  0x10
/* Bit 6: DSKDIAG, input — high while the floppy controller is healthy. */
#define VIA1_PB_DSKDIAG 0x40

static void via1_sync_bsy(lisa_t *lisa) {
    via_set_ca1(&lisa->via1, !profile_bsy(&lisa->prof));
}

/* An output pin only drives its line when DDRB makes it an output. */
static bool via1_pb_low(const via6522_t *via, uint8_t bit) {
    return (via->ddrb & bit) && !(via->orb & bit);
}

static void via1_portb_write(uint8_t val, uint8_t ddr, void *ctx) {
    lisa_t *lisa = (lisa_t *)ctx;
    (void)val;
    (void)ddr;
    profile_set_cmd(&lisa->prof, via1_pb_low(&lisa->via1, PROF_PB_CMD),
                    lisa->via1.ora & lisa->via1.ddra);
    via1_sync_bsy(lisa);
}

static uint8_t via1_portb_read(void *ctx) {
    lisa_t *lisa = (lisa_t *)ctx;
    uint8_t val = 0;
    if (!lisa->prof.mounted)
        val |= PROF_PB_OCD;
    if (!profile_bsy(&lisa->prof))
        val |= PROF_PB_BSY;
    if (fdc_diag(&lisa->fdc))
        val |= VIA1_PB_DSKDIAG;
    return val;
}

static void via1_porta_write(uint8_t val, uint8_t ddr, void *ctx) {
    lisa_t *lisa = (lisa_t *)ctx;
    (void)ddr;
    /* Only ORA writes pulse the strobe, and the drive only sees it with DEN low. */
    if (!lisa->via1.pa_handshake || !via1_pb_low(&lisa->via1, PROF_PB_DEN))
        return;
    profile_strobe_write(&lisa->prof, val);
    via1_sync_bsy(lisa);
}

static uint8_t via1_porta_read(void *ctx) {
    lisa_t *lisa = (lisa_t *)ctx;
    if (!via1_pb_low(&lisa->via1, PROF_PB_DEN))
        return 0xFF;
    uint8_t val = lisa->via1.pa_handshake ? profile_strobe_read(&lisa->prof)
                                          : profile_bus(&lisa->prof);
    via1_sync_bsy(lisa);
    return val;
}

/* VIA1 IRQ -> CPU IRQ level 1 */
static void via1_irq(bool state, void *ctx) {
    lisa_t *lisa = (lisa_t *)ctx;
    lisa->irq_via1 = state ? 1 : 0;
    /* Recalculate CPU IRQ level */
    int level = 0;
    if (lisa->irq_vretrace) level = 1;
    if (lisa->irq_via1 || lisa->irq_floppy) level = 1;
    if (lisa->irq_via2) level = 2;
    m68k_set_irq(&lisa->cpu, level);
}

/* COPS command states */
#define COPS_IDLE       0
#define COPS_CMD_RECV   1

/* VIA2 port B: COPS interface
 *   Bit 0: COPS data available (for interrupt)
 *   Bit 4: CRDY - COPS ready for command (1=ready, 0=busy)
 */
static void via2_portb_write(uint8_t val, uint8_t ddr, void *ctx) {
    /* COPS reset/control — bit 0 can be used to reset COPS */
    lisa_t *lisa = (lisa_t *)ctx;
    if ((ddr & 0x01) && !(val & 0x01)) {
        /* COPS reset — queue a keyboard ID response */
        cops_enqueue(&lisa->cops_rx, 0x80);  /* Reset indicator */
        cops_enqueue(&lisa->cops_rx, 0x2F);  /* Keyboard ID: US layout */
    }
}

static uint8_t via2_portb_read(void *ctx) {
    lisa_t *lisa = (lisa_t *)ctx;
    /* VIA2 Port B: COPS interface (from Lisa OS source COPSCMD)
     * Bit 0: Data available from COPS
     * Bit 1-3: Volume control (output)
     * Bit 4: (unused input, reads as 0)
     * Bit 5: Parity reset (output)
     * Bit 6: CRDY — COPS ready for command (1=ready, 0=busy processing)
     * Bit 7: Controller reset (output)
     *
     * COPSCMD protocol:
     *   1. Check CRDY=1 (ready for command)
     *   2. Write command to port A
     *   3. Check CRDY=1 (sanity check, should still be 1)
     *   4. Poll 16 times for CRDY=0 (COPS accepted command)
     *   5. When CRDY=0, set DDRA to output, spin, set back to input
     */
    uint8_t val = 0;

    /* Bit 0: data available from COPS */
    if (lisa->cops_rx.count > 0)
        val |= 0x01;

    /* Bit 4: FDIR, the floppy controller's interrupt request. */
    if (lisa->irq_floppy)
        val |= 0x10;

    /* Bit 6: CRDY — COPS ready for command.
     * After a command is written (via porta_write), CRDY goes low
     * for a few port B reads, then returns high. The COPSCMD routine
     * writes the command, does 1 sanity check (expects CRDY=1), then
     * polls up to 16 times for CRDY=0. So we keep CRDY=1 for the
     * first read after a command, then go to 0. */
    if (lisa->cops_crdy_count == 0) {
        val |= 0x40;  /* CRDY=1: ready for command (no command pending) */
    } else {
        /* Command was written. First read: CRDY still 1 (sanity check).
         * Subsequent reads: CRDY=0 (COPS processing). */
        if (lisa->cops_crdy_count == 1)
            val |= 0x40;  /* First read after command: still 1 */
        /* else: CRDY=0 (COPS busy — command accepted) */
        lisa->cops_crdy_count++;
        if (lisa->cops_crdy_count > 4)
            lisa->cops_crdy_count = 0;  /* Reset: CRDY returns to 1 */
    }

    return val;
}

static void via2_porta_write(uint8_t val, uint8_t ddr, void *ctx) {
    (void)ddr;
    lisa_t *lisa = (lisa_t *)ctx;

    /* COPS command protocol (from LisaEm reference):
     * $00 = Turn I/O port ON (reset COPS)
     * $01 = Turn I/O port OFF
     * $02 = Read clock data
     * $10-$1F = Write nibble to clock buffer
     * $20-$2F = Clock mode control (set/power/timer)
     * $30-$4F = Keyboard LED control
     * $50-$6F = NMI key configuration
     * $70-$77 = Mouse OFF
     * $78-$7F = Mouse ON with interval
     * $80-$FF = NOP */
    /* Start CRDY handshake: next port B read will see CRDY=1 (sanity),
     * then subsequent reads see CRDY=0 (COPS accepted command). */
    lisa->cops_crdy_count = 1;

    if (val >= 0x80) {
        /* NOP — high bit set commands are ignored */
    } else if (val == 0x00 || val == 0x01) {
        /* Reset/power — queue keyboard ID */
        cops_enqueue(&lisa->cops_rx, 0x80);  /* Reset marker */
        cops_enqueue(&lisa->cops_rx, 0x2F);  /* Keyboard ID: US layout */
    } else if (val == 0x02) {
        /* Read clock — queue clock data (LisaEm format) */
        cops_enqueue(&lisa->cops_rx, 0x80);  /* Reset/clock marker */
        cops_enqueue(&lisa->cops_rx, 0xE6);  /* Year nibble (1986 = 0xE6) */
        cops_enqueue(&lisa->cops_rx, 0x61);  /* Days high (061 = Feb) */
        cops_enqueue(&lisa->cops_rx, 0x10);  /* Days low + hours high */
        cops_enqueue(&lisa->cops_rx, 0x20);  /* Hours low + mins high */
        cops_enqueue(&lisa->cops_rx, 0x00);  /* Mins low + secs high */
        cops_enqueue(&lisa->cops_rx, 0x00);  /* Secs low + tenths */
    } else if (val >= 0x10 && val <= 0x1F) {
        /* Write clock nibble — acknowledge silently */
    } else if (val >= 0x20 && val <= 0x2F) {
        /* Clock mode control — acknowledge silently */
    } else if (val >= 0x70 && val <= 0x7F) {
        /* Mouse control */
        if (val >= 0x78) {
            /* Mouse ON — no response needed. COPS starts sending
             * mouse delta data ($00, Dx, Dy) on movement. */
        }
    } else {
        /* Other commands — acknowledge */
    }

    /* After processing a COPS command, if there's queued data waiting
     * (e.g., keyboard ID from boot), trigger CA1 to notify the OS.
     * The Level 2 interrupt handler will read VIA2 port A to consume
     * the data and clear the CA1 flag. We only do this after the first
     * command, when the interrupt infrastructure is fully initialized. */
    if (lisa->cops_rx.count > 0) {
        via_trigger_ca1(&lisa->via2);
    }
}

static uint8_t via2_porta_read(void *ctx) {
    lisa_t *lisa = (lisa_t *)ctx;

    /* Read byte from COPS */
    if (lisa->cops_rx.count > 0) {
        uint8_t val = cops_dequeue(&lisa->cops_rx);

        /* If more COPS data is queued, re-trigger CA1 so the Level 2
         * handler fires again. On real hardware, COPS holds CA1 asserted
         * as long as it has data to send. The VIA ORA read clears CA1,
         * then we re-assert it here if more data is available. */
        if (lisa->cops_rx.count > 0) {
            via_trigger_ca1(&lisa->via2);
        }

        return val;
    }
    return 0xFF;  /* No data */
}

/* VIA2 IRQ → CPU IRQ level 2 (COPS).
 * On the Lisa, VIA1 is level 1 (shared with vretrace) and VIA2/COPS
 * is level 2. The OS installs separate Level 1 and Level 2 handlers.
 * Level 1: vretrace + VIA1 (ProFile, Timer1)
 * Level 2: VIA2 CA1 (COPS keyboard/mouse/clock) */
static void via2_irq(bool state, void *ctx) {
    lisa_t *lisa = (lisa_t *)ctx;
    lisa->irq_via2 = state ? 1 : 0;
    /* Set CPU IRQ to highest active level */
    int level = 0;
    if (lisa->irq_vretrace || lisa->irq_via1 || lisa->irq_floppy) level = 1;
    if (lisa->irq_via2) level = 2;  /* VIA2/COPS is IRQ level 2 on Lisa */
    m68k_set_irq(&lisa->cpu, level);
}

/* ========================================================================
 * Display rendering
 * ======================================================================== */

static void render_framebuffer(lisa_t *lisa) {
    const uint8_t *video = lisa_mem_get_video(&lisa->mem);
    uint8_t contrast = lisa->mem.contrast;

    /* Calculate phosphor colors based on contrast */
    uint32_t fg_color, bg_color;
    if (contrast > 128) {
        /* Lisa has a white phosphor CRT */
        fg_color = 0xFF000000;                /* Black pixels (lit = dark on paper white) */
        bg_color = 0xFFFFFFFF;                /* White background */
    } else {
        fg_color = 0xFF000000;
        bg_color = 0xFF808080;                /* Dimmed background */
    }

    /* Convert 1-bit monochrome bitmap to ARGB */
    int pixel = 0;
    for (int y = 0; y < LISA_SCREEN_HEIGHT; y++) {
        for (int x = 0; x < LISA_SCREEN_WIDTH; x += 8) {
            int byte_idx = y * (LISA_SCREEN_WIDTH / 8) + (x / 8);
            uint8_t byte = video[byte_idx];

            for (int bit = 7; bit >= 0; bit--) {
                /* Lisa: 1 = black pixel, 0 = white pixel */
                lisa->framebuffer[pixel++] = (byte & (1 << bit)) ? fg_color : bg_color;
            }
        }
    }

    lisa->display_dirty = true;
}

static bool rom_call_cb(void *ctx, void *cpu);

/* ========================================================================
 * Public API
 * ======================================================================== */

void lisa_init(lisa_t *lisa) {
    memset(lisa, 0, sizeof(lisa_t));
    g_lisa = lisa;

    /* Initialize components */
    m68k_init(&lisa->cpu);
    lisa_mem_init(&lisa->mem);
    bootrom_generate(lisa->mem.rom);
    via_init(&lisa->via1);
    via_init(&lisa->via2);
    cops_queue_init(&lisa->cops_rx);

    /* Wire CPU to memory */
    lisa->mem.bus_fault = mem_bus_fault_cb;
    lisa->cpu.read8 = mem_read8_cb;
    lisa->cpu.read16 = mem_read16_cb;
    lisa->cpu.read32 = mem_read32_cb;
    lisa->cpu.write8 = mem_write8_cb;
    lisa->cpu.write16 = mem_write16_cb;
    lisa->cpu.write32 = mem_write32_cb;

    lisa->cpu.rom_call = rom_call_cb;
    lisa->cpu.rom_ctx = lisa;

    /* Wire memory I/O callbacks */
    lisa->mem.io_read = io_read_cb;
    lisa->mem.io_write = io_write_cb;

    /* Wire VIA1 (ProFile) */
    via_reset(&lisa->via1);
    lisa->via1.port_b_write = via1_portb_write;
    lisa->via1.port_b_read = via1_portb_read;
    lisa->via1.port_a_write = via1_porta_write;
    lisa->via1.port_a_read = via1_porta_read;
    lisa->via1.callback_ctx = lisa;
    lisa->via1.irq_callback = via1_irq;
    lisa->via1.irq_ctx = lisa;

    /* Wire VIA2 (Keyboard/COPS) */
    via_reset(&lisa->via2);
    lisa->via2.port_b_write = via2_portb_write;
    lisa->via2.port_b_read = via2_portb_read;
    lisa->via2.port_a_write = via2_porta_write;
    lisa->via2.port_a_read = via2_porta_read;
    lisa->via2.callback_ctx = lisa;
    lisa->via2.irq_callback = via2_irq;
    lisa->via2.irq_ctx = lisa;
}

void lisa_destroy(lisa_t *lisa) {
    free(lisa->prof.data);
    lisa->prof.data = NULL;
    lisa->prof.mounted = false;
    g_lisa = NULL;
}

bool lisa_reset(lisa_t *lisa) {
    g_lisa = lisa;
    lisa->running = false;
    lisa->power_on = false;
    if (!lisa->prof.mounted) {
        fprintf(stderr, "Cannot start: no disk image is mounted\n");
        return false;
    }

    lisa->mem.setup_mode = true;
    via_reset(&lisa->via1);
    via_reset(&lisa->via2);
    lisa->mem.vretrace_enabled = false;
    fdc_power_up(lisa);

    /* Both screen pages, so the display does not show the previous run. */
    memset(&lisa->mem.ram[LISA_ALT_SCREEN], 0, 0x10000);
    memset(lisa->framebuffer, 0, sizeof(lisa->framebuffer));

    m68k_reset(&lisa->cpu);

    /* The keyboard ID the COPS sends at reset, queued without raising CA1:
     * the boot polls for it before any interrupt handler exists. */
    cops_queue_init(&lisa->cops_rx);
    lisa->cops_rx.queue[0] = 0x80;
    lisa->cops_rx.queue[1] = 0x2F;
    lisa->cops_rx.count = 2;
    lisa->cops_rx.tail = 2;

    lisa->running = true;
    lisa->power_on = true;
    lisa->frame_cycles = 0;
    lisa->total_frames = 0;
    return true;
}

bool lisa_mount_profile(lisa_t *lisa, const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "Cannot open disk image %s\n", path);
        return false;
    }
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return false; }
    long size = ftell(f);
    if (size <= 0 || size % PROFILE_BLOCK_SIZE != 0 || fseek(f, 0, SEEK_SET) != 0) {
        fprintf(stderr, "%s is not a ProFile image: its size is not a multiple of %d bytes\n",
                path, PROFILE_BLOCK_SIZE);
        fclose(f);
        return false;
    }
    uint8_t *data = malloc((size_t)size);
    if (!data || fread(data, 1, (size_t)size, f) != (size_t)size) {
        fprintf(stderr, "Cannot read disk image %s\n", path);
        free(data);
        fclose(f);
        return false;
    }
    fclose(f);

    free(lisa->prof.data);
    profile_mount(&lisa->prof, data, (size_t)size);
    return true;
}

int lisa_run_frame(lisa_t *lisa) {
    if (!lisa->running || !lisa->power_on)
        return 0;

    g_lisa = lisa;
    int cycles_this_frame = 0;
    int via_tick_accum = 0;

    while (cycles_this_frame < LISA_CYCLES_PER_FRAME) {
        int executed = m68k_execute(&lisa->cpu, 64);
        cycles_this_frame += executed;
        via_tick_accum += executed;

        /* The VIAs are clocked at a tenth of the CPU clock. */
        if (via_tick_accum >= 10) {
            int via_cycles = via_tick_accum / 10;
            via_tick(&lisa->via1, via_cycles);
            via_tick(&lisa->via2, via_cycles);
            via_tick_accum -= via_cycles * 10;
        }

        profile_tick(&lisa->prof, executed);
        via1_sync_bsy(lisa);
    }

    /* Retrace latches and holds level 1 until software resets it. */
    lisa->vretrace_start_cycle = (uint32_t)lisa->cpu.total_cycles;
    if (lisa->mem.vretrace_enabled) vretrace_latch_set(lisa);

    render_framebuffer(lisa);

    lisa->total_frames++;
    return cycles_this_frame;
}

/* ========================================================================
 * Input handling
 * ======================================================================== */

/*
 * Lisa keyboard keycodes are sent via COPS as:
 *   Key down: keycode with bit 7 SET   ($80 | keycode)
 *   Key up:   keycode with bit 7 CLEAR (keycode & $7F)
 *
 * See Lisa_Source/LISA_OS/LIBS/LIBHW/libhw-DRIVERS.TEXT (COPS0 handler):
 *     AND.W  #$7F,D0      ; keycode
 *     AND.W  #$80,D1      ; $00=up, $80=down
 */
void lisa_key_down(lisa_t *lisa, int keycode) {
    if (keycode < 0 || keycode > 127) return;
    lisa->keys_down[keycode] = true;
    cops_enqueue(&lisa->cops_rx, (uint8_t)(keycode | 0x80));
    via_trigger_ca1(&lisa->via2);
}

void lisa_key_up(lisa_t *lisa, int keycode) {
    if (keycode < 0 || keycode > 127) return;
    lisa->keys_down[keycode] = false;
    cops_enqueue(&lisa->cops_rx, (uint8_t)(keycode & 0x7F));
    via_trigger_ca1(&lisa->via2);
}

/*
 * Mouse movement: COPS sends a 3-byte packet —
 *   byte 0: $00  (header: "mouse data follows", per libhw-DRIVERS COPS0/@4)
 *   byte 1: Dx   (signed 8-bit delta)
 *   byte 2: Dy   (signed 8-bit delta)
 *
 * WITHOUT the $00 header, the COPS0 handler takes the "keycode" branch
 * on the first byte (bit 7 = up/down, bits 0..6 = keycode), pumping
 * phantom keystrokes into Lisa OS on every mouse motion.
 */
void lisa_mouse_move(lisa_t *lisa, int dx, int dy) {
    if (dx == 0 && dy == 0) return;

    /* Clamp deltas to signed byte range */
    if (dx > 127) dx = 127;
    if (dx < -128) dx = -128;
    if (dy > 127) dy = 127;
    if (dy < -128) dy = -128;

    lisa->mouse_x += dx;
    lisa->mouse_y += dy;

    /* Clamp to screen bounds */
    if (lisa->mouse_x < 0) lisa->mouse_x = 0;
    if (lisa->mouse_x >= LISA_SCREEN_WIDTH) lisa->mouse_x = LISA_SCREEN_WIDTH - 1;
    if (lisa->mouse_y < 0) lisa->mouse_y = 0;
    if (lisa->mouse_y >= LISA_SCREEN_HEIGHT) lisa->mouse_y = LISA_SCREEN_HEIGHT - 1;

    /* 3-byte packet: header $00, then Dx, Dy */
    cops_enqueue(&lisa->cops_rx, 0x00);
    cops_enqueue(&lisa->cops_rx, (uint8_t)(int8_t)dx);
    cops_enqueue(&lisa->cops_rx, (uint8_t)(int8_t)dy);
    via_trigger_ca1(&lisa->via2);
}

void lisa_mouse_button(lisa_t *lisa, bool pressed) {
    if (lisa->mouse_button == pressed) return;
    lisa->mouse_button = pressed;
    /* COPS reports the mouse button as physical key $06 (LIBHW keycode table). */
    enum { COPS_KEY_MOUSE_BUTTON = 0x06 };
    cops_enqueue(&lisa->cops_rx, (uint8_t)(COPS_KEY_MOUSE_BUTTON | (pressed ? 0x80 : 0x00)));
    via_trigger_ca1(&lisa->via2);
}

const uint32_t *lisa_get_framebuffer(lisa_t *lisa) {
    return lisa->framebuffer;
}

int lisa_get_screen_width(void) {
    return LISA_SCREEN_WIDTH;
}

int lisa_get_screen_height(void) {
    return LISA_SCREEN_HEIGHT;
}

/* The boot ROM's ProFile read ($FE0090), which the ROM uses to load boot
 * block 0 and the boot blocks use to load the loader: D1 = block, A1 = tag
 * buffer (20 bytes), A2 = data buffer (512 bytes); carry set on failure.
 * Our ROM holds NOP, RTS there and the machine does the read. */
static bool rom_prof_entry(lisa_t *lisa, m68k_t *cpu) {
    enum { SPARE_TABLE_BLOCKS = 0xFFFFF0 };
    uint32_t block_num = cpu->d[1];
    uint32_t tag_dest = cpu->a[1] & 0xFFFFFF;
    uint32_t data_dest = cpu->a[2] & 0xFFFFFF;
    uint32_t total_blocks = (uint32_t)(lisa->prof.data_size / PROFILE_BLOCK_SIZE);

    uint8_t spare_block[PROFILE_BLOCK_SIZE];
    const uint8_t *block;
    if (!lisa->prof.mounted || !lisa->prof.data) {
        cpu->sr |= 1;
        cpu->pc += 2;
        return true;
    } else if (block_num >= SPARE_TABLE_BLOCKS) {
        /* The drive's identity block: block count, then 532 bytes per block. */
        memset(spare_block, 0, sizeof(spare_block));
        spare_block[24] = (total_blocks >> 16) & 0xFF;
        spare_block[25] = (total_blocks >> 8) & 0xFF;
        spare_block[26] = total_blocks & 0xFF;
        spare_block[27] = 0x02;
        spare_block[28] = 0x14;
        block = spare_block;
    } else if (block_num >= total_blocks) {
        cpu->sr |= 1;
        cpu->pc += 2;
        return true;
    } else {
        if (profile_read_hook) profile_read_hook(block_num);
        block = lisa->prof.data + (size_t)block_num * PROFILE_BLOCK_SIZE;
    }

    for (int i = 0; i < PROFILE_TAG_SIZE; i++)
        cpu->write8((tag_dest + i) & 0xFFFFFF, block[i]);
    for (int i = 0; i < PROFILE_DATA_SIZE; i++)
        cpu->write8((data_dest + i) & 0xFFFFFF, block[PROFILE_TAG_SIZE + i]);

    cpu->sr &= ~1;
    cpu->pc += 2;
    return true;
}

static bool rom_call_cb(void *ctx, void *cpu_ptr) {
    m68k_t *cpu = cpu_ptr;
    if ((cpu->pc & 0xFFFFFF) != 0xFE0090) return false;
    return rom_prof_entry(ctx, cpu);
}

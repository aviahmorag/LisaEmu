/*
 * LisaEm - Apple Lisa Emulator
 * Memory Management Unit and Memory Controller
 *
 * Lisa memory map (from source analysis):
 *   $000000-$0FFFFF  RAM (1MB max)
 *   $FE0000-$FEFFFF  ROM (Boot ROM, 16KB)
 *   $FC0000-$FCFFFF  I/O Space
 *   Video RAM is within main RAM, address set by video latch
 */

#ifndef LISA_MMU_H
#define LISA_MMU_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/* Lisa hardware constants */
#define LISA_RAM_SIZE       (2 * 1024 * 1024 + 256 * 1024)  /* 2.25 MB RAM — extra headroom for MMU segment wrapping */
#define LISA_ROM_SIZE       (16 * 1024)       /* 16 KB Boot ROM */
#define LISA_IO_BASE        0xFC0000
#define LISA_IO_SIZE        0x010000
#define LISA_ROM_BASE       0xFE0000
#define LISA_SCREEN_WIDTH   720
#define LISA_SCREEN_HEIGHT  364
#define LISA_SCREEN_BYTES   (LISA_SCREEN_WIDTH / 8 * LISA_SCREEN_HEIGHT)  /* 32,760 bytes */

/* I/O register offsets from LISA_IO_BASE */
#define IO_DISK_SHARED      0x0000   /* Disk controller shared memory */
#define IO_VIA1_BASE        0xD801   /* VIA1 - Parallel port / HD */
#define IO_VIA2_BASE        0xDD81   /* VIA2 - Keyboard / COPS */
#define IO_CONTRAST         0xD01C   /* Contrast latch */
#define IO_VIDEO_LATCH      0xE800   /* Video page latch */
#define IO_SETUP_SET        0xE010   /* Setup bit set */
#define IO_SETUP_RESET      0xE012   /* Setup bit reset */
#define IO_VRETRACE         0xE018   /* Vertical retrace interrupt */
#define IO_STATUS_REG       0xF800   /* Hardware status register */

/* MMU segment descriptor */
typedef struct {
    uint16_t slr;    /* Segment Limit Register */
    uint16_t sor;    /* Segment Origin Register */
    uint8_t  changed; /* Dirty flags: bit 0=SLR, bit 1=SOR */
} mmu_segment_t;

#define MMU_NUM_SEGMENTS  128
#define MMU_NUM_CONTEXTS  5   /* 4 normal + 1 start mode (context 0) */

/* SLR type values (bits 11:8) */
#define SLR_RO_STK      0x400
#define SLR_RO_MEM      0x500
#define SLR_RW_STK      0x600
#define SLR_RW_MEM      0x700
#define SLR_IO_SPACE     0x900
#define SLR_UNUSED_PAGE  0xC00
#define SLR_SIO_SPACE    0xF00
#define SLR_MASK         0xF00

/* I/O latch addresses for context switching */
#define IO_SEG1_CLEAR    0xE008
#define IO_SEG1_SET      0xE00A
#define IO_SEG2_CLEAR    0xE00C
#define IO_SEG2_SET      0xE00E

/* Memory controller state */
typedef struct {
    uint8_t  ram[LISA_RAM_SIZE];
    uint8_t  rom[LISA_ROM_SIZE];

    /* MMU */
    mmu_segment_t segments[MMU_NUM_CONTEXTS][MMU_NUM_SEGMENTS];
    int current_context;    /* Active context (0=start, 1-4=normal) */
    bool mmu_enabled;
    bool setup_mode;        /* When true, ROM is mapped to low memory */
    int segment1;           /* Context selector bit 0 (0 or 1) */
    int segment2;           /* Context selector bit 1 (0 or 2) */
    bool supervisor;        /* CPU S bit; faithful_hw translates supervisor accesses through context 1 */

    /* Video */
    uint32_t video_addr;    /* Base address of video RAM */
    bool     video_alt;     /* Using alternate video page */
    bool     faithful_hw;   /* Mirror of lisa_t.faithful_hw; see lisa_set_faithful_hw */
    uint8_t  contrast;      /* Display contrast 0-255 */

    /* Vertical retrace */
    bool     vretrace_irq;
    bool     vretrace_enabled;
    int      vretrace_counter;

    /* Status register */
    uint8_t  status_reg;

    /* I/O read/write callbacks */
    uint8_t  (*io_read)(uint32_t addr);
    void     (*io_write)(uint32_t addr, uint8_t val);

    /* faithful_hw only: an access the segment's limit/access bits forbid.
     * Does not return when the CPU aborts the instruction; when it does
     * return, the access was a debugger-style peek and goes ahead. */
    void     (*bus_fault)(uint32_t addr, bool write);
} lisa_mem_t;

/* Public API */
void lisa_mem_init(lisa_mem_t *mem);
void lisa_mem_load_rom(lisa_mem_t *mem, const uint8_t *data, size_t size);

uint8_t  lisa_mem_read8(lisa_mem_t *mem, uint32_t addr);
uint16_t lisa_mem_read16(lisa_mem_t *mem, uint32_t addr);
uint32_t lisa_mem_read32(lisa_mem_t *mem, uint32_t addr);

void lisa_mem_write8(lisa_mem_t *mem, uint32_t addr, uint8_t val);
void lisa_mem_write16(lisa_mem_t *mem, uint32_t addr, uint16_t val);
void lisa_mem_write32(lisa_mem_t *mem, uint32_t addr, uint32_t val);

/* Whether the segment registers permit this access (offset is within the
 * 128 KB segment). I/O segments have no limit; unused segments permit nothing. */
bool lisa_mmu_access_ok(uint16_t slr, uint32_t offset, bool write);

/* Tell the MMU the CPU's privilege level for the accesses that follow. */
void lisa_mem_set_supervisor(lisa_mem_t *mem, bool supervisor);

/* Get pointer to video RAM for display rendering */
const uint8_t *lisa_mem_get_video(lisa_mem_t *mem);

/* Register the active memory struct so diagnostics can inspect MMU state
 * without plumbing a pointer through the CPU callback layer. */
void lisa_mmu_register(lisa_mem_t *mem);

/* Diagnostic: dump all configured segments for the current context to stderr. */
void lisa_mmu_dump_segments(void);

/* Diagnostic: translate a logical address to physical using the currently
 * active MMU context, and optionally return the seg index / SOR / SLR /
 * changed flags so callers can reason about aliasing. Any out-ptr may be
 * NULL. Returns the physical address (24-bit, unwrapped — caller applies
 * % LISA_RAM_SIZE or similar if needed). */
uint32_t lisa_mmu_xlate_info(uint32_t logical,
                             int *out_seg, uint16_t *out_sor,
                             uint16_t *out_slr, uint8_t *out_changed);

/* Diagnostic: direct physical-RAM read, bypassing MMU. Returns 0 if
 * phys is out of range or no active mem is registered. */
uint8_t  lisa_mem_read_phys8 (uint32_t phys);
uint16_t lisa_mem_read_phys16(uint32_t phys);
uint32_t lisa_mem_read_phys32(uint32_t phys);

/* Diagnostic: peek at an MMU segment descriptor in a specific context.
 * Returns true if populated (out_* valid), false otherwise. */
bool     lisa_mmu_seg_info(int ctx, int seg,
                           uint16_t *out_sor, uint16_t *out_slr,
                           uint8_t *out_changed);

#endif /* LISA_MMU_H */

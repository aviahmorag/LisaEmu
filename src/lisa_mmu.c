/*
 * LisaEm - Apple Lisa Emulator
 * Memory Management Unit and Memory Controller
 *
 * The Lisa MMU uses a segmented address translation scheme:
 *   - 4 register sets (contexts 1-4)
 *   - 128 segments per context, each up to 128KB
 *   - Address split: bits[23:17]=segment, bits[16:0]=offset
 *   - Physical = (SOR << 9) + offset
 *
 * In setup mode, address bits 15:14 select the ROM or the segment
 * registers in every segment. Register set 1 translates supervisor
 * accesses; user accesses use 1 + (segment1 | segment2), where
 * segment1 is strobed by $FCE008/$FCE00A and segment2 by $FCE00C/$FCE00E.
 */

#include "lisa_mmu.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

void lisa_mem_init(lisa_mem_t *mem) {
    memset(mem, 0, sizeof(lisa_mem_t));

    mem->setup_mode = true;
    mem->mmu_enabled = false;
    mem->current_context = 0;
    mem->segment1 = 0;
    mem->segment2 = 0;
    mem->supervisor = true;

    mem->video_addr = LISA_MAIN_SCREEN;
    mem->contrast = 0xFF;
    /* Real hardware powers up with the retrace interrupt disabled. */
    mem->vretrace_enabled = false;
}

void lisa_mem_load_rom(lisa_mem_t *mem, const uint8_t *data, size_t size) {
    if (size > LISA_ROM_SIZE) size = LISA_ROM_SIZE;
    memcpy(mem->rom, data, size);
}

/* The hardware ignores SEG1/SEG2 while the CPU is in supervisor state, and
 * setup mode changes address decoding, not which register set translates. */
static int compute_context(lisa_mem_t *mem) {
    return 1 + (mem->supervisor ? 0 : (mem->segment1 | mem->segment2));
}

void lisa_mem_set_supervisor(lisa_mem_t *mem, bool supervisor) {
    mem->supervisor = supervisor;
    mem->current_context = compute_context(mem);
}

/* Setup-mode decode of address bits 15:14, which applies in every segment. */
typedef enum { SETUP_ROM, SETUP_MMU_REG, SETUP_NORMAL } setup_decode_t;

static setup_decode_t setup_decode(const lisa_mem_t *mem, uint32_t addr) {
    if (!mem->setup_mode || (addr & 0x4000)) return SETUP_NORMAL;
    return (addr & 0x8000) ? SETUP_MMU_REG : SETUP_ROM;
}

/* Register accesses address the SEG1/SEG2 register set even in supervisor state. */
static mmu_segment_t *setup_reg_segment(lisa_mem_t *mem, uint32_t addr) {
    return &mem->segments[1 + (mem->segment1 | mem->segment2)][(addr >> 17) & 0x7F];
}

/* Limit encoding per DO_AN_MMU (source-LDASM.TEXT): memory segments hold
 * twos_comp(pages) and are valid from page 0 up; stack segments hold
 * pages-1 and are valid from the top of the segment down. */
bool lisa_mmu_access_ok(uint16_t slr, uint32_t offset, bool write) {
    unsigned page = (offset >> 9) & 0xFF;
    unsigned edge = 0xFF - (slr & 0xFF);
    switch (slr & SLR_MASK) {
        case SLR_IO_SPACE:
        case SLR_SIO_SPACE: return true;
        case SLR_RO_MEM:    return !write && page <= edge;
        case SLR_RW_MEM:    return page <= edge;
        case SLR_RO_STK:    return !write && page >= edge;
        case SLR_RW_STK:    return page >= edge;
        default:            return false;
    }
}

static uint32_t mmu_translate(lisa_mem_t *mem, uint32_t addr, bool write) {
    if (!mem->mmu_enabled)
        return addr;

    int seg = (addr >> 17) & 0x7F;
    int ctx = mem->current_context;
    if (ctx >= MMU_NUM_CONTEXTS) ctx = 0;

    mmu_segment_t *s = &mem->segments[ctx][seg];

    /* A segment whose registers were never written maps one to one. */
    if (s->changed == 0)
        return addr;

    uint32_t offset = addr & 0x1FFFF;
    uint32_t phys = ((uint32_t)s->sor << 9) + offset;

    /* I/O segments ignore the origin: the offset goes straight to $FC0000+. */
    uint16_t slr_type = s->slr & SLR_MASK;
    if (slr_type == SLR_IO_SPACE || slr_type == SLR_SIO_SPACE)
        return 0xFC0000 | offset;

    if (mem->bus_fault && !lisa_mmu_access_ok(s->slr, offset, write))
        mem->bus_fault(addr, write);
    return phys & 0xFFFFFF;
}

static inline int addr_region(uint32_t addr) {
    if (addr >= LISA_ROM_BASE) return 2;      /* ROM */
    if (addr >= LISA_IO_BASE)  return 1;      /* I/O */
    return 0;                                  /* RAM */
}

/* The setup and context latches are strobed by address alone, so a read
 * flips them just as a write does; Apple's code uses TST.B on them. */
static void latch_strobe(lisa_mem_t *mem, uint32_t offset) {
    switch (offset & ~1u) {
        case IO_SETUP_SET:   mem->setup_mode = true;  break;
        case IO_SETUP_RESET: mem->setup_mode = false; break;
        case IO_SEG1_CLEAR:  mem->segment1 = 0;       break;
        case IO_SEG1_SET:    mem->segment1 = 1;       break;
        case IO_SEG2_CLEAR:  mem->segment2 = 0;       break;
        case IO_SEG2_SET:    mem->segment2 = 2;       break;
        default: return;
    }
    mem->current_context = compute_context(mem);
}

uint8_t lisa_mem_read8(lisa_mem_t *mem, uint32_t addr) {
    addr &= 0xFFFFFF;

    switch (setup_decode(mem, addr)) {
        case SETUP_ROM:
            return mem->rom[addr % LISA_ROM_SIZE];
        case SETUP_MMU_REG: {
            mmu_segment_t *s = setup_reg_segment(mem, addr);
            uint16_t reg = (addr & 8) ? s->sor : s->slr;
            return (addr & 1) ? (reg & 0xFF) : (reg >> 8);
        }
        case SETUP_NORMAL:
            break;
    }

    switch (addr_region(addr)) {
        case 0: { /* RAM */
            uint32_t phys = mmu_translate(mem, addr, false);
            if (phys >= LISA_IO_BASE && phys < LISA_ROM_BASE) {
                if (mem->io_read)
                    return mem->io_read(phys - LISA_IO_BASE);
                return 0xFF;
            }
            phys %= LISA_RAM_SIZE;
            return mem->ram[phys];
        }
        case 1: /* I/O */
            latch_strobe(mem, addr - LISA_IO_BASE);
            if (mem->io_read)
                return mem->io_read(addr - LISA_IO_BASE);
            return 0xFF;
        case 2: /* ROM */
            return mem->rom[(addr - LISA_ROM_BASE) % LISA_ROM_SIZE];
    }
    return 0xFF;
}

uint16_t lisa_mem_read16(lisa_mem_t *mem, uint32_t addr) {
    return ((uint16_t)lisa_mem_read8(mem, addr) << 8) |
           lisa_mem_read8(mem, addr + 1);
}

uint32_t lisa_mem_read32(lisa_mem_t *mem, uint32_t addr) {
    return ((uint32_t)lisa_mem_read16(mem, addr) << 16) |
           lisa_mem_read16(mem, addr + 2);
}

/* Translation starts with the first write to a setup or context latch. */
static void update_mmu_context(lisa_mem_t *mem) {
    mem->current_context = compute_context(mem);
    mem->mmu_enabled = true;
}

void lisa_mem_write8(lisa_mem_t *mem, uint32_t addr, uint8_t val) {
    addr &= 0xFFFFFF;

    switch (setup_decode(mem, addr)) {
        case SETUP_ROM:
            return;
        case SETUP_MMU_REG: {
            mmu_segment_t *s = setup_reg_segment(mem, addr);
            uint16_t *reg = (addr & 8) ? &s->sor : &s->slr;
            *reg = (addr & 1) ? ((*reg & 0x0F00) | val)
                              : ((*reg & 0x00FF) | ((uint16_t)(val & 0x0F) << 8));
            s->changed |= (addr & 8) ? 2 : 1;
            return;
        }
        case SETUP_NORMAL:
            break;
    }

    switch (addr_region(addr)) {
        case 0: { /* RAM */
            uint32_t phys = mmu_translate(mem, addr, true);
            if (phys >= LISA_IO_BASE && phys < LISA_ROM_BASE) {
                if (mem->io_write)
                    mem->io_write(phys - LISA_IO_BASE, val);
                break;
            }
            /* No memory is installed there; wrapping would alias onto real RAM. */
            if (addr >= LISA_RAM_SIZE && phys >= LISA_RAM_SIZE)
                break;
            phys %= LISA_RAM_SIZE;
            mem->ram[phys] = val;
            break;
        }
        case 1: { /* I/O */
            uint32_t offset = addr - LISA_IO_BASE;
            switch (offset) {
                case IO_CONTRAST:
                    mem->contrast = val;
                    break;
                case IO_SETUP_SET:
                    mem->setup_mode = true;
                    update_mmu_context(mem);
                    break;
                case IO_SETUP_RESET:
                    mem->setup_mode = false;
                    update_mmu_context(mem);
                    break;
                case IO_SEG1_CLEAR:
                    mem->segment1 = 0;
                    update_mmu_context(mem);
                    break;
                case IO_SEG1_SET:
                    mem->segment1 = 1;
                    update_mmu_context(mem);
                    break;
                case IO_SEG2_CLEAR:
                    mem->segment2 = 0;
                    update_mmu_context(mem);
                    break;
                case IO_SEG2_SET:
                    mem->segment2 = 2;
                    update_mmu_context(mem);
                    break;
                case IO_VRETRACE:
                    mem->vretrace_irq = false;
                    break;
                default:
                    if (mem->io_write)
                        mem->io_write(offset, val);
                    break;
            }
            break;
        }
        case 2: /* ROM */
            break;
    }
}

void lisa_mem_write16(lisa_mem_t *mem, uint32_t addr, uint16_t val) {
    lisa_mem_write8(mem, addr, (val >> 8) & 0xFF);
    lisa_mem_write8(mem, addr + 1, val & 0xFF);
}

void lisa_mem_write32(lisa_mem_t *mem, uint32_t addr, uint32_t val) {
    lisa_mem_write16(mem, addr, (val >> 16) & 0xFFFF);
    lisa_mem_write16(mem, addr + 2, val & 0xFFFF);
}

const uint8_t *lisa_mem_get_video(lisa_mem_t *mem) {
    return &mem->ram[mem->video_addr];
}

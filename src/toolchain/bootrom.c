/*
 * Boot ROM generator.
 *
 * Apple's boot ROM is not ours to ship, so the emulator makes its own 16 KB
 * ROM: reset vectors, the entry points Lisa OS calls by fixed address, and
 * start-up code that clears the screen, maps the first 2 MB one to one and
 * jumps to the boot blocks at $20000. It has no disk code: the machine
 * places the boot track in RAM at reset and services the ProFile read entry
 * ($FE0090) itself (see lisa.c).
 */

#include "bootrom.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* Big-endian helpers */
static void put16(uint8_t *p, uint16_t v) {
    p[0] = (v >> 8) & 0xFF;
    p[1] = v & 0xFF;
}

static void put32(uint8_t *p, uint32_t v) {
    p[0] = (v >> 24) & 0xFF;
    p[1] = (v >> 16) & 0xFF;
    p[2] = (v >> 8) & 0xFF;
    p[3] = v & 0xFF;
}

typedef struct {
    uint8_t *rom;
    uint32_t pc;
} rom_builder_t;

static void emit16(rom_builder_t *b, uint16_t v) {
    if (b->pc + 1 < ROM_SIZE) {
        put16(b->rom + b->pc, v);
    }
    b->pc += 2;
}

static void emit32(rom_builder_t *b, uint32_t v) {
    if (b->pc + 3 < ROM_SIZE) {
        put32(b->rom + b->pc, v);
    }
    b->pc += 4;
}

void bootrom_generate(uint8_t *rom) {
    memset(rom, 0, ROM_SIZE);

    rom_builder_t b = { .rom = rom, .pc = 0 };

    /* ================================================================
     * Exception vector table (at ROM base = $FE0000)
     * In setup mode, ROM appears at $000000.
     * ================================================================ */

    /* Vector 0: Initial SSP */
    emit32(&b, 0x000FFFFE);

    /* Vector 1: Initial PC — ROM code at $FE0400 */
    emit32(&b, 0x00FE0400);

    /* Vectors 2-63: default → RTE handler at $FE0300,
     * with specific handlers for Line-A (10) and Line-F (11).
     *
     * The PROM entry points at $FE0084-$FE00BC overlap vectors 33-47; the
     * code written there below replaces these entries. */
    for (int i = 2; i < 64; i++) {
        if (i == 10) {
            emit32(&b, 0x00FE0320);  /* Line-A → skip handler */
        } else if (i == 11) {
            emit32(&b, 0x00FE0310);  /* Line-F → SANE skip handler */
        } else {
            emit32(&b, 0x00FE0300);  /* Default RTE */
        }
    }

    /* ================================================================
     * PROM entry points, at the addresses Lisa OS calls them by.
     * ================================================================ */

    /* $FE0084: prom_monitor. There is no monitor: stop here. */
    b.pc = 0x0084;
    emit16(&b, 0x60FE);          /* BRA.S self */

    /* $FE0088: prom_message and $FE00B0: prom_value print boot progress;
     * the boot runs the same without the text. */
    b.pc = 0x0088;
    emit16(&b, 0x4E75);          /* RTS */
    b.pc = 0x00B0;
    emit16(&b, 0x4E75);          /* RTS */

    /* $FE0090: prof_entry, the ProFile block read the boot blocks call
     * (D1 = block, A1 = tag buffer, A2 = data buffer; carry set on error).
     * The machine performs the read when the CPU arrives here. */
    b.pc = 0x0090;
    emit16(&b, 0x4E71);          /* NOP */
    emit16(&b, 0x4E75);          /* RTS */

    /* $FE0094: twig_entry, the floppy read. No drive: report failure. */
    b.pc = 0x0094;
    emit16(&b, 0x003C);          /* ORI #1,CCR */
    emit16(&b, 0x0001);
    emit16(&b, 0x4E75);          /* RTS */

    /* ================================================================
     * PROM checksum routine at $FE00BC
     * Called by VERIFY_CKSUM (source-STARASM2.TEXT):
     *   A0 = address of parameter memory image
     *   D0 = word count - 1 (typically 31 for 32 words = 64 bytes)
     *   D1 = 0 (memory image) or 1 (shared memory)
     * Returns:
     *   D3 = computed checksum (0 if valid)
     *
     * Algorithm: XOR all 16-bit words. If the checksum field (last word)
     * is set correctly, XOR of all words including checksum = 0.
     * ================================================================ */
    b.pc = 0x00BC;
    /* CLR.L D3 */
    emit16(&b, 0x4283);
    /* loop: MOVE.W (A0)+,D2 */
    uint32_t cksum_loop = b.pc;
    emit16(&b, 0x3418);         /* MOVE.W (A0)+,D2 */
    /* EOR.W D2,D3 */
    emit16(&b, 0xB543);         /* EOR.W D2,D3 */
    /* DBRA D0,loop */
    emit16(&b, 0x51C8);
    emit16(&b, (uint16_t)((int16_t)(cksum_loop - b.pc)));
    /* RTS */
    emit16(&b, 0x4E75);

    /* ================================================================
     * Default exception handler at $FE0300: just RTE
     * ================================================================ */
    b.pc = 0x0300;
    emit16(&b, 0x4E73);  /* RTE */

    /* ================================================================
     * TRAP #5 handler (TRAPTOHW) at $FE0330:
     * Handles hardware interface calls during early boot.
     * Function number is in D7.
     * ScreenAddr ($18) / AltScreenAddr ($1A): return screen base in A0.
     * CursorDisplay ($14) / CursorHide ($10): no-op.
     * ================================================================ */
    b.pc = 0x0330;
    /* CMP.W #$18,D7 — is it ScreenAddr? */
    emit16(&b, 0x0C47);          /* CMPI.W #imm,D7 */
    emit16(&b, 0x0018);
    emit16(&b, 0x6706);          /* BEQ.S +6 → load screen addr */
    /* CMP.W #$1A,D7 — is it AltScreenAddr? */
    emit16(&b, 0x0C47);
    emit16(&b, 0x001A);
    emit16(&b, 0x6608);          /* BNE.S +8 → skip MOVEA.L+RTE to no-op RTE */
    /* Load screen address into A0. */
    emit16(&b, 0x2079);          /* MOVEA.L ($110).L,A0 */
    emit32(&b, 0x00000110);
    emit16(&b, 0x4E73);          /* RTE (screen addr path) */
    emit16(&b, 0x4E73);          /* RTE (all other TRAP5 calls — no-op) */

    /* ================================================================
     * Line-F (SANE FP) handler at $FE0310:
     * The 68000 pushes PC of the Line-F opcode on the stack.
     * Skip past it (add 2 to stacked PC) and return.
     * Stack frame: (SP)=SR, 2(SP)=PC.L
     * ================================================================ */
    b.pc = 0x0310;
    /* ADDQ.L #2, 2(A7) — add 2 to the stacked PC
     * ADDQ: 0101 qqq 1 ss EEEEEE, qqq=010(#2), ss=10(long), EA=101 111(d16,A7)
     * = 0101 010 1 10 101111 = $55AF, followed by displacement word $0002 */
    emit16(&b, 0x54AF);
    emit16(&b, 0x0002);
    emit16(&b, 0x4E73);          /* RTE */

    /* ================================================================
     * Line-A handler at $FE0320: same as Line-F — skip the opcode
     * ================================================================ */
    b.pc = 0x0320;
    emit16(&b, 0x54AF);
    emit16(&b, 0x0002);
    emit16(&b, 0x4E73);          /* RTE */

    /* ================================================================
     * Main boot code at $FE0400
     * ================================================================ */
    b.pc = 0x0400;

    /* 1. Set supervisor stack */
    emit16(&b, 0x2E7C);          /* MOVEA.L #imm,SP */
    emit32(&b, 0x00079000);

    /* 2. Disable interrupts */
    emit16(&b, 0x46FC);          /* MOVE #$2700,SR */
    emit16(&b, 0x2700);

    /* 3. Clear display to white — screen at top of 2MB RAM ($1F8000) */
    emit16(&b, 0x207C);          /* MOVEA.L #$1F8000,A0 */
    emit32(&b, 0x001F8000);
    emit16(&b, 0x303C);          /* MOVE.W #8189,D0 */
    emit16(&b, 0x1FFD);
    uint32_t clear_loop = b.pc;
    emit16(&b, 0x20FC);          /* MOVE.L #0,(A0)+ */
    emit32(&b, 0x00000000);
    emit16(&b, 0x51C8);          /* DBRA D0,clear_loop */
    emit16(&b, (uint16_t)((int16_t)(clear_loop - b.pc)));

    /* 4. Set contrast to max: MOVE.B #$FF,$FCD01C */
    emit16(&b, 0x13FC);
    emit16(&b, 0x00FF);
    emit32(&b, 0x00FCD01C);

    /* 5. Map the first 2 MB one to one before leaving setup mode.
     *
     * MMU registers accessed during setup mode:
     *   SLIM (Segment Limit) at physical addr = $8000 + seg * $20000
     *   SORG (Segment Origin) at physical addr = $8008 + seg * $20000
     *
     * SLR value $0700 = RW memory, length covers full segment
     * SOR value = physical page origin (seg * 256 pages, each 512 bytes)
     *
     * We map segments 0-7 for the first 1MB of physical RAM. */

    /* Turn setup ON explicitly (should already be on, but be safe) */
    emit16(&b, 0x13FC);          /* MOVE.B #0,$FCE010 (setup on) */
    emit16(&b, 0x0000);
    emit32(&b, 0x00FCE010);

    /* Set context bits to context 1 (segment1=0, segment2=0 → ctx=1) */
    emit16(&b, 0x13FC);          /* MOVE.B #0,$FCE008 (seg1=0) */
    emit16(&b, 0x0000);
    emit32(&b, 0x00FCE008);
    emit16(&b, 0x13FC);          /* MOVE.B #0,$FCE00C (seg2=0) */
    emit16(&b, 0x0000);
    emit32(&b, 0x00FCE00C);

    /* Program 16 segments for identity mapping (2MB — full RAM) */
    /* Segment 0: SLIM=$0700 at $008000, SORG=$0000 at $008008 */
    for (int seg = 0; seg < 16; seg++) {
        uint32_t slim_addr = 0x008000 + (uint32_t)seg * 0x20000;
        uint32_t sorg_addr = 0x008008 + (uint32_t)seg * 0x20000;
        uint16_t sor_val = (uint16_t)(seg * 256);  /* seg * 128KB / 512 = seg * 256 pages */

        /* MOVE.W #$0700, (slim_addr).L — SLR = RW mem, full segment */
        emit16(&b, 0x33FC);      /* MOVE.W #imm,abs.L */
        emit16(&b, 0x0700);      /* SLR value: RW memory */
        emit32(&b, slim_addr);

        /* MOVE.W #sor_val, (sorg_addr).L — SOR = identity page origin */
        emit16(&b, 0x33FC);      /* MOVE.W #imm,abs.L */
        emit16(&b, sor_val);
        emit32(&b, sorg_addr);
    }

    /* Also map I/O segment: segment 126 ($FC0000 >> 17 = 126) */
    {
        uint32_t slim_addr = 0x008000 + 126U * 0x20000;
        uint32_t sorg_addr = 0x008008 + 126U * 0x20000;
        emit16(&b, 0x33FC);
        emit16(&b, 0x0900);      /* SLR = I/O space */
        emit32(&b, slim_addr);
        emit16(&b, 0x33FC);
        emit16(&b, (uint16_t)(126 * 256));  /* SOR for $FC0000 */
        emit32(&b, sorg_addr);
    }

    /* Map ROM segment: segment 127 ($FE0000 >> 17 = 127) */
    {
        uint32_t slim_addr = 0x008000 + 127U * 0x20000;
        uint32_t sorg_addr = 0x008008 + 127U * 0x20000;
        emit16(&b, 0x33FC);
        emit16(&b, 0x0F00);      /* SLR = SIO space (ROM) */
        emit32(&b, slim_addr);
        emit16(&b, 0x33FC);
        emit16(&b, (uint16_t)(127 * 256));  /* SOR for $FE0000 */
        emit32(&b, sorg_addr);
    }

    /* Now exit setup mode: MOVE.B #0,$FCE012 */
    emit16(&b, 0x13FC);
    emit16(&b, 0x0000);
    emit32(&b, 0x00FCE012);

    /* 6. The low-memory values the loader reads (LDEQU). */
    static const struct { uint16_t addr; uint32_t value; } low_memory[] = {
        { 0x0110, 0x001F8000 },  /* prom_screen */
        { 0x0160, 0x001F8000 },  /* realscreenptr */
        { 0x0170, 0x001F0000 },  /* altscreenptr */
        { 0x0174, 0x001F8000 },  /* mainscreenptr */
        /* 2 MB: a segment origin is 12 bits of 512-byte pages. */
        { 0x0294, 0x00200000 },  /* prom_memsize */
        { 0x02A4, 0x00000000 },  /* prom_byte0 */
        { 0x02A8, 0x00200000 },  /* prom_realsize */
    };
    for (size_t i = 0; i < sizeof(low_memory) / sizeof(low_memory[0]); i++) {
        emit16(&b, 0x21FC);      /* MOVE.L #imm,(addr).W */
        emit32(&b, low_memory[i].value);
        emit16(&b, low_memory[i].addr);
    }

    /* 7. Read boot block 0 to $20000 through prof_entry; its tag goes just below. */
    emit16(&b, 0x7200);          /* MOVEQ #0,D1 */
    emit16(&b, 0x227C);          /* MOVEA.L #$1FFEC,A1 */
    emit32(&b, 0x0001FFEC);
    emit16(&b, 0x247C);          /* MOVEA.L #$20000,A2 */
    emit32(&b, 0x00020000);
    emit16(&b, 0x4EB9);          /* JSR ($FE0090).L */
    emit32(&b, 0x00FE0090);
    emit16(&b, 0x6512);          /* BCS.S no_boot */

    /* 8. Enter the boot block with a frame pointer and global pointer in RAM. */
    emit16(&b, 0x2A7C);          /* MOVEA.L #$70000,A5 */
    emit32(&b, 0x00070000);
    emit16(&b, 0x2C7C);          /* MOVEA.L #$79000,A6 */
    emit32(&b, 0x00079000);
    emit16(&b, 0x4EF9);          /* JMP ($20000).L */
    emit32(&b, 0x00020000);

    /* no_boot: no disk to boot from. Draw a diagonal line and stop. */
    emit16(&b, 0x207C);          /* MOVEA.L #$1F8000,A0 */
    emit32(&b, 0x001F8000);
    emit16(&b, 0x303C);          /* MOVE.W #363,D0 */
    emit16(&b, 0x016B);
    uint32_t diag_loop = b.pc;
    emit16(&b, 0x10FC);          /* MOVE.B #$FF,(A0)+ */
    emit16(&b, 0x00FF);
    emit16(&b, 0xD0FC);          /* ADDA.W #89,A0 */
    emit16(&b, 0x0059);
    emit16(&b, 0x51C8);          /* DBRA D0,diag_loop */
    emit16(&b, (uint16_t)((int16_t)(diag_loop - b.pc)));
    emit16(&b, 0x60FE);          /* BRA.S self */
}

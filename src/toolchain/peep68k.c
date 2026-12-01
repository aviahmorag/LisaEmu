/*
 * LisaEm Toolchain — 68000 peephole optimizer for one procedure body
 *
 * See peep68k.h. The body is decoded into instructions, register liveness
 * is computed over its branches, and a fixed set of rewrites is applied
 * until nothing changes. A rewrite never looks at where the code came
 * from: each one is valid for any 68000 code that follows the calling
 * convention the pass assumes:
 *
 *   - a called routine takes nothing in D0-D2/A0-A1 or the flags, and
 *     nothing is passed back in them at RTS or the `JMP (A0)` epilogue;
 *   - control enters the body only at its start, at branch targets inside
 *     it, and at the `entries` the caller lists.
 *
 * Only D0-D2, A0, A1 and the condition codes are tracked; every other
 * register is left exactly as it is used.
 */

#include "peep68k.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Operand kinds */
enum {
    EA_NONE, EA_D, EA_A, EA_IND, EA_POSTINC, EA_PREDEC, EA_DISP, EA_INDEX,
    EA_ABSW, EA_ABSL, EA_PCDISP, EA_PCINDEX, EA_IMM, EA_QUICK
};

/* Where an operand's register sits in the opcode word */
enum { F_NONE, F_EA0, F_MOVEDST, F_REG9, F_REG0 };

typedef struct {
    uint8_t kind, reg, fkind;
    uint8_t at, len;            /* extension bytes inside the instruction */
    uint8_t xreg, xlong;        /* index register (0-7 D, 8-15 A) and its width */
    int32_t val;                /* displacement or immediate */
} ea_t;

enum {
    K_OTHER, K_DATA, K_MOVE, K_MOVEA, K_MOVEQ, K_ADD, K_SUB, K_AND, K_OR, K_EOR,
    K_CMP, K_ADDA, K_SUBA, K_CMPA, K_LEA, K_PEA, K_CLR, K_TST, K_NEG, K_NOT,
    K_EXT, K_SWAP, K_SCC, K_BCC, K_BRA, K_BSR, K_DBCC, K_JSR, K_JMP, K_RTS,
    K_NOP, K_LINK, K_UNLK, K_MUL, K_DIV, K_SHIFT, K_BIT
};

typedef struct {
    uint32_t off, len;
    uint8_t kind, size, cc;
    uint16_t opw;
    ea_t src, dst, aux;
    uint8_t tfield;             /* PC-relative field: 0 none, 1 = 8 bits in the opcode, 2 = 16 bits at +2 */
    int64_t target;             /* what that field reaches (module offset) */
    bool opaque, label;
} insn_t;

/* Tracked resources: three parts of D0-D2, A0, A1, the flags. */
#define RB(n) (1u << (3 * (n)))
#define RW(n) (2u << (3 * (n)))
#define RH(n) (4u << (3 * (n)))
#define RD(n) (7u << (3 * (n)))
#define RA(a) (1u << (9 + (a)))
#define RCC   (1u << 11)
#define RALL  0xFFFu

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)rd16(p) << 16 | rd16(p + 2); }
static void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }

/* ------------------------------------------------------------------------
 * Decoder
 * ------------------------------------------------------------------------ */

static bool dec_ea(const uint8_t *ins, uint32_t avail, uint32_t *pos, int mode, int reg,
                   int size, int fkind, ea_t *ea) {
    memset(ea, 0, sizeof(*ea));
    ea->fkind = (uint8_t)fkind;
    ea->reg = (uint8_t)reg;
    ea->at = (uint8_t)*pos;
    int len = 0;
    switch (mode) {
        case 0: ea->kind = EA_D; break;
        case 1: ea->kind = EA_A; break;
        case 2: ea->kind = EA_IND; break;
        case 3: ea->kind = EA_POSTINC; break;
        case 4: ea->kind = EA_PREDEC; break;
        case 5: ea->kind = EA_DISP; len = 2; break;
        case 6: ea->kind = EA_INDEX; len = 2; break;
        default:
            switch (reg) {
                case 0: ea->kind = EA_ABSW; len = 2; break;
                case 1: ea->kind = EA_ABSL; len = 4; break;
                case 2: ea->kind = EA_PCDISP; len = 2; break;
                case 3: ea->kind = EA_PCINDEX; len = 2; break;
                case 4:
                    if (size == 0) return false;
                    ea->kind = EA_IMM;
                    len = size == 4 ? 4 : 2;
                    break;
                default: return false;
            }
    }
    if (*pos + (uint32_t)len > avail) return false;
    const uint8_t *x = ins + *pos;
    if (ea->kind == EA_DISP || ea->kind == EA_ABSW || ea->kind == EA_PCDISP) ea->val = (int16_t)rd16(x);
    else if (ea->kind == EA_ABSL) ea->val = (int32_t)rd32(x);
    else if (ea->kind == EA_IMM) {
        if (size == 4) ea->val = (int32_t)rd32(x);
        else if (size == 2) ea->val = (int16_t)rd16(x);
        else ea->val = (int8_t)x[1];
    } else if (ea->kind == EA_INDEX || ea->kind == EA_PCINDEX) {
        uint16_t w = rd16(x);
        if (w & 0x0700) return false;       /* 68020 forms */
        ea->xreg = (uint8_t)(w >> 12);
        ea->xlong = (w & 0x0800) != 0;
        ea->val = (int8_t)(w & 0xFF);
    }
    ea->len = (uint8_t)len;
    *pos += (uint32_t)len;
    return true;
}

static void reg_ea(ea_t *ea, int kind, int reg, int fkind) {
    memset(ea, 0, sizeof(*ea));
    ea->kind = (uint8_t)kind;
    ea->reg = (uint8_t)reg;
    ea->fkind = (uint8_t)fkind;
}

/* Decode the instruction at `p`; false if it is not a 68000 instruction
 * this pass knows the length of. */
static bool decode(const uint8_t *p, uint32_t avail, uint32_t off, insn_t *I) {
    memset(I, 0, sizeof(*I));
    I->off = off;
    I->target = -1;
    I->kind = K_OTHER;
    if (avail < 2) return false;
    uint16_t op = rd16(p);
    I->opw = op;
    uint32_t pos = 2;
    int mode = (op >> 3) & 7, reg = op & 7, r9 = (op >> 9) & 7;
    int szc = (op >> 6) & 3;
    int size = 1 << szc;        /* valid when szc != 3 */
    ea_t scratch;
    memset(&scratch, 0, sizeof(scratch));
#define EA(dst_, size_, f_) do { if (!dec_ea(p, avail, &pos, mode, reg, (size_), (f_), (dst_))) return false; } while (0)
    switch (op >> 12) {
        case 0x0:
            if (op & 0x0100) {
                if (mode == 1) { pos = 4; break; }              /* MOVEP */
                I->kind = K_BIT;
                I->cc = (uint8_t)szc;
                I->size = mode == 0 ? 4 : 1;
                reg_ea(&I->src, EA_D, r9, F_REG9);
                EA(&I->dst, 1, F_EA0);
            } else if (r9 == 4) {
                if (avail < 4) return false;
                I->kind = K_BIT;
                I->cc = (uint8_t)szc;
                I->size = mode == 0 ? 4 : 1;
                reg_ea(&I->src, EA_IMM, 0, F_NONE);
                I->src.at = 2; I->src.len = 2; I->src.val = p[3];
                pos = 4;
                EA(&I->dst, 1, F_EA0);
            } else {
                if (r9 == 7 || szc == 3) return false;
                if ((op & 0x3F) == 0x3C) { pos = 4; break; }    /* to CCR / SR */
                static const uint8_t kinds[7] = { K_OR, K_AND, K_SUB, K_ADD, 0, K_EOR, K_CMP };
                I->kind = kinds[r9];
                I->size = (uint8_t)size;
                uint32_t n = size == 4 ? 4 : 2;
                if (avail < 2 + n) return false;
                reg_ea(&I->src, EA_IMM, 0, F_NONE);
                I->src.at = 2; I->src.len = (uint8_t)n;
                I->src.val = size == 4 ? (int32_t)rd32(p + 2) : size == 2 ? (int16_t)rd16(p + 2) : (int8_t)p[3];
                pos = 2 + n;
                EA(&I->dst, size, F_EA0);
                if (I->dst.kind == EA_A || I->dst.kind >= EA_PCDISP) return false;
            }
            break;
        case 0x1: case 0x2: case 0x3: {
            I->size = (op >> 12) == 1 ? 1 : (op >> 12) == 2 ? 4 : 2;
            EA(&I->src, I->size, F_EA0);
            int dmode = (op >> 6) & 7;
            if (!dec_ea(p, avail, &pos, dmode, r9, 0, F_MOVEDST, &I->dst)) return false;
            if (I->dst.kind >= EA_PCDISP) return false;
            if (dmode == 1) {
                if (I->size == 1) return false;
                I->kind = K_MOVEA;
            } else {
                I->kind = K_MOVE;
            }
            break;
        }
        case 0x4:
            if (op == 0x4E75) { I->kind = K_RTS; break; }
            if (op == 0x4E71) { I->kind = K_NOP; break; }
            if (op == 0x4E70 || op == 0x4E73 || op == 0x4E76 || op == 0x4E77) break;
            if (op == 0x4E72) { pos = 4; break; }
            if ((op & 0xFFF0) == 0x4E40 || (op & 0xFFF0) == 0x4E60) break;
            if ((op & 0xFFF8) == 0x4E50) { I->kind = K_LINK; pos = 4; break; }
            if ((op & 0xFFF8) == 0x4E58) { I->kind = K_UNLK; break; }
            if ((op & 0xFF80) == 0x4E80) {
                I->kind = (op & 0x0040) ? K_JMP : K_JSR;
                EA(&I->src, 0, F_EA0);
                if (I->src.kind < EA_IND || I->src.kind == EA_POSTINC || I->src.kind == EA_PREDEC) return false;
                break;
            }
            if ((op & 0xFF00) == 0x4E00) return false;
            if ((op & 0xF1C0) == 0x41C0) {
                I->kind = K_LEA;
                EA(&I->src, 0, F_EA0);
                if (I->src.kind < EA_IND || I->src.kind == EA_POSTINC || I->src.kind == EA_PREDEC) return false;
                reg_ea(&I->dst, EA_A, r9, F_REG9);
                break;
            }
            if ((op & 0xF1C0) == 0x4180) { EA(&scratch, 2, F_EA0); break; }     /* CHK */
            if (op & 0x0100) return false;
            switch ((op >> 8) & 0xF) {
                case 0x0:                                       /* NEGX, MOVE from SR */
                    EA(&scratch, szc == 3 ? 2 : size, F_EA0);
                    break;
                case 0x2:
                    if (szc == 3) return false;
                    I->kind = K_CLR; I->size = (uint8_t)size;
                    EA(&I->dst, size, F_EA0);
                    break;
                case 0x4:
                    if (szc == 3) { EA(&scratch, 2, F_EA0); break; }            /* MOVE to CCR */
                    I->kind = K_NEG; I->size = (uint8_t)size;
                    EA(&I->dst, size, F_EA0);
                    break;
                case 0x6:
                    if (szc == 3) { EA(&scratch, 2, F_EA0); break; }            /* MOVE to SR */
                    I->kind = K_NOT; I->size = (uint8_t)size;
                    EA(&I->dst, size, F_EA0);
                    break;
                case 0x8:
                    if (szc == 0) { EA(&scratch, 1, F_EA0); break; }            /* NBCD */
                    if (szc == 1) {
                        if (mode == 0) { I->kind = K_SWAP; reg_ea(&I->dst, EA_D, reg, F_REG0); I->size = 4; break; }
                        I->kind = K_PEA;
                        EA(&I->src, 0, F_EA0);
                        if (I->src.kind < EA_IND || I->src.kind == EA_POSTINC || I->src.kind == EA_PREDEC) return false;
                        break;
                    }
                    if (mode == 0) {
                        I->kind = K_EXT; I->size = szc == 2 ? 2 : 4;
                        reg_ea(&I->dst, EA_D, reg, F_REG0);
                        break;
                    }
                    pos = 4;                                    /* MOVEM registers to memory */
                    EA(&scratch, 0, F_EA0);
                    break;
                case 0xA:
                    if (op == 0x4AFC) break;                    /* ILLEGAL */
                    if (szc == 3) { EA(&scratch, 1, F_EA0); break; }            /* TAS */
                    I->kind = K_TST; I->size = (uint8_t)size;
                    EA(&I->src, size, F_EA0);
                    break;
                case 0xC:
                    if (!(op & 0x0080)) return false;
                    pos = 4;                                    /* MOVEM memory to registers */
                    EA(&scratch, 0, F_EA0);
                    break;
                default:
                    return false;
            }
            break;
        case 0x5:
            if (szc == 3) {
                I->cc = (uint8_t)((op >> 8) & 0xF);
                if (mode == 1) {
                    if (avail < 4) return false;
                    I->kind = K_DBCC;
                    reg_ea(&I->dst, EA_D, reg, F_REG0);
                    I->tfield = 2;
                    I->target = (int64_t)off + 2 + (int16_t)rd16(p + 2);
                    pos = 4;
                } else {
                    I->kind = K_SCC; I->size = 1;
                    EA(&I->dst, 1, F_EA0);
                }
            } else {
                I->kind = (op & 0x0100) ? K_SUB : K_ADD;
                I->size = (uint8_t)size;
                reg_ea(&I->src, EA_QUICK, 0, F_NONE);
                I->src.val = r9 ? r9 : 8;
                EA(&I->dst, size, F_EA0);
                if (I->dst.kind >= EA_PCDISP || (I->dst.kind == EA_A && size == 1)) return false;
            }
            break;
        case 0x6:
            I->cc = (uint8_t)((op >> 8) & 0xF);
            I->kind = I->cc == 0 ? K_BRA : I->cc == 1 ? K_BSR : K_BCC;
            if ((op & 0xFF) == 0xFF) return false;
            if ((op & 0xFF) == 0) {
                if (avail < 4) return false;
                I->tfield = 2;
                I->target = (int64_t)off + 2 + (int16_t)rd16(p + 2);
                pos = 4;
            } else {
                I->tfield = 1;
                I->target = (int64_t)off + 2 + (int8_t)(op & 0xFF);
            }
            break;
        case 0x7:
            if (op & 0x0100) return false;
            I->kind = K_MOVEQ; I->size = 4;
            reg_ea(&I->dst, EA_D, r9, F_REG9);
            reg_ea(&I->src, EA_QUICK, 0, F_NONE);
            I->src.val = (int8_t)(op & 0xFF);
            break;
        case 0x8: case 0x9: case 0xB: case 0xC: case 0xD: {
            int hi = op >> 12, opm = (op >> 6) & 7;
            if (opm == 3 || opm == 7) {
                if (hi == 0x8 || hi == 0xC) {
                    I->kind = hi == 0x8 ? K_DIV : K_MUL;
                    I->cc = opm == 7;
                    I->size = 2;
                    EA(&I->src, 2, F_EA0);
                    if (I->src.kind == EA_A) return false;
                    reg_ea(&I->dst, EA_D, r9, F_REG9);
                } else {
                    I->kind = hi == 0x9 ? K_SUBA : hi == 0xD ? K_ADDA : K_CMPA;
                    I->size = opm == 3 ? 2 : 4;
                    EA(&I->src, I->size, F_EA0);
                    reg_ea(&I->dst, EA_A, r9, F_REG9);
                }
                break;
            }
            I->size = (uint8_t)size;
            if (opm < 3) {
                I->kind = hi == 0x8 ? K_OR : hi == 0x9 ? K_SUB : hi == 0xB ? K_CMP : hi == 0xC ? K_AND : K_ADD;
                EA(&I->src, size, F_EA0);
                if (I->src.kind == EA_A && (size == 1 || hi == 0x8 || hi == 0xC)) return false;
                reg_ea(&I->dst, EA_D, r9, F_REG9);
                break;
            }
            if (hi == 0xB) {
                if (mode == 1) break;                           /* CMPM */
                I->kind = K_EOR;
            } else {
                if (mode == 0 || mode == 1) break;              /* SBCD, SUBX, ABCD, EXG, ADDX */
                I->kind = hi == 0x8 ? K_OR : hi == 0x9 ? K_SUB : hi == 0xC ? K_AND : K_ADD;
            }
            reg_ea(&I->src, EA_D, r9, F_REG9);
            EA(&I->dst, size, F_EA0);
            if (I->dst.kind >= EA_PCDISP) return false;
            break;
        }
        case 0xE:
            if (szc == 3) { EA(&scratch, 2, F_EA0); break; }    /* memory shift */
            I->kind = K_SHIFT; I->size = (uint8_t)size;
            reg_ea(&I->dst, EA_D, reg, F_REG0);
            if (op & 0x0020) reg_ea(&I->aux, EA_D, r9, F_REG9);
            break;
        default:
            return false;
    }
#undef EA
    if (pos > avail) return false;
    I->len = pos;
    /* PC-relative operands: only the 16-bit displacement of a control
     * instruction is followed; anything else is not code this pass moves. */
    if (I->src.kind == EA_PCINDEX || I->dst.kind == EA_PCINDEX) return false;
    if (I->src.kind == EA_PCDISP) {
        if (I->kind != K_JSR && I->kind != K_JMP && I->kind != K_LEA && I->kind != K_PEA) return false;
        I->tfield = 2;
        I->target = (int64_t)off + 2 + I->src.val;
    }
    if (I->kind == K_OTHER && (scratch.kind == EA_PCDISP || scratch.kind == EA_PCINDEX)) return false;
    return true;
}

int p68_insn_length(const uint8_t *code, uint32_t avail) {
    insn_t I;
    return decode(code, avail, 0, &I) ? (int)I.len : 0;
}

/* ------------------------------------------------------------------------
 * What an instruction reads and writes
 * ------------------------------------------------------------------------ */

static uint32_t dparts(int n, int size) {
    if (n > 2) return 0;
    return size == 1 ? RB(n) : size == 2 ? (RB(n) | RW(n)) : RD(n);
}

static uint32_t areg(int a) { return a < 2 ? RA(a) : 0; }

/* Registers needed to form a memory operand's address. */
static uint32_t ea_addr(const ea_t *ea) {
    uint32_t m = 0;
    if (ea->kind >= EA_IND && ea->kind <= EA_INDEX) m |= areg(ea->reg);
    if (ea->kind == EA_INDEX)
        m |= ea->xreg >= 8 ? areg(ea->xreg - 8) : (dparts(ea->xreg, ea->xlong ? 4 : 2));
    return m;
}

static uint32_t ea_read(const ea_t *ea, int size) {
    if (ea->kind == EA_D) return dparts(ea->reg, size);
    if (ea->kind == EA_A) return areg(ea->reg);
    return ea_addr(ea);
}

static uint32_t ea_wdef(const ea_t *ea, int size) {
    if (ea->kind == EA_D) return dparts(ea->reg, size);
    if (ea->kind == EA_A) return areg(ea->reg);
    return 0;
}

/* (An)+ and -(An) also change An. */
static uint32_t ea_side(const ea_t *ea) {
    return (ea->kind == EA_POSTINC || ea->kind == EA_PREDEC) ? areg(ea->reg) : 0;
}

static bool is_d(const ea_t *ea, int n) { return ea->kind == EA_D && ea->reg == n; }

/* The generated epilogue's `JMP (A0)`: a return, not a jump inside the body. */
static bool is_return(const insn_t *I) {
    return I->kind == K_RTS || (I->kind == K_JMP && I->src.kind == EA_IND && I->src.reg == 0);
}

static void effects(const insn_t *I, uint32_t *use, uint32_t *def) {
    uint32_t u = 0, d = 0;
    int sz = I->size;
    switch (I->kind) {
        case K_MOVE:
            u = ea_read(&I->src, sz) | ea_addr(&I->dst);
            d = ea_wdef(&I->dst, sz) | ea_side(&I->src) | ea_side(&I->dst) | RCC;
            break;
        case K_MOVEA:
            u = ea_read(&I->src, sz);
            d = areg(I->dst.reg) | ea_side(&I->src);
            break;
        case K_MOVEQ:
            d = dparts(I->dst.reg, 4) | RCC;
            break;
        case K_ADD: case K_SUB: case K_AND: case K_OR: case K_EOR:
            if (I->dst.kind == EA_A) { u = d = areg(I->dst.reg); break; }
            u = ea_read(&I->src, sz) | ea_read(&I->dst, sz);
            d = ea_wdef(&I->dst, sz) | ea_side(&I->src) | ea_side(&I->dst) | RCC;
            break;
        case K_CMP:
            u = ea_read(&I->src, sz) | ea_read(&I->dst, sz);
            d = ea_side(&I->src) | ea_side(&I->dst) | RCC;
            break;
        case K_ADDA: case K_SUBA:
            u = ea_read(&I->src, sz) | areg(I->dst.reg);
            d = areg(I->dst.reg) | ea_side(&I->src);
            break;
        case K_CMPA:
            u = ea_read(&I->src, sz) | areg(I->dst.reg);
            d = ea_side(&I->src) | RCC;
            break;
        case K_LEA:
            u = ea_addr(&I->src);
            d = areg(I->dst.reg);
            break;
        case K_PEA: case K_JSR:
            u = ea_addr(&I->src);
            break;
        case K_CLR:
            u = ea_addr(&I->dst);
            d = ea_wdef(&I->dst, sz) | ea_side(&I->dst) | RCC;
            break;
        case K_TST:
            u = ea_read(&I->src, sz);
            d = ea_side(&I->src) | RCC;
            break;
        case K_NEG: case K_NOT:
            u = ea_read(&I->dst, sz);
            d = ea_wdef(&I->dst, sz) | ea_side(&I->dst) | RCC;
            break;
        case K_EXT:
            if (I->dst.reg <= 2) {
                int n = I->dst.reg;
                u = sz == 2 ? RB(n) : (RB(n) | RW(n));
                d = sz == 2 ? RW(n) : RH(n);
            }
            d |= RCC;
            break;
        case K_SWAP:
            u = dparts(I->dst.reg, 4);
            d = u | RCC;
            break;
        case K_SCC:
            u = (I->cc >= 2 ? RCC : 0) | ea_addr(&I->dst);
            d = ea_wdef(&I->dst, 1) | ea_side(&I->dst);
            break;
        case K_BCC:
            u = RCC;
            break;
        case K_BRA: case K_NOP: case K_LINK: case K_UNLK: case K_RTS:
            break;
        case K_JMP:
            u = is_return(I) ? RA(0) : RALL;
            break;
        case K_MUL:
            u = ea_read(&I->src, 2) | dparts(I->dst.reg, 2);
            d = dparts(I->dst.reg, 4) | ea_side(&I->src) | RCC;
            break;
        case K_DIV:
            u = ea_read(&I->src, 2) | dparts(I->dst.reg, 4);
            d = dparts(I->dst.reg, 4) | ea_side(&I->src) | RCC;
            break;
        case K_SHIFT:
            u = dparts(I->dst.reg, sz) | (I->aux.kind == EA_D ? dparts(I->aux.reg, 1) : 0);
            d = dparts(I->dst.reg, sz) | RCC;
            break;
        case K_BIT:
            u = ea_read(&I->dst, sz) | (I->src.kind == EA_D ? dparts(I->src.reg, 1) : 0);
            d = RCC | ea_side(&I->dst) | (I->cc != 0 ? ea_wdef(&I->dst, sz) : 0);
            break;
        default:
            u = RALL;
            break;
    }
    *use = u;
    *def = d;
}

/* ------------------------------------------------------------------------
 * One pass over the body
 * ------------------------------------------------------------------------ */

typedef struct { uint32_t newoff; int idx; uint8_t tfield; } fix_t;

typedef struct {
    p68_job_t *job;
    const uint8_t *code;        /* module code (this pass's input) */
    uint32_t start, end;
    insn_t *I;
    int n;
    int *idx_of;                /* body offset -> instruction index, or -1 */
    uint32_t *live;             /* live resources after each instruction */
    uint8_t *out;
    uint32_t outn;
    uint32_t *pmap;             /* old body offset -> new module offset */
    fix_t *fix;
    int nfix;
    bool changed;
    bool late;                  /* the first rules found nothing more: now the ones that would hide their patterns */
    uint32_t disable;
} pass_t;

static bool fail(p68_job_t *job, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(job->error, sizeof(job->error), fmt, ap);
    va_end(ap);
    return false;
}

static const uint8_t *bytes_of(const pass_t *P, int i) { return P->code + P->I[i].off; }

static void map_start(pass_t *P, int i) {
    uint32_t k = P->I[i].off - P->start;
    if (P->pmap[k] == P68_GONE) P->pmap[k] = P->start + P->outn;
}

/* Emit instruction `i` with the bytes `b` (its own, or the same layout
 * with registers changed): every byte keeps a place in the map. */
static void put_same(pass_t *P, int i, const uint8_t *b) {
    const insn_t *I = &P->I[i];
    for (uint32_t k = 0; k < I->len; k++) P->pmap[I->off - P->start + k] = P->start + P->outn + k;
    if (I->tfield) {
        P->fix[P->nfix].newoff = P->start + P->outn;
        P->fix[P->nfix].idx = i;
        P->fix[P->nfix].tfield = I->tfield;
        P->nfix++;
    }
    memcpy(P->out + P->outn, b, I->len);
    P->outn += I->len;
}

static void put_copy(pass_t *P, int i) { put_same(P, i, bytes_of(P, i)); }

static void put_new(pass_t *P, const uint8_t *b, uint32_t n) {
    memcpy(P->out + P->outn, b, n);
    P->outn += n;
    P->changed = true;
}

static void put_word(pass_t *P, uint16_t w) {
    uint8_t b[2];
    wr16(b, w);
    put_new(P, b, 2);
}

/* A plain instruction: no control transfer, fully described by its operands. */
static bool is_simple(const insn_t *I) {
    switch (I->kind) {
        case K_OTHER: case K_DATA: case K_BCC: case K_BRA: case K_BSR: case K_DBCC:
        case K_JSR: case K_JMP: case K_RTS: case K_LINK: case K_UNLK:
            return false;
        default:
            return true;
    }
}

static bool ea_on_sp(const ea_t *ea) {
    if (ea->kind == EA_A && ea->reg == 7) return true;
    if (ea->kind >= EA_IND && ea->kind <= EA_INDEX && ea->reg == 7) return true;
    return ea->kind == EA_INDEX && ea->xreg == 15;
}

static bool touches_sp(const insn_t *I) {
    if (!is_simple(I) || I->kind == K_PEA) return true;
    return ea_on_sp(&I->src) || ea_on_sp(&I->dst);
}

static bool ea_uses_d(const ea_t *ea, int n) {
    return (ea->kind == EA_D && ea->reg == n) || (ea->kind == EA_INDEX && ea->xreg == n);
}

static bool ea_uses_a(const ea_t *ea, int a) {
    if (ea->kind == EA_A && ea->reg == a) return true;
    if (ea->kind >= EA_IND && ea->kind <= EA_INDEX && ea->reg == a) return true;
    return ea->kind == EA_INDEX && ea->xreg == 8 + a;
}

static bool ea_same(const pass_t *P, int i, const ea_t *a, int j, const ea_t *b) {
    if (a->kind != b->kind || a->reg != b->reg || a->len != b->len) return false;
    return memcmp(bytes_of(P, i) + a->at, bytes_of(P, j) + b->at, a->len) == 0;
}

/* The 6-bit mode/register field of an operand taken from the opcode word. */
static int ea_bits(const insn_t *I, const ea_t *ea) {
    if (ea->fkind == F_EA0) return I->opw & 0x3F;
    if (ea->fkind == F_MOVEDST) return ((I->opw >> 6) & 7) << 3 | ((I->opw >> 9) & 7);
    return -1;
}

static int szc_of(int size) { return size == 1 ? 0 : size == 2 ? 1 : 2; }

static uint16_t move_op(int size, int src6, int dst6) {
    uint16_t base = size == 1 ? 0x1000 : size == 2 ? 0x3000 : 0x2000;
    return (uint16_t)(base | (dst6 & 7) << 9 | ((dst6 >> 3) & 7) << 6 | src6);
}

/* Change every use of data register `from` in instruction `i` to `to`. */
static bool rename_d(const pass_t *P, int i, int from, int to, uint8_t *b) {
    const insn_t *I = &P->I[i];
    if (!is_simple(I)) return false;
    memcpy(b, bytes_of(P, i), I->len);
    uint16_t opw = I->opw;
    const ea_t *ops[3] = { &I->src, &I->dst, &I->aux };
    for (int k = 0; k < 3; k++) {
        const ea_t *ea = ops[k];
        if (ea->kind == EA_D && ea->reg == from) {
            if (ea->fkind == F_EA0 || ea->fkind == F_REG0) opw = (uint16_t)((opw & ~7) | to);
            else if (ea->fkind == F_MOVEDST || ea->fkind == F_REG9) opw = (uint16_t)((opw & ~0x0E00) | to << 9);
            else return false;
        }
        if (ea->kind == EA_INDEX && ea->xreg == from)
            b[ea->at] = (uint8_t)((b[ea->at] & 0x0F) | to << 4);
    }
    wr16(b, opw);
    return true;
}

/* Instruction `i` with one operand (`dst` or the source) replaced by
 * mode/reg and `extlen` extension bytes. Returns the new length, 0 if the
 * operand cannot be replaced. */
static uint32_t rebuild_ea(const pass_t *P, int i, bool dst, int mode, int reg,
                           const uint8_t *ext, uint32_t extlen, uint8_t *b) {
    const insn_t *I = &P->I[i];
    const ea_t *ea = dst ? &I->dst : &I->src;
    const uint8_t *in = bytes_of(P, i);
    uint16_t opw = I->opw;
    if (ea->fkind == F_EA0) opw = (uint16_t)((opw & ~0x3F) | mode << 3 | reg);
    else if (ea->fkind == F_MOVEDST) opw = (uint16_t)((opw & ~0x0FC0) | reg << 9 | mode << 6);
    else return 0;
    wr16(b, opw);
    /* Extension order is source, then destination; `at` is where this
     * operand's bytes are, or would be. */
    uint32_t head = ea->at - 2, tail = I->len - ea->at - ea->len;
    memcpy(b + 2, in + 2, head);
    memcpy(b + 2 + head, ext, extlen);
    memcpy(b + 2 + head + extlen, in + ea->at + ea->len, tail);
    return 2 + head + extlen + tail;
}

#define ON(rule) (!(P->disable & (rule)))
#define MAX_RUN 24

/* Where the saved left operand of a binary operator comes back: the code
 * in between computes the right one into D0 from nothing but memory, so
 * it can compute it into D1 instead and leave D0 alone. `first` is the
 * save, `second` what restores it. Returns the index of `MOVE D0,D1`. */
static int find_operand_run(const pass_t *P, int i, bool on_stack, int s_save) {
    uint32_t defd = 0;
    for (int j = i + 1; j < P->n && j <= i + MAX_RUN; j++) {
        const insn_t *J = &P->I[j];
        if (J->label) return -1;
        if (J->kind == K_MOVE && is_d(&J->src, 0) && is_d(&J->dst, 1) && J->size >= 2 && j + 1 < P->n &&
            !P->I[j + 1].label) {
            const insn_t *R = &P->I[j + 1];
            bool restores = on_stack
                ? (R->kind == K_MOVE && R->size == 4 && R->src.kind == EA_POSTINC && R->src.reg == 7 && is_d(&R->dst, 0))
                : (R->kind == K_MOVE && R->size == s_save && is_d(&R->src, 2) && is_d(&R->dst, 0));
            if (restores) {
                if (!on_stack && J->size != s_save) return -1;
                if ((dparts(0, J->size) & ~defd) != 0) return -1;
                uint32_t L = P->live[j + 1];
                if (L & RCC) return -1;
                if (!on_stack && (L & dparts(2, s_save))) return -1;
                if (J->size == 2 && (defd & RH(0)) && (L & (RH(1) | (on_stack ? 0 : RH(0))))) return -1;
                return j;
            }
        }
        if (!is_simple(J)) return -1;
        uint32_t u, d;
        effects(J, &u, &d);
        if ((u | d) & RD(1)) return -1;
        if (on_stack ? touches_sp(J) : ((u | d) & RD(2)) != 0) return -1;
        if ((u & RD(0)) & ~defd) return -1;
        defd |= d & RD(0);
    }
    return -1;
}

/* Try every rule at instruction `i`. Returns how many instructions were
 * consumed (their replacement is already emitted), 0 for none. */
static int try_rules(pass_t *P, int i) {
    const insn_t *I = &P->I[i];
    const insn_t *N1 = i + 1 < P->n ? &P->I[i + 1] : NULL;
    const insn_t *N2 = i + 2 < P->n ? &P->I[i + 2] : NULL;
    bool n1 = N1 && !N1->label, n2 = n1 && N2 && !N2->label;
    uint32_t L = P->live[i];
    uint8_t b[40];

    if (I->kind == K_DATA || I->kind == K_OTHER) return 0;

    if (ON(P68_RULE_RELAX)) {
        if (I->kind == K_NOP) { map_start(P, i); P->changed = true; return 1; }
        if ((I->kind == K_BCC || I->kind == K_BRA) && I->tfield == 2 && !I->opaque) {
            int64_t d = I->target - ((int64_t)I->off + 2);
            if (d == 2) { map_start(P, i); P->changed = true; return 1; }
            if ((d > 2 && d <= 129) || (d < 0 && d >= -128)) {
                map_start(P, i);
                P->fix[P->nfix].newoff = P->start + P->outn;
                P->fix[P->nfix].idx = i;
                P->fix[P->nfix].tfield = 1;
                P->nfix++;
                put_word(P, (uint16_t)(I->opw & 0xFF00));
                return 1;
            }
        }
        if ((I->kind == K_BCC || I->kind == K_BRA) && I->tfield == 1 && I->target == (int64_t)I->off + 2) {
            map_start(P, i); P->changed = true; return 1;
        }
    }
    if (I->opaque) return 0;

    /* TST of a register whose flags the previous instruction already set. */
    if (ON(P68_RULE_TST) && n1 && N1->kind == K_TST && N1->src.kind == EA_D && !N1->opaque) {
        int n = N1->src.reg, s = N1->size;
        bool ok = false;
        switch (I->kind) {
            case K_MOVE:
                ok = I->size == s && (is_d(&I->dst, n) ||
                                      (is_d(&I->src, n) && I->dst.kind != EA_A && !is_d(&I->dst, n)));
                break;
            case K_MOVEQ: ok = is_d(&I->dst, n); break;
            case K_AND: case K_OR: case K_EOR: case K_NOT: case K_CLR:
                ok = is_d(&I->dst, n) && I->size == s;
                break;
            case K_EXT:
                ok = is_d(&I->dst, n) && (I->size == s || (I->size == 4 && s == 2));
                break;
            case K_ADD: case K_SUB: case K_NEG:
                /* V and C differ from TST's, Z and N do not. */
                ok = is_d(&I->dst, n) && I->size == s && n2 && N2->kind == K_BCC &&
                     (N2->cc == 6 || N2->cc == 7 || N2->cc == 0xA || N2->cc == 0xB) &&
                     !(P->live[i + 2] & RCC) && I->dst.kind != EA_A;
                break;
            default: break;
        }
        if (ok) { put_copy(P, i); map_start(P, i + 1); P->changed = true; return 2; }
    }

    /* MOVEQ #0,Dn; MOVE.B x,Dn; TST.W Dn; BEQ/BNE: the byte move set Z. */
    if (ON(P68_RULE_TST) && I->kind == K_MOVEQ && I->src.val == 0 && n2 && i + 3 < P->n &&
        !P->I[i + 3].label && N1->kind == K_MOVE && N1->size == 1 && is_d(&N1->dst, I->dst.reg) &&
        !ea_uses_d(&N1->src, I->dst.reg) && N2->kind == K_TST && is_d(&N2->src, I->dst.reg) &&
        P->I[i + 3].kind == K_BCC && (P->I[i + 3].cc == 6 || P->I[i + 3].cc == 7) && !(P->live[i + 3] & RCC)) {
        put_copy(P, i);
        put_copy(P, i + 1);
        map_start(P, i + 2);
        P->changed = true;
        return 3;
    }
    /* A value loaded only for its flags: test it where it is. */
    if (ON(P68_RULE_TST) && I->kind == K_MOVE && I->dst.kind == EA_D && I->dst.reg <= 2 && I->tfield == 0 &&
        (I->src.kind == EA_D || (I->src.kind >= EA_IND && I->src.kind <= EA_ABSL)) &&
        !(L & dparts(I->dst.reg, I->size)) && (L & RCC)) {
        map_start(P, i);
        put_word(P, (uint16_t)(0x4A00 | szc_of(I->size) << 6 | (I->opw & 0x3F)));
        put_new(P, bytes_of(P, i) + I->src.at, I->src.len);
        return 1;
    }

    if (ON(P68_RULE_EXT)) {
        if (I->kind == K_EXT && I->dst.reg <= 2) {
            int n = I->dst.reg;
            if (!(L & ((I->size == 4 ? RH(n) : RW(n)) | RCC))) { map_start(P, i); P->changed = true; return 1; }
        }
        if (I->kind == K_MOVEQ && n1 && N1->kind == K_EXT && is_d(&N1->dst, I->dst.reg)) {
            put_copy(P, i); map_start(P, i + 1); P->changed = true; return 2;
        }
        if (I->kind == K_EXT && I->size == 4 && n1 && N1->kind == K_EXT && N1->size == 4 && N1->dst.reg == I->dst.reg) {
            put_copy(P, i); map_start(P, i + 1); P->changed = true; return 2;
        }
    }

    /* A register load nobody reads. */
    if (ON(P68_RULE_DEAD) && I->tfield == 0) {
        bool dead = false;
        bool pure_src = I->src.kind != EA_POSTINC && I->src.kind != EA_PREDEC;
        switch (I->kind) {
            case K_MOVE: case K_ADD: case K_SUB: case K_AND: case K_OR: case K_EOR: case K_MUL:
                dead = I->dst.kind == EA_D && I->dst.reg <= 2 && pure_src &&
                       !(L & (dparts(I->dst.reg, I->kind == K_MUL ? 4 : I->size) | RCC));
                break;
            case K_MOVEQ:
                dead = I->dst.reg <= 2 && !(L & (RD(I->dst.reg) | RCC));
                break;
            case K_CLR: case K_NEG: case K_NOT:
                dead = I->dst.kind == EA_D && I->dst.reg <= 2 && !(L & (dparts(I->dst.reg, I->size) | RCC));
                break;
            case K_MOVEA: case K_LEA:
                dead = I->dst.reg < 2 && pure_src && !(L & RA(I->dst.reg));
                break;
            case K_SCC:
                dead = I->dst.kind == EA_D && I->dst.reg <= 2 && !(L & RB(I->dst.reg));
                break;
            default: break;
        }
        if (dead) { map_start(P, i); P->changed = true; return 1; }
        if (I->kind == K_MOVEA && I->size == 4 && I->src.kind == EA_A && I->src.reg == I->dst.reg) {
            map_start(P, i); P->changed = true; return 1;
        }
    }

    /* MOVE.s x,Dn; [EXT Dn;] OP.s y,Dn; MOVE.s Dn,x  ->  OP straight on x. */
    if (ON(P68_RULE_RMW) && I->kind == K_MOVE && I->dst.kind == EA_D && I->dst.reg <= 2 && n2 &&
        (I->src.kind == EA_IND || I->src.kind == EA_DISP || I->src.kind == EA_INDEX ||
         I->src.kind == EA_ABSW || I->src.kind == EA_ABSL) && !ea_uses_d(&I->src, I->dst.reg)) {
        int n = I->dst.reg, sl = I->size;
        int e = (N1->kind == K_EXT && is_d(&N1->dst, n) && N1->size == 2 * sl) ? 1 : 0;
        const insn_t *O = &P->I[i + 1 + e];
        const insn_t *S = i + 2 + e < P->n ? &P->I[i + 2 + e] : NULL;
        if (S && !S->label && !O->label &&
            (O->kind == K_ADD || O->kind == K_SUB || O->kind == K_AND || O->kind == K_OR) &&
            O->dst.kind == EA_D && O->dst.reg == n && !O->opaque && O->tfield == 0 &&
            S->kind == K_MOVE && is_d(&S->src, n) && !S->opaque &&
            ea_same(P, i, &I->src, i + 2 + e, &S->dst) &&
            !(P->live[i + 2 + e] & (RD(n) | RCC))) {
            int so = O->size, ss = S->size;
            int x6 = I->opw & 0x3F;
            const uint8_t *xext = bytes_of(P, i) + I->src.at;
            uint16_t opq = O->kind == K_ADD ? 0xD000 : O->kind == K_SUB ? 0x9000 : O->kind == K_AND ? 0xC000 : 0x8000;
            if ((O->src.kind == EA_IMM || O->src.kind == EA_QUICK) && sl >= ss && so >= ss) {
                int32_t v = O->src.val;
                bool addsub = O->kind == K_ADD || O->kind == K_SUB;
                map_start(P, i);
                if (addsub && v != 0 && v >= -8 && v <= 8) {
                    bool sub = (O->kind == K_SUB) != (v < 0);
                    int q = v < 0 ? -v : v;
                    put_word(P, (uint16_t)(0x5000 | (q & 7) << 9 | (sub ? 0x0100 : 0) | szc_of(ss) << 6 | x6));
                } else {
                    uint16_t base = O->kind == K_OR ? 0x0000 : O->kind == K_AND ? 0x0200 :
                                    O->kind == K_SUB ? 0x0400 : 0x0600;
                    put_word(P, (uint16_t)(base | szc_of(ss) << 6 | x6));
                    if (ss == 4) { put_word(P, (uint16_t)((uint32_t)v >> 16)); put_word(P, (uint16_t)v); }
                    else put_word(P, (uint16_t)(ss == 1 ? (v & 0xFF) : (v & 0xFFFF)));
                }
                put_new(P, xext, I->src.len);
                return 3 + e;
            }
            if (!e && sl == so && so == ss && O->src.kind == EA_D && O->src.reg != n && O->src.fkind == F_EA0) {
                map_start(P, i);
                put_word(P, (uint16_t)(opq | O->src.reg << 9 | (4 + szc_of(ss)) << 6 | x6));
                put_new(P, xext, I->src.len);
                return 3;
            }
            if (!e && sl == so && so == ss && O->src.fkind == F_EA0 && O->src.kind != EA_D &&
                O->src.kind != EA_IMM && O->src.kind != EA_POSTINC && O->src.kind != EA_PREDEC &&
                !ea_uses_d(&O->src, n) && (O->src.kind != EA_A || ss != 1)) {
                map_start(P, i);
                put_word(P, move_op(ss, O->opw & 0x3F, n));
                put_new(P, bytes_of(P, i + 1) + O->src.at, O->src.len);
                put_word(P, (uint16_t)(opq | n << 9 | (4 + szc_of(ss)) << 6 | x6));
                put_new(P, xext, I->src.len);
                return 3;
            }
        }
    }

    /* MOVE.s x,Dn; CMPI.s #c,Dn  ->  CMPI.s #c,x */
    if (ON(P68_RULE_CMPMEM) && I->kind == K_MOVE && I->dst.kind == EA_D && I->dst.reg <= 2 && n1 &&
        (I->src.kind == EA_IND || I->src.kind == EA_DISP || I->src.kind == EA_INDEX ||
         I->src.kind == EA_ABSW || I->src.kind == EA_ABSL) &&
        N1->kind == K_CMP && N1->src.kind == EA_IMM && is_d(&N1->dst, I->dst.reg) && N1->size == I->size &&
        !N1->opaque && !(P->live[i + 1] & dparts(I->dst.reg, I->size))) {
        map_start(P, i);
        put_word(P, (uint16_t)(0x0C00 | szc_of(I->size) << 6 | (I->opw & 0x3F)));
        put_new(P, bytes_of(P, i + 1) + N1->src.at, N1->src.len);
        put_new(P, bytes_of(P, i) + I->src.at, I->src.len);
        return 2;
    }

    /* MOVEQ #0,Dn; (address code); MOVE.s Dn,mem  ->  (address code); CLR.s mem */
    if (ON(P68_RULE_FORWARD) && I->kind == K_MOVEQ && I->src.val == 0 && I->dst.reg <= 2) {
        int n = I->dst.reg;
        for (int j = i + 1; j < P->n && j <= i + 6; j++) {
            const insn_t *J = &P->I[j];
            if (J->label || J->opaque) break;
            if (J->kind == K_MOVE && is_d(&J->src, n) && J->src.fkind == F_EA0 && J->dst.kind >= EA_IND &&
                J->dst.kind <= EA_ABSL && !ea_uses_d(&J->dst, n) && !(P->live[j] & RD(n))) {
                map_start(P, i);
                for (int k = i + 1; k < j; k++) put_copy(P, k);
                map_start(P, j);
                /* CLR's operand field is the MOVE's destination field. */
                put_word(P, (uint16_t)(0x4200 | szc_of(J->size) << 6 | ea_bits(J, &J->dst)));
                put_new(P, bytes_of(P, j) + J->dst.at, J->dst.len);
                return j + 1 - i;
            }
            if (J->kind != K_MOVEA && J->kind != K_LEA && J->kind != K_ADDA) break;
            uint32_t u, d;
            effects(J, &u, &d);
            if ((u | d) & RD(n)) break;
        }
    }

    /* MOVE.s x,Dn; MOVE.s Dn,y  ->  MOVE.s x,y */
    if (ON(P68_RULE_FORWARD) && I->kind == K_MOVE && I->dst.kind == EA_D && I->dst.reg <= 2 && n1 &&
        I->tfield == 0 && !N1->opaque && N1->tfield == 0 && N1->size == I->size &&
        is_d(&N1->src, I->dst.reg) && N1->src.fkind == F_EA0) {
        int n = I->dst.reg, s = I->size;
        /* Into another data register or onto the stack only late: those
         * moves are the saves the operand and push/pop rules look for. */
        bool is_save = N1->dst.kind == EA_D || (N1->dst.kind == EA_PREDEC && N1->dst.reg == 7);
        if (N1->kind == K_MOVE && !ea_uses_d(&N1->dst, n) && !(P->live[i + 1] & dparts(n, s)) &&
            (!is_save || P->late)) {
            map_start(P, i);
            put_word(P, (uint16_t)((N1->opw & 0xFFC0) | (I->opw & 0x3F)));
            put_new(P, bytes_of(P, i) + I->src.at, I->src.len);
            put_new(P, bytes_of(P, i + 1) + N1->dst.at, N1->dst.len);
            return 2;
        }
        if (N1->kind == K_MOVEA && !(P->live[i + 1] & (dparts(n, s) | RCC))) {
            map_start(P, i);
            put_word(P, (uint16_t)((N1->opw & 0xFFC0) | (I->opw & 0x3F)));
            put_new(P, bytes_of(P, i) + I->src.at, I->src.len);
            return 2;
        }
    }

    /* MOVEA.L x,An; MOVE.L An,y  ->  MOVE.L x,y */
    if (ON(P68_RULE_FORWARD) && I->kind == K_MOVEA && I->size == 4 && I->dst.reg < 2 && n1 && I->tfield == 0 &&
        !N1->opaque && N1->tfield == 0 && N1->size == 4 && N1->src.kind == EA_A && N1->src.reg == I->dst.reg &&
        N1->src.fkind == F_EA0 && (N1->kind == K_MOVE || N1->kind == K_MOVEA) &&
        !ea_uses_a(&N1->dst, I->dst.reg) && !(P->live[i + 1] & RA(I->dst.reg)) &&
        !(N1->kind == K_MOVEA && N1->dst.reg == I->dst.reg) &&
        (P->late || !(N1->dst.kind == EA_PREDEC && N1->dst.reg == 7))) {
        map_start(P, i);
        put_word(P, (uint16_t)((N1->opw & 0xFFC0) | (I->opw & 0x3F)));
        put_new(P, bytes_of(P, i) + I->src.at, I->src.len);
        put_new(P, bytes_of(P, i + 1) + N1->dst.at, N1->dst.len);
        return 2;
    }

    /* The left operand waits in D2 or on the stack while the right one is
     * computed into D0, moved to D1, and the left one comes back: compute
     * the right one into D1 and leave the left one where it is. */
    if (ON(P68_RULE_RETARGET) && I->kind == K_MOVE && is_d(&I->src, 0) && I->size >= 2 &&
        (is_d(&I->dst, 2) || (I->size == 4 && I->dst.kind == EA_PREDEC && I->dst.reg == 7))) {
        bool on_stack = I->dst.kind == EA_PREDEC;
        int j = find_operand_run(P, i, on_stack, I->size);
        if (j > 0) {
            bool ok = true;
            uint8_t (*rb)[12] = malloc((size_t)(j - i) * sizeof(*rb));
            if (!rb) return 0;
            for (int k = i + 1; k < j && ok; k++)
                ok = P->I[k].len <= 12 && rename_d(P, k, 0, 1, rb[k - i]);
            if (ok) {
                map_start(P, i);
                for (int k = i + 1; k < j; k++) put_same(P, k, rb[k - i]);
                map_start(P, j);
                map_start(P, j + 1);
                P->changed = true;
            }
            free(rb);
            if (ok) return j + 2 - i;
        }
    }

    /* MOVE.s x,Dm; OP.s Dm,Dn  ->  OP.s x,Dn */
    if (ON(P68_RULE_OPMEM) && I->kind == K_MOVE && I->dst.kind == EA_D && I->dst.reg <= 2 && n1 &&
        I->tfield == 0 && !N1->opaque && is_d(&N1->src, I->dst.reg) && N1->src.fkind == F_EA0 &&
        N1->dst.kind == EA_D && N1->dst.fkind == F_REG9 && N1->dst.reg != I->dst.reg &&
        !is_d(&I->src, I->dst.reg)) {
        int m = I->dst.reg, s = I->size;
        bool alu = (N1->kind == K_ADD || N1->kind == K_SUB || N1->kind == K_CMP ||
                    N1->kind == K_AND || N1->kind == K_OR) && N1->size == s;
        bool muldiv = (N1->kind == K_MUL || N1->kind == K_DIV) && s == 2;
        bool areg_ok = I->src.kind != EA_A || (N1->kind != K_AND && N1->kind != K_OR && !muldiv && s != 1);
        if ((alu || muldiv) && areg_ok && !(P->live[i + 1] & dparts(m, s))) {
            map_start(P, i);
            put_word(P, (uint16_t)((N1->opw & 0xFFC0) | (I->opw & 0x3F)));
            put_new(P, bytes_of(P, i) + I->src.at, I->src.len);
            return 2;
        }
    }
    /* MOVEQ #0,Dm; CMP Dm,Dn  ->  TST Dn */
    if (ON(P68_RULE_OPMEM) && I->kind == K_MOVEQ && I->src.val == 0 && I->dst.reg <= 2 && n1 &&
        N1->kind == K_CMP && is_d(&N1->src, I->dst.reg) && N1->dst.kind == EA_D &&
        N1->dst.reg != I->dst.reg && !(P->live[i + 1] & RD(I->dst.reg))) {
        map_start(P, i);
        put_word(P, (uint16_t)(0x4A00 | szc_of(N1->size) << 6 | N1->dst.reg));
        return 2;
    }

    /* An address formed in A0/A1 only to be used once: fold it into the operand. */
    if (ON(P68_RULE_ADDR) && n1 && !N1->opaque && N1->tfield == 0 && is_simple(N1) && N1->aux.kind == EA_NONE) {
        int a = -1, base = -1;
        int32_t off = 0;
        bool copy = false;
        if (I->kind == K_ADDA && I->src.kind == EA_IMM && I->dst.reg < 2) { a = base = I->dst.reg; off = I->src.val; }
        else if (I->kind == K_LEA && I->src.kind == EA_DISP && I->dst.reg < 2) { a = I->dst.reg; base = I->src.reg; off = I->src.val; }
        else if (I->kind == K_MOVEA && I->size == 4 && I->src.kind == EA_A && I->dst.reg < 2 && I->src.reg != I->dst.reg) {
            a = I->dst.reg; base = I->src.reg; copy = true;
        }
        if (a >= 0 && base != 7) {
            bool su = ea_uses_a(&N1->src, a), du = ea_uses_a(&N1->dst, a);
            const ea_t *ea = su ? &N1->src : &N1->dst;
            bool redefines = (N1->kind == K_MOVEA || N1->kind == K_LEA) && N1->dst.reg == a && su;
            if (redefines) du = false;
            bool dead_after = redefines || !(P->live[i + 1] & RA(a));
            /* The source operand is formed first; a destination operand
             * sees what the source did to the base register. */
            bool base_kept = base == a || su ||
                             !((N1->src.kind == EA_POSTINC || N1->src.kind == EA_PREDEC) && N1->src.reg == base);
            if (su != du && dead_after && base_kept && ea_bits(N1, ea) >= 0) {
                uint32_t n = 0;
                if (copy) {
                    int mode = ea->kind == EA_A ? 1 : ea->kind == EA_IND ? 2 : ea->kind == EA_POSTINC ? 3 :
                               ea->kind == EA_PREDEC ? 4 : ea->kind == EA_DISP ? 5 : ea->kind == EA_INDEX ? 6 : -1;
                    /* Only an operand that leaves the register alone. */
                    if (mode >= 0 && mode != 3 && mode != 4 && !(ea->kind == EA_INDEX && ea->xreg == 8 + a) &&
                        !(ea->kind == EA_A && ea == &N1->dst)) {
                        memcpy(b, bytes_of(P, i + 1), N1->len);
                        uint16_t opw = N1->opw;
                        if (ea->fkind == F_EA0) opw = (uint16_t)((opw & ~7) | base);
                        else opw = (uint16_t)((opw & ~0x0E00) | base << 9);
                        wr16(b, opw);
                        n = N1->len;
                    }
                } else if ((ea->kind == EA_IND || ea->kind == EA_DISP) &&
                           !(ea->kind == EA_INDEX)) {
                    int32_t d = off + (ea->kind == EA_DISP ? ea->val : 0);
                    if (d >= -32768 && d <= 32767) {
                        uint8_t ext[2];
                        wr16(ext, (uint16_t)d);
                        n = d == 0 ? rebuild_ea(P, i + 1, ea == &N1->dst, 2, base, ext, 0, b)
                                   : rebuild_ea(P, i + 1, ea == &N1->dst, 5, base, ext, 2, b);
                    }
                }
                if (n) {
                    map_start(P, i);
                    map_start(P, i + 1);
                    put_new(P, b, n);
                    return 2;
                }
            }
        }
        /* LEA x,An; MOVE.L An,-(SP)  ->  PEA x */
        if (P->late && I->kind == K_LEA && I->dst.reg < 2 && I->tfield == 0 && N1->kind == K_MOVE && N1->size == 4 &&
            N1->src.kind == EA_A && N1->src.reg == I->dst.reg && N1->dst.kind == EA_PREDEC && N1->dst.reg == 7 &&
            !(P->live[i + 1] & RA(I->dst.reg))) {
            map_start(P, i);
            put_word(P, (uint16_t)(0x4840 | (I->opw & 0x3F)));
            put_new(P, bytes_of(P, i) + I->src.at, I->src.len);
            return 2;
        }
    }

    /* A register saved on the stack around code that leaves it alone. */
    if (ON(P68_RULE_PUSHPOP) && I->kind == K_MOVE && I->dst.kind == EA_PREDEC && I->dst.reg == 7 &&
        ((I->src.kind == EA_A && I->src.reg < 2 && I->size == 4) ||
         (I->src.kind == EA_D && I->src.reg <= 2 && I->size >= 2))) {
        bool is_a = I->src.kind == EA_A;
        int r = I->src.reg, s = I->size;
        uint32_t mine = is_a ? RA(r) : dparts(r, s);
        uint32_t used = 0, defd = 0;
        for (int j = i + 1; j < P->n && j <= i + MAX_RUN; j++) {
            const insn_t *J = &P->I[j];
            if (J->label) break;
            bool pop = J->src.kind == EA_POSTINC && J->src.reg == 7 && J->size == s &&
                       (is_a ? (J->kind == K_MOVEA && J->dst.reg < 2) : (J->kind == K_MOVE && J->dst.kind == EA_D && J->dst.reg <= 2));
            if (pop) {
                int q = J->dst.reg;
                uint32_t theirs = is_a ? RA(q) : dparts(q, s);
                if (q == r) {
                    if ((defd & mine) || (!is_a && (P->live[j] & RCC))) break;
                    map_start(P, i);
                    for (int k = i + 1; k < j; k++) put_copy(P, k);
                    map_start(P, j);
                    P->changed = true;
                    return j + 1 - i;
                }
                if ((used | defd) & theirs) break;
                if (is_a) {
                    map_start(P, i);
                    put_word(P, (uint16_t)(0x2048 | q << 9 | r));       /* MOVEA.L Ar,Aq */
                    for (int k = i + 1; k < j; k++) put_copy(P, k);
                    map_start(P, j);
                } else {
                    if (defd & mine) break;
                    map_start(P, i);
                    for (int k = i + 1; k < j; k++) put_copy(P, k);
                    map_start(P, j);
                    put_word(P, move_op(s, r, q));                      /* MOVE.s Dr,Dq */
                }
                return j + 1 - i;
            }
            if (!is_simple(J) || touches_sp(J)) break;
            uint32_t u, d;
            effects(J, &u, &d);
            used |= u;
            defd |= d;
        }
    }
    return 0;
}

static bool run_pass(p68_job_t *job, uint32_t end, const p68_range_t *data, int num_data,
                     const uint32_t *opaque, int num_opaque, const uint32_t *entries, int num_entries,
                     uint32_t *pmap, uint32_t *new_end, bool *changed, bool late) {
    pass_t P;
    memset(&P, 0, sizeof(P));
    P.late = late;
    P.job = job;
    P.code = job->code;
    P.start = job->start;
    P.end = end;
    P.disable = job->disable;
    uint32_t len = end - job->start;
    bool ok = false;
    P.I = calloc(len / 2 + 2, sizeof(insn_t));
    P.idx_of = malloc((len + 1) * sizeof(int));
    P.live = calloc(len / 2 + 2, sizeof(uint32_t));
    P.out = malloc(len + 16);
    P.fix = malloc((len / 2 + 2) * sizeof(fix_t));
    uint32_t *live_in = calloc(len / 2 + 2, sizeof(uint32_t));
    if (!P.I || !P.idx_of || !P.live || !P.out || !P.fix || !live_in) { fail(job, "out of memory"); goto done; }
    P.pmap = pmap;
    for (uint32_t k = 0; k <= len; k++) { pmap[k] = P68_GONE; P.idx_of[k] = -1; }

    /* Decode. */
    for (uint32_t off = P.start; off < end; ) {
        insn_t *I = &P.I[P.n];
        int di = -1;
        for (int k = 0; k < num_data; k++)
            if (data[k].start == off) di = k;
        if (di >= 0) {
            memset(I, 0, sizeof(*I));
            I->off = off;
            I->len = data[di].end - data[di].start;
            I->kind = K_DATA;
            I->target = -1;
            if (I->len == 0 || off + I->len > end) { fail(job, "bad data range at $%X", off); goto done; }
        } else if (!decode(job->code + off, end - off, off, I)) {
            fail(job, "cannot decode the instruction at $%X (%04X)", off, rd16(job->code + off));
            goto done;
        }
        P.idx_of[off - P.start] = P.n;
        off += I->len;
        P.n++;
    }
    for (int k = 0; k < num_opaque; k++) {
        uint32_t o = opaque[k];
        if (o < P.start || o >= end) continue;
        int found = -1;
        for (uint32_t back = 0; back <= 8 && o - back >= P.start; back++)
            if (P.idx_of[o - back - P.start] >= 0) { found = P.idx_of[o - back - P.start]; break; }
        if (found < 0 || P.I[found].off + P.I[found].len <= o || P.I[found].kind == K_DATA) {
            fail(job, "a field at $%X to be filled in later is not inside an instruction", o);
            goto done;
        }
        P.I[found].opaque = true;
    }
    for (int i = 0; i < P.n; i++) {
        insn_t *I = &P.I[i];
        if (!I->tfield || I->opaque) continue;
        if (I->target < (int64_t)P.start || I->target > (int64_t)end) {
            if (I->target >= (int64_t)end || I->target < 0) {
                fail(job, "the reference at $%X leaves the code generated so far", I->off);
                goto done;
            }
            continue;
        }
        if (I->target == (int64_t)end) continue;
        int t = P.idx_of[I->target - P.start];
        if (t < 0) { fail(job, "the reference at $%X lands inside an instruction", I->off); goto done; }
        P.I[t].label = true;
    }
    for (int k = 0; k < num_entries; k++) {
        if (entries[k] < P.start || entries[k] > end) continue;
        if (entries[k] == end) continue;
        int t = P.idx_of[entries[k] - P.start];
        if (t < 0) { fail(job, "an entry at $%X is inside an instruction", entries[k]); goto done; }
        P.I[t].label = true;
    }

    /* Liveness, backward to a fixed point. */
    for (bool again = true; again; ) {
        again = false;
        for (int i = P.n - 1; i >= 0; i--) {
            const insn_t *I = &P.I[i];
            uint32_t out = 0, use, def;
            bool falls = I->kind != K_BRA && I->kind != K_JMP && I->kind != K_RTS;
            if (falls) out |= i + 1 < P.n ? live_in[i + 1] : RALL;
            if (I->kind == K_BCC || I->kind == K_BRA || I->kind == K_DBCC || I->kind == K_BSR) {
                if (!I->opaque && I->target >= (int64_t)P.start && I->target < (int64_t)end)
                    out |= live_in[P.idx_of[I->target - P.start]];
                else
                    out |= RALL;
            }
            effects(I, &use, &def);
            uint32_t in = use | (out & ~def);
            if (in != live_in[i] || out != P.live[i]) again = true;
            live_in[i] = in;
            P.live[i] = out;
        }
    }

    /* Rewrite. */
    for (int i = 0; i < P.n; ) {
        int k = try_rules(&P, i);
        if (k == 0) { put_copy(&P, i); k = 1; }
        i += k;
    }
    pmap[len] = P.start + P.outn;

    /* PC-relative fields follow their targets. */
    for (int k = 0; k < P.nfix; k++) {
        const insn_t *I = &P.I[P.fix[k].idx];
        if (I->opaque) continue;
        int64_t nt = I->target;
        if (I->target >= (int64_t)P.start && I->target <= (int64_t)end) {
            uint32_t m = pmap[I->target - P.start];
            if (m == P68_GONE) { fail(job, "the target of the reference at $%X was removed", I->off); goto done; }
            nt = m;
        }
        int64_t disp = nt - ((int64_t)P.fix[k].newoff + 2);
        uint8_t *at = P.out + (P.fix[k].newoff - P.start);
        if (P.fix[k].tfield == 2) {
            if (disp < -32768 || disp > 32767) { fail(job, "displacement out of range at $%X", I->off); goto done; }
            wr16(at + 2, (uint16_t)disp);
        } else if (disp == 0 && (I->kind == K_BCC || I->kind == K_BRA)) {
            wr16(at, 0x4E71);       /* reaches the next instruction: removed by the next pass */
            P.changed = true;
        } else {
            if (disp < -128 || disp > 127 || disp == 0 || disp == -1) {
                fail(job, "short displacement out of range at $%X", I->off);
                goto done;
            }
            at[1] = (uint8_t)disp;
        }
    }
    memcpy(job->code + P.start, P.out, P.outn);
    *new_end = P.start + P.outn;
    *changed = P.changed;
    ok = true;
done:
    free(P.I); free(P.idx_of); free(P.live); free(P.out); free(P.fix); free(live_in);
    return ok;
}

bool p68_optimize(p68_job_t *job, uint32_t *new_end) {
    uint32_t len = job->end - job->start;
    job->error[0] = '\0';
    if (job->end < job->start || (len & 1)) return fail(job, "odd code range");
    uint32_t *pmap = malloc((len + 1) * sizeof(uint32_t));
    uint8_t *backup = malloc(len + 1);
    p68_range_t *data = malloc(((size_t)job->num_data + 1) * sizeof(p68_range_t));
    uint32_t *opaque = malloc(((size_t)job->num_opaque + 1) * sizeof(uint32_t));
    uint32_t *entries = malloc(((size_t)job->num_entries + 1) * sizeof(uint32_t));
    bool ok = false;
    if (!pmap || !backup || !data || !opaque || !entries) { fail(job, "out of memory"); goto done; }
    memcpy(backup, job->code + job->start, len);
    if (job->num_data) memcpy(data, job->data, (size_t)job->num_data * sizeof(p68_range_t));
    if (job->num_opaque) memcpy(opaque, job->opaque, (size_t)job->num_opaque * sizeof(uint32_t));
    if (job->num_entries) memcpy(entries, job->entries, (size_t)job->num_entries * sizeof(uint32_t));
    for (uint32_t k = 0; k <= len; k++) job->map[k] = job->start + k;

    uint32_t end = job->end;
    ok = true;
    bool late = false;
    for (int pass = 0; pass < 60; pass++) {
        bool changed = false;
        uint32_t nend = end;
        if (!run_pass(job, end, data, job->num_data, opaque, job->num_opaque, entries, job->num_entries,
                      pmap, &nend, &changed, late)) { ok = false; break; }
#define REMAP(x) do { \
            uint32_t m_ = pmap[(x) - job->start]; \
            if (m_ == P68_GONE) { ok = fail(job, "an offset the caller tracks ($%X) was removed", (x)); } \
            else (x) = m_; \
        } while (0)
        for (int k = 0; k < job->num_data && ok; k++) {
            uint32_t n = data[k].end - data[k].start;
            REMAP(data[k].start);
            data[k].end = data[k].start + n;
        }
        for (int k = 0; k < job->num_opaque && ok; k++)
            if (opaque[k] >= job->start && opaque[k] < end) REMAP(opaque[k]);
        for (int k = 0; k < job->num_entries && ok; k++)
            if (entries[k] >= job->start && entries[k] <= end) REMAP(entries[k]);
#undef REMAP
        if (!ok) break;
        for (uint32_t k = 0; k <= len; k++)
            if (job->map[k] != P68_GONE) job->map[k] = pmap[job->map[k] - job->start];
        end = nend;
        if (!changed) {
            if (late) break;
            late = true;
        }
    }
    if (ok) *new_end = end;
    else memcpy(job->code + job->start, backup, len);
done:
    free(pmap); free(backup); free(data); free(opaque); free(entries);
    return ok;
}

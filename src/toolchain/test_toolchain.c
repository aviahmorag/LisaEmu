/* Regression tests for the toolchain: Pascal compiled, assembly assembled
 * and both linked position-independent, then RUN on the 68000 core at two
 * load addresses.
 * Expected values are the conventions and record offsets observed in
 * Apple's own compiled ProFile driver. Also covers the assembler fixes the
 * driver exposed: LABEL(Dn) table lookups and out-of-range `.S` branches. */
#include "pascal_parser.h"
#include "pascal_codegen.h"
#include "peep68k.h"
#include "asm68k.h"
#include "linker.h"
#include "../m68k.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static int failures = 0;

#define CHECK(cond, ...) do { \
    if (!(cond)) { printf("  FAIL: "); printf(__VA_ARGS__); printf("\n"); failures++; } \
} while (0)

/* ---- 68000 harness ---------------------------------------------------- */

#define MEM_SIZE 0x20000
#define OUT      0x7000       /* where test code leaves its observations */
#define REC      0x7800       /* scratch record the Pascal code fills in */
#define STACK    0x6F00

static uint8_t ram[MEM_SIZE];
static m68k_t cpu;

static uint8_t r8(uint32_t a) { return ram[a % MEM_SIZE]; }
static uint16_t r16(uint32_t a) { return (uint16_t)(r8(a) << 8 | r8(a + 1)); }
static uint32_t r32(uint32_t a) { return (uint32_t)r16(a) << 16 | r16(a + 2); }
static void w8(uint32_t a, uint8_t v) { ram[a % MEM_SIZE] = v; }
static void w16(uint32_t a, uint16_t v) { w8(a, (uint8_t)(v >> 8)); w8(a + 1, (uint8_t)v); }
static void w32(uint32_t a, uint32_t v) { w16(a, (uint16_t)(v >> 16)); w16(a + 2, (uint16_t)v); }

/* Load `code` at `base`, run from its first byte until it parks on the
 * harness's final `BRA.S` to itself. */
static bool run_at(const uint8_t *code, uint32_t size, uint32_t base) {
    memset(ram, 0, sizeof(ram));
    memcpy(ram + base, code, size);
    w32(0, STACK);
    w32(4, base);
    m68k_init(&cpu);
    cpu.read8 = r8; cpu.read16 = r16; cpu.read32 = r32;
    cpu.write8 = w8; cpu.write16 = w16; cpu.write32 = w32;
    m68k_reset(&cpu);
    for (int i = 0; i < 20000; i++) {
        uint32_t pc = cpu.pc;
        m68k_execute(&cpu, 1);
        if (cpu.pc == pc) return r16(pc) == 0x60FE;
    }
    return false;
}

/* ---- build helpers ---------------------------------------------------- */

static bool load_asm(linker_t *lk, const char *name, const char *src) {
    asm68k_t *as = calloc(1, sizeof(asm68k_t));
    asm68k_init(as);
    bool ok = asm68k_assemble_string(as, src, name);
    CHECK(ok, "%s did not assemble (%d errors)", name, asm68k_get_error_count(as));
    if (ok) {
        cg_symbol_t *syms = calloc((size_t)as->num_symbols + 1, sizeof(cg_symbol_t));
        cg_reloc_t *rels = calloc((size_t)as->num_relocs + 1, sizeof(cg_reloc_t));
        int nsyms = 0;
        for (int i = 0; i < as->num_symbols; i++) {
            asm_symbol_t *s = &as->symbols[i];
            if (!s->exported && !s->external && s->type != SYM_PROC && s->type != SYM_FUNC) continue;
            strncpy(syms[nsyms].name, s->name, 63);
            syms[nsyms].offset = s->value;
            syms[nsyms].is_external = s->external;
            nsyms++;
        }
        for (int i = 0; i < as->num_relocs; i++) {
            rels[i].offset = as->relocs[i].offset;
            rels[i].size = as->relocs[i].size;
            rels[i].pc_relative = as->relocs[i].pc_relative;
            strncpy(rels[i].symbol, as->relocs[i].symbol_idx == -2
                    ? "$SELF" : as->symbols[as->relocs[i].symbol_idx].name, 63);
        }
        ok = linker_load_codegen(lk, name, asm68k_get_output(as, NULL), as->output_size,
                                 syms, nsyms, rels, as->num_relocs);
        free(syms);
        free(rels);
    }
    asm68k_free(as);
    free(as);
    return ok;
}

/* Intrinsic-library settings for the next compile (NULL / false = plain). */
static int (*test_iu_number_of)(const char *name) = NULL;
static bool test_stack_probe = false;
/* Peephole rules the next compile leaves out (P68_RULE_ALL = no pass). */
static uint32_t test_peephole_disable = 0;

static int test_iu_table(const char *name) {
    static const struct { const char *name; int number; } units[] = {
        { "SHAPES", 3 }, { "ZOO", 4 }, { "PASLIB", 1 }, { "UCLASCAL", 47 }, { "BLKIOINT", 102 },
        { "BLOCKIO", 103 }, { "PASHEAP", 104 }, { NULL, 0 }
    };
    for (int i = 0; units[i].name; i++)
        if (strncasecmp(units[i].name, name, 8) == 0 && strlen(units[i].name) == strnlen(name, 8))
            return units[i].number;
    return 0;
}

static bool load_pascal(linker_t *lk, const char *name, const char *src) {
    parser_t p;
    parser_init(&p, src, name);
    ast_node_t *ast = parser_parse(&p);
    if (!ast || p.num_errors > 0) {
        CHECK(false, "%s did not parse", name);
        parser_free(&p);
        return false;
    }
    codegen_t *cg = calloc(1, sizeof(codegen_t));
    codegen_init(cg);
    int global_top = 0;
    cg->apple_global_top = &global_top;
    cg->apple_unit_id = 1;
    cg->apple_iu_number_of = test_iu_number_of;
    cg->apple_stack_probe = test_stack_probe;
    cg->peephole_disable = test_peephole_disable;
    strncpy(cg->current_file, name, sizeof(cg->current_file) - 1);
    codegen_generate(cg, ast);
    bool ok = cg->num_errors == 0;
    CHECK(ok, "%s: %d codegen errors", name, cg->num_errors);
    if (ok) {
        ok = linker_load_codegen(lk, name, cg->code, cg->code_size,
                                 cg->globals, cg->num_globals, cg->relocs, cg->num_relocs);
        /* The position-independent link wants one main-program root. */
        if (ok) lk->modules[lk->num_modules - 1]->is_program = true;
    }
    codegen_free(cg);
    free(cg);
    parser_free(&p);
    return ok;
}

/* Stand-in for PASMATH's 32-bit helpers, same convention: both longs on
 * the stack (left operand pushed first), result left in their place, every
 * register preserved, signed with a truncating quotient. */
static const char *RUNTIME_ASM =
    "        .PROC   RUNTIME\n"
    "        .DEF    %I_MUL4,%I_DIV4,%I_MOD4\n"
    "%I_MUL4 MOVEM.L D0-D2,-(SP)\n"
    "        MOVE.L  20(SP),D0\n"
    "        MOVE.L  16(SP),D1\n"
    "        MOVE.W  D0,D2\n"
    "        MULU    D1,D2\n"
    "        SWAP    D0\n"
    "        MULU    D1,D0\n"
    "        SWAP    D1\n"
    "        MULU    22(SP),D1\n"
    "        ADD.W   D1,D0\n"
    "        SWAP    D0\n"
    "        CLR.W   D0\n"
    "        ADD.L   D2,D0\n"
    "        MOVE.L  D0,20(SP)\n"
    "        BRA.S   MATHRET\n"
    "%I_DIV4 MOVEM.L D0-D2,-(SP)\n"
    "        MOVE.L  20(SP),D0\n"
    "        MOVE.L  16(SP),D1\n"
    "        BSR.S   DIVMOD\n"
    "        MOVE.L  D0,20(SP)\n"
    "        BRA.S   MATHRET\n"
    "%I_MOD4 MOVEM.L D0-D2,-(SP)\n"
    "        MOVE.L  20(SP),D0\n"
    "        MOVE.L  16(SP),D1\n"
    "        BSR.S   DIVMOD\n"
    "        MOVE.L  D2,20(SP)\n"
    "MATHRET MOVEM.L (SP)+,D0-D2\n"
    "        MOVE.L  (SP),4(SP)\n"
    "        ADDQ.L  #4,SP\n"
    "        RTS\n"
    "DIVMOD  MOVEM.L D3-D5,-(SP)\n"
    "        MOVE.L  D0,D4\n"
    "        BPL.S   DM1\n"
    "        NEG.L   D0\n"
    "DM1     MOVE.L  D1,D5\n"
    "        BPL.S   DM2\n"
    "        NEG.L   D1\n"
    "DM2     CLR.L   D2\n"
    "        MOVEQ   #31,D3\n"
    "DM3     ADD.L   D0,D0\n"
    "        ADDX.L  D2,D2\n"
    "        CMP.L   D1,D2\n"
    "        BCS.S   DM4\n"
    "        SUB.L   D1,D2\n"
    "        ADDQ.L  #1,D0\n"
    "DM4     DBRA    D3,DM3\n"
    "        TST.L   D4\n"
    "        BPL.S   DM5\n"
    "        NEG.L   D2\n"
    "DM5     EOR.L   D5,D4\n"
    "        BPL.S   DM6\n"
    "        NEG.L   D0\n"
    "DM6     MOVEM.L (SP)+,D3-D5\n"
    "        RTS\n"
    "        .END\n";

/* Harness (module 0) + Pascal unit, linked position-independent. */
static linker_t *build(const char *harness, const char *pascal) {
    linker_t *lk = calloc(1, sizeof(linker_t));
    linker_init(lk);
    if (!load_asm(lk, "harness", harness) || !load_pascal(lk, "unit", pascal) ||
        !load_asm(lk, "runtime", RUNTIME_ASM) || !linker_link(lk)) {
        CHECK(false, "build failed (%d link errors)", linker_get_error_count(lk));
        linker_free(lk);
        free(lk);
        return NULL;
    }
    return lk;
}

/* Run the image at two load addresses; `check` inspects RAM each time. */
static void run_both(linker_t *lk, void (*check)(uint32_t base)) {
    static const uint32_t bases[] = { 0x2000, 0x4A00 };
    uint32_t size = 0;
    const uint8_t *code = linker_get_output(lk, &size);
    for (int i = 0; i < 2; i++) {
        bool parked = run_at(code, size, bases[i]);
        CHECK(parked, "code loaded at $%X did not run to completion (PC=$%X)", bases[i], cpu.pc);
        if (parked) check(bases[i]);
    }
    linker_free(lk);
    free(lk);
}

/* ---- calling convention ------------------------------------------------ */

static const char *CALL_PASCAL =
    "unit t; interface\n"
    "function Add3(a: integer; b: longint; flag: boolean): longint;\n"
    "function Twice(x: integer): integer;\n"
    "function IsBig(x: integer): boolean;\n"
    "procedure Outer(var r: integer; x: integer);\n"
    "function AsmNeg(x: integer): integer;\n"
    "implementation\n"
    "function AsmNeg; external;\n"
    "function Add3;\n"
    "begin if flag then Add3 := a + b else Add3 := b - a end;\n"
    "function Twice;\n"
    "begin Twice := x + x end;\n"
    "function IsBig;\n"
    "begin IsBig := x > 100 end;\n"
    "procedure Outer;\n"
    "begin\n"
    "  r := Twice(x) + AsmNeg(3);\n"
    "  if IsBig(x) then r := r + 1000\n"
    "end;\n"
    "end.\n";

/* Callers follow Apple's convention exactly as its compiler emits it:
 * result slot, arguments left to right, no cleanup after the JSR. */
static const char *CALL_HARNESS =
    "        .PROC   HARNESS\n"
    "        .REF    ADD3,OUTER\n"
    "        .DEF    ASMNEG\n"
    "        MOVE.L  #$D3D3D3D3,D3\n"
    "        MOVE.L  #$D7D7D7D7,D7\n"
    "        MOVE.L  #$00A2A2A2,A2\n"
    "        MOVE.L  #$00A4A4A4,A4\n"
    "        CLR.L   -(SP)\n"
    "        MOVE.W  #5,-(SP)\n"
    "        MOVE.L  #100000,-(SP)\n"
    "        MOVE.B  #1,-(SP)\n"
    "        JSR     ADD3\n"
    "        MOVE.L  (SP)+,$7000\n"
    "        CLR.L   -(SP)\n"
    "        MOVE.W  #5,-(SP)\n"
    "        MOVE.L  #100000,-(SP)\n"
    "        CLR.B   -(SP)\n"
    "        JSR     ADD3\n"
    "        MOVE.L  (SP)+,$7004\n"
    "        PEA     $7008\n"
    "        MOVE.W  #200,-(SP)\n"
    "        JSR     OUTER\n"
    "        MOVE.L  SP,$700C\n"
    "        MOVE.L  D3,$7010\n"
    "        MOVE.L  D7,$7014\n"
    "        MOVE.L  A2,$7018\n"
    "        MOVE.L  A4,$701C\n"
    "DONE    BRA.S   DONE\n"
    /* function AsmNeg(x: integer): integer — callee pops, result on stack */
    "ASMNEG  MOVE.L  (SP)+,A0\n"
    "        MOVE.W  (SP)+,D0\n"
    "        NEG.W   D0\n"
    "        MOVE.W  D0,(SP)\n"
    "        JMP     (A0)\n"
    "        .END\n";

static void check_calls(uint32_t base) {
    (void)base;
    CHECK(r32(OUT) == 100005, "Add3(5,100000,true) = %u, want 100005", r32(OUT));
    CHECK(r32(OUT + 4) == 99995, "Add3(5,100000,false) = %u, want 99995", r32(OUT + 4));
    CHECK(r16(OUT + 8) == 1397, "Outer: r = %u, want 2*200 - 3 + 1000", r16(OUT + 8));
    CHECK(r32(OUT + 12) == STACK, "stack not balanced after callee-pops calls (SP=$%X)", r32(OUT + 12));
    CHECK(r32(OUT + 16) == 0xD3D3D3D3, "D3 clobbered ($%X)", r32(OUT + 16));
    CHECK(r32(OUT + 20) == 0xD7D7D7D7, "D7 clobbered ($%X)", r32(OUT + 20));
    CHECK(r32(OUT + 24) == 0x00A2A2A2, "A2 clobbered ($%X)", r32(OUT + 24));
    CHECK(r32(OUT + 28) == 0x00A4A4A4, "A4 clobbered ($%X)", r32(OUT + 28));
}

static void test_calling_convention(void) {
    printf("test_calling_convention\n");
    linker_t *lk = build(CALL_HARNESS, CALL_PASCAL);
    if (lk) run_both(lk, check_calls);
}

/* ---- record layout, signed bytes, widening, CASE, EXIT ------------------ */

/* The request block and control block from source-DRIVERDEFS.TEXT. */
static const char *REC_PASCAL =
    "unit t; interface\n"
    "type\n"
    "  int1 = -128..127; int2 = integer; int4 = longint;\n"
    "  relptr = int2; absptr = int4;\n"
    "  linkage = record fwd_link: relptr; bkwd_link: relptr end;\n"
    "  rb_type = (pcb_type, reqblk_type, ecm_type, spr1, spr2, spr3);\n"
    "  rb_headT = record headr: absptr; kind: rb_type end;\n"
    "  reqptr_type = ^reqblk;\n"
    "  reqsts_type = record\n"
    "    reqsrv_f: (active, in_service, complete);\n"
    "    reqsuccess_f: boolean;\n"
    "    reqabt_f: boolean\n"
    "  end;\n"
    "  reqblk = record\n"
    "    pcb_chain: rb_headT; dev_chain: linkage; list_chain: linkage;\n"
    "    unblk_chain: reqptr_type; blk_in_pcb: int1; reqstatus: reqsts_type;\n"
    "    operatn: int1; cfigptr: absptr; req_extent: absptr;\n"
    "    hard_error: integer; reqspec_info: longint\n"
    "  end;\n"
    "  pagelabel = packed record\n"
    "    version: integer; datastat: (dataok, datamaybe, databad); filler: -32..31;\n"
    "    volume: int1; fileid: integer; dataused: integer;\n"
    "    abspage: int4; relpage: int4; fwdlink: int4; bkwdlink: int4\n"
    "  end;\n"
    "  cb = record\n"
    "    config_addr: absptr; sect_left: integer; v_flag: boolean;\n"
    "    restrt_count: integer; soft_header: pagelabel; int_prio: 0..$700;\n"
    "    name: string[32]; slot_no: int1; iochannel: int1\n"
    "  end;\n"
    "  cbptr = ^cb;\n"
    "  cmdbuf = record case integer of\n"
    "    0: (cmd: 0..2);\n"
    "    1: (sector: longint; retry_cnt: int1; sparing_thresh: int1)\n"
    "  end;\n"
    "procedure Fill(p: reqptr_type; c: cbptr);\n"
    "function Sizes(which: integer): integer;\n"
    "function Chan(c: cbptr): integer;\n"
    "function Left(p: reqptr_type; base: longint): longint;\n"
    "function Pick(n: integer): integer;\n"
    "function Early(n: integer): integer;\n"
    "function Truth(a, b: longint): longint;\n"
    "implementation\n"
    "procedure Fill;\n"
    "begin\n"
    "  with p^ do begin\n"
    "    reqstatus.reqsrv_f := in_service;\n"
    "    reqstatus.reqsuccess_f := true;\n"
    "    operatn := 17;\n"
    "    cfigptr := 305419896;\n"
    "    hard_error := 8755;\n"
    "    reqspec_info := 1432778632;\n"
    "    list_chain.bkwd_link := 4660\n"
    "  end;\n"
    "  c^.v_flag := true;\n"
    "  c^.int_prio := 1280;\n"
    "  c^.iochannel := 9\n"
    "end;\n"
    "function Sizes;\n"
    "begin\n"
    "  case which of\n"
    "    0: Sizes := sizeof(reqblk);\n"
    "    1: Sizes := sizeof(pagelabel);\n"
    "    2: Sizes := sizeof(cb);\n"
    "    3: Sizes := sizeof(cmdbuf);\n"
    "    otherwise Sizes := -1\n"
    "  end\n"
    "end;\n"
    "function Chan;\n"
    "begin if c^.iochannel >= 0 then Chan := 1 else Chan := 2 end;\n"
    "function Left;\n"
    "begin Left := p^.dev_chain.bkwd_link - sizeof(rb_headT) + base end;\n"
    "function Pick;\n"
    "begin\n"
    "  case n of\n"
    "    1: Pick := 10;\n"
    "    3, 4: Pick := 30;\n"
    "    otherwise Pick := -1\n"
    "  end\n"
    "end;\n"
    "function Early;\n"
    "begin\n"
    "  Early := 7;\n"
    "  if n > 0 then exit(Early);\n"
    "  Early := 9\n"
    "end;\n"
    "function Truth;\n"
    "begin Truth := ord(a <> b) end;\n"
    "end.\n";

/* One call each; results stored as words/longs from $7000 on. */
static const char *REC_HARNESS =
    "        .PROC   HARNESS\n"
    "        .REF    FILL,SIZES,CHAN,LEFT,PICK,EARLY,TRUTH\n"
    "        MOVE.L  #$D3D3D3D3,D3\n"
    "        PEA     $7800\n"
    "        PEA     $7900\n"
    "        JSR     FILL\n"
    "        CLR.W   -(SP)\n"
    "        CLR.W   -(SP)\n"
    "        JSR     SIZES\n"
    "        MOVE.W  (SP)+,$7000\n"
    "        CLR.W   -(SP)\n"
    "        MOVE.W  #1,-(SP)\n"
    "        JSR     SIZES\n"
    "        MOVE.W  (SP)+,$7002\n"
    "        CLR.W   -(SP)\n"
    "        MOVE.W  #2,-(SP)\n"
    "        JSR     SIZES\n"
    "        MOVE.W  (SP)+,$7004\n"
    "        CLR.W   -(SP)\n"
    "        MOVE.W  #3,-(SP)\n"
    "        JSR     SIZES\n"
    "        MOVE.W  (SP)+,$7006\n"
    "        CLR.W   -(SP)\n"
    "        PEA     $7900\n"
    "        JSR     CHAN\n"
    "        MOVE.W  (SP)+,$7008\n"
    "        MOVE.B  $7947,$7024\n"         /* iochannel as Fill left it */
    "        MOVE.B  #$FF,$7947\n"          /* iochannel := -1 */
    "        CLR.W   -(SP)\n"
    "        PEA     $7900\n"
    "        JSR     CHAN\n"
    "        MOVE.W  (SP)+,$700A\n"
    "        MOVE.W  #2,$7808\n"            /* dev_chain.bkwd_link := 2 */
    "        CLR.L   -(SP)\n"
    "        PEA     $7800\n"
    "        MOVE.L  #$00CC0000,-(SP)\n"
    "        JSR     LEFT\n"
    "        MOVE.L  (SP)+,$700C\n"
    "        CLR.W   -(SP)\n"
    "        MOVE.W  #4,-(SP)\n"
    "        JSR     PICK\n"
    "        MOVE.W  (SP)+,$7010\n"
    "        CLR.W   -(SP)\n"
    "        MOVE.W  #2,-(SP)\n"
    "        JSR     PICK\n"
    "        MOVE.W  (SP)+,$7012\n"
    "        CLR.W   -(SP)\n"
    "        MOVE.W  #1,-(SP)\n"
    "        JSR     EARLY\n"
    "        MOVE.W  (SP)+,$7014\n"
    "        CLR.W   -(SP)\n"
    "        CLR.W   -(SP)\n"
    "        JSR     EARLY\n"
    "        MOVE.W  (SP)+,$7016\n"
    "        CLR.L   -(SP)\n"
    "        MOVE.L  #$12340000,-(SP)\n"
    "        MOVE.L  #$56780000,-(SP)\n"
    "        JSR     TRUTH\n"
    "        MOVE.L  (SP)+,$7018\n"
    "        MOVE.L  SP,$701C\n"
    "        MOVE.L  D3,$7020\n"
    "DONE    BRA.S   DONE\n"
    "        .END\n";

static void check_records(uint32_t base) {
    (void)base;
    /* Offsets Apple's compiler uses for these fields (system.cd_Profile). */
    CHECK(r8(REC + 0x14) == 1, "reqstatus.reqsrv_f must be the byte at $14");
    CHECK(r8(REC + 0x15) == 1, "reqstatus.reqsuccess_f must be the byte at $15");
    CHECK(r8(REC + 0x18) == 17, "operatn must be the byte at $18");
    CHECK(r32(REC + 0x1A) == 0x12345678, "cfigptr must be at $1A");
    CHECK(r16(REC + 0x22) == 0x2233, "hard_error must be at $22");
    CHECK(r32(REC + 0x24) == 0x55667788, "reqspec_info must be at $24");
    CHECK(r16(REC + 0x0C) == 0x1234, "list_chain.bkwd_link must be at $C");
    CHECK(r8(0x7900 + 6) == 1, "boolean v_flag must be one byte at 6");
    CHECK(r16(0x7900 + 0x22) == 0x500, "int_prio must follow the 24-byte packed pagelabel, at $22");
    CHECK(r8(OUT + 0x24) == 9,
          "iochannel must be the byte at $47: after slot_no, behind an even-padded string[32]");

    CHECK(r16(OUT) == 0x28, "sizeof(reqblk) = %d, want 40", r16(OUT));
    CHECK(r16(OUT + 2) == 24, "sizeof(pagelabel) = %d, want 24", r16(OUT + 2));
    CHECK(r16(OUT + 4) == 0x48, "sizeof(cb) = %d, want 72", r16(OUT + 4));
    CHECK(r16(OUT + 6) == 6, "sizeof(cmdbuf) = %d, want 6 (overlapping variants)", r16(OUT + 6));
    CHECK(r16(OUT + 8) == 1, "iochannel 9 >= 0 must be true");
    CHECK(r16(OUT + 10) == 2, "iochannel -1 >= 0 must be false: int1 is a signed byte");
    CHECK(r32(OUT + 12) == 0x00CBFFFC,
          "integer - sizeof + longint = $%X, want $CBFFFC (sign-extended before the long add)",
          r32(OUT + 12));
    CHECK(r16(OUT + 16) == 30, "Pick(4) = %d, want 30", (int16_t)r16(OUT + 16));
    CHECK(r16(OUT + 18) == 0xFFFF, "Pick(2) = %d, want -1", (int16_t)r16(OUT + 18));
    CHECK(r16(OUT + 20) == 7, "Early(1) = %d, want 7 (EXIT keeps the result)", r16(OUT + 20));
    CHECK(r16(OUT + 22) == 9, "Early(0) = %d, want 9", r16(OUT + 22));
    CHECK(r32(OUT + 24) == 1, "ord(long <> long) = $%X, want 1", r32(OUT + 24));
    CHECK(r32(OUT + 28) == STACK, "stack not balanced (SP=$%X)", r32(OUT + 28));
    CHECK(r32(OUT + 32) == 0xD3D3D3D3, "CASE clobbered callee-saved D3 ($%X)", r32(OUT + 32));
}

static void test_records_and_expressions(void) {
    printf("test_records_and_expressions\n");
    linker_t *lk = build(REC_HARNESS, REC_PASCAL);
    if (lk) run_both(lk, check_records);
}

/* ---- assembler ---------------------------------------------------------- */

static asm68k_t *assemble(const char *src) {
    asm68k_t *as = calloc(1, sizeof(asm68k_t));
    asm68k_init(as);
    bool ok = asm68k_assemble_string(as, src, "asm");
    CHECK(ok, "did not assemble (%d errors)", asm68k_get_error_count(as));
    return as;
}

static uint16_t word_at(asm68k_t *as, uint32_t off) {
    return off + 1 < as->output_size ? (uint16_t)(as->output[off] << 8 | as->output[off + 1]) : 0xFFFF;
}

static void test_asm_label_indexed_by_data_register(void) {
    printf("test_asm_label_indexed_by_data_register\n");
    asm68k_t *as = assemble(
        "        .PROC   T\n"
        "        MOVE    TABLE(D0),D0\n"     /* 0: 303B 0006 */
        "        JSR     TABLE(D0)\n"        /* 4: 4EBB 0002 */
        "TABLE   .WORD   4\n"                /* 8 */
        "        .WORD   6\n"
        "        .END\n");
    CHECK(word_at(as, 0) == 0x303B && word_at(as, 2) == 0x0006,
          "MOVE TABLE(D0),D0 = %04X %04X, want 303B 0006 (d8(PC,D0.W))", word_at(as, 0), word_at(as, 2));
    CHECK(word_at(as, 4) == 0x4EBB && word_at(as, 6) == 0x0002,
          "JSR TABLE(D0) = %04X %04X, want 4EBB 0002", word_at(as, 4), word_at(as, 6));
    CHECK(as->num_relocs == 0, "a PC-relative table lookup needs no relocation");
    asm68k_free(as);
    free(as);
}

static void test_asm_short_branch_out_of_range(void) {
    printf("test_asm_short_branch_out_of_range\n");
    char src[8192] =
        "        .PROC   T\n"
        "NEAR    NOP\n"                      /* 0 */
        "        BSR.S   FAR\n"              /* 2: must widen: 6100 disp16 */
        "        BRA.S   NEXT\n"             /* 6: target is next instruction: must widen */
        "NEXT    BSR.S   NEAR\n";            /* 10: stays short: 61F4 */
    for (int i = 0; i < 80; i++) strcat(src, "        NOP\n");
    strcat(src, "FAR     RTS\n        .END\n");
    asm68k_t *as = assemble(src);
    uint32_t far_off = 12 + 80 * 2;
    CHECK(word_at(as, 2) == 0x6100 && word_at(as, 4) == (uint16_t)(far_off - 4),
          "out-of-range BSR.S = %04X %04X, want 6100 %04X (word form reaching FAR)",
          word_at(as, 2), word_at(as, 4), far_off - 4);
    CHECK(word_at(as, 6) == 0x6000 && word_at(as, 8) == 0x0002,
          "BRA.S to the next instruction = %04X %04X, want 6000 0002", word_at(as, 6), word_at(as, 8));
    CHECK(word_at(as, 10) == 0x61F4, "in-range BSR.S = %04X, want 61F4", word_at(as, 10));
    CHECK(word_at(as, far_off) == 0x4E75, "FAR must land at $%X", far_off);
    asm68k_free(as);
    free(as);
}

static void test_asm_pc_relative_references(void) {
    printf("test_asm_pc_relative_references\n");
    const char *src =
        "        .PROC   T\n"
        "        .REF    OUTSIDE\n"
        "ABSVEC  .EQU    $210\n"
        "        JSR     OUTSIDE\n"          /* 0: 4EBA + 16-bit PC-relative reloc */
        "        LEA     LOCAL,A0\n"         /* 4: 41FA 0006 */
        "        MOVE.L  ABSVEC,A0\n"        /* 8: 2078 0210, constants stay absolute */
        "LOCAL   RTS\n"                      /* 12 */
        "        .END\n";
    asm68k_t *as = assemble(src);
    CHECK(word_at(as, 0) == 0x4EBA, "JSR external = %04X, want 4EBA (d16(PC))", word_at(as, 0));
    CHECK(as->num_relocs == 1 && as->relocs[0].offset == 2 && as->relocs[0].size == 2 &&
          as->relocs[0].pc_relative, "JSR external needs one 16-bit PC-relative relocation at 2");
    CHECK(word_at(as, 4) == 0x41FA && word_at(as, 6) == 0x0006,
          "LEA LOCAL,A0 = %04X %04X, want 41FA 0006", word_at(as, 4), word_at(as, 6));
    CHECK(word_at(as, 8) == 0x2078 && word_at(as, 10) == 0x0210,
          "MOVE.L of an EQU address must stay absolute, short form (%04X %04X)", word_at(as, 8), word_at(as, 10));
    asm68k_free(as);
    free(as);
}

/* ---- linker -------------------------------------------------------------- */

static void test_pic_link_drops_unreferenced_and_rejects_unresolved(void) {
    printf("test_pic_link_drops_unreferenced_and_rejects_unresolved\n");
    const char *entry =
        "        .PROC   ENTRY\n"
        "        .REF    USED\n"
        "        JSR     USED\n"
        "DONE    BRA.S   DONE\n"
        "        .END\n";
    const char *used = "        .PROC   USED\n        RTS\n        .END\n";
    const char *unused = "        .PROC   UNUSED\n        NOP\n        NOP\n        RTS\n        .END\n";
    const char *prog = "program main;\nbegin\nend.\n";

    linker_t *lk = calloc(1, sizeof(linker_t));
    linker_init(lk);
    bool ok = load_asm(lk, "entry", entry) && load_asm(lk, "unused", unused) &&
              load_asm(lk, "used", used) && load_pascal(lk, "main", prog) && linker_link(lk);
    CHECK(ok, "position-independent link failed");
    if (ok) {
        uint32_t size = 0;
        const uint8_t *out = linker_get_output(lk, &size);
        bool has_unused = false;
        for (uint32_t i = 0; i + 5 < size; i += 2)
            if (out[i] == 0x4E && out[i + 1] == 0x71 && out[i + 2] == 0x4E && out[i + 3] == 0x71)
                has_unused = true;
        CHECK(!has_unused, "unreferenced module must not be linked");
        CHECK(out[0] == 0x4E && out[1] == 0xBA, "entry module must be first");
        int16_t disp = (int16_t)(out[2] << 8 | out[3]);
        CHECK(2 + disp >= 0 && (uint32_t)(2 + disp) + 1 < size &&
              out[2 + disp] == 0x4E && out[2 + disp + 1] == 0x75,
              "JSR USED must be resolved PC-relative to USED's RTS");
    }
    linker_free(lk);
    free(lk);

    /* A reference nobody defines is an error, never a silent stub. */
    lk = calloc(1, sizeof(linker_t));
    linker_init(lk);
    ok = load_asm(lk, "entry", entry) && load_pascal(lk, "main", prog);
    CHECK(ok, "loading modules failed");
    CHECK(!linker_link(lk) && linker_get_error_count(lk) > 0,
          "an unresolved external must fail a position-independent link");
    linker_free(lk);
    free(lk);
}

/* ---- nested procedures, EXIT, non-local GOTO, procedural parameters ----
 *
 * Conventions taken from Apple's compiled kernel (system.os): the static
 * link is the last argument (8(A6) in the callee); a jump out of a nested
 * procedure sets A6 to the target frame and JMPs to code that re-bases SP
 * and calls %_GOTO with the marker %_LSTSG returned in the prologue; a
 * procedural argument is the routine address then its static link. */

static const char *NEST_PASCAL =
    "unit t; interface\n"
    "procedure Depth(var r: longint; a: integer);\n"
    "function Fact(n: integer): longint;\n"
    "function Sum(n: integer): longint;\n"
    "procedure ExitTest(var r: integer; x: integer);\n"
    "procedure GotoTest(var r: integer; x: integer);\n"
    "procedure ProcParam(var r: longint; x: integer);\n"
    "implementation\n"
    "procedure Depth;\n"
    "var loc: integer; big: longint;\n"
    "  procedure Inner1(k: integer);\n"
    "  var mine: integer;\n"
    "    procedure Inner2(m: integer);\n"
    "    begin\n"
    "      big := big + loc + a + k + mine + m;\n"
    "      mine := mine + 1;\n"
    "      loc := loc + 100\n"
    "    end;\n"
    "  begin\n"
    "    mine := 7;\n"
    "    Inner2(1000);\n"
    "    Inner2(2000);\n"
    "    r := r + mine;\n"
    "    loc := loc + k\n"
    "  end;\n"
    "begin\n"
    "  loc := 3; big := 0; r := 0;\n"
    "  Inner1(10);\n"
    "  r := r + big + loc\n"
    "end;\n"
    "function Fact;\n"
    "var acc: longint;\n"
    "  procedure Step(k: integer);\n"
    "  begin\n"
    "    if k > 1 then begin acc := acc * k; Step(k - 1) end\n"
    "  end;\n"
    "begin acc := 1; Step(n); Fact := acc end;\n"
    "function Sum;\n"
    "  function Rest: longint;\n"
    "  begin if n <= 0 then Rest := 0 else Rest := Sum(n - 1) end;\n"
    "begin Sum := n + Rest end;\n"
    "procedure ExitTest;\n"
    "var i: integer;\n"
    "  procedure Bail(code: integer);\n"
    "    procedure Deep;\n"
    "    begin if code = 77 then exit(ExitTest) end;\n"
    "  begin\n"
    "    Deep;\n"
    "    r := code;\n"
    "    if code > 50 then exit(ExitTest);\n"
    "    r := r + 1\n"
    "  end;\n"
    "begin\n"
    "  r := 0;\n"
    "  for i := 1 to 3 do Bail(x * i);\n"
    "  r := r + 1000\n"
    "end;\n"
    "procedure GotoTest;\n"
    "label 9;\n"
    "var n: integer;\n"
    "  procedure Jump(k: integer);\n"
    "  begin\n"
    "    n := n + k;\n"
    "    if n > x then goto 9\n"
    "  end;\n"
    "begin\n"
    "  n := 0; r := 0;\n"
    "  while true do begin Jump(3); r := r + 1 end;\n"
    "9: r := r * 100 + n\n"
    "end;\n"
    "function Twice(v: integer): integer;\n"
    "begin Twice := v + v end;\n"
    "function Apply(function f(v: integer): integer; x: integer): integer;\n"
    "begin Apply := f(x) + 1 end;\n"
    "procedure ProcParam;\n"
    "var base: integer;\n"
    "  function AddBase(v: integer): integer;\n"
    "  begin AddBase := v + base end;\n"
    "begin\n"
    "  base := 1000;\n"
    "  r := Apply(Twice, x);\n"
    "  r := r * 10000 + Apply(AddBase, x)\n"
    "end;\n"
    "end.\n";

#define LSTSG_MARK 0x5E6D7C8Bu

static const char *NEST_HARNESS =
    "        .PROC   HARNESS\n"
    "        .REF    DEPTH,FACT,SUM,EXITTEST,GOTOTEST,PROCPARAM\n"
    "        .DEF    %_GOTO,%_LSTSG\n"
    "        MOVE.L  #$D3D3D3D3,D3\n"
    "        MOVE.L  #$D7D7D7D7,D7\n"
    "        MOVE.L  #$00A2A2A2,A2\n"
    "        MOVE.L  #$00A4A4A4,A4\n"
    "        PEA     $7000\n"
    "        MOVE.W  #5,-(SP)\n"
    "        JSR     DEPTH\n"
    "        CLR.L   -(SP)\n"
    "        MOVE.W  #6,-(SP)\n"
    "        JSR     FACT\n"
    "        MOVE.L  (SP)+,$7004\n"
    "        CLR.L   -(SP)\n"
    "        MOVE.W  #4,-(SP)\n"
    "        JSR     SUM\n"
    "        MOVE.L  (SP)+,$7008\n"
    "        PEA     $700C\n"
    "        MOVE.W  #20,-(SP)\n"
    "        JSR     EXITTEST\n"
    "        PEA     $700E\n"
    "        MOVE.W  #5,-(SP)\n"
    "        JSR     EXITTEST\n"
    "        PEA     $7010\n"
    "        MOVE.W  #77,-(SP)\n"
    "        JSR     EXITTEST\n"
    "        PEA     $7012\n"
    "        MOVE.W  #7,-(SP)\n"
    "        JSR     GOTOTEST\n"
    "        PEA     $7014\n"
    "        MOVE.W  #7,-(SP)\n"
    "        JSR     PROCPARAM\n"
    "        MOVE.L  SP,$7018\n"
    "        MOVE.L  D3,$701C\n"
    "        MOVE.L  D7,$7020\n"
    "        MOVE.L  A2,$7024\n"
    "        MOVE.L  A4,$7028\n"
    "DONE    BRA.S   DONE\n"
    /* The Pascal runtime's pair, instrumented: %_LSTSG hands out a marker,
     * %_GOTO pops it (callee pops, like the real one) and logs it. */
    "%_LSTSG MOVE.L  #$5E6D7C8B,4(SP)\n"
    "        RTS\n"
    "%_GOTO  MOVE.L  (SP)+,A0\n"
    "        MOVE.L  (SP)+,D0\n"
    "        ADD.L   D0,$7030\n"
    "        ADDQ.W  #1,$7034\n"
    "        JMP     (A0)\n"
    "        .END\n";

static void check_nested(uint32_t base) {
    (void)base;
    CHECK(r32(OUT) == 3373, "Depth: uplevel reads/writes at depth 1 and 2 gave %u, want 3373", r32(OUT));
    CHECK(r32(OUT + 4) == 720, "Fact(6) through a recursive nested procedure = %u, want 720", r32(OUT + 4));
    CHECK(r32(OUT + 8) == 10, "Sum(4), parent recursing through its nested function = %u, want 10", r32(OUT + 8));
    CHECK(r16(OUT + 12) == 60, "ExitTest(20): EXIT(enclosing) from a nested procedure left r = %u, want 60", r16(OUT + 12));
    CHECK(r16(OUT + 14) == 1016, "ExitTest(5): no EXIT taken, r = %u, want 1016", r16(OUT + 14));
    CHECK(r16(OUT + 16) == 0, "ExitTest(77): EXIT from two levels down left r = %u, want 0", r16(OUT + 16));
    CHECK(r16(OUT + 18) == 209, "GotoTest(7): non-local GOTO gave r = %u, want 209", r16(OUT + 18));
    CHECK(r32(OUT + 20) == 151008, "ProcParam(7): procedural parameters gave %u, want 151008", r32(OUT + 20));
    CHECK(r32(OUT + 24) == STACK, "stack not unwound after EXIT/GOTO out of nested procedures (SP=$%X)", r32(OUT + 24));
    CHECK(r32(OUT + 28) == 0xD3D3D3D3, "D3 clobbered ($%X)", r32(OUT + 28));
    CHECK(r32(OUT + 32) == 0xD7D7D7D7, "D7 clobbered ($%X)", r32(OUT + 32));
    CHECK(r32(OUT + 36) == 0x00A2A2A2, "A2 clobbered ($%X)", r32(OUT + 36));
    CHECK(r32(OUT + 40) == 0x00A4A4A4, "A4 clobbered ($%X)", r32(OUT + 40));
    /* One arrival per ExitTest call (its exit point) and one at label 9. */
    CHECK(r16(OUT + 0x34) == 4, "%%_GOTO ran %u times, want 4", r16(OUT + 0x34));
    CHECK(r32(OUT + 0x30) == (uint32_t)(4u * LSTSG_MARK), "%%_GOTO did not get the %%_LSTSG marker back ($%X)", r32(OUT + 0x30));
}

static void test_nested_procedures(void) {
    printf("test_nested_procedures\n");
    linker_t *lk = build(NEST_HARNESS, NEST_PASCAL);
    if (lk) run_both(lk, check_nested);
}

/* Nested procedures that share a name (the kernel's many `Recover`s): each
 * call must reach the one nested in its own parent, also when the parent's
 * name is 8 characters or longer and when one of them takes no parameters. */
static const char *RECOVER_PASCAL =
    "unit t; interface\n"
    "procedure Get_Resources(var errnum: integer);\n"
    "procedure Get_ProgInfo(var errnum: integer);\n"
    "procedure Make_SProcess(var errnum: integer);\n"
    "procedure DS_OPEN(var errnum: integer);\n"
    "implementation\n"
    "procedure Get_Resources;\n"
    "  procedure Recover(error: integer);\n"
    "  begin errnum := error; exit(Get_Resources) end;\n"
    "begin Recover(5); errnum := 99 end;\n"
    "procedure Get_ProgInfo;\n"
    "  procedure Recover(error: integer);\n"
    "  begin errnum := error + 100; exit(Get_ProgInfo) end;\n"
    "begin Recover(6); errnum := 98 end;\n"
    "procedure Make_SProcess;\n"
    "  procedure Recover;\n"
    "  begin errnum := 7 end;\n"
    "begin if errnum <> 0 then Recover end;\n"
    "procedure DS_OPEN;\n"
    "  procedure RECOVER(error: integer);\n"
    "  begin errnum := error end;\n"
    "begin RECOVER(1) end;\n"
    "end.\n";

static const char *RECOVER_HARNESS =
    "        .PROC   HARNESS\n"
    "        .REF    GET_RESOURCES,GET_PROGINFO,MAKE_SPROCESS,DS_OPEN\n"
    "        .DEF    %_GOTO,%_LSTSG\n"
    "        PEA     $7000\n"
    "        JSR     GET_RESOURCES\n"
    "        PEA     $7002\n"
    "        JSR     GET_PROGINFO\n"
    "        MOVE.W  #1,$7004\n"
    "        PEA     $7004\n"
    "        JSR     MAKE_SPROCESS\n"
    "        PEA     $7006\n"
    "        JSR     DS_OPEN\n"
    "        MOVE.L  SP,$7008\n"
    "DONE    BRA.S   DONE\n"
    /* What EXIT out of a nested procedure calls in the Pascal runtime. */
    "%_LSTSG CLR.L   4(SP)\n"
    "        RTS\n"
    "%_GOTO  MOVE.L  (SP)+,A0\n"
    "        ADDQ.L  #4,SP\n"
    "        JMP     (A0)\n"
    "        .END\n";

static void check_recover(uint32_t base) {
    (void)base;
    CHECK(r16(OUT) == 5, "Get_Resources: its own Recover(5) then EXIT left %u, want 5", r16(OUT));
    CHECK(r16(OUT + 2) == 106, "Get_ProgInfo: its own Recover(6) left %u, want 106", r16(OUT + 2));
    CHECK(r16(OUT + 4) == 7, "Make_SProcess: its parameterless Recover left %u, want 7", r16(OUT + 4));
    CHECK(r16(OUT + 6) == 1, "DS_OPEN: RECOVER(1) left %u, want 1", r16(OUT + 6));
    CHECK(r32(OUT + 8) == STACK, "stack not unwound after the Recover calls (SP=$%X)", r32(OUT + 8));
}

static void test_same_named_nested_procedures(void) {
    printf("test_same_named_nested_procedures\n");
    linker_t *lk = build(RECOVER_HARNESS, RECOVER_PASCAL);
    if (lk) run_both(lk, check_recover);
}

/* Exact encodings of the sequences Apple's compiler emits. */
static bool code_has(const codegen_t *cg, const uint8_t *seq, size_t n) {
    for (uint32_t i = 0; i + n <= cg->code_size; i += 2)
        if (memcmp(cg->code + i, seq, n) == 0) return true;
    return false;
}

/* compile_only: give a PROGRAM Apple's main-program preamble. */
static bool compile_only_main_program = false;

static codegen_t *compile_only(const char *src, parser_t *p) {
    parser_init(p, src, "unit");
    ast_node_t *ast = parser_parse(p);
    codegen_t *cg = calloc(1, sizeof(codegen_t));
    codegen_init(cg);
    static int global_top;
    global_top = 0;
    cg->apple_global_top = &global_top;
    cg->apple_unit_id = 1;
    cg->apple_main_program = compile_only_main_program;
    cg->apple_iu_number_of = test_iu_number_of;
    cg->apple_stack_probe = test_stack_probe;
    strncpy(cg->current_file, "unit", sizeof(cg->current_file) - 1);
    if (ast) codegen_generate(cg, ast);
    return cg;
}

static void test_nested_encodings(void) {
    printf("test_nested_encodings\n");
    parser_t p;
    codegen_t *cg = compile_only(NEST_PASCAL, &p);
    CHECK(cg->num_errors == 0, "%d codegen errors", cg->num_errors);
    /* Child called by its parent / by a sibling: MOVE.L A6,-(SP) / MOVE.L 8(A6),-(SP), then JSR d16(PC). */
    static const uint8_t parent_call[] = { 0x2F, 0x0E, 0x4E, 0xBA };
    static const uint8_t sibling_call[] = { 0x2F, 0x2E, 0x00, 0x08, 0x4E, 0xBA };
    /* Uplevel access two frames out: MOVEA.L 8(A6),A0 ; MOVEA.L 8(A0),A0. */
    static const uint8_t two_up[] = { 0x20, 0x6E, 0x00, 0x08, 0x20, 0x68, 0x00, 0x08 };
    /* EXIT(enclosing): MOVEA.L 8(A6),A0 ; MOVEA.L A0,A6 ; JMP d16(PC). */
    static const uint8_t exit_jump[] = { 0x20, 0x6E, 0x00, 0x08, 0x2C, 0x48, 0x4E, 0xFA };
    /* Epilogue of a procedure whose only argument is the static link. */
    static const uint8_t link_only_ret[] = { 0x4E, 0x5E, 0x2E, 0x9F, 0x4E, 0x75 };
    /* Call through a procedural parameter. */
    static const uint8_t param_call[] = { 0x20, 0x18, 0x67, 0x02, 0x2F, 0x00, 0x20, 0x50, 0x4E, 0x90 };
    /* Target prologue: CLR.L -(SP) ; JSR %_LSTSG ; MOVE.L (SP)+,d(A6). */
    static const uint8_t lstsg_a[] = { 0x42, 0xA7, 0x4E, 0xBA };
    CHECK(code_has(cg, parent_call, sizeof(parent_call)), "no MOVE.L A6,-(SP) static link push");
    CHECK(code_has(cg, sibling_call, sizeof(sibling_call)), "no MOVE.L 8(A6),-(SP) static link push");
    CHECK(code_has(cg, two_up, sizeof(two_up)), "no two-hop static chain walk");
    CHECK(code_has(cg, exit_jump, sizeof(exit_jump)), "no non-local EXIT jump sequence");
    CHECK(code_has(cg, link_only_ret, sizeof(link_only_ret)), "no UNLK ; MOVE.L (SP)+,(SP) ; RTS epilogue");
    CHECK(code_has(cg, param_call, sizeof(param_call)), "no call through a procedural parameter");
    CHECK(code_has(cg, lstsg_a, sizeof(lstsg_a)), "no %%_LSTSG prologue");
    /* Nested procedures are private: the six interface routines and the
     * two top-level helpers have plain names; a nested procedure, and a
     * place one jumps to, has a dotted name no other module can match. */
    int entries = 0, private_names = 0;
    for (int i = 0; i < cg->num_globals; i++) {
        if (cg->globals[i].is_const || cg->globals[i].is_external) continue;
        if (strchr(cg->globals[i].name, '.')) private_names++;
        else entries++;
    }
    CHECK(private_names > 0, "nested procedures have no linker names of their own");
    CHECK(entries == 8, "%d linker entry symbols, want 8 (nested procedures must stay private)", entries);
    codegen_free(cg);
    free(cg);
    parser_free(&p);
}

/* Constructs the Apple ABI cannot express must fail the compile. */
static void expect_compile_error(const char *what, const char *src) {
    parser_t p;
    codegen_t *cg = compile_only(src, &p);
    CHECK(cg->num_errors > 0, "%s compiled without an error", what);
    codegen_free(cg);
    free(cg);
    parser_free(&p);
}

static void test_nested_errors(void) {
    printf("test_nested_errors\n");
    expect_compile_error("EXIT of a procedure that does not enclose the caller",
        "unit t; interface implementation\n"
        "procedure A; begin end;\n"
        "procedure B; begin exit(A) end;\n"
        "end.\n");
    expect_compile_error("GOTO to an undeclared label",
        "unit t; interface implementation\n"
        "procedure A; begin goto 5 end;\n"
        "end.\n");
    expect_compile_error("GOTO into a FOR loop",
        "unit t; interface implementation\n"
        "procedure A; label 5; var i: integer;\n"
        "begin goto 5; for i := 1 to 3 do begin 5: i := i end end;\n"
        "end.\n");
    expect_compile_error("FORWARD nested procedure without a body",
        "unit t; interface implementation\n"
        "procedure A;\n"
        "  procedure N; forward;\n"
        "begin N end;\n"
        "end.\n");
    expect_compile_error("the address of a packed boolean array element",
        "unit t; interface implementation\n"
        "procedure Q(var b: boolean); begin end;\n"
        "procedure A; var m: packed array[0..7] of boolean; begin Q(m[1]) end;\n"
        "end.\n");
    expect_compile_error("an undeclared identifier",
        "unit t; interface implementation\n"
        "procedure A; var i: integer; begin i := nosuch end;\n"
        "end.\n");
    expect_compile_error("call to an undeclared procedure",
        "unit t; interface implementation\n"
        "procedure A; begin Nowhere(1) end;\n"
        "end.\n");
}

/* ---- sets, packed boolean arrays, WITH, FOR, constants, write ----------- */

static const char *DATA_PASCAL =
    "unit t; interface\n"
    "type wt = (i_o, ostimer, pipe_io, sem, act_call);\n"
    "     blk = set of wt;\n"
    "     bits = packed array[3..20] of boolean;\n"
    "     prec = ^rec;\n"
    "     rec = record a: integer; st: blk; d: 0..3; link: prec end;\n"
    "procedure SetOps(var o: integer; reasons: blk; c: char);\n"
    "procedure BitOps(var o: integer; var m: bits);\n"
    "procedure WithTemp(var o: integer; p: prec);\n"
    "procedure Loops(var o: longint);\n"
    "procedure K(var o: integer);\n"
    "implementation\n"
    "var g: integer;\n"
    "procedure SetOps;\n"
    "var s: blk; r: rec;\n"
    "begin\n"
    "  o := 0;\n"
    "  r.st := reasons;\n"
    "  s := r.st + [sem] - [i_o];\n"
    "  if pipe_io in s then o := o + 1;\n"
    "  if c in ['a'..'z', '_'] then o := o + 2;\n"
    "  if s = [pipe_io, sem] then o := o + 4;\n"
    "  if r.st * [i_o] <> [] then o := o + 8;\n"
    "  if [sem] <= s then o := o + 16;\n"
    "  if ostimer in s then o := o + 32\n"
    "end;\n"
    "procedure BitOps;\n"
    "var i: integer;\n"
    "begin\n"
    "  for i := 3 to 20 do m[i] := false;\n"
    "  m[3] := true; m[10] := true; m[11] := true; m[20] := true;\n"
    "  m[10] := false;\n"
    "  o := 0;\n"
    "  for i := 3 to 20 do if m[i] then o := o + i\n"
    "end;\n"
    "procedure WithTemp;\n"
    "begin\n"
    "  with p^ do begin\n"
    "    a := 7;\n"
    "    p := link;\n"
    "    a := a + 1\n"
    "  end;\n"
    "  o := p^.a\n"
    "end;\n"
    "procedure Loops;\n"
    "var w: wt;\n"
    "begin\n"
    "  o := 0;\n"
    "  for w := i_o to act_call do o := o + ord(w) + 1;\n"
    "  for g := 3 downto 1 do o := o * 10 + g\n"
    "end;\n"
    "procedure K;\n"
    "const K = 21;\n"
    "begin o := K end;\n"
    "end.\n";

static const char *DATA_HARNESS =
    "        .PROC   HARNESS\n"
    "        .REF    SETOPS,BITOPS,WITHTEMP,LOOPS,K\n"
    "        LEA     $7F00,A5\n"
    "        PEA     $7000\n"
    "        MOVE.W  #5,-(SP)\n"          /* [i_o, pipe_io]: a one-byte set in the low byte of its word */
    "        MOVE.W  #113,-(SP)\n"        /* 'q': an unpacked CHAR is a word */
    "        JSR     SETOPS\n"
    "        PEA     $7002\n"
    "        PEA     $7100\n"
    "        JSR     BITOPS\n"
    "        LEA     $7210,A0\n"
    "        MOVE.L  A0,$7204\n"          /* rec1.link := @rec2 */
    "        MOVE.W  #99,$7210\n"         /* rec2.a := 99 */
    "        PEA     $7004\n"
    "        PEA     $7200\n"
    "        JSR     WITHTEMP\n"
    "        PEA     $7008\n"
    "        JSR     LOOPS\n"
    "        PEA     $700C\n"
    "        JSR     K\n"
    "        MOVE.L  SP,$7010\n"
    "DONE    BRA.S   DONE\n"
    "        .END\n";

static void check_data(uint32_t base) {
    (void)base;
    CHECK(r16(OUT) == 31, "SetOps: set arithmetic and IN gave %u, want 31", r16(OUT));
    CHECK(r16(OUT + 2) == 34, "BitOps: packed boolean array reads gave %u, want 3+11+20", r16(OUT + 2));
    /* Apple's layout: element i is bit i%8 of byte i/8, counted from the low bound. */
    CHECK(r8(0x7100) == 0x01 && r8(0x7101) == 0x01 && r8(0x7102) == 0x02,
          "packed boolean array bytes are %02X %02X %02X, want 01 01 02", r8(0x7100), r8(0x7101), r8(0x7102));
    CHECK(r16(0x7200) == 8, "WITH p^ must keep addressing the first record after `p := link` (a = %u, want 8)", r16(0x7200));
    CHECK(r16(OUT + 4) == 99, "WithTemp: p^.a after the WITH = %u, want 99", r16(OUT + 4));
    CHECK(r16(0x7210) == 99, "WITH wrote through the reassigned pointer (rec2.a = %u)", r16(0x7210));
    CHECK(r32(OUT + 8) == 15321, "Loops: FOR over a byte variable and a global gave %u, want 15321", r32(OUT + 8));
    CHECK(r16(OUT + 12) == 21, "a local CONST named like its procedure read as %u, want 21", r16(OUT + 12));
    CHECK(r32(OUT + 16) == STACK, "stack not balanced (SP=$%X)", r32(OUT + 16));
}

static void test_sets_bits_with_for(void) {
    printf("test_sets_bits_with_for\n");
    linker_t *lk = build(DATA_HARNESS, DATA_PASCAL);
    if (lk) run_both(lk, check_data);
}

/* writeln as Apple's SYSTEM_ERROR compiles it: output file pointer from
 * 12(A5); a string with width 0; an integer as a long with width 8. */
static void test_write_encoding(void) {
    printf("test_write_encoding\n");
    parser_t p;
    codegen_t *cg = compile_only(
        "unit t; interface implementation\n"
        "procedure W(n: integer);\n"
        "begin writeln('abc', n) end;\n"
        "end.\n", &p);
    CHECK(cg->num_errors == 0, "%d codegen errors", cg->num_errors);
    static const uint8_t str_tail[] = { 0x2F, 0x08, 0x42, 0x67, 0x4E, 0xBA };              /* push addr ; CLR.W -(SP) ; JSR */
    static const uint8_t int_seq[] = { 0x48, 0xC0, 0x2F, 0x00, 0x3F, 0x3C, 0x00, 0x08, 0x4E, 0xBA };
    static const uint8_t ln_seq[] = { 0x2F, 0x2D, 0x00, 0x0C, 0x4E, 0xBA };
    CHECK(code_has(cg, str_tail, sizeof(str_tail)), "no %%W_STR call with width 0");
    CHECK(code_has(cg, int_seq, sizeof(int_seq)), "no %%W_I call with a long value and width 8");
    CHECK(code_has(cg, ln_seq, sizeof(ln_seq)), "no MOVE.L 12(A5),-(SP) ; JSR %%W_LN");
    bool has_wstr = false, has_wi = false, has_wln = false;
    for (int i = 0; i < cg->num_relocs; i++) {
        if (strcmp(cg->relocs[i].symbol, "%W_STR") == 0) has_wstr = true;
        if (strcmp(cg->relocs[i].symbol, "%W_I") == 0) has_wi = true;
        if (strcmp(cg->relocs[i].symbol, "%W_LN") == 0) has_wln = true;
    }
    CHECK(has_wstr && has_wi && has_wln, "write did not reference %%W_STR, %%W_I and %%W_LN");
    codegen_free(cg);
    free(cg);
    parser_free(&p);
}

/* ---- milestone 2: kernel-sized programs --------------------------------- */

static const char *M2_PASCAL =
    "unit t; interface\n"
    "type flags = array[1..3] of boolean;\n"
    "     pk = packed record a: integer; b: -128..127; c: 0..255 end;\n"
    "     s32 = string[32];\n"
    "     link = record fwd, bkwd: integer end;\n"
    "function Fwd(current: link): longint;\n"
    "function UseFwd(seed: integer): longint;\n"
    "function LDiv(a, b: longint): longint;\n"
    "function LMod(a, b: longint): longint;\n"
    "function LMul(a, b: longint): longint;\n"
    "function Ops(x, y: integer; l, m: longint): longint;\n"
    "function NotElem(i: integer): integer;\n"
    "function Sizes(which: integer): integer;\n"
    "function LongName(start_value: integer): integer;\n"
    "function ListGap: longint;\n"
    "implementation\n"
    "function Fwd; begin Fwd := current.fwd + 1000 end;\n"
    "function UseFwd;\n"
    "var l: link;\n"
    "begin l.fwd := seed; l.bkwd := 99; UseFwd := Fwd(l) end;\n"
    "function LDiv; begin LDiv := a div b end;\n"
    "function LMod; begin LMod := a mod b end;\n"
    "function LMul; begin LMul := a * b end;\n"
    "function Ops;\n"
    "var r: longint;\n"
    "begin\n"
    "  r := 0;\n"
    "  if x + 5 = 12 then r := r + 1;\n"
    "  if x - 300 < 0 then r := r + 2;\n"
    "  if l + 100000 = 100007 then r := r + 4;\n"
    "  if l > 1000 then r := r + 8;\n"
    "  if x + y = 10 then r := r + 16;\n"
    "  if l - m = 4 then r := r + 32;\n"
    "  if x <= y then r := r + 64;\n"
    "  if y <> 0 then r := r + 128;\n"
    "  Ops := r\n"
    "end;\n"
    "function NotElem;\n"
    "var done: flags;\n"
    "begin\n"
    "  done[1] := true; done[2] := false; done[3] := true;\n"
    "  if not done[i] then NotElem := 1 else NotElem := 0\n"
    "end;\n"
    "function Sizes;\n"
    "begin if which = 0 then Sizes := sizeof(pk) else Sizes := sizeof(s32) end;\n"
    "function LongName;\n"
    "var left_sort_ptr: integer;\n"
    "begin left_sort_ptr := start_value; LongName := left_sort_pointer + 1 end;\n"
    "function ListGap;\n"
    "var himem, lomem: longint;\n"
    "begin ListGap := ord4(@lomem) - ord4(@himem) end;\n"
    "end.\n";

static const char *M2_HARNESS =
    "        .PROC   HARNESS\n"
    "        .REF    LDIV,LMOD,LMUL,OPS,NOTELEM,SIZES,LONGNAME,LISTGAP,FWD,USEFWD\n"
    /* A 4-byte record by value is the record itself on the stack, as Apple's callers push it. */
    "        CLR.L   -(SP)\n"
    "        MOVE.L  #$00050063,-(SP)\n"
    "        JSR     FWD\n"
    "        MOVE.L  (SP)+,$7024\n"
    "        CLR.L   -(SP)\n"
    "        MOVE.W  #7,-(SP)\n"
    "        JSR     USEFWD\n"
    "        MOVE.L  (SP)+,$7028\n"
    "        CLR.L   -(SP)\n"
    "        MOVE.L  #-7,-(SP)\n"
    "        MOVE.L  #2,-(SP)\n"
    "        JSR     LDIV\n"
    "        MOVE.L  (SP)+,$7000\n"
    "        CLR.L   -(SP)\n"
    "        MOVE.L  #-7,-(SP)\n"
    "        MOVE.L  #2,-(SP)\n"
    "        JSR     LMOD\n"
    "        MOVE.L  (SP)+,$7004\n"
    "        CLR.L   -(SP)\n"
    "        MOVE.L  #100000,-(SP)\n"
    "        MOVE.L  #-3,-(SP)\n"
    "        JSR     LMUL\n"
    "        MOVE.L  (SP)+,$7008\n"
    "        CLR.L   -(SP)\n"
    "        MOVE.W  #7,-(SP)\n"
    "        MOVE.W  #3,-(SP)\n"
    "        MOVE.L  #7,-(SP)\n"
    "        MOVE.L  #3,-(SP)\n"
    "        JSR     OPS\n"
    "        MOVE.L  (SP)+,$700C\n"
    "        CLR.W   -(SP)\n"
    "        MOVE.W  #1,-(SP)\n"
    "        JSR     NOTELEM\n"
    "        MOVE.W  (SP)+,$7010\n"
    "        CLR.W   -(SP)\n"
    "        MOVE.W  #2,-(SP)\n"
    "        JSR     NOTELEM\n"
    "        MOVE.W  (SP)+,$7012\n"
    "        CLR.W   -(SP)\n"
    "        CLR.W   -(SP)\n"
    "        JSR     SIZES\n"
    "        MOVE.W  (SP)+,$7014\n"
    "        CLR.W   -(SP)\n"
    "        MOVE.W  #1,-(SP)\n"
    "        JSR     SIZES\n"
    "        MOVE.W  (SP)+,$7016\n"
    "        CLR.W   -(SP)\n"
    "        MOVE.W  #41,-(SP)\n"
    "        JSR     LONGNAME\n"
    "        MOVE.W  (SP)+,$7018\n"
    "        CLR.L   -(SP)\n"
    "        JSR     LISTGAP\n"
    "        MOVE.L  (SP)+,$701C\n"
    "        MOVE.L  SP,$7020\n"
    "DONE    BRA.S   DONE\n"
    "        .END\n";

static void check_m2(uint32_t base) {
    (void)base;
    CHECK(r32(OUT) == (uint32_t)-3, "-7 div 2 = %d, want -3 (signed, truncating)", (int32_t)r32(OUT));
    CHECK(r32(OUT + 4) == (uint32_t)-1, "-7 mod 2 = %d, want -1", (int32_t)r32(OUT + 4));
    CHECK(r32(OUT + 8) == (uint32_t)-300000, "100000 * -3 = %d, want -300000", (int32_t)r32(OUT + 8));
    CHECK(r32(OUT + 12) == 183, "operand forms: result %u, want 183", r32(OUT + 12));
    CHECK(r16(OUT + 16) == 0, "not done[1] (true) must be false");
    CHECK(r16(OUT + 18) == 1, "not done[2] (false) must be true");
    CHECK(r16(OUT + 20) == 4, "sizeof(packed record integer, -128..127, 0..255) = %d, want 4", r16(OUT + 20));
    CHECK(r16(OUT + 22) == 34, "sizeof(string[32]) = %d, want 34", r16(OUT + 22));
    CHECK(r16(OUT + 24) == 42, "left_sort_pointer must name left_sort_ptr (8 significant characters)");
    CHECK(r32(OUT + 28) == 4, "@lomem - @himem = %d, want 4: `himem, lomem` places the last name first",
          (int32_t)r32(OUT + 28));
    CHECK(r32(OUT + 32) == STACK, "stack not balanced (SP=$%X)", r32(OUT + 32));
    CHECK(r32(OUT + 36) == 1005, "callee read a by-value 4-byte record as %d, want 1005", (int32_t)r32(OUT + 36));
    CHECK(r32(OUT + 40) == 1007, "caller passed a by-value 4-byte record: got %d, want 1007", (int32_t)r32(OUT + 40));
}

static void test_kernel_codegen_semantics(void) {
    printf("test_kernel_codegen_semantics\n");
    linker_t *lk = build(M2_HARNESS, M2_PASCAL);
    if (lk) run_both(lk, check_m2);
}

static void test_operand_encodings(void) {
    printf("test_operand_encodings\n");
    parser_t p;
    codegen_t *cg = compile_only(
        "unit t; interface implementation\n"
        "function F(x, y: integer; l: longint): longint;\n"
        "begin\n"
        "  if x + 5 = y then F := l + 100 else F := l div 3\n"
        "end;\n"
        "end.\n", &p);
    CHECK(cg->num_errors == 0, "%d codegen errors", cg->num_errors);
    static const uint8_t addq[] = { 0x5A, 0x40 };                           /* ADDQ.W #5,D0 */
    static const uint8_t moveq_add[] = { 0x72, 0x64, 0xD0, 0x81 };          /* MOVEQ #100,D1 ; ADD.L D1,D0 */
    static const uint8_t div_call[] = { 0x2F, 0x02, 0x2F, 0x00, 0x4E, 0xBA };   /* push D2, D0 ; JSR */
    CHECK(code_has(cg, addq, sizeof(addq)), "x + 5 is not ADDQ.W #5,D0");
    CHECK(code_has(cg, moveq_add, sizeof(moveq_add)), "l + 100 is not MOVEQ #100,D1 ; ADD.L D1,D0");
    CHECK(code_has(cg, div_call, sizeof(div_call)), "l div 3 does not push both operands and call");
    bool cmp_mem = false, has_div = false;
    for (uint32_t i = 0; i + 4 <= cg->code_size; i += 2)                    /* CMP.W d16(A6),D0 */
        if (cg->code[i] == 0xB0 && cg->code[i + 1] == 0x6E) cmp_mem = true;
    for (int i = 0; i < cg->num_relocs; i++)
        if (strcmp(cg->relocs[i].symbol, "%I_DIV4") == 0) has_div = true;
    CHECK(cmp_mem, "`... = y` does not compare against y in memory");

    CHECK(has_div, "longint div does not reference %%I_DIV4");
    codegen_free(cg);
    free(cg);
    parser_free(&p);
}

static int global_offset(const codegen_t *cg, const char *name) {
    for (int i = 0; i < cg->num_globals; i++)
        if (strcasecmp(cg->globals[i].name, name) == 0) return cg->globals[i].offset;
    return 1;
}

static void test_unit_variable_layout(void) {
    printf("test_unit_variable_layout\n");
    parser_t p;
    /* The shape of SYSGLOBAL's first variables, whose offsets PASCALDEFS fixes. */
    codegen_t *cg = compile_only(
        "unit t; interface\n"
        "var pool: longint;\n"
        "    size: integer;\n"
        "    ptrs: array[1..8] of longint;\n"
        "    flag: boolean;\n"
        "    big: array[1..33] of integer;\n"
        "    ga, gb: integer;\n"
        "implementation\n"
        "var hidden: longint;\n"
        "end.\n", &p);
    CHECK(cg->num_errors == 0, "%d codegen errors", cg->num_errors);
    CHECK(global_offset(cg, "pool") == -4, "pool at %d, want -4", global_offset(cg, "pool"));
    CHECK(global_offset(cg, "size") == -6, "size at %d, want -6", global_offset(cg, "size"));
    CHECK(global_offset(cg, "ptrs") == -38, "ptrs at %d, want -38", global_offset(cg, "ptrs"));
    CHECK(global_offset(cg, "flag") == -39, "a one-byte variable takes the next byte: flag at %d, want -39",
          global_offset(cg, "flag"));
    CHECK(global_offset(cg, "big") == -106, "big at %d, want -106 (aligned after the byte)",
          global_offset(cg, "big"));
    CHECK(global_offset(cg, "gb") == -108 && global_offset(cg, "ga") == -110,
          "ga, gb at %d, %d; want -110, -108 (last name first)", global_offset(cg, "ga"), global_offset(cg, "gb"));
    CHECK(global_offset(cg, "hidden") == -114, "hidden at %d, want -114", global_offset(cg, "hidden"));
    bool private_ok = false;
    for (int i = 0; i < cg->num_globals; i++)
        if (strcasecmp(cg->globals[i].name, "hidden") == 0) private_ok = cg->globals[i].var_private;
    CHECK(private_ok, "an IMPLEMENTATION variable must be private to its unit");
    codegen_free(cg);
    free(cg);
    parser_free(&p);
}

static void test_main_program_preamble(void) {
    printf("test_main_program_preamble\n");
    parser_t p;
    compile_only_main_program = true;
    codegen_t *cg = compile_only(
        "program t;\n"
        "procedure Work; begin end;\n"
        "begin Work end.\n", &p);
    compile_only_main_program = false;
    CHECK(cg->num_errors == 0, "%d codegen errors", cg->num_errors);
    CHECK(cg->program_entry >= 0, "no program entry recorded");
    if (cg->program_entry >= 0) {
        const uint8_t *e = cg->code + cg->program_entry;
        /* JSR %_BEGIN ; LINK A6,#0 ; MOVEA.L (SP)+,A6 ; LINK A5,#0 ; SUBA.L 16(A5),SP ; JSR %_INIT */
        static const uint8_t body[] = { 0x4E, 0x56, 0x00, 0x00, 0x2C, 0x5F, 0x4E, 0x55, 0x00, 0x00,
                                        0x9F, 0xED, 0x00, 0x10, 0x4E, 0xBA };
        CHECK(e[0] == 0x4E && e[1] == 0xBA && memcmp(e + 4, body, sizeof(body)) == 0,
              "main program does not start with Apple's preamble");
        /* ... JSR %_TERM ; UNLK A5 ; JSR %_END ; RTS ; UNLK A6 ; RTS */
        const uint8_t *t = cg->code + cg->code_size - 16;
        CHECK(t[0] == 0x4E && t[1] == 0xBA && t[4] == 0x4E && t[5] == 0x5D && t[6] == 0x4E && t[7] == 0xBA &&
              t[10] == 0x4E && t[11] == 0x75 && t[12] == 0x4E && t[13] == 0x5E && t[14] == 0x4E && t[15] == 0x75,
              "main program does not end with Apple's postamble");
    }
    const char *want[] = { "%_BEGIN", "%_INIT", "%_TERM", "%_END" };
    for (int w = 0; w < 4; w++) {
        bool found = false;
        for (int i = 0; i < cg->num_relocs; i++)
            if (strcmp(cg->relocs[i].symbol, want[w]) == 0) found = true;
        CHECK(found, "main program does not call %s", want[w]);
    }
    codegen_free(cg);
    free(cg);
    parser_free(&p);
}

/* Two hand-built modules: a main program in the blank segment and a routine in segment "two". */
static linker_t *segmented_fixture(uint16_t far_opcode, const char *far_segment) {
    static const char *const order[] = { "", "two", NULL };
    linker_t *lk = calloc(1, sizeof(linker_t));
    linker_init(lk);
    lk->segmented = true;
    lk->segment_order = order;
    uint8_t main_code[20] = { 0x4E, 0xBA, 0, 0,                 /* 0: JSR FAR */
                              0x4E, 0xBA, 0, 0,                 /* 4: JSR NEAR */
                              (uint8_t)(far_opcode >> 8), (uint8_t)far_opcode, 0, 0,   /* 8: <op> FAR */
                              0x4E, 0x75,                       /* 12: RTS */
                              0x4E, 0x75,                       /* 14: NEAR */
                              0x4E, 0x71, 0x4E, 0x75 };         /* 16: DEAD */
    cg_symbol_t main_syms[2];
    memset(main_syms, 0, sizeof(main_syms));
    strcpy(main_syms[0].name, "NEAR"); main_syms[0].offset = 14;
    strcpy(main_syms[1].name, "DEAD"); main_syms[1].offset = 16;
    cg_reloc_t main_rels[3];
    memset(main_rels, 0, sizeof(main_rels));
    strcpy(main_rels[0].symbol, "FAR");  main_rels[0].offset = 2;
    strcpy(main_rels[1].symbol, "NEAR"); main_rels[1].offset = 6;
    strcpy(main_rels[2].symbol, "FAR");  main_rels[2].offset = 10;
    for (int i = 0; i < 3; i++) { main_rels[i].size = 2; main_rels[i].pc_relative = true; }
    uint8_t far_code[4] = { 0x4E, 0x71, 0x4E, 0x75 };
    cg_symbol_t far_sym;
    memset(&far_sym, 0, sizeof(far_sym));
    strcpy(far_sym.name, "FAR");
    link_piece_t main_pieces[3] = { { .start = 0, .end = 14 }, { .start = 14, .end = 16 }, { .start = 16, .end = 20 } };
    link_piece_t far_piece = { .start = 0, .end = 4 };
    snprintf(far_piece.seg, sizeof(far_piece.seg), "%s", far_segment);
    bool ok = linker_load_codegen(lk, "main", main_code, sizeof(main_code), main_syms, 2, main_rels, 3) &&
              linker_load_codegen(lk, "far", far_code, sizeof(far_code), &far_sym, 1, NULL, 0) &&
              linker_set_module_pieces(lk, 0, main_pieces, 3) && linker_set_module_pieces(lk, 1, &far_piece, 1);
    CHECK(ok, "segmented fixture did not load");
    lk->modules[0]->is_program = true;
    lk->modules[0]->program_entry_off = 0;
    return lk;
}

static void test_segmented_link(void) {
    printf("test_segmented_link\n");
    linker_t *lk = segmented_fixture(0x41FA, "two");        /* LEA FAR,A0 */
    bool ok = linker_link(lk);
    CHECK(ok, "segmented link failed (%d errors)", linker_get_error_count(lk));
    if (ok) {
        const uint8_t *c = lk->out_segs[0].code;
        int32_t jt1 = linker_jt_a5_offset(2, 1);
        CHECK(lk->num_out_segs == 2 && lk->out_segs[0].size == 16 && lk->out_segs[1].size == 4,
              "segments: %d of %u and %u bytes; want 2 of 16 (unreferenced routine dropped) and 4",
              lk->num_out_segs, lk->out_segs[0].size, lk->out_segs[1].size);
        CHECK(jt1 == 0x200 + 2 + 24 + 2 + 6, "jump-table entry 1 of a 2-segment program at %d(A5)", jt1);
        CHECK(linker_jt_a5_offset(24, 201) == 0x7DA,
              "Apple's 24-segment kernel calls entry 201 as JSR $7DA(A5); got $%X", linker_jt_a5_offset(24, 201));
        CHECK(c[0] == 0x4E && c[1] == 0xAD && (c[2] << 8 | c[3]) == jt1,
              "cross-segment call = %02X%02X %02X%02X, want JSR %d(A5)", c[0], c[1], c[2], c[3], jt1);
        CHECK(c[4] == 0x4E && c[5] == 0xBA && (c[6] << 8 | c[7]) == 8,
              "same-segment call = %02X%02X %02X%02X, want JSR 8(PC)", c[4], c[5], c[6], c[7]);
        CHECK(c[8] == 0x41 && c[9] == 0xED && (c[10] << 8 | c[11]) == jt1,
              "cross-segment address = %02X%02X %02X%02X, want LEA %d(A5),A0", c[8], c[9], c[10], c[11], jt1);
        CHECK(lk->num_jt == 2 && lk->jt[0].seg == 0 && lk->jt[0].offset == 0 &&
              lk->jt[1].seg == 1 && lk->jt[1].offset == 0,
              "jump table must be {main program, FAR}; has %d entries", lk->num_jt);
    }
    linker_free(lk);
    free(lk);

    lk = segmented_fixture(0x303A, "two");                  /* MOVE.W FAR(PC),D0: data cannot cross */
    CHECK(!linker_link(lk), "a data read from another segment must be a link error");
    linker_free(lk);
    free(lk);

    lk = segmented_fixture(0x41FA, "nowhere");
    CHECK(!linker_link(lk), "a segment missing from the segment order must be a link error");
    linker_free(lk);
    free(lk);
}

static void test_asm_apple_mode_fixes(void) {
    printf("test_asm_apple_mode_fixes\n");
    asm68k_t *as = assemble(
        "        .PROC   A\n"
        "        ANDI    #$DFFF,SR\n"        /* 0: 027C DFFF */
        "        ORI.W   #$0700,SR\n"        /* 4: 007C 0700 */
        "LOOP    SUBQ.W  #1,D0\n"            /* 8 */
        "        BNE.S   LOOP\n"             /* 10: 66FC */
        "        RTS\n"                      /* 12 */
        "        .PROC   B\n"
        "        NOP\n"                      /* 14 */
        "LOOP    SUBQ.W  #1,D1\n"            /* 16 */
        "        BNE.S   LOOP\n"             /* 18: 66FC */
        "        RTS\n"
        "        .END\n");
    CHECK(word_at(as, 0) == 0x027C && word_at(as, 2) == 0xDFFF, "ANDI #$DFFF,SR = %04X %04X, want 027C DFFF",
          word_at(as, 0), word_at(as, 2));
    CHECK(word_at(as, 4) == 0x007C && word_at(as, 6) == 0x0700, "ORI #$0700,SR = %04X %04X, want 007C 0700",
          word_at(as, 4), word_at(as, 6));
    CHECK(word_at(as, 10) == 0x66FC, "BNE.S LOOP in the first .PROC = %04X, want 66FC (its own LOOP)", word_at(as, 10));
    CHECK(word_at(as, 18) == 0x66FC, "BNE.S LOOP in the second .PROC = %04X, want 66FC (its own LOOP)", word_at(as, 18));
    asm68k_free(as);
    free(as);

    as = calloc(1, sizeof(asm68k_t));
    asm68k_init(as);
    bool ok = asm68k_assemble_string(as,
        "        .SEG    'one'\n"
        "        .PROC   A\n"
        "        BSR     HELPER\n"
        "        RTS\n"
        "        .SEG    'two'\n"
        "HELPER  RTS\n"
        "        .END\n", "asm");
    CHECK(!ok, "a branch into another .SEG must be an assembly error");
    asm68k_free(as);
    free(as);
}

/* ---- miscompiles found booting the kernel on Apple's disk -------------- */

static const char *M3_PASCAL =
    "unit t; interface\n"
    "type int1 = -128..127;\n"
    "     pint1 = ^int1;\n"
    "     name8 = packed array[1..8] of char;\n"
    "     str8 = string[8];\n"
    "     str2 = string[2];\n"
    "     ints = array[0..9] of integer;\n"
    "     pints = ^ints;\n"
    "     big = record a, b, c: integer end;\n"
    "     cell = packed record sz: -16..15; f1, f2, f3: boolean end;\n"
    "     outarr = array[0..15] of integer;\n"
    "procedure Run(var o: outarr; mid: pints; mark: pint1);\n"
    "implementation\n"
    /* FSDIR.Gobble's loop: a one-character literal compared with a char. */
    "function Scan(var path: str8): integer;\n"
    "var c: char; i: integer; more: boolean;\n"
    "begin\n"
    "  i := 1; c := path[i]; more := true;\n"
    "  while (c <> '-') and (c <> '+') and more do\n"
    "  begin i := i + 1; more := i <= length(path); if more then c := path[i] end;\n"
    "  Scan := i\n"
    "end;\n"
    "function Upper(s: str8): integer;\n"
    "begin s[1] := 'Z'; s[0] := chr(1); Upper := ord(s[1]) end;\n"
    "function Sum(r: big): integer;\n"
    "begin r.a := r.a + 100; Sum := r.a + r.b + r.c end;\n"
    "function Minus5: int1;\n"
    "begin Minus5 := -5 end;\n"
    "function CountUp(n: integer): integer;\n"
    "var i, s: integer;\n"
    "begin s := 0; for i := n to 32767 do s := s + 1; CountUp := s end;\n"
    "procedure Run;\n"
    "var s: str8; two: str2; guard: integer; a, b: name8; r: big; c: cell; i: integer;\n"
    "begin\n"
    "  s := 'ab-cd'; o[0] := Scan(s);\n"
    "  i := 2; o[1] := mid^[-i];\n"
    "  guard := 7; two := 'XX'; o[2] := length(two) * 256 + ord(two[2]) - guard;\n"
    "  a := 'ABCDEFGH'; b := a;\n"
    "  if a = b then o[3] := 1 else o[3] := 0;\n"
    "  b[8] := 'X';\n"
    "  if a = b then o[4] := 1 else o[4] := 0;\n"
    "  if a <> b then o[5] := 1 else o[5] := 0;\n"
    "  if mark^ = -123 then o[6] := 1 else o[6] := 0;\n"
    "  c.f1 := true; c.sz := -3; c.f3 := true; o[7] := c.sz;\n"
    "  s := 'hello'; o[8] := Upper(s); o[9] := ord(s[1]) * 256 + length(s);\n"
    "  r.a := 1; r.b := 2; r.c := 3; o[10] := Sum(r); o[11] := r.a;\n"
    "  o[12] := Minus5;\n"
    "  o[13] := CountUp(32760);\n"
    "  if a = 'ABCDEFGH' then o[14] := 1 else o[14] := 0\n"
    "end;\n"
    "end.\n";

static const char *M3_HARNESS =
    "        .PROC   HARNESS\n"
    "        .REF    RUN\n"
    "        MOVE.W  #4242,$7810\n"       /* mid^[-2], two words below $7814 */
    "        MOVE.B  #$85,$7830\n"        /* -123 as a byte */
    "        PEA     $7000\n"
    "        PEA     $7814\n"
    "        PEA     $7830\n"
    "        JSR     RUN\n"
    "        MOVE.L  SP,$7020\n"
    "DONE    BRA.S   DONE\n"
    "        .END\n";

static void check_m3(uint32_t base) {
    (void)base;
    CHECK(r16(OUT) == 3, "scan for '-' in 'ab-cd' stopped at %d, want 3 (a 1-char literal is a char)", (int16_t)r16(OUT));
    CHECK(r16(OUT + 2) == 4242, "a^[-2] = %d, want 4242 (the index is signed)", (int16_t)r16(OUT + 2));
    CHECK(r16(OUT + 4) == 2 * 256 + 'X' - 7, "string[2] := 'XX' gave %d (a 4-byte string is still copied)", (int16_t)r16(OUT + 4));
    CHECK(r16(OUT + 6) == 1, "equal PACKED ARRAY OF CHAR compared unequal");
    CHECK(r16(OUT + 8) == 0, "PACKED ARRAYs differing in the last char compared equal");
    CHECK(r16(OUT + 10) == 1, "<> of differing PACKED ARRAYs is false");
    CHECK(r16(OUT + 12) == 1, "p^ = -123 through ^int1 is false (the byte is signed)");
    CHECK((int16_t)r16(OUT + 14) == -3, "5-bit field -16..15 read back %d, want -3", (int16_t)r16(OUT + 14));
    CHECK(r16(OUT + 16) == 'Z', "callee's own copy of a string parameter reads %d", r16(OUT + 16));
    CHECK(r16(OUT + 18) == 'h' * 256 + 5, "callee changed the caller's string passed by value (%04X)", r16(OUT + 18));
    CHECK(r16(OUT + 20) == 106, "record by value: callee computed %d, want 106", (int16_t)r16(OUT + 20));
    CHECK(r16(OUT + 22) == 1, "callee changed the caller's record passed by value (%d)", (int16_t)r16(OUT + 22));
    CHECK((int16_t)r16(OUT + 24) == -5, "int1 function result %d, want -5", (int16_t)r16(OUT + 24));
    CHECK(r16(OUT + 26) == 8, "FOR 32760 TO 32767 ran %d times, want 8", (int16_t)r16(OUT + 26));
    CHECK(r16(OUT + 28) == 1, "PACKED ARRAY OF CHAR = literal of its length is false");
    CHECK(r32(OUT + 32) == STACK, "stack not balanced (SP=$%X)", r32(OUT + 32));
}

static void test_boot_miscompiles(void) {
    printf("test_boot_miscompiles\n");
    linker_t *lk = build(M3_HARNESS, M3_PASCAL);
    if (lk) run_both(lk, check_m3);

    /* Apple's prologue for a by-value string[32]: MOVEA.L 8(A6),A0; LEA
     * -34(A6),A1; MOVEQ #8,D0; MOVE.L (A0)+,(A1)+; SUBQ.W #1,D0; BGT; MOVE.W. */
    parser_t p;
    codegen_t *cg = compile_only(
        "unit t; interface implementation\n"
        "type e_name = string[32];\n"
        "procedure P(n: e_name); begin end;\n"
        "end.\n", &p);
    static const uint8_t copy[] = { 0x20, 0x6E, 0x00, 0x08, 0x43, 0xEE, 0xFF, 0xDE, 0x70, 0x08,
                                    0x22, 0xD8, 0x53, 0x40, 0x6E, 0xFA, 0x32, 0xD8 };
    CHECK(cg->num_errors == 0, "%d codegen errors", cg->num_errors);
    CHECK(code_has(cg, copy, sizeof(copy)), "a by-value string[32] is not copied into the frame the way Apple does");
    codegen_free(cg);
    free(cg);
    parser_free(&p);

    expect_compile_error("ordering comparison of strings",
        "unit t; interface implementation\n"
        "function F(var a, b: string[8]): boolean; begin F := a < b end;\n"
        "end.\n");
    expect_compile_error("comparison of arrays of different sizes",
        "unit t; interface implementation\n"
        "type n4 = packed array[1..4] of char; n8 = packed array[1..8] of char;\n"
        "function F(var a: n4; var b: n8): boolean; begin F := a = b end;\n"
        "end.\n");
    expect_compile_error("one name for two enum constants with different values",
        "unit t; interface implementation\n"
        "type c1 = (red, green); c2 = (green, blue);\n"
        "end.\n");
}

static void test_asm_boot_fixes(void) {
    printf("test_asm_boot_fixes\n");
    asm68k_t *as = assemble(
        "A7_FIELD .EQU   66\n"
        "        .PROC   A\n"
        "        CMP.L   #1,24(A6)\n"        /* 0: 0CAE 0000 0001 0018 */
        "        MOVE.L  A2,A7_FIELD(SP)\n"  /* 8: 2F4A 0042 */
        "        MOVEM.L (SP)+,A0\n"         /* 12: 4CDF 0100 */
        "        ADD.W   #400,(A0)\n"        /* 16: 0650 0190 */
        "        RTS\n"
        "        .END\n");
    CHECK(word_at(as, 0) == 0x0CAE && word_at(as, 4) == 0x0001 && word_at(as, 6) == 0x0018,
          "CMP.L #1,24(A6) = %04X .. %04X %04X, want CMPI.L (UNPACKCODE's version check)",
          word_at(as, 0), word_at(as, 4), word_at(as, 6));
    CHECK(word_at(as, 8) == 0x2F4A && word_at(as, 10) == 0x0042,
          "MOVE.L A2,A7_FIELD(SP) = %04X %04X, want 2F4A 0042 (a name starting with A7 is not A7)",
          word_at(as, 8), word_at(as, 10));
    CHECK(word_at(as, 12) == 0x4CDF && word_at(as, 14) == 0x0100,
          "MOVEM.L (SP)+,A0 = %04X %04X, want 4CDF 0100", word_at(as, 12), word_at(as, 14));
    CHECK(word_at(as, 16) == 0x0650 && word_at(as, 18) == 0x0190,
          "ADD.W #400,(A0) = %04X %04X, want ADDI.W", word_at(as, 16), word_at(as, 18));
    asm68k_free(as);
    free(as);

    as = calloc(1, sizeof(asm68k_t));
    asm68k_init(as);
    bool ok = asm68k_assemble_string(as,
        "        .PROC   A\n"
        "        CMP.W   (A0),(A1)\n"
        "        .END\n", "asm");
    CHECK(!ok, "CMP between two memory operands must be an assembly error");
    asm68k_free(as);
    free(as);
}

/* Apple's assembler: `0(An)` is `(An)` and `MOVE #0` is `CLR`, when the
 * zero is known where it is used (drivers' assembly, byte for byte). */
static void test_asm_zero_folds(void) {
    printf("test_asm_zero_folds\n");
    asm68k_t *as = assemble(
        "STATUS  .EQU    0\n"
        "IDLING  .EQU    0\n"
        "        .PROC   A\n"
        "        MOVE.B  #9,STATUS(A2)\n"   /* 0: 14BC 0009 */
        "        MOVE.B  #IDLING,25(A3)\n"  /* 4: 422B 0019 */
        "        MOVE.B  #0,D2\n"           /* 8: 4202 */
        "        MOVEP.W 0(A0),D1\n"        /* 10: 0308 0000 */
        "        MOVE.W  #LATER,D0\n"       /* 14: 303C 0000 */
        "        TST.B   LATER(A1)\n"       /* 18: 4A29 0000 */
        "        MOVE.L  #0,A1\n"           /* 22: 227C 0000 0000 */
        "        RTS\n"                     /* 28 */
        "LATER   .EQU    0\n"
        "        .END\n");
    CHECK(word_at(as, 0) == 0x14BC && word_at(as, 2) == 0x0009,
          "MOVE.B #9,0(A2) = %04X %04X, want 14BC 0009", word_at(as, 0), word_at(as, 2));
    CHECK(word_at(as, 4) == 0x422B && word_at(as, 6) == 0x0019,
          "MOVE.B #0,25(A3) = %04X %04X, want CLR.B 422B 0019", word_at(as, 4), word_at(as, 6));
    CHECK(word_at(as, 8) == 0x4202, "MOVE.B #0,D2 = %04X, want CLR.B D2 4202", word_at(as, 8));
    CHECK(word_at(as, 10) == 0x0308 && word_at(as, 12) == 0x0000,
          "MOVEP.W 0(A0),D1 = %04X %04X, want 0308 0000 (no (An) form)", word_at(as, 10), word_at(as, 12));
    CHECK(word_at(as, 14) == 0x303C && word_at(as, 16) == 0x0000,
          "MOVE.W #LATER,D0 = %04X, a zero defined further down keeps the long form", word_at(as, 14));
    CHECK(word_at(as, 18) == 0x4A29 && word_at(as, 20) == 0x0000,
          "TST.B LATER(A1) = %04X, a zero defined further down keeps d16(An)", word_at(as, 18));
    CHECK(word_at(as, 22) == 0x227C, "MOVE.L #0,A1 = %04X, want MOVEA (CLR has no An form)", word_at(as, 22));
    CHECK(word_at(as, 28) == 0x4E75, "RTS at 28, got %04X: the two passes disagreed on sizes", word_at(as, 28));
    asm68k_free(as);
    free(as);
}

/* What Apple's assembler makes of LIBHW's DRIVERS (our output is byte for
 * byte the code in Apple's system.lld): expressions left to right with
 * `|` and `<...>`, quick and short forms, `*+n` branches, nested .IF. */
static void test_asm_apple_assembler_rules(void) {
    printf("test_asm_apple_assembler_rules\n");
    asm68k_t *as = assemble(
        "ALARMS  .EQU    3\n"
        "BASE    .EQU    $CC0000\n"
        "ODD     .EQU    BASE+5\n"
        "EVEN    .EQU    ODD|1+1\n"              /* (ODD|1)+1 = $CC0006 */
        "AFTER   .EQU    EVEN+<ALARMS+1*4>\n"    /* +(3+1)*4 = $CC0016 */
        "VEC     .EQU    $64\n"
        "        .MACRO  TAIL\n"
        "        .IF     %1 = 0\n"
        "        RTS\n"
        "        .ELSE\n"
        "          .IF   %1 = 4\n"
        "          NOP\n"
        "          .ELSE\n"
        "          TRAP  #1\n"
        "          .ENDC\n"
        "        .ENDC\n"
        "        .ENDM\n"
        "        .PROC   A\n"
        "        ADD.L   #1,AFTER\n"        /* 0: 52B9 00CC 0016 */
        "        MOVE.L  A0,VEC\n"          /* 6: 21C8 0064 */
        "        CMP.B   #$80,D0\n"         /* 10: 0C00 0080 */
        "        MOVE.L  #50,D1\n"          /* 14: 7232 */
        "        SUB.W   #2,D0\n"           /* 16: 5540 */
        "        BNE.S   *+6\n"             /* 18: 6604 */
        "        JSR     TABLE\n"           /* 20: 4EBA .... */
        "        LEA     TABLE-2,A0\n"      /* 24: 41FA 0004 */
        "        TAIL    0\n"               /* 28: 4E75 only */
        "TABLE   .WORD   7\n"               /* 30 */
        "        BLO.S   TABLE\n"           /* 32: 6500 FFFC */
        "        .END\n");
    CHECK(word_at(as, 0) == 0x52B9 && word_at(as, 2) == 0x00CC && word_at(as, 4) == 0x0016,
          "ADD.L #1,AFTER = %04X %04X %04X, want ADDQ.L to $CC0016 (left-to-right, | and <>)",
          word_at(as, 0), word_at(as, 2), word_at(as, 4));
    CHECK(word_at(as, 6) == 0x21C8 && word_at(as, 8) == 0x0064,
          "MOVE.L A0,VEC = %04X %04X, want 21C8 0064 (absolute short)", word_at(as, 6), word_at(as, 8));
    CHECK(word_at(as, 10) == 0x0C00 && word_at(as, 12) == 0x0080,
          "CMP.B #$80,D0 = %04X, want CMPI 0C00 0080", word_at(as, 10));
    CHECK(word_at(as, 14) == 0x7232, "MOVE.L #50,D1 = %04X, want MOVEQ 7232", word_at(as, 14));
    CHECK(word_at(as, 16) == 0x5540, "SUB.W #2,D0 = %04X, want SUBQ 5540", word_at(as, 16));
    CHECK(word_at(as, 18) == 0x6604, "BNE.S *+6 = %04X, want 6604", word_at(as, 18));
    CHECK(word_at(as, 24) == 0x41FA && word_at(as, 26) == 0x0002,
          "LEA TABLE-2,A0 = %04X %04X, want 41FA 0002 (d16(PC) to TABLE-2)", word_at(as, 24), word_at(as, 26));
    CHECK(word_at(as, 28) == 0x4E75 && word_at(as, 30) == 0x0007,
          "TAIL 0 = %04X then %04X, want RTS alone: a nested .ELSE in a skipped region stays skipped",
          word_at(as, 28), word_at(as, 30));
    CHECK(word_at(as, 32) == 0x6500 && word_at(as, 34) == 0xFFFC,
          "BLO.S TABLE = %04X %04X, want the word form 6500 FFFC", word_at(as, 32), word_at(as, 34));
    asm68k_free(as);
    free(as);
}

/* Apple's linker treats each .PROC as a module: a driver gets only the
 * library routines it calls (system.cd_Modem A has %_RCHCK-free OSINTPASLIB). */
static void test_pic_link_drops_unreferenced_procedures(void) {
    printf("test_pic_link_drops_unreferenced_procedures\n");
    const char *entry =
        "        .PROC   ENTRY\n"
        "        .REF    USED\n"
        "        JSR     USED\n"
        "        RTS\n"
        "        .END\n";
    /* DEAD needs a symbol nobody defines; linking it would be an error. */
    const char *lib =
        "        .PROC   DEAD\n"            /* 0..6 */
        "        .REF    MISSING\n"
        "        JSR     MISSING\n"
        "        RTS\n"
        "        .PROC   USED\n"            /* 6..10 */
        "        MOVEQ   #7,D0\n"
        "        RTS\n"
        "        .PROC   DEAD2\n"           /* 10.. */
        "        NOP\n"
        "        NOP\n"
        "        RTS\n"
        "        .END\n";
    const char *prog = "program main;\nbegin\nend.\n";
    linker_t *lk = calloc(1, sizeof(linker_t));
    linker_init(lk);
    bool ok = load_asm(lk, "entry", entry) && load_asm(lk, "lib", lib) &&
              load_pascal(lk, "main", prog);
    link_piece_t pieces[3] = { { .start = 0, .end = 6 }, { .start = 6, .end = 10 }, { .start = 10, .end = 16 } };
    ok = ok && linker_set_module_pieces(lk, 1, pieces, 3) && linker_link(lk);
    CHECK(ok, "link failed (%d errors): an unreferenced procedure's externals must not matter",
          linker_get_error_count(lk));
    if (ok) {
        uint32_t size = 0;
        const uint8_t *out = linker_get_output(lk, &size);
        int16_t disp = (int16_t)(out[2] << 8 | out[3]);
        CHECK(2 + disp == 6 && out[6] == 0x70 && out[7] == 0x07,
              "JSR USED lands at %d, want 6 (USED moved up over DEAD)", 2 + disp);
        bool has_dead2 = false;
        for (uint32_t i = 0; i + 3 < size; i += 2)
            if (out[i] == 0x4E && out[i + 1] == 0x71 && out[i + 2] == 0x4E && out[i + 3] == 0x71)
                has_dead2 = true;
        CHECK(!has_dead2, "unreferenced procedure DEAD2 must not be linked");
    }
    linker_free(lk);
    free(lk);

    /* An empty module (OSINTPASLIB's %_TERM in the OS configuration) gives
     * its entry an address and links nothing: the call lands right after
     * the last code before it, not in the module that follows. */
    lk = calloc(1, sizeof(linker_t));
    linker_init(lk);
    cg_symbol_t term;
    memset(&term, 0, sizeof(term));
    strcpy(term.name, "USED");
    term.is_global = true;
    const char *follower = "        .PROC   FOLLOWER\n        NOP\n        NOP\n        RTS\n        .END\n";
    ok = load_asm(lk, "entry", entry) && linker_load_codegen(lk, "lib#USED", NULL, 0, &term, 1, NULL, 0) &&
         load_asm(lk, "follower", follower) && load_pascal(lk, "main", prog) && linker_link(lk);
    CHECK(ok, "link with an empty module failed (%d errors)", linker_get_error_count(lk));
    if (ok) {
        uint32_t size = 0;
        const uint8_t *out = linker_get_output(lk, &size);
        int16_t disp = (int16_t)(out[2] << 8 | out[3]);
        CHECK(2 + disp == 6, "JSR to the empty module's entry lands at %d, want 6 (end of ENTRY)", 2 + disp);
        bool has_follower = false;
        for (uint32_t i = 0; i + 3 < size; i += 2)
            if (out[i] == 0x4E && out[i + 1] == 0x71 && out[i + 2] == 0x4E && out[i + 3] == 0x71)
                has_follower = true;
        CHECK(!has_follower, "the module after an empty one must not be linked for it");
    }
    linker_free(lk);
    free(lk);

    /* Without the split the module is one piece and DEAD's reference counts. */
    lk = calloc(1, sizeof(linker_t));
    linker_init(lk);
    ok = load_asm(lk, "entry", entry) && load_asm(lk, "lib", lib) &&
         load_pascal(lk, "main", prog);
    CHECK(ok, "loading modules failed");
    CHECK(!linker_link(lk) && linker_get_error_count(lk) > 0,
          "an unresolved external in linked code must fail the link");
    linker_free(lk);
    free(lk);
}

/* Loader FINDMAINENTRY: `aseg[numbsegs+1]` with a longint index and a
 * 12-byte element is MULS #12 on the index's low word in Apple's loader. */
static void test_longint_index_odd_element(void) {
    printf("test_longint_index_odd_element\n");
    parser_t p;
    codegen_t *cg = compile_only(
        "unit t; interface implementation\n"
        "type seg = record a, b, c: longint end;\n"
        "     tab = array[1..48] of seg;\n"
        "function F(var t: tab; n: longint): longint; begin F := t[n+1].c end;\n"
        "end.\n", &p);
    static const uint8_t muls[] = { 0xC1, 0xFC, 0x00, 0x0C };
    CHECK(cg->num_errors == 0, "%d codegen errors", cg->num_errors);
    CHECK(code_has(cg, muls, sizeof(muls)), "a longint index into 12-byte elements must use MULS #12");
    codegen_free(cg);
    free(cg);
    parser_free(&p);
}

/* Size: operands go straight from memory to where they are needed, the
 * way Apple's compiler writes them (the boot loader has to fit 29 blocks). */
static void test_size_peepholes(void) {
    printf("test_size_peepholes\n");
    parser_t p;
    codegen_t *cg = compile_only(
        "unit t; interface implementation\n"
        "type arr = array[0..9] of integer;\n"
        "procedure Q(a: longint; b: integer; var c: integer; d: boolean); external;\n"
        "function B(x: integer): boolean; external;\n"
        "procedure P(n: longint);\n"
        "var l: longint; w, i: integer; flag: boolean; t: arr;\n"
        "begin\n"
        "  Q(l, 0, w, flag);\n"
        "  w := 0;\n"
        "  l := 300;\n"
        "  t[i] := 5;\n"
        "  if B(w) then w := t[i];\n"
        "  l := n * l;\n"
        "end;\n"
        "end.\n", &p);
    CHECK(cg->num_errors == 0, "%d codegen errors", cg->num_errors);
    static const uint8_t push_long[] = { 0x2F, 0x2E, 0xFF, 0xFC };       /* MOVE.L -4(A6),-(SP) */
    static const uint8_t push_zero[] = { 0x42, 0x67 };                   /* CLR.W -(SP) */
    static const uint8_t pea_var[] = { 0x48, 0x6E, 0xFF, 0xF8 };         /* PEA -8(A6): `w, i` puts w lower */
    static const uint8_t push_byte[] = { 0x1F, 0x2E, 0xFF, 0xF7 };       /* MOVE.B -9(A6),-(SP) */
    static const uint8_t clr_w[] = { 0x42, 0x6E, 0xFF, 0xF8 };           /* CLR.W -8(A6) */
    static const uint8_t long_const[] = { 0x2D, 0x7C, 0x00, 0x00, 0x01, 0x2C, 0xFF, 0xFC };  /* MOVE.L #300,-4(A6) */
    static const uint8_t save_a0[] = { 0x2F, 0x08 };                     /* MOVE.L A0,-(SP) */
    static const uint8_t save_w[] = { 0x3F, 0x00 };                      /* MOVE.W D0,-(SP) */
    static const uint8_t pop_test[] = { 0x4A, 0x1F, 0x67 };              /* TST.B (SP)+; BEQ */
    static const uint8_t mul_args[] = { 0x2F, 0x02, 0x2F, 0x00, 0x4E, 0xBA };  /* MOVE.L D2,-(SP); MOVE.L D0,-(SP); JSR */
    CHECK(code_has(cg, push_long, sizeof(push_long)), "a long local argument is not pushed straight from the frame");
    CHECK(code_has(cg, push_zero, sizeof(push_zero)), "a zero word argument is not CLR.W -(SP)");
    CHECK(code_has(cg, pea_var, sizeof(pea_var)), "a VAR argument that is a local is not PEA d(A6)");
    CHECK(code_has(cg, push_byte, sizeof(push_byte)), "a boolean local argument is not MOVE.B d(A6),-(SP)");
    CHECK(code_has(cg, clr_w, sizeof(clr_w)), "w := 0 is not CLR.W d(A6)");
    CHECK(code_has(cg, long_const, sizeof(long_const)), "l := 300 has an EXT.L after the constant");
    CHECK(!code_has(cg, save_a0, sizeof(save_a0)), "A0 is saved around an index that is one frame load");
    CHECK(!code_has(cg, save_w, sizeof(save_w)), "a constant is saved on the stack while the address is computed");
    CHECK(code_has(cg, pop_test, sizeof(pop_test)), "a boolean function result is not tested by its pop");
    CHECK(code_has(cg, mul_args, sizeof(mul_args)), "n * l does not push D2 and D0 for %%I_MUL4");
    codegen_free(cg);
    free(cg);
    parser_free(&p);
}


/* ---- intrinsic units, stack probes, Clascal ---------------------------- */

/* A unit shaped like blkiointr: intrinsic, with a class whose ABSTRACT
 * methods are implemented elsewhere and two methods of its own. */
static const char *CLASS_PASCAL =
    "{$S PASIOLIB}\n"
    "unit shapes; intrinsic;\n"
    "interface\n"
    "type TShape = subclass of NIL\n"
    "       function CREATE: TShape; abstract;\n"
    "       procedure Draw(x: integer; var r: integer); abstract;\n"
    "       function Area(w: integer): longint; abstract;\n"
    "       procedure Reset;\n"
    "       procedure Grow(by: integer);\n"
    "     end;\n"
    "var count: integer; total: longint; flag: boolean; shape: TShape;\n"
    "procedure Run(var r: integer);\n"
    "function Bump(by: integer): longint;\n"
    "implementation\n"
    "var hidden: integer;\n"
    "function Bump; begin count := count + by; total := total + count; flag := true; hidden := 7; Bump := total end;\n"
    "procedure Run; var a: longint;\n"
    "begin shape.Draw(5, r); a := shape.Area(9); total := a; shape.Grow(40); if total = 27 then shape.Reset end;\n"
    "methods of TShape;\n"
    "  procedure Reset; begin count := count + 1000 end;\n"
    "  procedure Grow; begin count := count + by end;\n"
    "end;\n"
    "end.\n";

/* The harness plays the system: A5, unit 3's data pointer at $208(A5), a
 * method dispatcher behind the JMP at 0(A5), and stand-ins for %_UNIT and
 * %_CLASS. %_CLASS reads the JSR list after its call as UCLASCAL does and
 * keeps the method addresses; the dispatcher serves slice 0 from them. */
static const char *CLASS_HARNESS =
    "        .PROC   HARNESS\n"
    "        .REF    SHAPES,RUN,BUMP\n"
    "        .DEF    %_UNIT,%_CLASS\n"
    "        LEA     $7400,A5\n"
    "        MOVE.L  #$7C00,$208(A5)\n"
    "        LEA     DISP,A0\n"
    "        MOVE.W  #$4EF9,(A5)\n"
    "        MOVE.L  A0,2(A5)\n"
    "        JSR     SHAPES\n"
    "        JSR     SHAPES\n"
    "        MOVE.L  #$00012344,$7BF4\n"
    "        CLR.L   -(SP)\n"
    "        MOVE.W  #4,-(SP)\n"
    "        JSR     BUMP\n"
    "        MOVE.L  (SP)+,$7000\n"
    "        MOVE.W  $7BFE,$7004\n"
    "        PEA     $7006\n"
    "        JSR     RUN\n"
    "        MOVE.L  SP,$7008\n"
    "DONE    BRA.S   DONE\n"
    "%_UNIT  ADDQ.W  #1,$7030\n"
    "        RTS\n"
    "%_CLASS MOVEA.L (SP)+,A1\n"
    "        MOVE.W  (SP)+,$7040\n"
    "        MOVE.W  (SP)+,$7042\n"
    "        MOVE.W  (SP)+,$7044\n"
    "        MOVE.L  (SP)+,$7048\n"
    "        MOVEA.L (SP)+,A0\n"
    "        MOVE.B  (A0),$7050\n"
    "        MOVE.B  1(A0),$7051\n"
    "        MOVE.B  8(A0),$7052\n"
    "        MOVEA.L (SP)+,A0\n"
    "        MOVE.B  (A0),$7054\n"
    "        MOVE.B  1(A0),$7055\n"
    "        MOVE.B  8(A0),$7056\n"
    "        LEA     $7060,A2\n"
    "        LEA     %_CLASS,A3\n"
    "CL1     CMPI.W  #$4EBA,(A1)\n"
    "        BNE.S   CLBAD\n"
    "        MOVEA.L A1,A0\n"
    "        ADDQ.L  #2,A0\n"
    "        ADDA.W  (A0),A0\n"
    "        ADDQ.L  #4,A1\n"
    "        CMPA.L  A3,A0\n"
    "        BEQ.S   CLEND\n"
    "        MOVE.L  A0,(A2)+\n"
    "        BRA.S   CL1\n"
    "CLEND   ADDQ.W  #1,$7032\n"
    "        JMP     (A1)\n"
    "CLBAD   MOVE.W  #$DEAD,$7034\n"
    "        JMP     (A1)\n"
    "DISP    MOVEA.L (SP)+,A1\n"
    "        MOVEQ   #0,D0\n"
    "        MOVE.B  (A1)+,D0\n"
    "        MOVEQ   #0,D1\n"
    "        MOVE.B  (A1)+,D1\n"
    "        TST.W   D0\n"
    "        BNE.S   DODD\n"
    "        MOVE.L  A1,-(SP)\n"
    "        LSL.W   #2,D1\n"
    "        LEA     $705C,A0\n"
    "        ADDA.W  D1,A0\n"
    "        MOVEA.L (A0),A0\n"
    "        JMP     (A0)\n"
    "DODD    CMPI.W  #1,D1\n"
    "        BNE.S   DAREA\n"
    "        MOVE.L  (SP)+,$7020\n"
    "        MOVEA.L (SP)+,A0\n"
    "        MOVE.W  (SP)+,D0\n"
    "        ADDI.W  #70,D0\n"
    "        MOVE.W  D0,(A0)\n"
    "        JMP     (A1)\n"
    "DAREA   MOVE.L  (SP)+,$7024\n"
    "        MOVE.W  (SP)+,D0\n"
    "        MULU    #3,D0\n"
    "        MOVE.L  D0,(SP)\n"
    "        JMP     (A1)\n"
    "        .END\n";

static void check_class(uint32_t base) {
    (void)base;
    CHECK(r16(0x7030) == 2, "%%_UNIT called %u times, want 2 (once per JSR to the unit's entry)", r16(0x7030));
    CHECK(r16(0x7032) == 2 && r16(0x7034) == 0, "the class-init JSR list did not end at JSR %%_CLASS (%u, $%X)",
          r16(0x7032), r16(0x7034));
    CHECK(r16(0x7044) == 2 && r16(0x7042) == 2 && r16(0x7040) == 4,
          "%%_CLASS got even=%u odd=%u size=%u, want 2, 2, 4", r16(0x7044), r16(0x7042), r16(0x7040));
    CHECK(r32(0x7048) == 0x7BEC, "slice table at $%X, want $7BEC (after the interface variables)", r32(0x7048));
    CHECK(r8(0x7050) == 8 && r8(0x7051) == 'N' && r8(0x7052) == ' ', "superclass name is not 'NIL     '");
    CHECK(r8(0x7054) == 8 && r8(0x7055) == 'T' && r8(0x7056) == ' ', "class name is not 'TSHAPE  '");
    CHECK(r32(OUT) == 4, "Bump(4) = %u, want 4", r32(OUT));
    CHECK(r16(OUT + 4) == 4, "count after Bump = %u, want 4 at -2 of the unit's data", r16(OUT + 4));
    CHECK(r8(0x7BF9) == 1, "flag is not at -7 of the unit's data");
    CHECK(r16(0x7BE6) == 7, "the IMPLEMENTATION variable is not at -26, below the class's slice table");
    CHECK(r32(0x7020) == 0x12344 && r32(0x7024) == 0x12344, "SELF was not the last argument pushed ($%X, $%X)",
          r32(0x7020), r32(0x7024));
    CHECK(r16(OUT + 6) == 75, "Draw(5, r): r = %u, want 75", r16(OUT + 6));
    CHECK(r32(0x7BFA) == 27, "total = %u, want Area(9) = 27", r32(0x7BFA));
    CHECK(r16(0x7BFE) == 1044, "count = %u, want 4 + Grow(40) + Reset's 1000 through the method table", r16(0x7BFE));
    CHECK(r32(OUT + 8) == STACK, "stack not balanced after method calls (SP=$%X)", r32(OUT + 8));
}

static void test_intrinsic_unit_and_class(void) {
    printf("test_intrinsic_unit_and_class\n");
    test_iu_number_of = test_iu_table;
    test_stack_probe = true;
    parser_t p;
    codegen_t *cg = compile_only(CLASS_PASCAL, &p);
    CHECK(cg->num_errors == 0, "%d codegen errors", cg->num_errors);
    CHECK(cg->apple_iu_number == 3 && !cg->apple_iu_shared, "unit number %d, want 3", cg->apple_iu_number);
    CHECK(cg->apple_iu_data_size == 26, "unit data is %d bytes, want 26", cg->apple_iu_data_size);
    CHECK(strcmp(cg->apple_unit_entry, "shapes") == 0, "unit entry is '%s', want 'shapes'", cg->apple_unit_entry);
    /* Apple's method call: JSR (A5), then slice and method number. */
    static const uint8_t draw[] = { 0x4E, 0x95, 0x01, 0x01 }, area[] = { 0x4E, 0x95, 0x01, 0x02 };
    static const uint8_t reset[] = { 0x4E, 0x95, 0x00, 0x01 }, grow[] = { 0x4E, 0x95, 0x00, 0x02 };
    CHECK(code_has(cg, draw, 4) && code_has(cg, area, 4), "ABSTRACT methods are not called as slice 1, methods 1 and 2");
    CHECK(code_has(cg, reset, 4) && code_has(cg, grow, 4), "implemented methods are not called as slice 0, methods 1 and 2");
    /* SELF straight from the unit's data: MOVEA.L $208(A5),A0 ; MOVE.L -12(A0),-(SP) ; JSR (A5). */
    static const uint8_t self[] = { 0x20, 0x6D, 0x02, 0x08, 0x2F, 0x28, 0xFF, 0xF4, 0x4E, 0x95 };
    CHECK(code_has(cg, self, sizeof(self)), "SELF is not pushed last, from -12 of unit 3's data pointer");
    /* Class-init: PEA name; PEA super; MOVEA.L $208(A5),A0; PEA -20(A0); MOVE.W #2/#2/#4,-(SP). */
    static const uint8_t init[] = { 0x20, 0x6D, 0x02, 0x08, 0x48, 0x68, 0xFF, 0xEC,
                                    0x3F, 0x3C, 0x00, 0x02, 0x3F, 0x3C, 0x00, 0x02, 0x3F, 0x3C, 0x00, 0x04 };
    CHECK(code_has(cg, init, sizeof(init)), "class-init does not pass the slice table and the three counts");
    /* Every routine starts TST.W -$1000-locals(SP); Run has 4 bytes of locals. */
    int probes = 0;
    bool run_probe = false;
    for (uint32_t i = 0; i + 8 <= cg->code_size; i += 2)
        if (cg->code[i] == 0x4A && cg->code[i + 1] == 0x6F && cg->code[i + 4] == 0x4E && cg->code[i + 5] == 0x56) {
            probes++;
            if (cg->code[i + 2] == 0xEF && cg->code[i + 3] == 0xFC && cg->code[i + 6] == 0xFF && cg->code[i + 7] == 0xFC)
                run_probe = true;
        }
    CHECK(probes == 6, "%d stack probes, want 6 (two routines, two methods, class-init, unit entry)", probes);
    CHECK(run_probe, "Run does not start TST.W -$1004(SP) ; LINK A6,#-4");
    bool all_in_segment = cg->num_seg_extents > 0;
    uint32_t covered = 0;
    for (int i = 0; i < cg->num_seg_extents; i++) {
        if (strcmp(cg->seg_extents[i].seg, "PASIOLIB") != 0) all_in_segment = false;
        covered += cg->seg_extents[i].end - cg->seg_extents[i].start;
    }
    CHECK(all_in_segment && covered == cg->code_size,
          "a {$S} before the UNIT header must place all the unit's code (%u of %u bytes covered)", covered, cg->code_size);
    /* A method's linker name is private to the unit: the class-init routine reaches it by relocation. */
    bool plain_symbol = false, private_symbols = false;
    for (int i = 0; i < cg->num_globals; i++) {
        if (strcasecmp(cg->globals[i].name, "Reset") == 0 || strcasecmp(cg->globals[i].name, "Grow") == 0)
            plain_symbol = true;
        if (strcmp(cg->globals[i].name, "Reset.TShape.0.1") == 0) private_symbols = true;
    }
    CHECK(!plain_symbol && private_symbols, "a method must be the linker symbol Name.Class.0.unit, never its bare name");
    bool init_reloc = false;
    for (int i = 0; i < cg->num_relocs; i++)
        if (strcmp(cg->relocs[i].symbol, "Grow.TShape.0.1") == 0 && cg->relocs[i].pc_relative) init_reloc = true;
    CHECK(init_reloc, "the class-init routine's JSR to a method is not a relocation");
    codegen_free(cg);
    free(cg);
    parser_free(&p);

    linker_t *lk = build(CLASS_HARNESS, CLASS_PASCAL);
    if (lk) run_both(lk, check_class);

    /* Without the intrinsic directory the same unit keeps its data below A5. */
    test_iu_number_of = NULL;
    test_stack_probe = false;
    cg = compile_only(CLASS_PASCAL, &p);
    CHECK(cg->num_errors == 0 && cg->apple_iu_number == 0 && cg->apple_iu_data_size == 0,
          "a unit of a target without intrinsic units must not get unit data");
    static const uint8_t a5_table[] = { 0x48, 0x6D, 0xFF, 0xEC };          /* PEA -20(A5) */
    CHECK(code_has(cg, a5_table, 4), "A5-based unit: slice table is not passed as PEA -20(A5)");
    static const uint8_t probe[] = { 0x4A, 0x6F };
    CHECK(!code_has(cg, probe, 2), "stack probes must be off unless asked for");
    codegen_free(cg);
    free(cg);
    parser_free(&p);

    test_iu_number_of = test_iu_table;
    expect_compile_error("an INTRINSIC unit with variables but no number in the directory",
        "unit nosuch; intrinsic; interface var v: integer; implementation end.\n");
    expect_compile_error("a subclass of a class the unit does not declare",
        "unit shapes; intrinsic; interface\n"
        "type TB = subclass of TNope procedure Q; end;\n"
        "implementation methods of TB; procedure Q; begin end; end; end.\n");
    expect_compile_error("an OVERRIDE of a method no superclass has",
        "unit shapes; intrinsic; interface\n"
        "type TA = subclass of NIL procedure P; override; end;\n"
        "implementation methods of TA; procedure P; begin end; end; end.\n");
    expect_compile_error("an inherited method redeclared without OVERRIDE",
        "unit shapes; intrinsic; interface\n"
        "type TA = subclass of NIL procedure P; end; TB = subclass of TA procedure P; end;\n"
        "implementation methods of TA; procedure P; begin end; end;\n"
        "methods of TB; procedure P; begin end; end; end.\n");
    expect_compile_error("a body for an ABSTRACT method",
        "unit shapes; intrinsic; interface\n"
        "type TA = subclass of NIL procedure P; abstract; end;\n"
        "implementation methods of TA; procedure P; begin end; end; end.\n");
    expect_compile_error("a method without a body",
        "unit shapes; intrinsic; interface\n"
        "type TA = subclass of NIL procedure P; procedure Q; end;\n"
        "implementation methods of TA; procedure P; begin end; end; end.\n");
    expect_compile_error("a name that is both a field and a method",
        "unit shapes; intrinsic; interface\n"
        "type TA = subclass of NIL size: integer; function Size: integer; end;\n"
        "implementation methods of TA; function Size; begin Size := 1 end; end; end.\n");
    expect_compile_error("SUPERSELF in a class without a superclass",
        "unit shapes; intrinsic; interface\n"
        "type TA = subclass of NIL procedure P; end;\n"
        "implementation methods of TA; procedure P; begin SUPERSELF.P end; end; end.\n");
    expect_compile_error("CREATE called on a class whose CREATE is ABSTRACT",
        "unit shapes; intrinsic; interface\n"
        "type TA = subclass of NIL function CREATE: TA; abstract; procedure P; end; var a: TA;\n"
        "implementation procedure X; begin a := TA.CREATE end;\n"
        "methods of TA; procedure P; begin end; end; end.\n");
    expect_compile_error("THISCLASS outside METHODS OF",
        "unit shapes; intrinsic; interface\n"
        "type TA = subclass of NIL procedure P; end; var v: longint;\n"
        "implementation procedure X; begin v := THISCLASS end;\n"
        "methods of TA; procedure P; begin end; end; end.\n");
    expect_compile_error("a class without its METHODS OF block",
        "unit shapes; intrinsic; interface\n"
        "type TA = subclass of NIL procedure P; end;\n"
        "implementation end.\n");
    expect_compile_error("a call of a method the class does not declare",
        "unit shapes; intrinsic; interface\n"
        "type TA = subclass of NIL procedure P; end; var a: TA;\n"
        "implementation procedure X; begin a.Nope end;\n"
        "methods of TA; procedure P; begin end; end; end.\n");
    expect_compile_error("a FILE OF variable",
        "unit shapes; intrinsic; interface var f: file of integer; implementation end.\n");
    test_iu_number_of = NULL;
}

/* ---- compile-time expressions: numbers and comparisons ---------------- */

/* UUniversalText sets `LibraryVersion := 30` and tests `LibraryVersion <= 20`. */
static const char *CT_PASCAL =
    "unit ct; interface\n"
    "type arr = array[0..7] of integer; parr = ^arr;\n"
    "procedure Run(o: parr);\n"
    "implementation\n"
    "{$SETC Version := 30}\n"
    "{$SETC IsOld := Version <= 20}\n"
    "{$SETC Both := (Version > 20) AND NOT IsOld}\n"
    "procedure Run;\n"
    "begin\n"
    "  {$IFC Version <= 20} o^[0] := 1; {$ELSEC} o^[0] := 2; {$ENDC}\n"
    "  {$IFC Version > 20} o^[1] := 1; {$ELSEC} o^[1] := 2; {$ENDC}\n"
    "  {$IFC Version <= 20 AND FALSE} o^[2] := 1; {$ELSEC} o^[2] := 2; {$ENDC}\n"
    "  {$IFC IsOld} o^[3] := 1; {$ELSEC} o^[3] := 2; {$ENDC}\n"
    "  {$IFC Both} o^[4] := 1; {$ELSEC} o^[4] := 2; {$ENDC}\n"
    "  {$IFC Version = 30} o^[5] := 1; {$ELSEC} o^[5] := 2; {$ENDC}\n"
    "  {$IFC Version <> 30 OR Version >= 30} o^[6] := 1; {$ELSEC} o^[6] := 2; {$ENDC}\n"
    "  {$IFC NOT IsOld AND TRUE} o^[7] := 1; {$ELSEC} o^[7] := 2; {$ENDC}\n"
    "end;\n"
    "end.\n";

static const char *CT_HARNESS =
    "        .PROC   HARNESS\n"
    "        .REF    RUN\n"
    "        PEA     $7000\n"
    "        JSR     RUN\n"
    "DONE    BRA.S   DONE\n"
    "        .END\n";

static void check_ct(uint32_t base) {
    (void)base;
    static const uint16_t want[8] = { 2, 1, 2, 2, 1, 1, 1, 1 };
    for (int i = 0; i < 8; i++)
        CHECK(r16(OUT + 2 * (uint32_t)i) == want[i], "compile-time test %d took branch %u, want %u", i,
              r16(OUT + 2 * (uint32_t)i), want[i]);
}

static void test_compile_time_expressions(void) {
    printf("test_compile_time_expressions\n");
    linker_t *lk = build(CT_HARNESS, CT_PASCAL);
    if (lk) run_both(lk, check_ct);
    /* A symbol nobody set is an error when the lexer is strict, also inside a comparison. */
    parser_t p;
    parser_init(&p, "unit u; interface\n{$IFC Nope <= 20} const k = 1; {$ENDC}\nimplementation end.\n", "unit");
    p.lex.strict_symbols = true;
    (void)parser_parse(&p);
    CHECK(strcmp(p.lex.undefined_symbol, "Nope") == 0, "undefined symbol in a comparison reported as '%s'", p.lex.undefined_symbol);
    parser_free(&p);
    expect_compile_error("SIZEOF of something that is neither a type nor a variable",
        "unit u; interface implementation\n"
        "procedure P; var n: integer; begin n := sizeof(nosuch) end;\n"
        "end.\n");
}

/* ---- Clascal: subclasses, fields, OVERRIDE, DEFAULT, CREATE, SUPERSELF ---- */

/* Four classes shaped like UUniversalText's: a root with fields and an
 * ABSTRACT and two DEFAULT methods, a subclass that overrides, a subclass
 * of that, and a second subclass of the root. */
static const char *ZOO_PASCAL =
    "{$S ZooSeg}\n"
    "unit zoo; intrinsic;\n"
    "interface\n"
    "type\n"
    "  TAnimal = subclass of NIL\n"
    "      legs: integer;\n"
    "      weight: longint;\n"
    "      function CREATE(obj: TAnimal; itsLegs: integer): TAnimal;\n"
    "      function LegCount: integer;\n"
    "      function Sound: integer; abstract;\n"
    "      function Speed: integer; default;\n"
    "      procedure Feed(amount: longint);\n"
    "      procedure Rest; default;\n"
    "      end;\n"
    "  TDog = subclass of TAnimal\n"
    "      tricks: integer;\n"
    "      good: boolean;\n"
    "      function CREATE(obj: TAnimal; itsTricks: integer): TDog;\n"
    "      function Sound: integer; override;\n"
    "      procedure Feed(amount: longint); override;\n"
    "      function Tricks2: integer;\n"
    "      end;\n"
    "  TPuppy = subclass of TDog\n"
    "      age: integer;\n"
    "      function CREATE(itsAge: integer): TPuppy;\n"
    "      function Speed: integer; override;\n"
    "      function Sound: integer; override;\n"
    "      end;\n"
    "  TCat = subclass of TAnimal\n"
    "      function CREATE: TCat;\n"
    "      function Sound: integer; override;\n"
    "      end;\n"
    "  TTag = record id: integer; flag: boolean; mark: -128..127 end;\n"
    "var r: array[0..23] of longint;\n"
    "    started: integer;\n"
    "procedure Run;\n"
    "implementation\n"
    "function NewObj(cls: longint): longint; external;\n"
    "function Raw(n: longint): longint; begin Raw := n end;\n"
    "methods of TAnimal;\n"
    "  function CREATE;\n"
    "  begin\n"
    "    SELF := obj;\n"
    "    with SELF do begin legs := itsLegs; weight := 100 end;\n"
    "  end;\n"
    "  function LegCount; begin LegCount := SELF.legs end;\n"
    "  function Speed; begin Speed := 10 * SELF.legs end;\n"
    "  procedure Feed; begin SELF.weight := SELF.weight + amount end;\n"
    "  procedure Rest; begin SELF.weight := SELF.weight - 1 end;\n"
    "begin\n"
    "  started := started + 1;\n"
    "end;\n"
    "methods of TDog;\n"
    "  function CREATE(obj: TAnimal; itsTricks: integer): TDog;\n"
    "  begin\n"
    "    if obj = nil then obj := TAnimal(NewObj(THISCLASS));\n"
    "    SELF := TDog(TAnimal.CREATE(obj, 4));\n"
    "    SELF.tricks := itsTricks;\n"
    "    SELF.good := true;\n"
    "  end;\n"
    "  function Sound; begin Sound := 300 + SELF.tricks end;\n"
    "  procedure Feed(amount: longint);\n"
    "  begin SUPERSELF.Feed(amount + amount); SELF.tricks := SELF.tricks + 1 end;\n"
    "  function Tricks2; begin Tricks2 := 2 * SELF.tricks end;\n"
    "end;\n"
    "methods of TPuppy;\n"
    "  function CREATE(itsAge: integer): TPuppy;\n"
    "  begin\n"
    "    SELF := TPuppy(TDog.CREATE(TAnimal(NewObj(THISCLASS)), 1));\n"
    "    SELF.age := itsAge;\n"
    "  end;\n"
    "  function Speed; begin Speed := SUPERSELF.Speed + SELF.age end;\n"
    "  function Sound; begin Sound := SUPERSELF.Sound + 1000 end;\n"
    "end;\n"
    "methods of TCat;\n"
    "  function CREATE: TCat;\n"
    "  begin SELF := TCat(TAnimal.CREATE(TAnimal(NewObj(THISCLASS)), 4)) end;\n"
    "  function Sound; begin Sound := 77 end;\n"
    "end;\n"
    "procedure Run;\n"
    "var d: TDog; p: TPuppy; c: TCat; a: TAnimal;\n"
    "begin\n"
    "  d := TDog.CREATE(nil, 5);\n"
    "  p := TPuppy.CREATE(3);\n"
    "  c := TCat.CREATE;\n"
    "  r[0] := d.Sound;\n"
    "  r[1] := d.LegCount;\n"
    "  r[2] := d.Speed;\n"
    "  d.Feed(7);\n"
    "  r[3] := d.weight;\n"
    "  r[4] := d.Tricks2;\n"
    "  r[5] := p.Speed;\n"
    "  r[6] := p.Sound;\n"
    "  r[7] := c.Sound;\n"
    "  a := p;\n"
    "  r[8] := a.Sound;\n"
    "  a := c;\n"
    "  r[9] := a.Sound;\n"
    "  a.Rest;\n"
    "  r[10] := a.weight;\n"
    "  r[11] := ord(d.good) + 256 * p.age;\n"
    "  with p do begin age := age + 1; tricks := tricks + 10 end;\n"
    "  r[12] := p.age * 100 + p.tricks;\n"
    "  r[13] := started;\n"
    "  p.Feed(1);\n"
    "  r[14] := p.weight;\n"
    "  r[15] := p.tricks;\n"
    "  r[16] := sizeof(d.weight) * 100 + sizeof(p.good) * 10 + sizeof(TTag);\n"
    "  r[17] := TTag(Raw(305419896)).mark;\n"
    "end;\n"
    "end.\n";

/* The harness plays the system as UCLASCAL and CLASLIB do it: %_CLASS
 * registers the class, builds a method array for each of its slices (the
 * superclass's entries, or a trap where a method is ABSTRACT) and reads the
 * JSR list after its call; the dispatcher behind the JMP at 0(A5) and
 * %_SUPER are CLASLIB's %_MethodCall and %_Super instruction for
 * instruction (without the debug check). NEWOBJ makes a handle whose data
 * starts with the class pointer.
 * $7100: class registry, 40 bytes each: name, slice table, own even slice,
 * object size, methods per slice. $7200: method arrays. $7300: objects. */
static const char *ZOO_HARNESS =
    "        .PROC   HARNESS\n"
    "        .REF    ZOO,RUN\n"
    "        .DEF    %_UNIT,%_CLASS,%_SUPER,NEWOBJ\n"
    "        LEA     $7400,A5\n"
    "        MOVE.L  #$7C00,$20C(A5)\n"
    "        LEA     DISP,A0\n"
    "        MOVE.W  #$4EF9,(A5)\n"
    "        MOVE.L  A0,2(A5)\n"
    "        MOVE.L  #$7200,$70F4\n"
    "        MOVE.L  #$7300,$70F8\n"
    "        JSR     ZOO\n"
    "        JSR     RUN\n"
    "        MOVE.L  SP,$7008\n"
    "DONE    BRA.S   DONE\n"
    "ABSTR   MOVE.W  #$DEAD,$7036\n"
    "ABS1    BRA.S   ABS1\n"
    "%_UNIT  ADDQ.W  #1,$7030\n"
    "        RTS\n"
    "%_CLASS MOVEA.L (SP)+,A1\n"
    "        MOVE.W  (SP)+,D5\n"
    "        MOVE.W  (SP)+,D4\n"
    "        MOVE.W  (SP)+,D3\n"
    "        MOVEA.L (SP)+,A2\n"
    "        MOVEA.L (SP)+,A3\n"
    "        MOVEA.L (SP)+,A4\n"
    "        MOVE.W  $70F0,D0\n"
    "        MULU    #40,D0\n"
    "        LEA     $7100,A0\n"
    "        ADDA.W  D0,A0\n"
    "        ADDQ.W  #1,$70F0\n"
    "        MOVEQ   #7,D0\n"
    "        MOVEQ   #0,D1\n"
    "CN1     MOVE.B  1(A4,D1.W),0(A0,D1.W)\n"
    "        ADDQ.W  #1,D1\n"
    "        DBRA    D0,CN1\n"
    "        MOVE.L  A2,8(A0)\n"
    "        MOVE.W  D5,14(A0)\n"
    "        PEA     ABSTR\n"
    "        MOVE.L  (SP)+,D5\n"
    "        MOVEQ   #0,D6\n"
    "        CMPI.B  #$4E,1(A3)\n"
    "        BNE.S   CS0\n"
    "        CMPI.B  #$49,2(A3)\n"
    "        BNE.S   CS0\n"
    "        CMPI.B  #$4C,3(A3)\n"
    "        BNE.S   CS0\n"
    "        CMPI.B  #$20,4(A3)\n"
    "        BEQ.S   CS9\n"
    "CS0     LEA     $7100,A4\n"
    "CS1     CMPA.L  A0,A4\n"
    "        BEQ     CBAD\n"
    "        MOVEQ   #7,D0\n"
    "        MOVEQ   #0,D1\n"
    "CS2     MOVE.B  1(A3,D1.W),D2\n"
    "        CMP.B   0(A4,D1.W),D2\n"
    "        BNE.S   CS3\n"
    "        ADDQ.W  #1,D1\n"
    "        DBRA    D0,CS2\n"
    "        MOVE.L  A4,D6\n"
    "        BRA.S   CS9\n"
    "CS3     ADDA.W  #40,A4\n"
    "        BRA.S   CS1\n"
    "CS9     MOVEQ   #0,D7\n"
    "        TST.L   D6\n"
    "        BEQ.S   CL0\n"
    "        MOVEA.L D6,A4\n"
    "        MOVE.W  12(A4),D7\n"
    "        ADDQ.W  #2,D7\n"
    "        MOVEQ   #11,D0\n"
    "        MOVEQ   #0,D1\n"
    "CL1     MOVE.W  16(A4,D1.W),16(A0,D1.W)\n"
    "        ADDQ.W  #2,D1\n"
    "        DBRA    D0,CL1\n"
    "CL0     MOVE.W  D7,12(A0)\n"
    "        MOVE.W  D7,D1\n"
    "        ADD.W   D1,D1\n"
    "        MOVE.W  D3,16(A0,D1.W)\n"
    "        MOVE.W  D4,18(A0,D1.W)\n"
    "        CLR.L   -4(A2)\n"
    "        TST.L   D6\n"
    "        BEQ.S   CT0\n"
    "        MOVEA.L D6,A4\n"
    "        MOVE.L  8(A4),-4(A2)\n"
    "CT0     MOVEQ   #0,D1\n"
    "CT1     MOVEA.L $70F4,A3\n"
    "        MOVE.W  D1,D0\n"
    "        LSL.W   #2,D0\n"
    "        MOVE.L  A3,0(A2,D0.W)\n"
    "        MOVE.W  D1,D0\n"
    "        ADD.W   D0,D0\n"
    "        MOVE.W  16(A0,D0.W),D2\n"
    "        BEQ.S   CT5\n"
    "        SUBQ.W  #1,D2\n"
    "        SUBA.L  A4,A4\n"
    "        CMP.W   D7,D1\n"
    "        BGE.S   CT3\n"
    "        MOVEA.L D6,A4\n"
    "        MOVEA.L 8(A4),A4\n"
    "        MOVE.W  D1,D0\n"
    "        LSL.W   #2,D0\n"
    "        MOVEA.L 0(A4,D0.W),A4\n"
    "CT3     MOVE.L  D5,(A3)\n"
    "        MOVE.L  A4,D0\n"
    "        BEQ.S   CT4\n"
    "        MOVE.L  (A4)+,(A3)\n"
    "CT4     ADDQ.L  #4,A3\n"
    "        DBRA    D2,CT3\n"
    "CT5     MOVE.L  A3,$70F4\n"
    "        ADDQ.W  #1,D1\n"
    "        MOVE.W  D7,D0\n"
    "        ADDQ.W  #1,D0\n"
    "        CMP.W   D0,D1\n"
    "        BLE.S   CT1\n"
    "        MOVE.W  D7,D6\n"
    "        MOVEQ   #0,D4\n"
    "CI1     CMPI.W  #$3F3C,(A1)\n"
    "        BNE.S   CI2\n"
    "        MOVEQ   #0,D6\n"
    "        MOVE.B  2(A1),D6\n"
    "        MOVEQ   #0,D4\n"
    "        MOVE.B  3(A1),D4\n"
    "        SUBQ.W  #1,D4\n"
    "        ADDQ.L  #4,A1\n"
    "        BRA.S   CI1\n"
    "CI2     CMPI.W  #$4EBA,(A1)\n"
    "        BNE.S   CBAD\n"
    "        MOVEA.L A1,A3\n"
    "        ADDQ.L  #2,A3\n"
    "        ADDA.W  (A3),A3\n"
    "        ADDQ.L  #4,A1\n"
    "        LEA     %_CLASS,A4\n"
    "        CMPA.L  A4,A3\n"
    "        BEQ.S   CI9\n"
    "        ADDQ.W  #1,D4\n"
    "        MOVE.W  D6,D0\n"
    "        LSL.W   #2,D0\n"
    "        MOVEA.L 0(A2,D0.W),A4\n"
    "        MOVE.W  D4,D0\n"
    "        LSL.W   #2,D0\n"
    "        MOVE.L  A3,-4(A4,D0.W)\n"
    "        BRA.S   CI1\n"
    "CI9     ADDQ.W  #1,$7032\n"
    "        JMP     (A1)\n"
    "CBAD    MOVE.W  #$DEAD,$7034\n"
    "CBAD1   BRA.S   CBAD1\n"
    "DISP    MOVEA.L (SP)+,A1\n"
    "        MOVEQ   #0,D0\n"
    "        MOVE.B  (A1)+,D0\n"
    "        LSL.W   #2,D0\n"
    "        MOVEQ   #0,D1\n"
    "        MOVE.B  (A1)+,D1\n"
    "        LSL.W   #2,D1\n"
    "        MOVE.L  A1,-(SP)\n"
    "        MOVEA.L 4(SP),A0\n"
    "        MOVEA.L (A0),A0\n"
    "        MOVEA.L (A0),A0\n"
    "        MOVEA.L 0(A0,D0.W),A0\n"
    "        MOVEA.L -4(A0,D1.W),A0\n"
    "        JMP     (A0)\n"
    "%_SUPER MOVEA.L (SP)+,A1\n"
    "        MOVEQ   #0,D1\n"
    "        MOVE.B  1(SP),D1\n"
    "        LSL.W   #2,D1\n"
    "        MOVEQ   #0,D0\n"
    "        MOVE.B  (SP)+,D0\n"
    "        LSL.W   #2,D0\n"
    "        MOVE.W  (SP)+,D2\n"
    "        MOVEA.L (SP)+,A0\n"
    "        MOVE.L  A1,-(SP)\n"
    "        BRA.S   SU2\n"
    "SU1     MOVEA.L -4(A0),A0\n"
    "SU2     DBRA    D2,SU1\n"
    "        MOVEA.L 0(A0,D0.W),A0\n"
    "        MOVEA.L -4(A0,D1.W),A0\n"
    "        JMP     (A0)\n"
    "NEWOBJ  MOVEA.L (SP)+,A1\n"
    "        MOVE.L  (SP)+,D0\n"
    "        LEA     $7100,A0\n"
    "NO1     CMP.L   8(A0),D0\n"
    "        BEQ.S   NO2\n"
    "        ADDA.W  #40,A0\n"
    "        BRA.S   NO1\n"
    "NO2     MOVEQ   #0,D1\n"
    "        MOVE.W  14(A0),D1\n"
    "        MOVEA.L $70F8,A0\n"
    "        MOVE.L  A0,(SP)\n"
    "        MOVE.L  A0,D2\n"
    "        ADDQ.L  #4,D2\n"
    "        MOVE.L  D2,(A0)\n"
    "        MOVEA.L D2,A0\n"
    "        MOVE.L  D0,(A0)\n"
    "        ADD.L   D1,D2\n"
    "        MOVE.L  D2,$70F8\n"
    "        JMP     (A1)\n"
    "        .END\n";

static void check_zoo(uint32_t base) {
    (void)base;
    const uint32_t R = 0x7C00 - 96;                 /* r: the unit's first variable */
    CHECK(r16(0x7030) == 1, "%%_UNIT called %u times, want 1", r16(0x7030));
    CHECK(r16(0x7034) == 0 && r16(0x7032) == 4, "%u of 4 class-init JSR lists ended at JSR %%_CLASS (bad list: $%X)",
          r16(0x7032), r16(0x7034));
    CHECK(r16(0x7036) == 0, "an ABSTRACT method was called");
    /* Classes in Apple's order (a class, then its subclasses, last declared first), tables downward. */
    static const struct { const char *name; uint32_t stp; int level, size; } want[] = {
        { "TANIMAL ", 0x7C00 - 106, 0, 10 }, { "TCAT    ", 0x7C00 - 126, 2, 10 },
        { "TDOG    ", 0x7C00 - 146, 2, 14 }, { "TPUPPY  ", 0x7C00 - 174, 4, 16 },
    };
    CHECK(r16(0x70F0) == 4, "%u classes registered, want 4", r16(0x70F0));
    for (int i = 0; i < 4; i++) {
        uint32_t e = 0x7100 + 40 * (uint32_t)i;
        CHECK(memcmp(ram + e, want[i].name, 8) == 0, "class %d is '%.8s', want '%s'", i, (const char *)ram + e, want[i].name);
        CHECK(r32(e + 8) == want[i].stp && r16(e + 12) == want[i].level && r16(e + 14) == want[i].size,
              "%s: slice table $%X, even slice %u, object size %u; want $%X, %d, %d", want[i].name,
              r32(e + 8), r16(e + 12), r16(e + 14), want[i].stp, want[i].level, want[i].size);
    }
    /* TAnimal: 2 plain methods, 3 in the odd slice (one ABSTRACT, two DEFAULT); TDog adds one plain. */
    CHECK(r16(0x7100 + 16) == 2 && r16(0x7100 + 18) == 3, "TAnimal: %u even and %u odd methods, want 2 and 3",
          r16(0x7100 + 16), r16(0x7100 + 18));
    CHECK(r16(0x7100 + 80 + 20) == 1 && r16(0x7100 + 80 + 22) == 0, "TDog: %u even and %u odd methods, want 1 and 0",
          r16(0x7100 + 80 + 20), r16(0x7100 + 80 + 22));
    static const uint32_t results[] = {
        305,        /* d.Sound: OVERRIDE of an ABSTRACT method, reading a field of the subclass */
        4,          /* d.LegCount: inherited method, inherited field */
        40,         /* d.Speed: a DEFAULT method nobody overrode */
        114,        /* d.weight after d.Feed(7): the override passed 14 to SUPERSELF.Feed */
        12,         /* d.Tricks2: the subclass's own slice */
        43,         /* p.Speed: DEFAULT overridden two classes down; SUPERSELF finds TAnimal's through TDog */
        1301,       /* p.Sound: override of an override, SUPERSELF is TDog's */
        77,         /* c.Sound */
        1301,       /* a.Sound with a = p: dispatch by the object's class, not the variable's */
        77,         /* a.Sound with a = c */
        99,         /* a.weight after a.Rest (DEFAULT, procedure) */
        1 + 256 * 3,/* d.good, p.age: fields of two subclass levels */
        4 * 100 + 11,/* WITH p DO: fields of TPuppy and of TDog by bare name */
        1,          /* the creation block of TAnimal ran once */
        102,        /* p.weight after p.Feed(1): TDog's override inherited by TPuppy */
        12,         /* p.tricks after it */
        4 * 100 + 1 * 10 + 4,   /* SIZEOF of fields and of a record type */
        0x78,       /* the last byte of a function result seen as a 4-byte record */
    };
    for (size_t i = 0; i < sizeof(results) / sizeof(results[0]); i++)
        CHECK(r32(R + 4 * (uint32_t)i) == results[i], "r[%zu] = %u, want %u", i, r32(R + 4 * (uint32_t)i), results[i]);
    /* The first object is the dog: handle $7300, data at $7304: class, legs, weight, tricks, good. */
    CHECK(r32(0x7300) == 0x7304 && r32(0x7304) == 0x7C00 - 146, "the dog's data does not start with TDog's slice table");
    CHECK(r16(0x7308) == 4 && r32(0x730A) == 114 && r16(0x730E) == 6 && r8(0x7310) == 1,
          "dog fields: legs %u at 4, weight %u at 6, tricks %u at 10, good %u at 12; want 4, 114, 6, 1",
          r16(0x7308), r32(0x730A), r16(0x730E), r8(0x7310));
    /* The puppy follows: 14 bytes of TDog, then age at 14. */
    CHECK(r32(0x7312) == 0x7316 && r32(0x7316) == 0x7C00 - 174 && r16(0x7316 + 14) == 4,
          "puppy: class $%X, age %u at 14; want $%X, 4", r32(0x7316), r16(0x7316 + 14), 0x7C00 - 174);
    CHECK(r32(OUT + 8) == STACK, "stack not balanced after the method calls (SP=$%X)", r32(OUT + 8));
}

static void test_clascal_objects(void) {
    printf("test_clascal_objects\n");
    test_iu_number_of = test_iu_table;
    test_stack_probe = true;
    parser_t p;
    codegen_t *cg = compile_only(ZOO_PASCAL, &p);
    CHECK(cg->num_errors == 0, "%d codegen errors (first: %s)", cg->num_errors, cg->num_errors ? cg->errors[0] : "");
    /* 96 + 2 bytes of variables, then the four slice tables: 12 + 20 + 20 + 28. */
    CHECK(cg->apple_iu_data_size == 178, "unit data is %d bytes, want 178", cg->apple_iu_data_size);
    /* d.Sound is slice 1 method 1 (the root's ABSTRACT slot), d.Tricks2 slice 2 method 1,
     * p.Speed slice 1 method 2 (a DEFAULT slot), Feed slice 0 method 2. */
    static const uint8_t sound[] = { 0x4E, 0x95, 0x01, 0x01 }, tricks[] = { 0x4E, 0x95, 0x02, 0x01 };
    static const uint8_t speed[] = { 0x4E, 0x95, 0x01, 0x02 }, feed[] = { 0x4E, 0x95, 0x00, 0x02 };
    CHECK(code_has(cg, sound, 4) && code_has(cg, tricks, 4) && code_has(cg, speed, 4) && code_has(cg, feed, 4),
          "method calls do not carry Apple's slice and method numbers");
    /* SUPERSELF.Feed in TDog: PEA TDog's table; MOVE.W #1,-(SP); MOVE.W #$0002,-(SP). */
    static const uint8_t super[] = { 0x20, 0x6D, 0x02, 0x0C, 0x48, 0x68, 0xFF, 0x6E, 0x3F, 0x3C, 0x00, 0x01, 0x3F, 0x3C, 0x00, 0x02 };
    CHECK(code_has(cg, super, sizeof(super)), "SUPERSELF.Feed does not pass TDog's slice table, 1, and slice 0 method 2");
    /* TDog's class-init: PEA table; 1 even, 0 odd, 14 bytes; then #$0101 Sound, #$0002 Feed, #$0201 Tricks2. */
    static const uint8_t init[] = { 0x20, 0x6D, 0x02, 0x0C, 0x48, 0x68, 0xFF, 0x6E,
                                    0x3F, 0x3C, 0x00, 0x01, 0x3F, 0x3C, 0x00, 0x00, 0x3F, 0x3C, 0x00, 0x0E };
    CHECK(code_has(cg, init, sizeof(init)), "TDog's class-init does not pass its table, 1, 0 and 14");
    static const uint8_t list[] = { 0x3F, 0x3C, 0x01, 0x01, 0x4E, 0xBA, 0x00, 0x00, 0x3F, 0x3C, 0x00, 0x02, 0x4E, 0xBA, 0x00, 0x00,
                                    0x3F, 0x3C, 0x02, 0x01, 0x4E, 0xBA, 0x00, 0x00 };
    CHECK(code_has(cg, list, sizeof(list)), "TDog's class-init does not list its overrides first, then its own slice");
    /* THISCLASS as an argument: MOVEA.L $20C(A5),A0; PEA table(A0) (Apple: LEA, then MOVE.L A0,-(SP)). */
    static const uint8_t thisclass[] = { 0x20, 0x6D, 0x02, 0x0C, 0x48, 0x68, 0xFF, 0x52 };
    CHECK(code_has(cg, thisclass, sizeof(thisclass)), "THISCLASS in TPuppy is not the address of its slice table");
    /* A class's CREATE is a function named after the class; an ABSTRACT one would have none. */
    bool creates = true;
    static const char *const names[] = { "TAnimal", "TDog", "TPuppy", "TCat", "Sound.TPuppy.0.1", "%_CR3000.TPuppy.0.1" };
    for (size_t n = 0; n < sizeof(names) / sizeof(names[0]); n++) {
        bool found = false;
        for (int i = 0; i < cg->num_globals; i++)
            if (strcmp(cg->globals[i].name, names[n]) == 0) found = true;
        if (!found) creates = false;
    }
    CHECK(creates, "CREATE functions, methods and class-init routines do not have their linker names");
    codegen_free(cg);
    free(cg);
    parser_free(&p);

    linker_t *lk = build(ZOO_HARNESS, ZOO_PASCAL);
    if (lk) run_both(lk, check_zoo);
    test_iu_number_of = NULL;
    test_stack_probe = false;
}

/* ---- record layout Apple's FIB needs, big sets, casts, string temporaries -- */

static const char *LIB_PASCAL =
    "unit t; interface\n"
    "type\n"
    "  kind = (ka, kb, kc, kd, ke, kf, kg, kh, ki);\n"
    "  date = packed record year: 0..100; day: 0..31; month: 0..12 end;\n"
    "  entry = packed record\n"
    "            first: integer;\n"
    "            status: boolean; filler: 0..1024;\n"
    "            case fk: kind of\n"
    "              ka: (vol: integer);\n"
    "              kb, kc: (last: integer;\n"
    "                       case boolean of true: (ref: integer;); false: (acc: date;);)\n"
    "          end;\n"
    "  fib = record\n"
    "          w: longint; e1, e2: boolean; st: kind; size: integer;\n"
    "          case open: boolean of\n"
    "            true: (blkd: boolean; nw: boolean; un: 0..20; mx: integer;\n"
    "                   hdr: entry;\n"
    "                   h4: 0..100;\n"
    "                   case soft: boolean of\n"
    "                     true: (maxb, nxtb: integer; buf: packed array[0..5] of char))\n"
    "        end;\n"
    "  pfib = ^fib; plong = ^longint; s20 = string[20];\n"
    "  bigset = set of 0..255;\n"
    "procedure Fill(p: pfib);\n"
    "procedure Sets(var res: integer; c: integer);\n"
    "procedure Casts(a: longint; var res: longint);\n"
    "procedure Strs(var dst: s20);\n"
    "procedure Hold(procedure cb(x: integer); var res: longint);\n"
    "implementation\n"
    "var f: file; after: integer;\n"
    "procedure Take(s: s20; var d: s20); begin d := s end;\n"
    "procedure Bump(var l: longint); begin l := l + 1 end;\n"
    "procedure Fill;\n"
    "begin\n"
    "  p^.un := 4; p^.hdr.fk := kc; p^.hdr.filler := 1000; p^.hdr.status := true;\n"
    "  p^.hdr.acc.year := 99; p^.hdr.acc.day := 30; p^.hdr.acc.month := 11;\n"
    "  p^.soft := true; p^.nxtb := $1234; p^.size := sizeof(fib); p^.mx := sizeof(entry);\n"
    "  p^.maxb := p^.hdr.filler + ord(p^.hdr.fk) + p^.hdr.acc.day + p^.hdr.acc.year;\n"
    "  p^.hdr.filler := 0; p^.hdr.acc.day := 1;\n"
    "  after := 5\n"
    "end;\n"
    "procedure Sets; var s, t: bigset;\n"
    "begin\n"
    "  s := [$80, $84..$86, 255, 0]; t := s; res := 0;\n"
    "  if c in s then res := res + 1;\n"
    "  if 255 in t then res := res + 2;\n"
    "  if $83 in s then res := res + 4;\n"
    "  if 0 in t then res := res + 8\n"
    "end;\n"
    "procedure Casts; var q: plong;\n"
    "begin q := plong(a); res := plong(a)^; Bump(longint(q)); res := res + ord4(q) - a end;\n"
    "procedure Strs;\n"
    "begin dst := 'ab'; Take(concat(dst, concat('cd', dst)), dst) end;\n"
    "procedure Hold(procedure cb(x: integer); var res: longint); var pp: plong;\n"
    "begin pp := @cb; res := ord4(pp) end;\n"
    "end.\n";

/* %_CAT as PASLIBDOC documents it: the strings' addresses (first pushed
 * first), the result's address, the count; every register preserved. */
static const char *LIB_HARNESS =
    "        .PROC   HARNESS\n"
    "        .REF    FILL,SETS,CASTS,STRS,HOLD\n"
    "        .DEF    %_CAT\n"
    "        LEA     $7400,A5\n"
    "        PEA     $7800\n"
    "        JSR     FILL\n"
    "        PEA     $7000\n"
    "        MOVE.W  #$85,-(SP)\n"
    "        JSR     SETS\n"
    "        PEA     $7002\n"
    "        MOVE.W  #300,-(SP)\n"
    "        JSR     SETS\n"
    "        PEA     $7004\n"
    "        MOVE.W  #-1,-(SP)\n"
    "        JSR     SETS\n"
    "        MOVE.L  #$CAFE0001,$17800\n"
    "        MOVE.L  #$00017800,-(SP)\n"
    "        PEA     $7008\n"
    "        JSR     CASTS\n"
    "        PEA     $7040\n"
    "        JSR     STRS\n"
    "        MOVE.L  #$00123456,-(SP)\n"
    "        CLR.L   -(SP)\n"
    "        PEA     $700C\n"
    "        JSR     HOLD\n"
    "        MOVE.L  SP,$7010\n"
    "DONE    BRA.S   DONE\n"
    "%_CAT   MOVE.L  A0,$7F00\n"
    "        MOVE.L  A1,$7F04\n"
    "        MOVE.L  A2,$7F08\n"
    "        MOVE.L  D0,$7F0C\n"
    "        MOVE.L  D1,$7F10\n"
    "        MOVE.L  D2,$7F14\n"
    "        MOVE.L  (SP)+,$7F20\n"
    "        MOVE.W  (SP)+,D0\n"
    "        MOVEA.L (SP)+,A1\n"
    "        MOVE.L  A1,$7F24\n"
    "        ADDQ.L  #1,A1\n"
    "        MOVE.W  D0,D1\n"
    "        LSL.W   #2,D1\n"
    "        MOVEA.L SP,A2\n"
    "        ADDA.W  D1,A2\n"
    "        MOVE.L  A2,$7F28\n"
    "        MOVEQ   #0,D2\n"
    "CAT1    MOVEA.L -(A2),A0\n"
    "        MOVEQ   #0,D1\n"
    "        MOVE.B  (A0)+,D1\n"
    "        ADD.W   D1,D2\n"
    "        BRA.S   CAT3\n"
    "CAT2    MOVE.B  (A0)+,(A1)+\n"
    "CAT3    DBRA    D1,CAT2\n"
    "        SUBQ.W  #1,D0\n"
    "        BNE.S   CAT1\n"
    "        MOVEA.L $7F24,A1\n"
    "        MOVE.B  D2,(A1)\n"
    "        MOVEA.L $7F28,SP\n"
    "        MOVE.L  $7F20,-(SP)\n"
    "        MOVEA.L $7F00,A0\n"
    "        MOVEA.L $7F04,A1\n"
    "        MOVEA.L $7F08,A2\n"
    "        MOVE.L  $7F0C,D0\n"
    "        MOVE.L  $7F10,D1\n"
    "        MOVE.L  $7F14,D2\n"
    "        RTS\n"
    "        .END\n";

static void check_lib(uint32_t base) {
    (void)base;
    /* Offsets as in Apple's FIB: the arms start right after a one-byte tag. */
    CHECK(r8(REC + 13) == 4, "un is not at 13: variant arms must start right after the tag at 10");
    CHECK(r16(REC + 8) == 36, "sizeof(fib) = %u, want 36", r16(REC + 8));
    CHECK(r16(REC + 14) == 8, "sizeof(entry) = %u, want 8 (bit fields share a word; nested arms overlap)", r16(REC + 14));
    /* status in bit 15, filler in 14..4, the 4-bit fk in 3..0 (Apple's DirEntry: nine file kinds). */
    CHECK(r16(REC + 18) == 0x8002, "status/filler/fk word = $%04X, want $8002 after filler := 0", r16(REC + 18));
    CHECK(r16(REC + 22) == 0xC61B, "date word = $%04X, want $C61B (year 99, day 1, month 11)", r16(REC + 22));
    CHECK(r8(REC + 25) == 1, "the nested CASE's tag `soft` is not at 25");
    CHECK(r16(REC + 26) == 1131, "maxb = %u, want 1000 + 2 + 30 + 99 read back from the bit fields", r16(REC + 26));
    CHECK(r16(REC + 28) == 0x1234, "nxtb is not at 28");
    CHECK(r16(0x7400 - 82) == 5, "the variable after an 80-byte FILE is not at -82(A5)");
    CHECK(r16(OUT) == 11, "set of 0..255 with $85: %u, want 11", r16(OUT));
    CHECK(r16(OUT + 2) == 10, "300 IN a set of 0..255: %u, want 10 (not a member)", r16(OUT + 2));
    CHECK(r16(OUT + 4) == 10, "-1 IN a set of 0..255: %u, want 10 (not a member)", r16(OUT + 4));
    CHECK(r32(OUT + 8) == 0xCAFE0002, "cast: $%X, want $CAFE0002 (pointer cast above $7FFF, cast as VAR argument)",
          r32(OUT + 8));
    CHECK(memcmp(ram + 0x7040, "\006abcdab", 7) == 0, "nested CONCAT as a string argument gave length %u", r8(0x7040));
    CHECK(r32(OUT + 12) == 0x123456, "@procedural-parameter = $%X, want the routine address $123456", r32(OUT + 12));
    CHECK(r32(OUT + 16) == STACK, "stack not balanced (SP=$%X)", r32(OUT + 16));
}

static void test_library_constructs(void) {
    printf("test_library_constructs\n");
    linker_t *lk = build(LIB_HARNESS, LIB_PASCAL);
    if (lk) run_both(lk, check_lib);
    parser_t p;
    codegen_t *cg = compile_only(LIB_PASCAL, &p);
    /* The set constant as Apple stores it: element e in bit e mod 8 of the
     * byte e div 8 back from the last. [$80,$84..$86,255,0]: byte 0 = $80
     * (255), byte 15 = $71, byte 31 = $01. */
    bool found = false;
    for (uint32_t i = 0; i + 32 <= cg->code_size; i += 2)
        if (cg->code[i] == 0x80 && cg->code[i + 15] == 0x71 && cg->code[i + 31] == 0x01 && cg->code[i + 16] == 0) {
            found = true;
            for (int k = 1; k < 31; k++)
                if (k != 15 && cg->code[i + k] != 0) found = false;
            if (found) break;
        }
    CHECK(found, "the 32-byte set constant is not in the code in Apple's representation");
    codegen_free(cg);
    free(cg);
    parser_free(&p);
}

/* ---- Apple's own library units, when the sources are there -------------- */

#define LIBPL_DIR "/LISA_OS/LIBS/LIBPL/"

static char *slurp(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    char *buf = calloc(1, 1 << 20);
    size_t n = buf ? fread(buf, 1, (1 << 20) - 1, f) : 0;
    fclose(f);
    if (buf) buf[n] = '\0';
    return buf;
}

/* Compile syscall, psyscall, an empty PASLIB and the four Pascal units of
 * IOSPASLIB, each seeing the ones before it, and compare what the library
 * file of Apple's Lisa OS 3.0 records: the size of each unit's data. */
static void test_iospaslib_units(void) {
    printf("test_iospaslib_units\n");
    const char *root = getenv("LISA_SOURCE");
    if (!root) root = "Lisa_Source";
    static const char *const files[] = {
        "/LISA_OS/LIBS/LIBOS/libos-syscall.text.unix.txt",
        "/LISA_OS/LIBS/LIBOS/libos-psyscall.text.unix.txt",
        NULL,   /* PASLIB: an empty unit, absent from Apple's release */
        LIBPL_DIR "libpl-UCLASCAL.TEXT.unix.txt",
        LIBPL_DIR "libpl-BLKIOINTR.TEXT.unix.txt",
        LIBPL_DIR "libpl-BLOCKIO.TEXT.unix.txt",
        LIBPL_DIR "libpl-PASHEAP.TEXT.unix.txt",
    };
    static const int want_data[] = { 0, 0, 0, 0x4E, 0xD8, 0x5C4, 0x22 };
    static const char *const want_entry[] = { "", "", "", "", "blkiointr", "blockio", "" };
    enum { NFILES = 7, MAXG = 16384, MAXT = 4096, MAXS = 8192 };
    char path[1024];
    snprintf(path, sizeof(path), "%s%s", root, files[5]);
    FILE *probe = fopen(path, "rb");
    if (!probe) {
        printf("  SKIPPED: Apple's sources not found under '%s' (set LISA_SOURCE)\n", root);
        return;
    }
    fclose(probe);

    cg_symbol_t *globals = calloc(MAXG, sizeof(cg_symbol_t));
    type_desc_t *types = calloc(MAXT, sizeof(type_desc_t));
    cg_proc_sig_t *sigs = calloc(MAXS, sizeof(cg_proc_sig_t));
    static lex_symbol_t symbols[LEX_MAX_SYMBOLS];
    int nglobals = 0, ntypes = 0, nsigs = 0, nsymbols = 0, a5_top = 0;
    /* The units stay allocated: later ones point into their type tables. */
    codegen_t *units[NFILES];
    parser_t *parsers[NFILES];
    char *sources[NFILES];
    for (int u = 0; u < NFILES; u++) {
        if (files[u]) {
            snprintf(path, sizeof(path), "%s%s", root, files[u]);
            sources[u] = slurp(path);
        } else {
            snprintf(path, sizeof(path), "PASLIB");
            sources[u] = strdup("UNIT PASLIB; INTRINSIC; INTERFACE IMPLEMENTATION END.\n");
        }
        parsers[u] = calloc(1, sizeof(parser_t));
        units[u] = calloc(1, sizeof(codegen_t));
        if (!sources[u] || !parsers[u] || !units[u] || !globals || !types || !sigs) {
            CHECK(false, "cannot read %s", path);
            return;
        }
        parser_init(parsers[u], sources[u], path);
        snprintf(parsers[u]->lex.source_root, sizeof(parsers[u]->lex.source_root), "%s", root);
        for (int i = 0; i < nsymbols; i++) lexer_define_symbol(&parsers[u]->lex, symbols[i].name, symbols[i].value);
        parsers[u]->lex.strict_symbols = true;
        ast_node_t *ast = parser_parse(parsers[u]);
        CHECK(ast && parsers[u]->num_errors == 0 && parsers[u]->lex.include_failures == 0 &&
              !parsers[u]->lex.undefined_symbol[0], "%s: %d parse errors, %d missing includes, undefined symbol '%s'",
              path, parsers[u]->num_errors, parsers[u]->lex.include_failures, parsers[u]->lex.undefined_symbol);
        if (!ast) return;
        nsymbols = 0;
        for (int i = 0; i < parsers[u]->lex.num_symbols && nsymbols < LEX_MAX_SYMBOLS; i++)
            symbols[nsymbols++] = parsers[u]->lex.symbols[i];
        codegen_t *cg = units[u];
        codegen_init(cg);
        cg->apple_global_top = &a5_top;
        cg->apple_unit_id = u + 1;
        cg->apple_iu_number_of = test_iu_table;
        cg->apple_stack_probe = true;
        strncpy(cg->current_file, path, sizeof(cg->current_file) - 1);
        cg->imported_globals = globals;
        cg->imported_globals_count = nglobals;
        cg->imported_types = types;
        cg->imported_types_count = ntypes;
        cg->imported_proc_sigs = sigs;
        cg->imported_proc_sigs_count = nsigs;
        codegen_generate(cg, ast);
        CHECK(cg->num_errors == 0, "%s: %d codegen errors (first: %s)", ast->name, cg->num_errors,
              cg->num_errors ? cg->errors[0] : "");
        CHECK(cg->apple_iu_data_size == want_data[u], "%s: unit data is $%X bytes, Apple's library says $%X",
              ast->name, cg->apple_iu_data_size, want_data[u]);
        CHECK(strcmp(cg->apple_unit_entry, want_entry[u]) == 0, "%s: unit entry '%s', want '%s'",
              ast->name, cg->apple_unit_entry, want_entry[u]);
        uint32_t covered = 0;
        bool named = true;
        for (int i = 0; i < cg->num_seg_extents; i++) {
            covered += cg->seg_extents[i].end - cg->seg_extents[i].start;
            if (!cg->seg_extents[i].seg[0]) named = false;
        }
        CHECK(covered == cg->code_size && named, "%s: %u of %u bytes of code are in a named segment",
              ast->name, covered, cg->code_size);
        for (int i = 0; i < cg->num_globals && nglobals < MAXG; i++)
            if (!cg->globals[i].is_external && !cg->globals[i].is_forward) globals[nglobals++] = cg->globals[i];
        for (int i = 0; i < cg->num_types && ntypes < MAXT; i++) types[ntypes++] = cg->types[i];
        for (int i = 0; i < cg->num_proc_sigs && nsigs < MAXS; i++)
            if (!cg->proc_sigs[i].owner_scope) sigs[nsigs++] = cg->proc_sigs[i];
    }
    CHECK(a5_top == 0, "%d bytes of A5 globals: every variable of the library belongs to an intrinsic unit", a5_top);
    /* Offsets read out of Apple's compiled code (iospaslib.obj). */
    static const struct { int unit; const char *name; int offset; } vars[] = {
        { 3, "pFinishedProc", -0x44 }, { 3, "authorOfUnit", -0x45 }, { 3, "numMethods", -0x26 },
        { 4, "IORslt", -2 }, { 4, "PConsWindow", -0x1A }, { 4, "PInWindow", -0x1C },
        { 4, "PInputfile", -0x6E }, { 4, "POutputfile", -0xC0 }, { 4, "PasTerm", -0xC4 },
        { 5, "initflag", -1 }, { 5, "inputfile", -0x244 }, { 5, "outputfile", -0x488 },
        { 5, "consoleRefnum", -0x594 }, { 5, "shellProcessid", -0x59A }, { 5, "tracefence", -0x5C4 },
        { 6, "HerrResult", -0x1A }, { 6, "plinitok", -0x1F }, { 6, "hdebug", -0x22 }, { 6, "heapstart", -0x14 },
    };
    for (size_t i = 0; i < sizeof(vars) / sizeof(vars[0]); i++)
        CHECK(global_offset(units[vars[i].unit], vars[i].name) == vars[i].offset, "%s at -$%X, Apple has it at -$%X",
              vars[i].name, -global_offset(units[vars[i].unit], vars[i].name), -vars[i].offset);
    /* blockio's PasTerm.VGotoxy(x, y): unit 102's pointer, PasTerm at -$C4, slice 1 method 3. */
    static const uint8_t gotoxy[] = { 0x20, 0x6D, 0x03, 0x94, 0x2F, 0x28, 0xFF, 0x3C, 0x4E, 0x95, 0x01, 0x03 };
    CHECK(code_has(units[5], gotoxy, sizeof(gotoxy)), "blockio does not call PasTerm.VGotoxy the way Apple's code does");
    /* blkiointr's class-init: PEA -$D4 of unit 102's data, then 2, 10, 4. */
    static const uint8_t init[] = { 0x20, 0x6D, 0x03, 0x94, 0x48, 0x68, 0xFF, 0x2C,
                                    0x3F, 0x3C, 0x00, 0x02, 0x3F, 0x3C, 0x00, 0x0A, 0x3F, 0x3C, 0x00, 0x04 };
    CHECK(code_has(units[4], init, sizeof(init)), "blkiointr's class-init differs from Apple's");
    for (int u = 0; u < NFILES; u++) {
        codegen_free(units[u]);
        free(units[u]);
        parser_free(parsers[u]);
        free(parsers[u]);
        free(sources[u]);
    }
    free(globals);
    free(types);
    free(sigs);
}

/* ---- constructs Apple's system.shell needs ----------------------------- */

/* Expected values are what Apple's compiled shell does with the same
 * source: string assignments move no more than the source holds, a bit
 * field alone in its byte is the whole byte (HWINT's KeyEvent.key), and
 * a WITH record is located once even when the body's calls change the
 * index. */
static const char *SHELL_PASCAL =
    "unit t; interface\n"
    "type e_name = string[32]; s2 = string[2]; s8 = string[8];\n"
    "     kev = packed record key: 0..127; ascii: char; state: integer end;\n"
    "     item = record tag, val: integer end;\n"
    "     port = record bits: array[1..54] of integer end;\n"
    "var idx: integer; items: array[0..3] of item; pp: ^port;\n"
    "procedure Lit(var s, t: e_name; var w: s2);\n"
    "procedure Widen(var big: e_name; var small: s8);\n"
    "procedure Narrow(var small: s8; var big: e_name);\n"
    "procedure SetKey(var k: kev);\n"
    "function GetKey(var k: kev): integer;\n"
    "procedure WithCall;\n"
    "procedure WithNested;\n"
    "procedure Go(x, y: integer);\n"
    "implementation\n"
    "procedure Go; begin gotoxy(x, y + 1); new(pp) end;\n"
    "procedure Lit; begin s := '#'; t := ''; w := 'XX' end;\n"
    "procedure Widen; begin big := small end;\n"
    "procedure Narrow; begin small := big end;\n"
    "procedure SetKey; begin k.key := 6; k.ascii := 'A'; k.state := 258 end;\n"
    "function GetKey; begin GetKey := k.key end;\n"
    "procedure Bump; begin idx := idx + 1 end;\n"
    "procedure WithCall;\n"
    "begin idx := 1; with items[idx] do begin tag := 11; Bump; val := 22 end end;\n"
    "procedure WithNested;\n"
    "var j: integer; loc: array[0..3] of item;\n"
    "  procedure Step; begin j := j + 1 end;\n"
    "begin\n"
    "  j := 0; loc[0].val := 0; loc[1].val := 0;\n"
    "  with loc[j] do begin Step; val := 33 end;\n"
    "  items[3].tag := loc[0].val; items[3].val := loc[1].val\n"
    "end;\n"
    "end.\n";

static const char *SHELL_HARNESS =
    "        .PROC   HARNESS\n"
    "        .REF    LIT,WIDEN,NARROW,SETKEY,GETKEY,WITHCALL,WITHNESTED,GO\n"
    "        .DEF    %_GOTOXY,%_NEW\n"
    "        LEA     $7F00,A5\n"
    "        LEA     $7800,A0\n"
    "        MOVE.W  #255,D0\n"
    "FILL    MOVE.B  #$EE,(A0)+\n"
    "        DBRA    D0,FILL\n"
    "        PEA     $7800\n"               /* s */
    "        PEA     $7830\n"               /* t */
    "        PEA     $7860\n"               /* w */
    "        JSR     LIT\n"
    "        MOVE.L  #$03616263,$7880\n"    /* small = 'abc' */
    "        PEA     $7890\n"
    "        PEA     $7880\n"
    "        JSR     WIDEN\n"
    "        MOVE.L  #$20515253,$78C0\n"    /* big = 32 chars starting 'QRS' */
    "        PEA     $78B0\n"
    "        PEA     $78C0\n"
    "        JSR     NARROW\n"
    "        PEA     $7870\n"
    "        JSR     SETKEY\n"
    "        MOVE.B  #8,$7878\n"            /* an event as LIBHW writes it: key code in the whole byte */
    "        CLR.W   -(SP)\n"
    "        PEA     $7878\n"
    "        JSR     GETKEY\n"
    "        MOVE.W  (SP)+,$7000\n"
    "        JSR     WITHCALL\n"
    "        JSR     WITHNESTED\n"
    "        MOVE.W  #3,-(SP)\n"
    "        MOVE.W  #4,-(SP)\n"
    "        JSR     GO\n"
    "        MOVE.L  SP,$7004\n"
    "DONE    BRA.S   DONE\n"
    /* %_GOTOXY (source-osintpaslib): the X word, then the Y word. */
    "%_GOTOXY MOVE.L (SP)+,A0\n"
    "        MOVE.W  (SP)+,$700A\n"
    "        MOVE.W  (SP)+,$7008\n"
    "        JMP     (A0)\n"
    /* %_NEW(var ptr; size: integer), as PASHEAP declares it. */
    "%_NEW   MOVE.L  (SP)+,A0\n"
    "        MOVE.W  (SP)+,$700C\n"
    "        MOVE.L  (SP)+,A1\n"
    "        MOVE.L  #$00123456,(A1)\n"
    "        JMP     (A0)\n"
    "        .END\n";

static void check_shell(uint32_t base) {
    (void)base;
    CHECK(r8(0x7800) == 1 && r8(0x7801) == '#' && r8(0x7802) == 0xEE,
          "s := '#' wrote %02X %02X %02X, want 01 23 and nothing after", r8(0x7800), r8(0x7801), r8(0x7802));
    CHECK(r8(0x7830) == 0 && r8(0x7831) == 0xEE, "t := '' wrote %02X %02X, want 00 and nothing after",
          r8(0x7830), r8(0x7831));
    CHECK(r8(0x7860) == 2 && r8(0x7861) == 'X' && r8(0x7862) == 'X' && r8(0x7863) == 0xEE,
          "w := 'XX' wrote %02X %02X %02X %02X", r8(0x7860), r8(0x7861), r8(0x7862), r8(0x7863));
    /* string[32] := string[8] moves the 10 bytes of the source. */
    CHECK(r32(0x7890) == 0x03616263 && r8(0x7899) == 0xEE && r8(0x789A) == 0xEE,
          "big := small: %08X, byte 9/10 = %02X %02X (want the source's 10 bytes only)",
          r32(0x7890), r8(0x7899), r8(0x789A));
    /* string[8] := string[32] moves the 10 bytes the target has. */
    CHECK(r32(0x78B0) == 0x20515253 && r8(0x78B9) == 0xEE && r8(0x78BA) == 0xEE,
          "small := big: %08X, byte 9/10 = %02X %02X", r32(0x78B0), r8(0x78B9), r8(0x78BA));
    CHECK(r8(0x7870) == 6 && r8(0x7871) == 'A' && r16(0x7872) == 258,
          "KeyEvent bytes %02X %02X %04X, want 06 41 0102 (key is the whole first byte)",
          r8(0x7870), r8(0x7871), r16(0x7872));
    CHECK(r16(OUT) == 8, "k.key read %u from a byte holding 8", r16(OUT));
    /* items at -18(A5): the WITH kept items[1] although Bump moved idx to 2. */
    CHECK(r16(0x7F00 - 18 + 4) == 11 && r16(0x7F00 - 18 + 6) == 22 && r16(0x7F00 - 18 + 10) == 0,
          "with items[idx]: items[1] = (%u, %u), items[2].val = %u; want (11, 22), 0",
          r16(0x7F00 - 18 + 4), r16(0x7F00 - 18 + 6), r16(0x7F00 - 18 + 10));
    CHECK(r16(0x7F00 - 18 + 12) == 33 && r16(0x7F00 - 18 + 14) == 0,
          "with loc[j] and a nested routine changing j: loc[0].val = %u, loc[1].val = %u; want 33, 0",
          r16(0x7F00 - 18 + 12), r16(0x7F00 - 18 + 14));
    /* Apple's shell: MOVE.W x,-(SP) ; MOVE.W y,-(SP) ; %_GOTOXY, and for
     * New(myPort): PEA myPort ; MOVE.W #108,-(SP) ; %_NEW. pp is at -22(A5). */
    CHECK(r16(OUT + 8) == 3 && r16(OUT + 10) == 5, "gotoxy(3, 4 + 1) passed X=%u Y=%u", r16(OUT + 8), r16(OUT + 10));
    CHECK(r16(OUT + 12) == 108 && r32(0x7F00 - 22) == 0x123456,
          "new(pp) passed size %u and stored $%X through its first argument; want 108, $123456",
          r16(OUT + 12), r32(0x7F00 - 22));
    CHECK(r32(OUT + 4) == STACK, "stack not balanced (SP=$%X)", r32(OUT + 4));
}

static bool has_reloc(const codegen_t *cg, const char *sym) {
    for (int i = 0; i < cg->num_relocs; i++)
        if (strcmp(cg->relocs[i].symbol, sym) == 0) return true;
    return false;
}

/* Stand-ins for the runtime a main program needs. %_CAT as documented in
 * source-osintpaslib: the N source addresses, the result address, N. */
static const char *MAIN_HARNESS =
    "        .PROC   HARNESS\n"
    "        .REF    MAINENTR\n"
    "        .DEF    %_BEGIN,%_INIT,%_TERM,%_END,%_CAT\n"
    "        CLR.L   -(SP)\n"
    "        CLR.L   -(SP)\n"
    "        MOVE.L  #$400,-(SP)\n"         /* becomes 16(A5): bytes of globals */
    "        CLR.L   -(SP)\n"
    "        CLR.L   -(SP)\n"
    "        JSR     MAINENTR\n"
    "        MOVE.L  SP,$7010\n"
    "DONE    BRA.S   DONE\n"
    "%_BEGIN\n"
    "%_INIT\n"
    "%_TERM\n"
    "%_END   RTS\n"
    "%_CAT   MOVE.L  (SP)+,A2\n"
    "        MOVE.W  (SP)+,D2\n"
    "        MOVE.L  (SP)+,A1\n"
    "        MOVE.W  D2,D1\n"
    "        LSL.W   #2,D1\n"
    "        LEA     0(SP,D1.W),A3\n"
    "        CLR.W   D3\n"
    "        LEA     1(A1),A4\n"
    "CATNEXT MOVE.L  -(A3),A0\n"
    "        CLR.W   D0\n"
    "        MOVE.B  (A0)+,D0\n"
    "        ADD.W   D0,D3\n"
    "        BRA.S   CATTEST\n"
    "CATCOPY MOVE.B  (A0)+,(A4)+\n"
    "CATTEST DBRA    D0,CATCOPY\n"
    "        SUBQ.W  #1,D2\n"
    "        BNE.S   CATNEXT\n"
    "        MOVE.B  D3,(A1)\n"
    "        ADDA.W  D1,SP\n"
    "        JMP     (A2)\n"
    "        .END\n";

/* WITH and CONCAT in a main program body: it has no frame, so their
 * temporaries are hidden program variables below A5. */
static const char *MAIN_PASCAL =
    "program t;\n"
    "type rec = record a, b: integer end; pi = ^integer; str = string[40];\n"
    "var i: integer; arr: array[0..3] of rec; s, u: str; out: pi;\n"
    "procedure Bump; begin i := i + 1 end;\n"
    "procedure Take(x: str); begin out := pointer(28680); out^ := length(x) end;\n"
    "begin\n"
    "  i := 1; arr[2].b := 0;\n"
    "  with arr[i] do begin a := 5; Bump; b := 7 end;\n"
    "  out := pointer(28672); out^ := arr[1].a * 100 + arr[1].b;\n"
    "  out := pointer(28674); out^ := arr[2].b;\n"
    "  s := 'ab'; u := concat(s, 'cd', s);\n"
    "  out := pointer(28676); out^ := length(u);\n"
    "  out := pointer(28678); out^ := ord(u[6]);\n"
    "  Take(concat(u, '!'))\n"
    "end.\n";

static void check_main(uint32_t base) {
    (void)base;
    CHECK(r16(OUT) == 507, "main-body WITH: arr[1] gives %u, want 507", r16(OUT));
    CHECK(r16(OUT + 2) == 0, "main-body WITH wrote arr[2].b = %u", r16(OUT + 2));
    CHECK(r16(OUT + 4) == 6 && r16(OUT + 6) == 'b', "main-body CONCAT: length %u, last char %u; want 6, 'b'",
          r16(OUT + 4), r16(OUT + 6));
    CHECK(r16(OUT + 8) == 7, "CONCAT as an argument in the main body: length %u, want 7", r16(OUT + 8));
    CHECK(r32(OUT + 16) == STACK - 20, "main program left SP=$%X, want $%X", r32(OUT + 16), STACK - 20);
}

/* One compile pass of MAIN_PASCAL; `first` is the earlier pass, if any. */
static codegen_t *compile_main_pass(parser_t *p, int *global_top, codegen_t *first) {
    parser_init(p, MAIN_PASCAL, "prog");
    ast_node_t *ast = parser_parse(p);
    codegen_t *cg = calloc(1, sizeof(codegen_t));
    codegen_init(cg);
    cg->apple_global_top = global_top;
    cg->apple_unit_id = 1;
    cg->apple_main_program = true;
    if (first) {
        cg->imported_globals = first->globals;
        cg->imported_globals_count = first->num_globals;
    }
    strncpy(cg->current_file, "prog", sizeof(cg->current_file) - 1);
    if (ast) codegen_generate(cg, ast);
    return cg;
}

static void test_shell_constructs(void) {
    printf("test_shell_constructs\n");
    linker_t *lk = build(SHELL_HARNESS, SHELL_PASCAL);
    if (lk) run_both(lk, check_shell);

    parser_t p;
    codegen_t *cg = compile_only(
        "unit t; interface implementation\n"
        "procedure P; begin halt end;\n"
        "end.\n", &p);
    CHECK(cg->num_errors == 0, "%d codegen errors", cg->num_errors);
    /* Apple's heapError: a call of %_HALT with nothing pushed. */
    static const uint8_t spin[] = { 0x60, 0xFC };
    CHECK(has_reloc(cg, "%_HALT") && !code_has(cg, spin, sizeof(spin)), "HALT does not call %%_HALT");
    codegen_free(cg);
    free(cg);
    parser_free(&p);
    expect_compile_error("NEW with variant tags",
        "unit t; interface implementation\n"
        "type r = record case boolean of true: (a: integer); false: (b: longint) end;\n"
        "var q: ^r;\n"
        "procedure P; begin new(q, true) end;\n"
        "end.\n");
    expect_compile_error("a literal longer than the string it is assigned to",
        "unit t; interface implementation\n"
        "var s: string[2];\n"
        "procedure P; begin s := 'abc' end;\n"
        "end.\n");

    /* Two passes, as the build makes them: the second finds the temporaries
     * where the first put them and allocates nothing more. */
    parser_t p1, p2;
    int top = 0;
    codegen_t *c1 = compile_main_pass(&p1, &top, NULL);
    int top1 = top;
    codegen_t *c2 = compile_main_pass(&p2, &top, c1);
    CHECK(c1->num_errors == 0 && c2->num_errors == 0, "main program: %d and %d codegen errors",
          c1->num_errors, c2->num_errors);
    /* i, arr, s, u, out = 2 + 16 + 42 + 42 + 4; then one WITH address and two 256-byte strings. */
    CHECK(top1 == 106 + 4 + 256 + 256, "main-body temporaries: %d bytes of globals, want %d", top1, 106 + 4 + 512);
    CHECK(top == top1, "the second pass allocated %d more bytes of globals", top - top1);
    CHECK(c1->code_size == c2->code_size && memcmp(c1->code, c2->code, c1->code_size) == 0,
          "the two passes generated different code");
    /* The WITH address is kept below A5: MOVE.L A0,-110(A5). */
    static const uint8_t with_store[] = { 0x2B, 0x48, 0xFF, 0x92 };
    CHECK(code_has(c2, with_store, sizeof(with_store)), "no MOVE.L A0,-110(A5) for the main body's WITH");
    if (c2->num_errors == 0 && c2->program_entry >= 0) {
        lk = calloc(1, sizeof(linker_t));
        linker_init(lk);
        cg_symbol_t *syms = calloc((size_t)c2->num_globals + 1, sizeof(cg_symbol_t));
        memcpy(syms, c2->globals, (size_t)c2->num_globals * sizeof(cg_symbol_t));
        strcpy(syms[c2->num_globals].name, "MAINENTR");
        syms[c2->num_globals].offset = c2->program_entry;
        bool ok = load_asm(lk, "harness", MAIN_HARNESS) &&
                  linker_load_codegen(lk, "prog", c2->code, c2->code_size, syms, c2->num_globals + 1,
                                      c2->relocs, c2->num_relocs);
        if (ok) lk->modules[lk->num_modules - 1]->is_program = true;
        ok = ok && load_asm(lk, "runtime", RUNTIME_ASM) && linker_link(lk);
        CHECK(ok, "main program did not link (%d errors)", linker_get_error_count(lk));
        free(syms);
        if (ok) run_both(lk, check_main);
        else { linker_free(lk); free(lk); }
    }
    codegen_free(c1); free(c1); parser_free(&p1);
    codegen_free(c2); free(c2); parser_free(&p2);
}

/* ---- gap-fill routines (gapfill/LIBPL) --------------------------------- */

static char *read_text(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { CHECK(false, "cannot open %s (run the tests from the repo root)", path); return NULL; }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    rewind(f);
    char *text = calloc((size_t)n + 1, 1);
    if (fread(text, 1, (size_t)n, f) != (size_t)n) { CHECK(false, "short read of %s", path); }
    fclose(f);
    return text;
}

static linker_t *link_asm(const char *a_name, const char *a, const char *b_name, const char *b) {
    linker_t *lk = calloc(1, sizeof(linker_t));
    linker_init(lk);
    bool ok = load_asm(lk, a_name, a);
    if (ok) lk->modules[0]->is_program = true;
    if (!ok || (b && !load_asm(lk, b_name, b)) || !linker_link(lk)) {
        CHECK(false, "%s: build failed (%d link errors)", a_name, linker_get_error_count(lk));
        linker_free(lk);
        free(lk);
        return NULL;
    }
    return lk;
}

static void check_pwrii(uint32_t base) {
    (void)base;
    static const int32_t want[] = { 243, 1, -8, 0, 1, 7, 1024, 16 };
    for (int i = 0; i < 8; i++)
        CHECK((int32_t)r32(OUT + 4 * (uint32_t)i) == want[i], "%%I_PWRII case %d = %d, want %d",
              i, (int32_t)r32(OUT + 4 * (uint32_t)i), want[i]);
    CHECK(r32(OUT + 32) == STACK, "%%I_PWRII left SP at $%X, want $%X", r32(OUT + 32), STACK);
    CHECK(r32(OUT + 36) == 0x11111111 && r32(OUT + 40) == 0x22222222 && r32(OUT + 44) == 0x33333333,
          "%%I_PWRII changed D0-D2: %08X %08X %08X", r32(OUT + 36), r32(OUT + 40), r32(OUT + 44));
}

/* Our %I_PWRII against stub multiply/divide with Apple's stack interface. */
static void test_gapfill_pwrii(void) {
    printf("test_gapfill_pwrii\n");
    char *body = read_text("gapfill/LIBPL/LIBPL-PWRII.TEXT");
    if (!body) return;
    static const struct { int base, exp; } cases[] = {
        {3, 5}, {2, 0}, {-2, 3}, {2, -1}, {1, -3}, {7, 1}, {2, 10}, {-4, 2} };
    char src[8192];
    int n = snprintf(src, sizeof(src),
        "        .PROC   MATH\n"
        "        MOVE.L  #$11111111,D0\n"
        "        MOVE.L  #$22222222,D1\n"
        "        MOVE.L  #$33333333,D2\n");
    for (int i = 0; i < 8; i++)
        n += snprintf(src + n, sizeof(src) - (size_t)n,
            "        MOVE.L  #%d,-(SP)\n"
            "        MOVE.L  #%d,-(SP)\n"
            "        JSR     %%I_PWRII\n"
            "        MOVE.L  (SP)+,$%X\n", cases[i].base, cases[i].exp, OUT + 4 * i);
    n += snprintf(src + n, sizeof(src) - (size_t)n,
        "        MOVE.L  SP,$%X\n"
        "        MOVE.L  D0,$%X\n"
        "        MOVE.L  D1,$%X\n"
        "        MOVE.L  D2,$%X\n"
        "PARK    BRA.S   PARK\n"
        "%%I_MUL4 MOVE.L  D0,-(SP)\n"
        "        MOVE.L  8(SP),D0\n"
        "        MULS    14(SP),D0\n"
        "        MOVE.L  D0,12(SP)\n"
        "        MOVE.L  (SP)+,D0\n"
        "        MOVE.L  (SP)+,(SP)\n"
        "        RTS\n"
        "%%I_DIV4 MOVE.L  D0,-(SP)\n"
        "        MOVE.L  12(SP),D0\n"
        "        DIVS    10(SP),D0\n"
        "        EXT.L   D0\n"
        "        MOVE.L  D0,12(SP)\n"
        "        MOVE.L  (SP)+,D0\n"
        "        MOVE.L  (SP)+,(SP)\n"
        "        RTS\n", OUT + 32, OUT + 36, OUT + 40, OUT + 44);
    snprintf(src + n, sizeof(src) - (size_t)n, "%s", body);
    free(body);
    linker_t *lk = link_asm("pwrii", src, NULL, NULL);
    if (lk) run_both(lk, check_pwrii);
}

static void check_pasmem(uint32_t base) {
    (void)base;
    CHECK(r32(OUT) == 0x00123456, "%%_MEMAV returned %08X, want 00123456", r32(OUT));
    CHECK(r16(OUT + 4) == 6153, "%%_HEAPRES returned %d, want 6153", r16(OUT + 4));
    CHECK(r32(OUT + 6) == STACK, "PASMEM left SP at $%X, want $%X", r32(OUT + 6), STACK);
    CHECK(r32(OUT + 10) == 0x44444444 && r32(OUT + 14) == 0x00005555,
          "PASMEM did not preserve registers: D3=%08X A2=%08X", r32(OUT + 10), r32(OUT + 14));
}

/* Our %_MEMAV/%_HEAPRES: result appears on the stack, registers survive
 * Pascal callees that clobber them. */
static void test_gapfill_pasmem(void) {
    printf("test_gapfill_pasmem\n");
    char *body = read_text("gapfill/LIBPL/LIBPL-PASMEM.TEXT");
    if (!body) return;
    char harness[2048];
    snprintf(harness, sizeof(harness),
        "        .PROC   HARNESS\n"
        "        .DEF    %%_PHWORD,%%_HHEAPR\n"
        "        .REF    %%_MEMAV,%%_HEAPRE\n"
        "        MOVE.L  #$44444444,D3\n"
        "        MOVE.L  #$5555,A2\n"
        "        JSR     %%_MEMAV\n"
        "        MOVE.L  (SP)+,$%X\n"
        "        JSR     %%_HEAPRE\n"
        "        MOVE.W  (SP)+,$%X\n"
        "        MOVE.L  SP,$%X\n"
        "        MOVE.L  D3,$%X\n"
        "        MOVE.L  A2,$%X\n"
        "PARK    BRA.S   PARK\n"
        "%%_PHWORD MOVE.L #$123456,4(SP)\n"
        "        MOVEQ   #0,D3\n"
        "        SUBA.L  A2,A2\n"
        "        RTS\n"
        "%%_HHEAPR MOVE.W #6153,4(SP)\n"
        "        MOVEQ   #0,D3\n"
        "        SUBA.L  A2,A2\n"
        "        RTS\n"
        "        .END\n", OUT, OUT + 4, OUT + 6, OUT + 10, OUT + 14);
    linker_t *lk = link_asm("harness", harness, "pasmem", body);
    free(body);
    if (lk) run_both(lk, check_pasmem);
}

/* ---- Sys1Lib: sets on the stack, text files, constant conditions --------- */

static const char *STACKSET_PASCAL =
    "unit t; interface\n"
    "type big = set of 0..63;\n"
    "     res = array[0..7] of integer;\n"
    "     pres = ^res;\n"
    "procedure Sets(r: pres; i: integer);\n"
    "implementation\n"
    "procedure Sets;\n"
    "var a, b: big; s: set of 0..7;\n"
    "begin\n"
    "  a := [];\n"
    "  a := a + [i];\n"
    "  a := a + [3, i + 1..i + 3];\n"
    "  b := [3, 60];\n"
    "  r^[0] := ord(40 in a) + 2 * ord(44 in a) + 4 * ord(i + 3 in a) + 8 * ord(63 in a);\n"
    "  r^[1] := ord(a = b) + 2 * ord(a <> b) + 4 * ord(a * b = [3]) + 8 * ord(a - b = [40..43]);\n"
    "  b := a;\n"
    "  r^[2] := ord(a = b) + 2 * ord(b <= a) + 4 * ord(a >= b + [5]);\n"
    "  s := [i - 39];\n"
    "  r^[3] := ord(s = [1]) + 2 * ord(i in [3, i]) + 4 * ord(i in [3, i + 1]);\n"
    "  r^[4] := ord(100 in a) + 2 * ord(-1 in a) + 4 * ord(3 in a);\n"
    "  s := [];\n"
    "  s := s + [i - 38, 5];\n"
    "  r^[5] := ord(s = [2, 5]);\n"
    "end;\n"
    "end.\n";

static const char *STACKSET_HARNESS =
    "        .PROC   HARNESS\n"
    "        .REF    SETS\n"
    "        LEA     $7400,A5\n"
    "        PEA     $7000\n"
    "        MOVE.W  #40,-(SP)\n"
    "        JSR     SETS\n"
    "        MOVE.L  SP,$7010\n"
    "DONE    BRA.S   DONE\n"
    "        .END\n";

static void check_stack_sets(uint32_t base) {
    (void)base;
    CHECK(r16(OUT) == 5, "IN on a 64-element set built at run time: %u, want 5", r16(OUT));
    CHECK(r16(OUT + 2) == 14, "=, <>, * and - on 64-element sets: %u, want 14", r16(OUT + 2));
    CHECK(r16(OUT + 4) == 3, "copy, <= and >= on 64-element sets: %u, want 3", r16(OUT + 4));
    CHECK(r16(OUT + 6) == 3, "small set from a run-time element, IN a run-time constructor: %u, want 3", r16(OUT + 6));
    CHECK(r16(OUT + 8) == 4, "elements outside the set: %u, want 4", r16(OUT + 8));
    CHECK(r16(OUT + 10) == 1, "union into a one-byte set: %u, want 1", r16(OUT + 10));
    CHECK(r32(OUT + 16) == STACK, "stack not balanced (SP=$%X)", r32(OUT + 16));
}

/* Sets of more than 32 elements run on Apple's own PASSET (LIBPL). */
static void test_stack_sets(void) {
    printf("test_stack_sets\n");
    const char *root = getenv("LISA_SOURCE");
    if (!root) root = "Lisa_Source";
    char path[1024];
    snprintf(path, sizeof(path), "%s%s", root, "/LISA_OS/LIBS/LIBPL/libpl-PASSET.TEXT.unix.txt");
    char *passet = slurp(path);
    if (!passet) {
        printf("  SKIPPED: Apple's sources not found under '%s' (set LISA_SOURCE)\n", root);
        return;
    }
    linker_t *lk = calloc(1, sizeof(linker_t));
    linker_init(lk);
    bool ok = load_asm(lk, "harness", STACKSET_HARNESS) && load_pascal(lk, "unit", STACKSET_PASCAL) &&
              load_asm(lk, "passet", passet) && load_asm(lk, "runtime", RUNTIME_ASM) && linker_link(lk);
    free(passet);
    CHECK(ok, "build failed (%d link errors)", linker_get_error_count(lk));
    if (ok) run_both(lk, check_stack_sets);
    else { linker_free(lk); free(lk); }
}

static bool has_reloc_to(const codegen_t *cg, const char *sym) {
    for (int i = 0; i < cg->num_relocs; i++)
        if (strcmp(cg->relocs[i].symbol, sym) == 0) return true;
    return false;
}

/* File I/O as Apple's compiler calls the runtime (Menus' ReadMenu, UnitFile). */
static void test_file_io_encoding(void) {
    printf("test_file_io_encoding\n");
    parser_t p;
    codegen_t *cg = compile_only(
        "unit t; interface implementation\n"
        "type s20 = string[20];\n"
        "var g: file; cnt: integer;\n"
        "procedure R(var f: text; var n: integer; var s: s20; b: boolean);\n"
        "begin readln(f, n); read(f, s); writeln(f, b); write(b:3) end;\n"
        "procedure F(var name: s20; var buf: s20);\n"
        "begin\n"
        "  rewrite(g, name); reset(g, name);\n"
        "  cnt := blockread(g, buf, 2, 7); cnt := blockwrite(g, buf, 2);\n"
        "  close(g, lock); close(g);\n"
        "  cnt := ioresult;\n"
        "  cnt := scaneq(10, 'x', buf) + scanne(10, 'x', buf)\n"
        "end;\n"
        "end.\n", &p);
    CHECK(cg->num_errors == 0, "%d codegen errors", cg->num_errors);
    /* MOVE.L 20(A6),-(SP) ; JSR %R_I ; ... ; MOVE.L (SP)+,D0 ; MOVE.W D0,(A0) */
    static const uint8_t read_int[] = { 0x20, 0x1F, 0x30, 0x80 };
    /* MOVE.W #20,-(SP) ; JSR %R_STR */
    static const uint8_t read_str[] = { 0x3F, 0x3C, 0x00, 0x14, 0x4E, 0xBA };
    /* MOVE.B b,-(SP) ; MOVE.W #5,-(SP) ; JSR %W_B */
    static const uint8_t write_bool[] = { 0x1F, 0x2E, 0x00, 0x08, 0x3F, 0x3C, 0x00, 0x05, 0x4E, 0xBA };
    /* MOVE.W #-1,-(SP) ; JSR: an untyped file, and a sequential BLOCKWRITE */
    static const uint8_t kind_file[] = { 0x3F, 0x3C, 0xFF, 0xFF, 0x4E, 0xBA };
    /* MOVE.W #1,-(SP) ; JSR %_CLOSE */
    static const uint8_t close_lock[] = { 0x3F, 0x3C, 0x00, 0x01, 0x4E, 0xBA };
    CHECK(code_has(cg, read_int, sizeof(read_int)), "READ of an integer does not pop a long and store a word");
    CHECK(code_has(cg, read_str, sizeof(read_str)), "READ of a string does not pass its maximum length");
    CHECK(code_has(cg, write_bool, sizeof(write_bool)), "a boolean is not written with the default width 5");
    CHECK(code_has(cg, kind_file, sizeof(kind_file)), "REWRITE of an untyped file does not pass kind -1");
    CHECK(code_has(cg, close_lock, sizeof(close_lock)), "CLOSE(f, LOCK) does not pass mode 1");
    static const char *const calls[] = { "%R_I", "%R_LN", "%R_STR", "%W_B", "%W_LN", "%_REWRT", "%_RESET",
                                         "%_BLKRD", "%_BLKWR", "%_CLOSE", "%_IORES", "%_SCANE", "%_SCANN" };
    for (size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); i++)
        CHECK(has_reloc_to(cg, calls[i]), "no call to %s", calls[i]);
    /* The standard output file is not used when a file is named: no MOVE.L 12(A5),-(SP) in R before %W_LN. */
    codegen_free(cg);
    free(cg);
    parser_free(&p);

    /* PRSTDINFO's data size in Apple's library puts a Text variable at 602 bytes. */
    cg = compile_only(
        "unit t; interface\n"
        "var a: integer; f: text; b: integer;\n"
        "implementation end.\n", &p);
    CHECK(global_offset(cg, "a") - global_offset(cg, "b") == 604, "a Text variable takes %d bytes, want 602",
          global_offset(cg, "a") - global_offset(cg, "b") - 2);
    codegen_free(cg);
    free(cg);
    parser_free(&p);
}

/* A constant condition leaves only the branch taken (Apple's HLockN has no
 * trace of `IF fTstHz THEN WRITELN(...)`), and a procedure's own types hide
 * outer ones without replacing them. */
static void test_constant_conditions_and_local_types(void) {
    printf("test_constant_conditions_and_local_types\n");
    parser_t p;
    codegen_t *cg = compile_only(
        "unit t; interface implementation\n"
        "const dbg = false; lim = 3;\n"
        "type rec = record dbg: boolean end;\n"
        "var g: integer;\n"
        "procedure A(var r: rec);\n"
        "begin\n"
        "  if dbg then writeln('never');\n"
        "  if dbg or (lim > 4) then g := 1 else g := 2;\n"
        "  if not dbg and (lim = 3) then g := g + 1;\n"
        "  with r do if dbg then g := 7\n"
        "end;\n"
        "end.\n", &p);
    CHECK(cg->num_errors == 0, "%d codegen errors", cg->num_errors);
    CHECK(!has_reloc_to(cg, "%W_STR") && !has_reloc_to(cg, "%W_LN"), "code was generated for `if false then writeln`");
    int branches = 0;
    for (uint32_t i = 0; i + 2 <= cg->code_size; ) {
        int n = p68_insn_length(cg->code + i, cg->code_size - i);
        CHECK(n > 0, "undecodable instruction at %u", i);
        if (n <= 0) break;
        if ((cg->code[i] & 0xF0) == 0x60 && cg->code[i] > 0x61) branches++;
        i += (uint32_t)n;
    }
    CHECK(branches == 1, "%d conditional branches, want 1 (only the WITH field `dbg` is tested at run time)", branches);
    codegen_free(cg);
    free(cg);
    parser_free(&p);

    cg = compile_only(
        "unit t; interface implementation\n"
        "type T = integer;\n"
        "var g: T;\n"
        "procedure A;\n"
        "type T = array[0..9] of longint;\n"
        "var x: T;\n"
        "begin x[1] := 1 end;\n"
        "procedure B;\n"
        "var y: T;\n"
        "begin y := 5; g := y end;\n"
        "end.\n", &p);
    CHECK(cg->num_errors == 0, "%d codegen errors", cg->num_errors);
    /* B's frame holds one word: LINK A6,#-2. A's local T must not have replaced the unit's. */
    static const uint8_t link_word[] = { 0x4E, 0x56, 0xFF, 0xFE };
    static const uint8_t link_array[] = { 0x4E, 0x56, 0xFF, 0xD8 };
    CHECK(code_has(cg, link_word, sizeof(link_word)), "after a procedure with a local type T, the unit's T is not an integer");
    CHECK(code_has(cg, link_array, sizeof(link_array)), "the local type T (40 bytes) was not used inside its procedure");
    codegen_free(cg);
    free(cg);
    parser_free(&p);

    /* A routine belongs to the segment in force at its body (Menus' ReadMenu). */
    cg = compile_only(
        "unit t; interface implementation\n"
        "{$S first}\n"
        "procedure A;\n"
        "var i: integer;\n"
        "{$S second}\n"
        "begin i := 1 end;\n"
        "procedure B;\n"
        "begin end;\n"
        "end.\n", &p);
    CHECK(cg->num_errors == 0, "%d codegen errors", cg->num_errors);
    CHECK(cg->num_seg_extents == 2 && strcmp(cg->seg_extents[0].seg, "second") == 0 &&
          strcmp(cg->seg_extents[1].seg, "second") == 0,
          "segments '%s' and '%s', want 'second' for both", cg->seg_extents[0].seg, cg->seg_extents[1].seg);
    codegen_free(cg);
    free(cg);
    parser_free(&p);
}

/* QuickDraw's `EOR #4,D5`, and INTRASM's VERYWEAK: a label in one
 * procedure, an equate in others. */
static void test_asm_sys1lib_fixes(void) {
    printf("test_asm_sys1lib_fixes\n");
    asm68k_t *as = assemble(
        "        .PROC   ONE\n"
        "VW      .EQU    8\n"
        "        EOR     #4,D5\n"
        "        EOR.B   #$FF,6(A6)\n"
        "        MOVE.B  VW(A6),D2\n"
        "        RTS\n"
        "        .PROC   TWO\n"
        "        BEQ     VW\n"
        "        NOP\n"
        "VW      RTS\n"
        "        .PROC   THREE\n"
        "VW      .EQU    10\n"
        "        MOVE.B  VW(A6),D2\n"
        "        RTS\n"
        "        .END\n");
    CHECK(asm68k_get_error_count(as) == 0, "%d assembly errors", asm68k_get_error_count(as));
    CHECK(word_at(as, 0) == 0x0A45 && word_at(as, 2) == 0x0004, "EOR #4,D5 = %04X %04X, want EORI.W 0A45 0004",
          word_at(as, 0), word_at(as, 2));
    CHECK(word_at(as, 4) == 0x0A2E && word_at(as, 6) == 0x00FF && word_at(as, 8) == 0x0006,
          "EOR.B #$FF,6(A6) = %04X %04X %04X", word_at(as, 4), word_at(as, 6), word_at(as, 8));
    CHECK(word_at(as, 12) == 0x0008, "VW(A6) in ONE uses displacement %u, want the equate 8", word_at(as, 12));
    CHECK(word_at(as, 16) == 0x6700 && word_at(as, 18) == 0x0004, "BEQ VW in TWO = %04X %04X, want the label 4 bytes on",
          word_at(as, 16), word_at(as, 18));
    CHECK(word_at(as, 26) == 0x000A, "VW(A6) in THREE uses displacement %u, want the equate 10", word_at(as, 26));
    asm68k_free(as);
    free(as);
}

/* ---- peephole pass ------------------------------------------------------ */

/* Harness words in front of a body under test: A6 = $7800, D0-D2/A0/A1
 * from the seed, JSR body, park. */
#define PEEP_PREFIX 20
static uint32_t peep_image(uint8_t *img, const uint16_t *body, int nwords, uint32_t seed) {
    const uint16_t pre[PEEP_PREFIX] = {
        0x4DF9, 0x0000, 0x7800,                                         /* LEA $7800,A6 */
        0x203C, (uint16_t)(seed >> 16), (uint16_t)seed,                 /* MOVE.L #seed,D0 */
        0x223C, (uint16_t)~(seed >> 16), (uint16_t)(seed * 7),          /* MOVE.L #..,D1 */
        0x243C, (uint16_t)(seed >> 3), (uint16_t)(seed * 13),           /* MOVE.L #..,D2 */
        0x207C, 0x0000, 0x7900,                                         /* MOVEA.L #$7900,A0 */
        0x227C, 0x0000, 0x7A00,                                         /* MOVEA.L #$7A00,A1 */
        0x4EBA, 0x0004,                                                 /* JSR body */
    };
    uint32_t n = 0;
    for (int i = 0; i < PEEP_PREFIX; i++) { img[n++] = (uint8_t)(pre[i] >> 8); img[n++] = (uint8_t)pre[i]; }
    img[n++] = 0x60; img[n++] = 0xFE;                                   /* BRA.S self */
    for (int i = 0; i < nwords; i++) { img[n++] = (uint8_t)(body[i] >> 8); img[n++] = (uint8_t)body[i]; }
    return n;
}

/* Run an image whose frame area ($7800-$7BFF) holds bytes made from the
 * seed, with a pointer to $7900 at 12(A6); leave RAM for the caller. */
static bool peep_run(const uint8_t *img, uint32_t size, uint32_t seed) {
    memset(ram, 0, sizeof(ram));
    memcpy(ram + 0x2000, img, size);
    uint32_t x = seed * 2654435761u + 12345;
    for (uint32_t a = 0x7800; a < 0x7C00; a++) { x = x * 1103515245u + 12345; ram[a] = (uint8_t)(x >> 16); }
    w32(0x780C, 0x7900);
    w16(0x780A, (seed & 1) ? 0 : 0x1234);       /* 10(A6): zero for odd seeds */
    w32(0, STACK);
    w32(4, 0x2000);
    m68k_init(&cpu);
    cpu.read8 = r8; cpu.read16 = r16; cpu.read32 = r32;
    cpu.write8 = w8; cpu.write16 = w16; cpu.write32 = w32;
    m68k_reset(&cpu);
    for (int i = 0; i < 20000; i++) {
        uint32_t pc = cpu.pc;
        m68k_execute(&cpu, 1);
        if (cpu.pc == pc) return r16(pc) == 0x60FE && cpu.a[7] == STACK;
    }
    return false;
}

/* Optimize `body`; the result must be `want` (NULL: only its length,
 * `want_words`), and must leave memory exactly as the original does. */
static void peep_case(const char *what, const uint16_t *body, int nwords, const uint16_t *want, int want_words,
                      const uint32_t *entries, int num_entries, uint32_t disable) {
    static uint8_t before[4096], after[4096];
    static uint8_t mem_before[0x1000];
    uint32_t map[2048];
    uint32_t size = peep_image(before, body, nwords, 0);
    uint32_t start = size - (uint32_t)nwords * 2;
    memcpy(after, before, size);
    uint32_t abs_entries[8];
    for (int i = 0; i < num_entries && i < 8; i++) abs_entries[i] = start + entries[i];
    p68_job_t job;
    memset(&job, 0, sizeof(job));
    job.code = after;
    job.start = start;
    job.end = size;
    job.entries = abs_entries;
    job.num_entries = num_entries;
    job.disable = disable;
    job.map = map;
    uint32_t new_end = 0;
    bool ok = p68_optimize(&job, &new_end);
    CHECK(ok, "%s: %s", what, job.error);
    if (!ok) return;
    int got_words = (int)(new_end - start) / 2;
    CHECK(got_words == want_words, "%s: %d words, want %d", what, got_words, want_words);
    for (int i = 0; want && i < want_words && i < got_words; i++) {
        uint16_t w = (uint16_t)(after[start + 2 * (uint32_t)i] << 8 | after[start + 2 * (uint32_t)i + 1]);
        if (w != want[i]) { CHECK(false, "%s: word %d is %04X, want %04X", what, i, w, want[i]); break; }
    }
    CHECK(map[0] == start && map[size - start] == new_end, "%s: the map does not cover the body", what);
    for (uint32_t seed = 1; seed <= 6; seed++) {
        uint32_t n1 = peep_image(before, body, nwords, seed * 0x01234567u);
        bool ran = peep_run(before, n1, seed);
        memcpy(mem_before, ram + 0x7000, sizeof(mem_before));
        memcpy(after, before, start);           /* same registers, the optimized body */
        bool ran2 = peep_run(after, new_end, seed);
        CHECK(ran && ran2, "%s: seed %u did not run to completion (%d, %d)", what, seed, ran, ran2);
        CHECK(memcmp(mem_before, ram + 0x7000, sizeof(mem_before)) == 0,
              "%s: seed %u leaves memory different from the original code", what, seed);
    }
}

#define WORDS(a) (a), (int)(sizeof(a) / sizeof((a)[0]))

static void test_peephole_rules(void) {
    printf("test_peephole_rules\n");
    {   /* Bcc.W over a short distance becomes Bcc.S. */
        static const uint16_t in[] = { 0x4A6E, 0x000A, 0x6700, 0x0006, 0x526E, 0x0010, 0x4E75 };
        static const uint16_t out[] = { 0x4A6E, 0x000A, 0x6704, 0x526E, 0x0010, 0x4E75 };
        peep_case("short branch", WORDS(in), WORDS(out), NULL, 0, 0);
        peep_case("short branch, rule off", WORDS(in), WORDS(in), NULL, 0, P68_RULE_RELAX);
    }
    {   /* A branch to the next instruction goes away. */
        static const uint16_t in[] = { 0x4A6E, 0x000A, 0x6700, 0x0002, 0x526E, 0x0010, 0x4E75 };
        static const uint16_t out[] = { 0x4A6E, 0x000A, 0x526E, 0x0010, 0x4E75 };
        peep_case("branch to the next instruction", WORDS(in), WORDS(out), NULL, 0, 0);
    }
    {   /* a > p^.f with the left operand parked in D2: CMP straight from memory. */
        static const uint16_t in[] = {
            0x302E, 0x0008,     /* MOVE.W 8(A6),D0 */
            0x3400,             /* MOVE.W D0,D2 */
            0x206E, 0x000C,     /* MOVEA.L 12(A6),A0 */
            0x3028, 0x0004,     /* MOVE.W 4(A0),D0 */
            0x3200,             /* MOVE.W D0,D1 */
            0x3002,             /* MOVE.W D2,D0 */
            0xB041,             /* CMP.W D1,D0 */
            0x5EC0, 0x4400,     /* SGT D0; NEG.B D0 */
            0x1D40, 0x0010,     /* MOVE.B D0,16(A6) */
            0x4E75 };
        static const uint16_t out[] = {
            0x302E, 0x0008, 0x206E, 0x000C, 0xB068, 0x0004, 0x5EC0, 0x4400, 0x1D40, 0x0010, 0x4E75 };
        peep_case("operand from memory", WORDS(in), WORDS(out), NULL, 0, 0);
        /* With D2 read afterwards the left operand must stay in D2. */
        static const uint16_t live[] = {
            0x302E, 0x0008, 0x3400, 0x206E, 0x000C, 0x3028, 0x0004, 0x3200, 0x3002, 0xB041,
            0x5EC0, 0x4400, 0x1D40, 0x0010,
            0x3D42, 0x0012,     /* MOVE.W D2,18(A6) */
            0x4E75 };
        static const uint16_t live_out[] = {     /* only the two loads go straight to their registers */
            0x342E, 0x0008, 0x206E, 0x000C, 0x3228, 0x0004, 0x3002, 0xB041,
            0x5EC0, 0x4400, 0x1D40, 0x0010, 0x3D42, 0x0012, 0x4E75 };
        peep_case("operand from memory, D2 still read", WORDS(live), WORDS(live_out), NULL, 0, 0);
        /* A jump into the middle of the sequence forbids it too. */
        static const uint32_t entry[] = { 14 };  /* at MOVE.W D0,D1 */
        static const uint16_t entered[] = {      /* the right operand still goes through D0 */
            0x342E, 0x0008, 0x206E, 0x000C, 0x3028, 0x0004, 0x3200, 0x3002, 0xB041,
            0x5EC0, 0x4400, 0x1D40, 0x0010, 0x4E75 };
        peep_case("operand from memory, entered in the middle", WORDS(in), WORDS(entered), entry, 1, 0);
    }
    {   /* Left operand saved on the stack, right one computed without it. */
        static const uint16_t in[] = {
            0x202E, 0x0014,     /* MOVE.L 20(A6),D0 */
            0x2F00,             /* MOVE.L D0,-(SP) */
            0x202E, 0x0018,     /* MOVE.L 24(A6),D0 */
            0x2200,             /* MOVE.L D0,D1 */
            0x201F,             /* MOVE.L (SP)+,D0 */
            0xD081,             /* ADD.L D1,D0 */
            0x2D40, 0x001C,     /* MOVE.L D0,28(A6) */
            0x4E75 };
        static const uint16_t out[] = { 0x202E, 0x0014, 0xD0AE, 0x0018, 0x2D40, 0x001C, 0x4E75 };
        peep_case("operand saved on the stack", WORDS(in), WORDS(out), NULL, 0, 0);
    }
    {   /* i := i + 1 */
        static const uint16_t in[] = { 0x302E, 0x0008, 0x5240, 0x3D40, 0x0008, 0x4E75 };
        static const uint16_t out[] = { 0x526E, 0x0008, 0x4E75 };
        peep_case("add to memory", WORDS(in), WORDS(out), NULL, 0, 0);
        /* x := x - y */
        static const uint16_t in2[] = { 0x302E, 0x0008, 0x906E, 0x0014, 0x3D40, 0x0008, 0x4E75 };
        static const uint16_t out2[] = { 0x302E, 0x0014, 0x916E, 0x0008, 0x4E75 };
        peep_case("subtract a variable in memory", WORDS(in2), WORDS(out2), NULL, 0, 0);
        /* A byte counter: zero-extended load, word add, byte store. */
        static const uint16_t in3[] = { 0x7000, 0x102E, 0x0009, 0x5240, 0x1D40, 0x0009, 0x4E75 };
        static const uint16_t out3[] = { 0x522E, 0x0009, 0x4E75 };
        peep_case("add to a byte in memory", WORDS(in3), WORDS(out3), NULL, 0, 0);
        /* The sum is used again: nothing may change but nothing must break. */
        static const uint16_t in4[] = { 0x302E, 0x0008, 0x5240, 0x3D40, 0x0008, 0x3D40, 0x0016, 0x4E75 };
        peep_case("add to memory, sum reused", WORDS(in4), WORDS(in4), NULL, 0, 0);
    }
    {   /* A word copied through D0 with a pointless EXT.L. */
        static const uint16_t in[] = { 0x302E, 0x0008, 0x48C0, 0x3D40, 0x0010, 0x4E75 };
        static const uint16_t out[] = { 0x3D6E, 0x0008, 0x0010, 0x4E75 };
        peep_case("word copy", WORDS(in), WORDS(out), NULL, 0, 0);
        /* Stored as a long, the EXT.L is needed. */
        static const uint16_t in2[] = { 0x302E, 0x0008, 0x48C0, 0x2D40, 0x0010, 0x4E75 };
        peep_case("word widened to a long", WORDS(in2), WORDS(in2), NULL, 0, 0);
    }
    {   /* TST after the MOVE that set the same flags; then the load itself
         * is only a test. */
        static const uint16_t in[] = { 0x302E, 0x000A, 0x4A40, 0x6700, 0x0006, 0x526E, 0x0010, 0x4E75 };
        static const uint16_t out[] = { 0x4A6E, 0x000A, 0x6704, 0x526E, 0x0010, 0x4E75 };
        peep_case("test in memory", WORDS(in), WORDS(out), NULL, 0, 0);
        /* A boolean byte: MOVEQ #0; MOVE.B; TST.W; BEQ. */
        static const uint16_t in2[] = { 0x7000, 0x102E, 0x000A, 0x4A40, 0x6700, 0x0006, 0x526E, 0x0010, 0x4E75 };
        static const uint16_t out2[] = { 0x4A2E, 0x000A, 0x6704, 0x526E, 0x0010, 0x4E75 };
        peep_case("test of a byte in memory", WORDS(in2), WORDS(out2), NULL, 0, 0);
    }
    {   /* p <> nil */
        static const uint16_t in[] = { 0x202E, 0x000C, 0x2400, 0x7000, 0x2200, 0x2002, 0xB081,
                                       0x6700, 0x0006, 0x526E, 0x0010, 0x4E75 };
        static const uint16_t out[] = { 0x4AAE, 0x000C, 0x6704, 0x526E, 0x0010, 0x4E75 };
        peep_case("compare with nil", WORDS(in), WORDS(out), NULL, 0, 0);
    }
    {   /* Address arithmetic folded into the operand; A0 pushed and popped
         * around code that keeps it. */
        static const uint16_t in[] = {
            0x206E, 0x000C,     /* MOVEA.L 12(A6),A0 */
            0xD0FC, 0x0006,     /* ADDA.W #6,A0 */
            0x3D50, 0x0010,     /* MOVE.W (A0),16(A6) */
            0x41EE, 0x0020,     /* LEA 32(A6),A0 */
            0x2F08,             /* MOVE.L A0,-(SP) */
            0x302E, 0x0008,     /* MOVE.W 8(A6),D0 */
            0x205F,             /* MOVEA.L (SP)+,A0 */
            0x3080,             /* MOVE.W D0,(A0) */
            0x4E75 };
        static const uint16_t out[] = {
            0x206E, 0x000C, 0x3D68, 0x0006, 0x0010,
            0x3D6E, 0x0008, 0x0020, 0x4E75 };
        peep_case("addresses folded", WORDS(in), WORDS(out), NULL, 0, 0);
    }
    {   /* A value live on one path only: nothing here may be removed. */
        static const uint16_t in[] = {
            0x302E, 0x0008,     /* MOVE.W 8(A6),D0 */
            0x4A6E, 0x000A,     /* TST.W 10(A6) */
            0x6702,             /* BEQ.S over */
            0x7005,             /* MOVEQ #5,D0 */
            0x3D40, 0x0010,     /* MOVE.W D0,16(A6) */
            0x4E75 };
        peep_case("value live across a branch", WORDS(in), WORDS(in), NULL, 0, 0);
    }
    {   /* Backward loop with a short branch already in place: displacements follow. */
        static const uint16_t in[] = {
            0x7003,             /* MOVEQ #3,D0 */
            0x3D40, 0x0010,     /* MOVE.W D0,16(A6) */
            0x302E, 0x0008,     /* loop: MOVE.W 8(A6),D0 */
            0x5240,             /* ADDQ.W #1,D0 */
            0x3D40, 0x0008,     /* MOVE.W D0,8(A6) */
            0x536E, 0x0010,     /* SUBQ.W #1,16(A6) */
            0x6E00, 0xFFF0,     /* BGT.W loop */
            0x4E75 };
        static const uint16_t out[] = { 0x7003, 0x3D40, 0x0010, 0x526E, 0x0008, 0x536E, 0x0010, 0x6EF6, 0x4E75 };
        peep_case("loop", WORDS(in), WORDS(out), NULL, 0, 0);
    }

    /* Data inside the body is stepped over, and a field somebody else
     * fills in later keeps its place in the map. */
    {
        uint8_t code[] = {
            0x4A, 0x6E, 0x00, 0x0A,     /* 0: TST.W 10(A6) */
            0x67, 0x00, 0x00, 0x12,     /* 4: BEQ.W 24 */
            0x41, 0xFA, 0x00, 0x06,     /* 8: LEA 16(PC),A0 */
            0x60, 0x00, 0x00, 0x06,     /* 12: BRA.W 20 */
            0x03, 'a', 'b', 'c',        /* 16: a string */
            0x4E, 0xBA, 0x00, 0x00,     /* 20: JSR somewhere (relocation) */
            0x4E, 0x75 };               /* 24 */
        static const uint8_t want[] = {
            0x4A, 0x6E, 0x00, 0x0A, 0x67, 0x0E, 0x41, 0xFA, 0x00, 0x04, 0x60, 0x04,
            0x03, 'a', 'b', 'c', 0x4E, 0xBA, 0x00, 0x00, 0x4E, 0x75 };
        p68_range_t data = { 16, 20 };
        uint32_t opaque = 22, map[sizeof(code) + 1], new_end = 0;
        p68_job_t job;
        memset(&job, 0, sizeof(job));
        job.code = code;
        job.end = sizeof(code);
        job.data = &data;
        job.num_data = 1;
        job.opaque = &opaque;
        job.num_opaque = 1;
        job.map = map;
        bool ok = p68_optimize(&job, &new_end);
        CHECK(ok, "body with data: %s", job.error);
        CHECK(ok && new_end == sizeof(want) && memcmp(code, want, sizeof(want)) == 0, "body with data is not as expected");
        CHECK(ok && map[22] == 18 && map[16] == 12 && map[24] == 20, "map: field %u, string %u, RTS %u; want 18, 12, 20",
              map[22], map[16], map[24]);
        /* Without the data range the string is not an instruction stream
         * the pass may trust: here its bytes decode, so the branch into
         * them is what gives it away. */
        uint8_t bad[] = { 0x60, 0x02, 0xA0, 0x00, 0x4E, 0x75 };
        memset(&job, 0, sizeof(job));
        job.code = bad;
        job.end = sizeof(bad);
        job.map = map;
        CHECK(!p68_optimize(&job, &new_end) && job.error[0], "an undecodable word must fail the pass");
        CHECK(bad[2] == 0xA0 && bad[0] == 0x60 && bad[1] == 0x02, "a failed pass must leave the code alone");
    }
    static const uint8_t lens[][8] = {
        { 0x4E, 0x75 }, { 0x2D, 0x7C, 0, 0, 1, 0x2C, 0xFF, 0xFC }, { 0x48, 0xE7, 0x01, 0x08 },
        { 0x0C, 0x6E, 0, 5, 0, 8 }, { 0x41, 0xF0, 0x08, 0x02 }, { 0x51, 0xC8, 0xFF, 0xFC },
    };
    static const int want_len[] = { 2, 8, 4, 6, 4, 4 };
    for (int i = 0; i < 6; i++)
        CHECK(p68_insn_length(lens[i], 8) == want_len[i], "instruction %d: length %d, want %d", i,
              p68_insn_length(lens[i], 8), want_len[i]);
}

/* The same Pascal compiled with and without the peephole pass must
 * compute the same things; conditions written as branches must follow
 * Pascal's rules, with every call made. */
static const char *PEEP_PASCAL =
    "unit t; interface\n"
    "type rec = record a, b: integer; c: longint; f: boolean; ch: char; n: -128..127; k: 0..255 end;\n"
    "     prec = ^rec;\n"
    "     arr = array[0..7] of integer;\n"
    "     outs = array[0..47] of integer;\n"
    "procedure Run(var o: outs; var r: rec; var t: arr);\n"
    "implementation\n"
    "function Bump(var cnt: integer; x: integer): boolean;\n"
    "begin cnt := cnt + 1; Bump := x > 2 end;\n"
    "function Cond(a, b, c: integer; f: boolean): integer;\n"
    "var s: integer;\n"
    "begin\n"
    "  s := 0;\n"
    "  if (a > b) and (b > c) then s := s + 1;\n"
    "  if (a > b) or (b > c) then s := s + 2;\n"
    "  if not (a > b) then s := s + 4;\n"
    "  if not ((a > b) and (b > c)) or f then s := s + 8;\n"
    "  if (a = b) or (b = c) and not f then s := s + 16;\n"
    "  if f then s := s + 32 else s := s + 256;\n"
    "  if not f and ((a < 0) or (c < 0)) then s := s + 64;\n"
    "  while (a < b) and (s < 1000) do begin a := a + 1; s := s + 128 end;\n"
    "  repeat c := c + 1; s := s + 1024 until (c >= b) or not f or (c > 3);\n"
    "  Cond := s\n"
    "end;\n"
    "function Mix(p: prec; x, y: integer; l: longint): longint;\n"
    "var i, s: integer;\n"
    "begin\n"
    "  s := 0;\n"
    "  with p^ do begin\n"
    "    if (x > a) and (y < b) and (c <> l) then s := s + 1;\n"
    "    if (x > a) or (y = b) then s := s + 2;\n"
    "    if f and (ch = 'q') or (n < 0) then s := s + 8;\n"
    "    a := a + x; b := b - 3; c := c + l; n := n + 1; k := k + 200;\n"
    "    f := (a > b) and not f;\n"
    "    if p <> nil then ch := 'q'\n"
    "  end;\n"
    "  i := 0;\n"
    "  while i < 5 do begin s := s + i * y; i := i + 1 end;\n"
    "  repeat i := i - 1; s := s - (p^.a - p^.b) until i <= 0;\n"
    "  Mix := l * 3 + s - p^.c div 7 + p^.k\n"
    "end;\n"
    "procedure Run;\n"
    "var i, cnt: integer; v: longint;\n"
    "begin\n"
    "  r.a := 4; r.b := 9; r.c := 70000; r.f := true; r.ch := 'z'; r.n := -2; r.k := 100;\n"
    "  for i := 0 to 7 do t[i] := 3 * i - 5;\n"
    "  cnt := 0; o[0] := 0;\n"
    "  if Bump(cnt, 1) and Bump(cnt, 5) then o[0] := o[0] + 1;\n"
    "  if Bump(cnt, 5) or Bump(cnt, 1) then o[0] := o[0] + 2;\n"
    "  if (t[3] > 100) and Bump(cnt, 9) then o[0] := o[0] + 4;\n"
    "  if (t[3] < 100) or Bump(cnt, 9) then o[0] := o[0] + 8;\n"
    "  o[1] := cnt;\n"
    "  o[2] := Cond(5, 3, 1, false); o[3] := Cond(5, 3, 1, true); o[4] := Cond(1, 3, 5, false);\n"
    "  o[5] := Cond(1, 3, 5, true); o[6] := Cond(2, 2, -4, false); o[7] := Cond(-3, 2, 2, true);\n"
    "  o[8] := Cond(0, 0, 0, true); o[9] := Cond(7, -2, 3, false);\n"
    "  v := Mix(@r, 3, 4, 100000); o[10] := v div 65536; o[11] := v mod 65536;\n"
    "  v := Mix(@r, -3, 9, -5); o[12] := v div 65536; o[13] := v mod 65536;\n"
    "  v := Mix(@r, 30, 2, 70000); o[14] := v div 65536; o[15] := v mod 65536;\n"
    "  o[16] := r.a; o[17] := r.b; o[18] := ord(r.f); o[19] := r.n; o[20] := r.k; o[21] := ord(r.ch);\n"
    "  o[22] := r.c div 3;\n"
    "  for i := 0 to 7 do o[24 + i] := t[i] * t[7 - i] + i\n"
    "end;\n"
    "end.\n";

static const char *PEEP_HARNESS =
    "        .PROC   HARNESS\n"
    "        .REF    RUN\n"
    "        PEA     $7000\n"
    "        PEA     $7800\n"
    "        PEA     $7900\n"
    "        JSR     RUN\n"
    "        MOVE.L  SP,$70F0\n"
    "DONE    BRA.S   DONE\n"
    "        .END\n";

static int cond_model(int a, int b, int c, bool f) {
    int s = 0;
    if (a > b && b > c) s += 1;
    if (a > b || b > c) s += 2;
    if (!(a > b)) s += 4;
    if (!(a > b && b > c) || f) s += 8;
    if (a == b || (b == c && !f)) s += 16;
    if (f) s += 32; else s += 256;
    if (!f && (a < 0 || c < 0)) s += 64;
    while (a < b && s < 1000) { a++; s += 128; }
    do { c++; s += 1024; } while (!(c >= b || !f || c > 3));
    return s;
}

static void test_peephole_preserves_results(void) {
    printf("test_peephole_preserves_results\n");
    static uint8_t plain[0x200];
    uint32_t sizes[2] = { 0, 0 };
    for (int pass = 0; pass < 2; pass++) {
        test_peephole_disable = pass == 0 ? P68_RULE_ALL : 0;
        linker_t *lk = build(PEEP_HARNESS, PEEP_PASCAL);
        test_peephole_disable = 0;
        if (!lk) return;
        const uint8_t *code = linker_get_output(lk, &sizes[pass]);
        bool parked = run_at(code, sizes[pass], 0x2000);
        CHECK(parked, "%s code did not run to completion (PC=$%X)", pass ? "optimized" : "plain", cpu.pc);
        CHECK(r32(OUT + 0xF0) == STACK, "%s code: stack not balanced", pass ? "optimized" : "plain");
        if (pass == 0) memcpy(plain, ram + OUT, sizeof(plain));
        else CHECK(memcmp(plain, ram + OUT, sizeof(plain)) == 0, "the peephole pass changed what the code computes");
        linker_free(lk);
        free(lk);
    }
    CHECK(sizes[1] * 10 < sizes[0] * 9, "optimized code is %u bytes against %u: less than 10%% smaller", sizes[1], sizes[0]);
    /* Bump(1) and Bump(5): both called; Bump(5) or Bump(1): both called;
     * (false) and Bump(9), (true) or Bump(9): called all the same. */
    CHECK(r16(OUT) == 2 + 8, "conditions with calls gave %d, want 10", r16(OUT));
    CHECK(r16(OUT + 2) == 6, "%d calls made by four conditions, want 6 (a call is never skipped)", r16(OUT + 2));
    static const int args[8][4] = { {5, 3, 1, 0}, {5, 3, 1, 1}, {1, 3, 5, 0}, {1, 3, 5, 1},
                                    {2, 2, -4, 0}, {-3, 2, 2, 1}, {0, 0, 0, 1}, {7, -2, 3, 0} };
    for (int i = 0; i < 8; i++) {
        int want = cond_model(args[i][0], args[i][1], args[i][2], args[i][3] != 0);
        CHECK((int16_t)r16(OUT + 4 + 2 * (uint32_t)i) == want, "Cond(%d,%d,%d,%d) = %d, want %d", args[i][0], args[i][1],
              args[i][2], args[i][3], (int16_t)r16(OUT + 4 + 2 * (uint32_t)i), want);
    }
}

/* A nested procedure goes to the segment of the {$S} in force at its own
 * body, as Apple's compiler places it; the linker then makes the call to
 * it, and its jump back into the parent, cross the segments. */
static void test_nested_procedure_segments(void) {
    printf("test_nested_procedure_segments\n");
    parser_t p;
    codegen_t *cg = compile_only(
        "unit t; interface\n"
        "procedure Outer(var r: integer);\n"
        "implementation\n"
        "{$S one}\n"
        "procedure Outer;\n"
        "label 9;\n"
        "var k: integer;\n"
        "  {$S two}\n"
        "  procedure Inner(x: integer);\n"
        "  begin k := k + x; if k > 5 then goto 9 end;\n"
        "  {$S one}\n"
        "begin\n"
        "  k := 1; Inner(2); Inner(4); k := 100;\n"
        "9: r := k\n"
        "end;\n"
        "procedure Later; begin end;\n"
        "end.\n", &p);
    CHECK(cg->num_errors == 0, "%d codegen errors", cg->num_errors);
    CHECK(cg->num_seg_extents == 3 && strcmp(cg->seg_extents[0].seg, "two") == 0 &&
          strcmp(cg->seg_extents[1].seg, "one") == 0 && strcmp(cg->seg_extents[2].seg, "one") == 0,
          "%d pieces in '%s', '%s', ...; want Inner in 'two', Outer and Later in 'one'", cg->num_seg_extents,
          cg->seg_extents[0].seg, cg->seg_extents[1].seg);
    CHECK(cg->num_seg_extents == 3 && cg->seg_extents[0].end == cg->seg_extents[1].start &&
          cg->seg_extents[1].end == cg->seg_extents[2].start && cg->seg_extents[2].end == cg->code_size,
          "the pieces do not cover the code one after the other");
    int inner_refs = 0, label_refs = 0;
    for (int i = 0; i < cg->num_relocs; i++) {
        if (strncasecmp(cg->relocs[i].symbol, "Inner.Outer.", 12) == 0) inner_refs++;
        if (strncmp(cg->relocs[i].symbol, "%L9.Outer.", 10) == 0) label_refs++;
    }
    CHECK(inner_refs == 2 && label_refs == 1, "%d calls of Inner and %d jumps to label 9 left to the linker; want 2 and 1",
          inner_refs, label_refs);

    static const char *const order[] = { "", "one", "two", NULL };
    linker_t *lk = calloc(1, sizeof(linker_t));
    linker_init(lk);
    lk->segmented = true;
    lk->segment_order = order;
    /* JSR Outer; RTS; and stand-ins for the runtime's %_LSTSG and %_GOTO */
    static const uint8_t main_code[] = { 0x4E, 0xBA, 0, 0, 0x4E, 0x75, 0x4E, 0x75, 0x4E, 0x75 };
    cg_symbol_t main_syms[2];
    memset(main_syms, 0, sizeof(main_syms));
    strcpy(main_syms[0].name, "%_LSTSG"); main_syms[0].offset = 6;
    strcpy(main_syms[1].name, "%_GOTO"); main_syms[1].offset = 8;
    cg_reloc_t main_rel;
    memset(&main_rel, 0, sizeof(main_rel));
    strcpy(main_rel.symbol, "Outer");
    main_rel.offset = 2; main_rel.size = 2; main_rel.pc_relative = true;
    link_piece_t main_piece = { .start = 0, .end = sizeof(main_code) };
    link_piece_t pieces[3];
    memset(pieces, 0, sizeof(pieces));
    for (int i = 0; i < 3 && i < cg->num_seg_extents; i++) {
        pieces[i].start = cg->seg_extents[i].start;
        pieces[i].end = cg->seg_extents[i].end;
        snprintf(pieces[i].seg, sizeof(pieces[i].seg), "%s", cg->seg_extents[i].seg);
    }
    bool ok = linker_load_codegen(lk, "main", main_code, sizeof(main_code), main_syms, 2, &main_rel, 1) &&
              linker_load_codegen(lk, "unit", cg->code, cg->code_size, cg->globals, cg->num_globals,
                                  cg->relocs, cg->num_relocs) &&
              linker_set_module_pieces(lk, 0, &main_piece, 1) && linker_set_module_pieces(lk, 1, pieces, 3);
    if (ok) {
        lk->modules[0]->is_program = true;
        lk->modules[0]->program_entry_off = 0;
        ok = linker_link(lk);
    }
    CHECK(ok, "link failed (%d errors)", linker_get_error_count(lk));
    for (int i = 0; !ok && i < lk->num_errors; i++) printf("    %s\n", lk->errors[i]);
    if (ok) {
        CHECK(lk->num_out_segs == 3, "%d segments, want 3", lk->num_out_segs);
        int far_calls = 0, far_jumps = 0, near_calls = 0;
        for (uint32_t i = 0; lk->num_out_segs == 3 && i + 2 <= lk->out_segs[1].size; i += 2) {
            uint16_t w = (uint16_t)(lk->out_segs[1].code[i] << 8 | lk->out_segs[1].code[i + 1]);
            if (w == 0x4EAD) far_calls++;
            if (w == 0x4EBA) near_calls++;
        }
        for (uint32_t i = 0; lk->num_out_segs == 3 && i + 2 <= lk->out_segs[2].size; i += 2)
            if ((lk->out_segs[2].code[i] << 8 | lk->out_segs[2].code[i + 1]) == 0x4EED) far_jumps++;
        /* Two calls of Inner, and %_LSTSG and %_GOTO in the blank segment. */
        CHECK(far_calls == 4 && near_calls == 0, "segment 'one' has %d JSR d(A5) and %d JSR d(PC); want 4 and 0",
              far_calls, near_calls);
        CHECK(far_jumps == 1, "Inner's GOTO 9 is %d JMP d(A5), want 1", far_jumps);
        CHECK(lk->num_out_segs == 3 && lk->out_segs[2].size == cg->seg_extents[0].end - cg->seg_extents[0].start,
              "segment 'two' holds %u bytes, want Inner's %u", lk->out_segs[2].size,
              cg->seg_extents[0].end - cg->seg_extents[0].start);
    }
    linker_free(lk);
    free(lk);
    codegen_free(cg);
    free(cg);
    parser_free(&p);

    expect_compile_error("a nested procedure declared FORWARD and never defined",
        "unit t; interface implementation\n"
        "procedure Outer;\n"
        "  procedure Inner; forward;\n"
        "begin end;\n"
        "end.\n");
}

int main(void) {
    test_peephole_rules();
    test_nested_procedure_segments();
    test_peephole_preserves_results();
    test_stack_sets();
    test_file_io_encoding();
    test_constant_conditions_and_local_types();
    test_asm_sys1lib_fixes();
    test_shell_constructs();
    test_intrinsic_unit_and_class();
    test_compile_time_expressions();
    test_clascal_objects();
    test_library_constructs();
    test_iospaslib_units();
    test_asm_apple_assembler_rules();
    test_size_peepholes();
    test_longint_index_odd_element();
    test_asm_zero_folds();
    test_pic_link_drops_unreferenced_procedures();
    test_calling_convention();
    test_records_and_expressions();
    test_nested_procedures();
    test_same_named_nested_procedures();
    test_nested_encodings();
    test_nested_errors();
    test_sets_bits_with_for();
    test_write_encoding();
    test_asm_label_indexed_by_data_register();
    test_asm_short_branch_out_of_range();
    test_asm_pc_relative_references();
    test_pic_link_drops_unreferenced_and_rejects_unresolved();
    test_kernel_codegen_semantics();
    test_operand_encodings();
    test_unit_variable_layout();
    test_main_program_preamble();
    test_segmented_link();
    test_asm_apple_mode_fixes();
    test_boot_miscompiles();
    test_asm_boot_fixes();
    test_gapfill_pwrii();
    test_gapfill_pasmem();
    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("Toolchain tests passed\n");
    return 0;
}

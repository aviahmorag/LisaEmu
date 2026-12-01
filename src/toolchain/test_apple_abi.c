/* Regression tests for the Apple-ABI toolchain mode: Pascal compiled with
 * codegen_set_apple_abi(), assembled with pc_relative_refs, linked
 * position-independent, then RUN on the 68000 core at two load addresses.
 * Expected values are the conventions and record offsets observed in
 * Apple's own compiled ProFile driver. Also covers the assembler fixes the
 * driver exposed: LABEL(Dn) table lookups and out-of-range `.S` branches. */
#include "pascal_parser.h"
#include "pascal_codegen.h"
#include "asm68k.h"
#include "linker.h"
#include "../m68k.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* Emulator-core symbols m68k.c's boot diagnostics link against. */
int g_slr_enforce;
uint32_t g_hle_smt_base, hle_addr_system_error;
bool lisa_hle_enter_loader(m68k_t *c) { (void)c; return false; }
bool lisa_hle_p115_fixup_pending(void) { return false; }
void lisa_hle_p115_clear(void) {}
void lisa_hle_prog_mmu(uint32_t d, uint32_t i, uint32_t n, uint32_t b) { (void)d; (void)i; (void)n; (void)b; }
uint8_t lisa_mem_read_phys8(uint32_t a) { (void)a; return 0; }
uint16_t lisa_mem_read_phys16(uint32_t a) { (void)a; return 0; }
uint32_t lisa_mem_read_phys32(uint32_t a) { (void)a; return 0; }
bool lisa_mmu_seg_info(int c, int s, uint16_t *o, uint16_t *l, uint8_t *ch) {
    (void)c; (void)s; (void)o; (void)l; (void)ch; return false;
}
uint32_t lisa_mmu_xlate_info(uint32_t a, int *s, uint16_t *o, uint16_t *l, uint8_t *ch) {
    (void)s; (void)o; (void)l; (void)ch; return a;
}
extern bool g_faithful_hw;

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
    g_faithful_hw = true;
    for (int i = 0; i < 20000; i++) {
        uint32_t pc = cpu.pc;
        m68k_execute(&cpu, 1);
        if (cpu.pc == pc) return r16(pc) == 0x60FE;
    }
    return false;
}

/* ---- build helpers ---------------------------------------------------- */

static bool load_asm(linker_t *lk, const char *name, const char *src, bool pc_relative) {
    asm68k_t *as = calloc(1, sizeof(asm68k_t));
    asm68k_init(as);
    as->pc_relative_refs = pc_relative;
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
    codegen_set_apple_abi(cg);
    int global_top = 0;
    cg->apple_global_top = &global_top;
    cg->apple_unit_id = 1;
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
    lk->position_independent = true;
    if (!load_asm(lk, "harness", harness, true) || !load_pascal(lk, "unit", pascal) ||
        !load_asm(lk, "runtime", RUNTIME_ASM, true) || !linker_link(lk)) {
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

static asm68k_t *assemble(const char *src, bool pc_relative) {
    asm68k_t *as = calloc(1, sizeof(asm68k_t));
    asm68k_init(as);
    as->pc_relative_refs = pc_relative;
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
        "        .END\n", false);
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
    asm68k_t *as = assemble(src, false);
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
    asm68k_t *as = assemble(src, true);
    CHECK(word_at(as, 0) == 0x4EBA, "JSR external = %04X, want 4EBA (d16(PC))", word_at(as, 0));
    CHECK(as->num_relocs == 1 && as->relocs[0].offset == 2 && as->relocs[0].size == 2 &&
          as->relocs[0].pc_relative, "JSR external needs one 16-bit PC-relative relocation at 2");
    CHECK(word_at(as, 4) == 0x41FA && word_at(as, 6) == 0x0006,
          "LEA LOCAL,A0 = %04X %04X, want 41FA 0006", word_at(as, 4), word_at(as, 6));
    CHECK(word_at(as, 8) == 0x2078 && word_at(as, 10) == 0x0210,
          "MOVE.L of an EQU address must stay absolute, short form (%04X %04X)", word_at(as, 8), word_at(as, 10));
    asm68k_free(as);
    free(as);

    as = assemble(src, false);
    CHECK(word_at(as, 0) == 0x4EB9 && as->num_relocs >= 1 && !as->relocs[0].pc_relative,
          "without pc_relative_refs the legacy absolute JSR must be unchanged");
    asm68k_free(as);
    free(as);
}

/* ---- linker -------------------------------------------------------------- */

static void test_pic_link_drops_unreferenced_and_rejects_absolute(void) {
    printf("test_pic_link_drops_unreferenced_and_rejects_absolute\n");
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
    lk->position_independent = true;
    bool ok = load_asm(lk, "entry", entry, true) && load_asm(lk, "unused", unused, true) &&
              load_asm(lk, "used", used, true) && load_pascal(lk, "main", prog) && linker_link(lk);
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

    /* Same sources assembled with absolute references must be refused. */
    lk = calloc(1, sizeof(linker_t));
    linker_init(lk);
    lk->position_independent = true;
    ok = load_asm(lk, "entry", entry, false) && load_asm(lk, "used", used, false) &&
         load_pascal(lk, "main", prog);
    CHECK(ok, "loading modules failed");
    CHECK(!linker_link(lk) && linker_get_error_count(lk) > 0,
          "an absolute reference must fail a position-independent link");
    linker_free(lk);
    free(lk);

    /* A reference nobody defines is an error, never a silent stub. */
    lk = calloc(1, sizeof(linker_t));
    linker_init(lk);
    lk->position_independent = true;
    ok = load_asm(lk, "entry", entry, true) && load_pascal(lk, "main", prog);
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
    codegen_set_apple_abi(cg);
    static int global_top;
    global_top = 0;
    cg->apple_global_top = &global_top;
    cg->apple_unit_id = 1;
    cg->apple_main_program = compile_only_main_program;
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
    /* Nested procedures are private: only the six interface routines and the
     * two top-level helpers are linker symbols. */
    int entries = 0;
    for (int i = 0; i < cg->num_globals; i++)
        if (!cg->globals[i].is_const && !cg->globals[i].is_external) entries++;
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
    expect_compile_error("a set constructor element above 31 outside IN",
        "unit t; interface implementation\n"
        "procedure A; var s: set of 0..63; begin s := [40] end;\n"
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
    static const uint8_t str_tail[] = { 0x2F, 0x00, 0x42, 0x67, 0x4E, 0xBA };              /* push addr ; CLR.W -(SP) ; JSR */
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
    lk->position_independent = true;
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
        "        .END\n", true);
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
    as->pc_relative_refs = true;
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
        "        .END\n", true);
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
    as->pc_relative_refs = true;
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
        "        .END\n", true);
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

    /* The legacy targets keep their old encodings. */
    as = assemble(
        "        .PROC   A\n"
        "        MOVE.B  #0,0(A2)\n"
        "        .END\n", false);
    CHECK(word_at(as, 0) == 0x157C, "legacy MOVE.B #0,0(A2) = %04X, want 157C unchanged", word_at(as, 0));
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
        "        .END\n", true);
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
    lk->position_independent = true;
    bool ok = load_asm(lk, "entry", entry, true) && load_asm(lk, "lib", lib, true) &&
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
    lk->position_independent = true;
    cg_symbol_t term;
    memset(&term, 0, sizeof(term));
    strcpy(term.name, "USED");
    term.is_global = true;
    const char *follower = "        .PROC   FOLLOWER\n        NOP\n        NOP\n        RTS\n        .END\n";
    ok = load_asm(lk, "entry", entry, true) && linker_load_codegen(lk, "lib#USED", NULL, 0, &term, 1, NULL, 0) &&
         load_asm(lk, "follower", follower, true) && load_pascal(lk, "main", prog) && linker_link(lk);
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
    lk->position_independent = true;
    ok = load_asm(lk, "entry", entry, true) && load_asm(lk, "lib", lib, true) &&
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
    static const uint8_t long_const[] = { 0x20, 0x3C, 0x00, 0x00, 0x01, 0x2C, 0x2D, 0x40 };  /* MOVE.L #300,D0; MOVE.L D0,d(A6) */
    static const uint8_t save_a0[] = { 0x2F, 0x08 };                     /* MOVE.L A0,-(SP) */
    static const uint8_t save_w[] = { 0x3F, 0x00 };                      /* MOVE.W D0,-(SP) */
    static const uint8_t pop_test[] = { 0x10, 0x1F, 0x67 };              /* MOVE.B (SP)+,D0; BEQ */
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

int main(void) {
    test_asm_apple_assembler_rules();
    test_size_peepholes();
    test_longint_index_odd_element();
    test_asm_zero_folds();
    test_pic_link_drops_unreferenced_procedures();
    test_calling_convention();
    test_records_and_expressions();
    test_nested_procedures();
    test_nested_encodings();
    test_nested_errors();
    test_sets_bits_with_for();
    test_write_encoding();
    test_asm_label_indexed_by_data_register();
    test_asm_short_branch_out_of_range();
    test_asm_pc_relative_references();
    test_pic_link_drops_unreferenced_and_rejects_absolute();
    test_kernel_codegen_semantics();
    test_operand_encodings();
    test_unit_variable_layout();
    test_main_program_preamble();
    test_segmented_link();
    test_asm_apple_mode_fixes();
    test_boot_miscompiles();
    test_asm_boot_fixes();
    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("Apple ABI toolchain tests passed\n");
    return 0;
}

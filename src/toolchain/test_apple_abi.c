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

/* Harness (module 0) + Pascal unit, linked position-independent. */
static linker_t *build(const char *harness, const char *pascal) {
    linker_t *lk = calloc(1, sizeof(linker_t));
    linker_init(lk);
    lk->position_independent = true;
    if (!load_asm(lk, "harness", harness, true) || !load_pascal(lk, "unit", pascal) ||
        !linker_link(lk)) {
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
        "        LEA     LOCAL,A0\n"         /* 4: 41FA 0008 */
        "        MOVE.L  ABSVEC,A0\n"        /* 8: constants stay absolute */
        "LOCAL   RTS\n"                      /* 14 */
        "        .END\n";
    asm68k_t *as = assemble(src, true);
    CHECK(word_at(as, 0) == 0x4EBA, "JSR external = %04X, want 4EBA (d16(PC))", word_at(as, 0));
    CHECK(as->num_relocs == 1 && as->relocs[0].offset == 2 && as->relocs[0].size == 2 &&
          as->relocs[0].pc_relative, "JSR external needs one 16-bit PC-relative relocation at 2");
    CHECK(word_at(as, 4) == 0x41FA && word_at(as, 6) == 0x0008,
          "LEA LOCAL,A0 = %04X %04X, want 41FA 0008", word_at(as, 4), word_at(as, 6));
    CHECK(word_at(as, 8) == 0x2079, "MOVE.L of an EQU address must stay absolute (%04X)", word_at(as, 8));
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

static codegen_t *compile_only(const char *src, parser_t *p) {
    parser_init(p, src, "unit");
    ast_node_t *ast = parser_parse(p);
    codegen_t *cg = calloc(1, sizeof(codegen_t));
    codegen_init(cg);
    codegen_set_apple_abi(cg);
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

int main(void) {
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
    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("Apple ABI toolchain tests passed\n");
    return 0;
}

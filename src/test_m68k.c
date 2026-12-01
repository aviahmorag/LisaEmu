/* Tests for 68000 bus-error and address-error exceptions: the 14-byte frame
 * and the CPU state Lisa OS's BUS_ERR handler (source-EXCEPASM.TEXT) relies
 * on to restart TST, JSR, JMP, RTS and RTE after loading a segment. */
#include "m68k.h"
#include "lisa_mmu.h"
#include <stdio.h>
#include <string.h>
#include <unistd.h>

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

#define MEM_SIZE    0x100000
#define ABSENT_LO   0x40000     /* stands in for a segment the MMU refuses */
#define ABSENT_HI   0x60000
#define CODE        0x2000
#define USER_SP     0x60100
#define SUPER_SP    0x8000
#define BUS_HANDLER 0x400
#define ADR_HANDLER 0x500

static uint8_t ram[MEM_SIZE];
static m68k_t cpu;
static bool absent;
static int failures = 0;
static FILE *out;

#define CHECK(cond, ...) do { \
    if (!(cond)) { fprintf(out, "  FAIL: "); fprintf(out, __VA_ARGS__); fprintf(out, "\n"); failures++; } \
} while (0)

static void bus(uint32_t addr, bool write) {
    if (absent && addr >= ABSENT_LO && addr < ABSENT_HI) m68k_bus_error(&cpu, addr, write);
}

static uint8_t r8(uint32_t a) { bus(a, false); return ram[a % MEM_SIZE]; }
static uint16_t r16(uint32_t a) { return (uint16_t)(r8(a) << 8 | r8(a + 1)); }
static uint32_t r32(uint32_t a) { return (uint32_t)r16(a) << 16 | r16(a + 2); }
static void w8(uint32_t a, uint8_t v) { bus(a, true); ram[a % MEM_SIZE] = v; }
static void w16(uint32_t a, uint16_t v) { w8(a, (uint8_t)(v >> 8)); w8(a + 1, (uint8_t)v); }
static void w32(uint32_t a, uint32_t v) { w16(a, (uint16_t)(v >> 16)); w16(a + 2, (uint16_t)v); }

static uint16_t peek16(uint32_t a) { return (uint16_t)(ram[a] << 8 | ram[a + 1]); }
static uint32_t peek32(uint32_t a) { return (uint32_t)peek16(a) << 16 | peek16(a + 2); }
static void poke16(uint32_t a, uint16_t v) { ram[a] = (uint8_t)(v >> 8); ram[a + 1] = (uint8_t)v; }
static void poke32(uint32_t a, uint32_t v) { poke16(a, (uint16_t)(v >> 16)); poke16(a + 2, (uint16_t)v); }

/* Fresh machine with the given words at CODE, about to execute them. */
static void start(bool user, const uint16_t *code, int words) {
    memset(ram, 0, sizeof(ram));
    m68k_init(&cpu);
    cpu.read8 = r8; cpu.read16 = r16; cpu.read32 = r32;
    cpu.write8 = w8; cpu.write16 = w16; cpu.write32 = w32;
    poke32(0, SUPER_SP);
    poke32(4, CODE);
    poke32(VEC_BUS_ERROR * 4, BUS_HANDLER);
    poke32(VEC_ADDRESS_ERROR * 4, ADR_HANDLER);
    for (int i = 0; i < words; i++) poke16(CODE + 2 * i, code[i]);
    absent = false;
    m68k_reset(&cpu);
    g_faithful_hw = true;
    absent = true;
    if (user) {
        cpu.ssp = cpu.a[7];
        cpu.a[7] = USER_SP;
        cpu.sr = 0x0000;
    }
}

static void step(void) { m68k_execute(&cpu, 1); }

typedef struct { uint16_t ssw; uint32_t addr; uint16_t ir, sr; uint32_t pc; } frame_t;

static frame_t frame(void) {
    uint32_t sp = cpu.a[7];
    frame_t f = { peek16(sp), peek32(sp + 2), peek16(sp + 6), peek16(sp + 8), peek32(sp + 10) };
    return f;
}

#define SSW_READ     0x10
#define SSW_NOT_INSN 0x08
#define FC_USER_DATA 1
#define FC_USER_PROG 2
#define FC_SUPER_DATA 5
#define FC_SUPER_PROG 6

static void check_bus_error_taken(const char *what, uint32_t ssp_before) {
    CHECK(cpu.pc == BUS_HANDLER, "%s: must vector through vector 2 (PC=$%X)", what, cpu.pc);
    CHECK(cpu.sr & SR_SUPERVISOR, "%s: handler must run in supervisor state", what);
    CHECK(cpu.a[7] == ssp_before - 14, "%s: frame must be 14 bytes on the supervisor stack", what);
}

static void test_tst_stack_probe(void) {
    /* TST.W -$200(A7): the stack-growth probe Lisa Pascal emits at procedure entry. */
    static const uint16_t code[] = { 0x4A6F, 0xFE00, 0x4E71 };
    start(true, code, 3);
    step();
    check_bus_error_taken("TST", SUPER_SP);
    frame_t f = frame();
    CHECK(f.addr == USER_SP - 0x200, "TST: access address (got $%X)", f.addr);
    CHECK(f.ir == 0x4A6F, "TST: instruction register (got $%X)", f.ir);
    CHECK(f.sr == 0x0000, "TST: SR at the time of the fault (got $%X)", f.sr);
    CHECK(f.pc == CODE + 2, "TST: handler backs the PC up by 2 to retry (got $%X)", f.pc);
    CHECK((f.ssw & 0x1F) == (SSW_READ | FC_USER_DATA), "TST: status word (got $%X)", f.ssw);
    CHECK(cpu.usp == USER_SP, "TST: user stack pointer must be untouched");
}

static void test_restart_like_lisa_os(void) {
    /* What BUS_ERR does for a TST once the segment is in: PC-2, pop 8, RTE. */
    static const uint16_t code[] = { 0x4A6F, 0xFE00, 0x7E2A /* MOVEQ #42,D7 */ };
    static const uint16_t handler[] = { 0x55AF, 0x000A, 0x504F, 0x4E73 };
    start(true, code, 3);
    for (int i = 0; i < 4; i++) poke16(BUS_HANDLER + 2 * i, handler[i]);
    step();
    absent = false;
    step(); step(); step();
    CHECK(cpu.pc == CODE && !(cpu.sr & SR_SUPERVISOR), "restart: RTE must return to the TST (PC=$%X)", cpu.pc);
    CHECK(cpu.a[7] == USER_SP && cpu.ssp == SUPER_SP, "restart: both stacks must be balanced");
    step(); step();
    CHECK(cpu.d[7] == 42, "restart: execution must continue past the TST");
}

static void test_jsr_forms(void) {
    static const struct { const char *name; uint16_t code[3]; uint32_t len; } forms[] = {
        { "JSR abs.L",   { 0x4EB9, 0x0004, 0x0000 }, 6 },
        { "JSR d16(A0)", { 0x4EA8, 0x0010, 0x4E71 }, 4 },
        { "JSR (A0)",    { 0x4E90, 0x4E71, 0x4E71 }, 2 },
    };
    for (int i = 0; i < 3; i++) {
        start(true, forms[i].code, 3);
        cpu.a[0] = ABSENT_LO;
        step();
        check_bus_error_taken(forms[i].name, SUPER_SP);
        frame_t f = frame();
        CHECK(f.pc == CODE + forms[i].len, "%s: stacked PC is the return address (got $%X)", forms[i].name, f.pc);
        CHECK(f.ir == forms[i].code[0], "%s: instruction register (got $%X)", forms[i].name, f.ir);
        CHECK((f.addr & 0xFE0000) == ABSENT_LO, "%s: access address is the target (got $%X)", forms[i].name, f.addr);
        CHECK((f.ssw & 0x1F) == (SSW_READ | FC_USER_PROG), "%s: status word (got $%X)", forms[i].name, f.ssw);
        CHECK(cpu.usp == USER_SP, "%s: nothing may be pushed before the target is fetched", forms[i].name);
    }
}

static void test_jmp_forms(void) {
    static const struct { const char *name; uint16_t code[3]; } forms[] = {
        { "JMP abs.L", { 0x4EF9, 0x0004, 0x0000 } },
        { "JMP (A0)",  { 0x4ED0, 0x4E71, 0x4E71 } },
    };
    for (int i = 0; i < 2; i++) {
        start(true, forms[i].code, 3);
        cpu.a[0] = ABSENT_LO;
        step();
        check_bus_error_taken(forms[i].name, SUPER_SP);
        frame_t f = frame();
        CHECK(f.pc == CODE + 2, "%s: handler backs the PC up by 2 (got $%X)", forms[i].name, f.pc);
        CHECK(f.ir == forms[i].code[0], "%s: instruction register (got $%X)", forms[i].name, f.ir);
        CHECK(f.addr == ABSENT_LO, "%s: access address is the target (got $%X)", forms[i].name, f.addr);
    }
}

static void test_rts(void) {
    static const uint16_t code[] = { 0x4E75 };
    start(true, code, 1);
    cpu.a[7] = USER_SP - 4;
    poke32(USER_SP - 4, ABSENT_LO + 0x204);
    step();
    check_bus_error_taken("RTS", SUPER_SP);
    frame_t f = frame();
    CHECK(f.pc == CODE + 2 && f.ir == 0x4E75, "RTS: PC/IR (got $%X/$%X)", f.pc, f.ir);
    CHECK(f.addr == ABSENT_LO + 0x204, "RTS: access address is the return address (got $%X)", f.addr);
    CHECK(cpu.usp == USER_SP, "RTS: return address is already popped; the handler backs USP up by 4");
}

static void test_rte(void) {
    static const uint16_t code[] = { 0x4E73 };
    start(false, code, 1);
    cpu.usp = USER_SP;
    cpu.a[7] = SUPER_SP - 6;
    poke16(SUPER_SP - 6, 0x0004);
    poke32(SUPER_SP - 4, ABSENT_LO + 0x10);
    step();
    check_bus_error_taken("RTE", SUPER_SP);
    frame_t f = frame();
    CHECK(f.ir == 0x4E73, "RTE: instruction register (got $%X)", f.ir);
    CHECK(f.sr == 0x0004, "RTE: stacked SR is the one RTE restored (got $%X)", f.sr);
    CHECK(f.addr == ABSENT_LO + 0x10, "RTE: handler resumes at the access address (got $%X)", f.addr);
    CHECK((f.ssw & 0x1F) == (SSW_READ | FC_USER_PROG), "RTE: target is fetched in user state (got $%X)", f.ssw);
}

static void test_write_fault(void) {
    static const uint16_t code[] = { 0x3080 };  /* MOVE.W D0,(A0) */
    start(false, code, 1);
    cpu.a[0] = ABSENT_LO;
    step();
    check_bus_error_taken("write", SUPER_SP);
    frame_t f = frame();
    CHECK((f.ssw & 0x1F) == FC_SUPER_DATA, "write: R/W clear, supervisor data (got $%X)", f.ssw);
    CHECK(f.sr == 0x2700, "write: stacked SR (got $%X)", f.sr);
    CHECK(peek16(ABSENT_LO) == 0, "write: the refused cycle must not reach memory");
}

static void test_opcode_fetch_fault(void) {
    static const uint16_t code[] = { 0x4E71 };
    start(false, code, 1);
    cpu.pc = ABSENT_LO;
    step();
    check_bus_error_taken("fetch", SUPER_SP);
    CHECK((frame().ssw & 0x1F) == (SSW_READ | FC_SUPER_PROG), "fetch: program space (got $%X)", frame().ssw);
}

static void test_address_error(void) {
    static const uint16_t code[] = { 0x3010 };  /* MOVE.W (A0),D0 */
    start(true, code, 1);
    cpu.a[0] = 0x3001;
    step();
    CHECK(cpu.pc == ADR_HANDLER, "odd word read must vector through vector 3 (PC=$%X)", cpu.pc);
    frame_t f = frame();
    CHECK(cpu.a[7] == SUPER_SP - 14, "address error uses the 14-byte frame");
    CHECK(f.addr == 0x3001 && f.ir == 0x3010 && f.pc == CODE + 2, "address error frame");

    start(true, code, 1);
    cpu.a[0] = 0x3001;
    cpu.sr = 0x0000;
    static const uint16_t byte_read[] = { 0x1010 };  /* MOVE.B (A0),D0 */
    poke16(CODE, byte_read[0]);
    step();
    CHECK(cpu.pc == CODE + 2, "odd byte read is legal");
}

static void test_double_fault_halts(void) {
    static const uint16_t code[] = { 0x3010, 0x4E71 };
    start(false, code, 2);
    cpu.a[0] = ABSENT_LO;
    cpu.a[7] = ABSENT_LO + 0x100;
    step();
    CHECK(cpu.halted, "a fault while stacking the bus-error frame must halt the CPU");
    uint32_t pc = cpu.pc;
    step();
    CHECK(cpu.pc == pc, "a halted CPU must not execute");
}

static void test_legacy_cpu_has_no_group0(void) {
    static const uint16_t code[] = { 0x3010, 0x4A6F, 0xFE00 };
    start(true, code, 3);
    g_faithful_hw = false;
    cpu.a[0] = 0x3001;
    step();
    CHECK(cpu.pc == CODE + 2, "legacy mode must not raise address errors");
    step();
    CHECK(cpu.pc == CODE + 6 && !(cpu.sr & SR_SUPERVISOR), "legacy mode must not raise bus errors");
}

/* Lisa Pascal stores a packed-array element with AND.B Dn,(An) / OR.B Dn,(An);
 * these share their top bits with ABCD/SBCD, which exist only for Dn and -(An). */
static void test_byte_logic_to_memory_is_not_bcd(void) {
    static const uint16_t store[] = { 0xC110, 0x8310 };   /* AND.B D0,(A0) ; OR.B D1,(A0) */
    start(false, store, 2);
    cpu.a[0] = 0x3000;
    cpu.d[0] = 0xFFFFFFFE;
    cpu.d[1] = 0x00000010;
    ram[0x3000] = 0x0F;
    step();
    CHECK(ram[0x3000] == 0x0E, "AND.B D0,(A0): memory (got $%02X)", ram[0x3000]);
    CHECK(cpu.a[0] == 0x3000, "AND.B D0,(A0): A0 must not change (got $%X)", cpu.a[0]);
    step();
    CHECK(ram[0x3000] == 0x1E, "OR.B D1,(A0): memory (got $%02X)", ram[0x3000]);
    CHECK(cpu.a[0] == 0x3000 && cpu.a[1] == 0, "OR.B D1,(A0): address registers must not change");

    static const uint16_t modes[] = {
        0xC118,           /* AND.B D0,(A0)+ */
        0x8320,           /* OR.B  D1,-(A0) */
        0xC128, 0x0004,   /* AND.B D0,4(A0) */
        0x8330, 0x2000,   /* OR.B  D1,0(A0,D2.W) */
        0xC138, 0x3010,   /* AND.B D0,$3010.W */
    };
    start(false, modes, 8);
    cpu.a[0] = 0x3000;
    cpu.d[0] = 0x000000F0;
    cpu.d[1] = 0x00000001;
    cpu.d[2] = 8;
    ram[0x3000] = 0xFF; ram[0x3004] = 0x3C; ram[0x3008] = 0x80; ram[0x3010] = 0x5A;
    step();
    CHECK(ram[0x3000] == 0xF0 && cpu.a[0] == 0x3001, "AND.B D0,(A0)+ (mem $%02X, A0 $%X)", ram[0x3000], cpu.a[0]);
    step();
    CHECK(ram[0x3000] == 0xF1 && cpu.a[0] == 0x3000, "OR.B D1,-(A0) (mem $%02X, A0 $%X)", ram[0x3000], cpu.a[0]);
    step();
    CHECK(ram[0x3004] == 0x30, "AND.B D0,4(A0) (got $%02X)", ram[0x3004]);
    step();
    CHECK(ram[0x3008] == 0x81, "OR.B D1,0(A0,D2.W) (got $%02X)", ram[0x3008]);
    step();
    CHECK(ram[0x3010] == 0x50, "AND.B D0,$3010.W (got $%02X)", ram[0x3010]);
    CHECK(cpu.pc == CODE + 16, "byte logic ops must consume their extension words (PC=$%X)", cpu.pc);
}

static void test_bcd_still_decodes(void) {
    static const uint16_t code[] = {
        0xC101,   /* ABCD D1,D0 */
        0x8101,   /* SBCD D1,D0 */
        0xC109,   /* ABCD -(A1),-(A0) */
        0x8109,   /* SBCD -(A1),-(A0) */
    };
    start(false, code, 4);
    cpu.d[0] = 0x19; cpu.d[1] = 0x03;
    cpu.a[0] = 0x3002; cpu.a[1] = 0x3012;
    ram[0x3001] = 0x45; ram[0x3011] = 0x38;
    ram[0x3000] = 0x50; ram[0x3010] = 0x25;
    step();
    CHECK((cpu.d[0] & 0xFF) == 0x22, "ABCD D1,D0: 19+03 (got $%02X)", cpu.d[0] & 0xFF);
    step();
    CHECK((cpu.d[0] & 0xFF) == 0x19, "SBCD D1,D0: 22-03 (got $%02X)", cpu.d[0] & 0xFF);
    step();
    CHECK(ram[0x3001] == 0x83 && cpu.a[0] == 0x3001 && cpu.a[1] == 0x3011, "ABCD -(A1),-(A0): 45+38 (got $%02X)", ram[0x3001]);
    step();
    CHECK(ram[0x3000] == 0x25 && cpu.a[0] == 0x3000 && cpu.a[1] == 0x3010, "SBCD -(A1),-(A0): 50-25 (got $%02X)", ram[0x3000]);
}

/* ---- Instruction semantics: one regression per bug the single-step suite
 * (make test-m68k-suite) found. These run in both CPU modes. ---- */

#define FLAGS (SR_EXTEND | SR_NEGATIVE | SR_ZERO | SR_OVERFLOW | SR_CARRY)

static const char *mode_name;

/* Supervisor at CODE with SR=$2700 plus the given condition codes. */
static void begin(bool faithful, uint16_t ccr, const uint16_t *code, int words) {
    start(false, code, words);
    g_faithful_hw = faithful;
    mode_name = faithful ? "faithful" : "legacy";
    cpu.sr = (uint16_t)(0x2700 | ccr);
}

#define RUN1(ccr, ...) do { \
    static const uint16_t code_[] = { __VA_ARGS__ }; \
    begin(faithful, (ccr), code_, (int)(sizeof(code_) / sizeof(code_[0]))); \
} while (0)

#define EXPECT(cond, what) CHECK(cond, "%s (%s; SR=$%04X D0=$%08X)", what, mode_name, cpu.sr, cpu.d[0])

static void test_byte_logic_to_memory(bool faithful) {
    RUN1(FLAGS, 0xC910);  /* AND.B D4,(A0): shares its opmode with ABCD */
    cpu.a[0] = 0x3000; cpu.d[4] = 0x1234560F; ram[0x3000] = 0xF3;
    step();
    EXPECT(ram[0x3000] == 0x03 && cpu.a[0] == 0x3000 && cpu.d[4] == 0x1234560F, "AND.B Dn,(An) must AND into memory");
    EXPECT((cpu.sr & FLAGS) == SR_EXTEND, "AND.B Dn,(An) flags");

    RUN1(0, 0x8D2C, 0x0010);  /* OR.B D6,$10(A4): shares its opmode with SBCD */
    cpu.a[4] = 0x3000; cpu.d[6] = 0x81; ram[0x3010] = 0x02;
    step();
    EXPECT(ram[0x3010] == 0x83 && cpu.pc == CODE + 4, "OR.B Dn,d16(An) must OR into memory");
    EXPECT((cpu.sr & FLAGS) == SR_NEGATIVE, "OR.B Dn,d16(An) flags");
}

static void test_tas(bool faithful) {
    RUN1(FLAGS, 0x4AD0);  /* TAS (A0) */
    cpu.a[0] = 0x3000; ram[0x3000] = 0x35;
    step();
    EXPECT(ram[0x3000] == 0xB5, "TAS must set bit 7 of the operand");
    EXPECT((cpu.sr & FLAGS) == SR_EXTEND, "TAS flags come from the old value");

    RUN1(0, 0x4AC0);  /* TAS D0 */
    step();
    EXPECT(cpu.d[0] == 0x80 && (cpu.sr & FLAGS) == SR_ZERO, "TAS D0 of zero");

    RUN1(0, 0x4AFC);  /* ILLEGAL */
    poke32(VEC_ILLEGAL_INST * 4, 0x600);
    step();
    EXPECT(cpu.pc == 0x600 && peek32(SUPER_SP - 4) == CODE, "$4AFC must take the illegal-instruction vector");
}

static void test_addx_subx_negx(bool faithful) {
    RUN1(SR_ZERO, 0xD101);  /* ADDX.B D1,D0 */
    cpu.d[0] = 0x0000FF10; cpu.d[1] = 0x0000FF20;
    step();
    EXPECT(cpu.d[0] == 0x0000FF30, "ADDX.B result");
    EXPECT((cpu.sr & FLAGS) == 0, "ADDX.B must ignore the registers' upper bytes and clear Z on a nonzero result");

    RUN1(0, 0xD181);  /* ADDX.L D1,D0 */
    step();
    EXPECT(cpu.d[0] == 0 && (cpu.sr & FLAGS) == 0, "ADDX must leave Z clear on a zero result");

    RUN1(SR_ZERO | SR_EXTEND, 0xD141);  /* ADDX.W D1,D0 */
    cpu.d[0] = 0xFFFF; cpu.d[1] = 0;
    step();
    EXPECT((cpu.d[0] & 0xFFFF) == 0 && (cpu.sr & FLAGS) == (SR_ZERO | SR_EXTEND | SR_CARRY), "ADDX.W carry out with Z kept");

    RUN1(0, 0xD30F);  /* ADDX.B -(A7),-(A1) */
    cpu.a[1] = 0x3001; ram[0x3000] = 0x01; ram[SUPER_SP - 2] = 0x02;
    step();
    EXPECT(cpu.a[1] == 0x3000 && cpu.a[7] == SUPER_SP - 2 && ram[0x3000] == 0x03,
           "ADDX.B -(A7),-(A1): only A7 steps by 2");

    RUN1(0, 0x9B85);  /* SUBX.L D5,D5 */
    cpu.d[5] = 0x12345678;
    step();
    EXPECT(cpu.d[5] == 0 && (cpu.sr & FLAGS) == 0, "SUBX must leave Z clear on a zero result");

    RUN1(SR_EXTEND | SR_ZERO, 0x9B85);
    cpu.d[5] = 0x12345678;
    step();
    EXPECT(cpu.d[5] == 0xFFFFFFFF && (cpu.sr & FLAGS) == (SR_EXTEND | SR_NEGATIVE | SR_CARRY), "SUBX.L borrow");

    RUN1(SR_EXTEND | SR_ZERO, 0x9101);  /* SUBX.B D1,D0 */
    cpu.d[0] = 0x00; cpu.d[1] = 0xFF;
    step();
    EXPECT((cpu.d[0] & 0xFF) == 0 && (cpu.sr & FLAGS) == (SR_EXTEND | SR_ZERO | SR_CARRY), "SUBX.B of $FF plus X borrows");

    RUN1(SR_EXTEND | SR_ZERO, 0x4000);  /* NEGX.B D0 */
    cpu.d[0] = 0xFF;
    step();
    EXPECT((cpu.d[0] & 0xFF) == 0 && (cpu.sr & FLAGS) == (SR_EXTEND | SR_ZERO | SR_CARRY), "NEGX.B of $FF plus X borrows");

    RUN1(0, 0x4000);
    step();
    EXPECT(cpu.d[0] == 0 && (cpu.sr & FLAGS) == 0, "NEGX must leave Z clear on a zero result");
}

static void test_cmpm_a7(bool faithful) {
    RUN1(0, 0xB30F);  /* CMPM.B (A7)+,(A1)+ */
    cpu.a[1] = 0x3000;
    step();
    EXPECT(cpu.a[1] == 0x3001 && cpu.a[7] == SUPER_SP + 2, "CMPM.B (A7)+,(A1)+: only A7 steps by 2");
}

static void test_sr_unimplemented_bits(bool faithful) {
    RUN1(0, 0x44FC, 0xFFFF);  /* MOVE #$FFFF,CCR */
    step();
    EXPECT(cpu.sr == 0x271F, "MOVE to CCR must not set unimplemented bits");

    RUN1(0, 0x007C, 0x58E0);  /* ORI #$58E0,SR */
    step();
    EXPECT(cpu.sr == 0x2700, "ORI to SR must not set unimplemented bits");

    RUN1(0, 0x0A7C, 0x58E0);  /* EORI #$58E0,SR */
    step();
    EXPECT(cpu.sr == 0x2700, "EORI to SR must not set unimplemented bits");

    RUN1(0, 0x46FC, 0x7FFF);  /* MOVE #$7FFF,SR */
    step();
    EXPECT(cpu.sr == 0x271F, "MOVE to SR must not set unimplemented bits");

    RUN1(0, 0x4E73);  /* RTE */
    cpu.a[7] = SUPER_SP - 6;
    poke16(SUPER_SP - 6, 0x7FFF);
    poke32(SUPER_SP - 4, 0x3000);
    step();
    EXPECT(cpu.sr == 0x271F && cpu.pc == 0x3000, "RTE must not restore unimplemented SR bits");

    RUN1(0, 0x4E77);  /* RTR */
    cpu.a[7] = SUPER_SP - 6;
    poke16(SUPER_SP - 6, 0xFFFF);
    poke32(SUPER_SP - 4, 0x3000);
    step();
    EXPECT(cpu.sr == 0x271F && cpu.pc == 0x3000, "RTR restores only the five condition codes");
}

static void test_trace_sampled_at_instruction_start(bool faithful) {
    RUN1(0, 0x46FC, 0xA700, 0x4E71, 0x4E71);  /* MOVE #$A700,SR; NOP; NOP */
    poke32(VEC_TRACE * 4, 0x700);
    poke16(0x700, 0x4E73);  /* RTE */
    step();
    EXPECT(cpu.pc == CODE + 4 && cpu.sr == 0xA700, "the instruction that sets T is not itself traced");
    step();
    EXPECT(cpu.pc == 0x700 && cpu.sr == 0x2700, "the next instruction runs, then traces");
    EXPECT(peek16(SUPER_SP - 6) == 0xA700 && peek32(SUPER_SP - 4) == CODE + 6, "trace frame");
    step();
    EXPECT(cpu.pc == CODE + 6 && cpu.sr == 0xA700, "RTE back into traced code must not trace before the next instruction");
    step();
    EXPECT(cpu.pc == 0x700 && peek32(SUPER_SP - 4) == CODE + 8, "single-stepping makes progress");

    RUN1(0, 0x027C, 0x7FFF, 0x4E71);  /* ANDI #$7FFF,SR */
    cpu.sr = 0xA700;
    poke32(VEC_TRACE * 4, 0x700);
    step();
    EXPECT(cpu.pc == 0x700 && peek16(SUPER_SP - 6) == 0x2700, "an instruction that clears T is still traced");
}

static void test_link_a7(bool faithful) {
    RUN1(0, 0x4E57, 0xFFF8);  /* LINK A7,#-8 */
    step();
    EXPECT(peek32(SUPER_SP - 4) == SUPER_SP - 4 && cpu.a[7] == SUPER_SP - 12, "LINK A7 stacks the decremented A7");
}

static void test_movem_predec_base_in_list(bool faithful) {
    RUN1(0, 0x48E0, 0x0080);  /* MOVEM.L A0,-(A0) */
    cpu.a[0] = 0x3008;
    step();
    EXPECT(peek32(0x3004) == 0x3008 && cpu.a[0] == 0x3004, "MOVEM.L A0,-(A0) stores the initial A0");
}

static void test_roxl_zero_count(bool faithful) {
    RUN1(SR_EXTEND, 0xE370);  /* ROXL.W D1,D0 with D1=0 */
    cpu.d[0] = 0x1234;
    step();
    EXPECT(cpu.d[0] == 0x1234 && (cpu.sr & FLAGS) == (SR_EXTEND | SR_CARRY), "ROXL by zero copies X into C");

    RUN1(SR_CARRY, 0xE360);  /* ASL.W D1,D0 with D1=0 */
    cpu.d[0] = 0x1234;
    step();
    EXPECT((cpu.sr & FLAGS) == 0, "ASL by zero clears C");
}

static void test_chk_flags(bool faithful) {
    RUN1(FLAGS, 0x4181);  /* CHK D1,D0 */
    cpu.d[0] = 5; cpu.d[1] = 10;
    step();
    EXPECT(cpu.pc == CODE + 2 && (cpu.sr & FLAGS) == (SR_EXTEND | SR_NEGATIVE), "CHK in bounds clears Z, V and C");

    RUN1(SR_ZERO | SR_OVERFLOW | SR_CARRY, 0x4181);
    cpu.d[0] = 0xFFFF; cpu.d[1] = 10;
    poke32(VEC_CHK * 4, 0x680);
    step();
    EXPECT(cpu.pc == 0x680 && peek16(SUPER_SP - 6) == (0x2700 | SR_NEGATIVE) && peek32(SUPER_SP - 4) == CODE + 2,
           "CHK below zero traps with only N set");

    RUN1(FLAGS, 0x4181);
    cpu.d[0] = 11; cpu.d[1] = 10;
    poke32(VEC_CHK * 4, 0x680);
    step();
    EXPECT(cpu.pc == 0x680 && peek16(SUPER_SP - 6) == (0x2700 | SR_EXTEND), "CHK above the bound traps with N clear");
}

static void test_bcd(bool faithful) {
    RUN1(SR_ZERO, 0xC101);  /* ABCD D1,D0 */
    cpu.d[0] = 0x19; cpu.d[1] = 0x28;
    step();
    EXPECT(cpu.d[0] == 0x47 && (cpu.sr & FLAGS) == 0, "ABCD 19+28");

    RUN1(SR_ZERO, 0xC101);
    cpu.d[0] = 0x99; cpu.d[1] = 0x01;
    step();
    EXPECT(cpu.d[0] == 0x00 && (cpu.sr & FLAGS) == (SR_ZERO | SR_EXTEND | SR_CARRY), "ABCD 99+01 carries, Z kept");

    RUN1(0, 0xC101);
    cpu.d[0] = 0x49; cpu.d[1] = 0x50;
    step();
    EXPECT(cpu.d[0] == 0x99 && (cpu.sr & FLAGS) == SR_NEGATIVE, "ABCD sets N from the result");

    RUN1(SR_EXTEND, 0x8101);  /* SBCD D1,D0 */
    cpu.d[0] = 0x10; cpu.d[1] = 0x01;
    step();
    EXPECT(cpu.d[0] == 0x08 && (cpu.sr & FLAGS) == 0, "SBCD 10-01-X");

    RUN1(0, 0x8101);
    cpu.d[0] = 0x00; cpu.d[1] = 0x01;
    step();
    EXPECT(cpu.d[0] == 0x99 && (cpu.sr & FLAGS) == (SR_EXTEND | SR_NEGATIVE | SR_CARRY), "SBCD 00-01 borrows");

    RUN1(0, 0x4800);  /* NBCD D0 */
    cpu.d[0] = 0x01;
    step();
    EXPECT(cpu.d[0] == 0x99 && (cpu.sr & FLAGS) == (SR_EXTEND | SR_NEGATIVE | SR_CARRY), "NBCD 01");
}

static void test_divide_by_zero_flags(bool faithful) {
    RUN1(FLAGS, 0x80C1);  /* DIVU D1,D0 */
    cpu.d[0] = 100;
    poke32(VEC_ZERO_DIVIDE * 4, 0x6C0);
    step();
    EXPECT(cpu.pc == 0x6C0 && peek32(SUPER_SP - 4) == CODE + 2, "DIVU by zero traps past the instruction");
    EXPECT(peek16(SUPER_SP - 6) == (0x2700 | SR_EXTEND), "divide by zero clears N, Z, V and C");
}

static void test_privilege_violation_pc(bool faithful) {
    static const uint16_t code[] = { 0x46FC, 0x2700, 0x4E73, 0x4E72, 0x2000, 0x4E70, 0x4E60, 0x027C, 0xFFFF };
    static const struct { const char *name; uint32_t at; } cases[] = {
        { "MOVE to SR", CODE }, { "RTE", CODE + 4 }, { "STOP", CODE + 6 },
        { "RESET", CODE + 10 }, { "MOVE An,USP", CODE + 12 }, { "ANDI to SR", CODE + 14 },
    };
    for (int i = 0; i < 6; i++) {
        start(true, code, 9);
        g_faithful_hw = faithful;
        mode_name = faithful ? "faithful" : "legacy";
        poke32(VEC_PRIVILEGE * 4, 0x740);
        cpu.pc = cases[i].at;
        step();
        CHECK(cpu.pc == 0x740 && (cpu.sr & SR_SUPERVISOR) && cpu.a[7] == SUPER_SP - 6 && cpu.usp == USER_SP,
              "%s in user state must take the privilege-violation vector (%s; PC=$%X)", cases[i].name, mode_name, cpu.pc);
        CHECK(peek32(SUPER_SP - 4) == cases[i].at && peek16(SUPER_SP - 6) == 0x0000,
              "%s: the frame must point at the privileged instruction (%s; got $%X)", cases[i].name, mode_name,
              peek32(SUPER_SP - 4));
    }
}

static void test_instruction_semantics(bool faithful) {
    test_byte_logic_to_memory(faithful);
    test_tas(faithful);
    test_addx_subx_negx(faithful);
    test_cmpm_a7(faithful);
    test_sr_unimplemented_bits(faithful);
    test_trace_sampled_at_instruction_start(faithful);
    test_link_a7(faithful);
    test_movem_predec_base_in_list(faithful);
    test_roxl_zero_count(faithful);
    test_chk_flags(faithful);
    test_bcd(faithful);
    test_divide_by_zero_flags(faithful);
    test_privilege_violation_pc(faithful);
}

int main(void) {
    /* m68k.c traces every exception on both streams; keep test output readable. */
    out = fdopen(dup(STDOUT_FILENO), "w");
    if (!out || !freopen("/dev/null", "w", stderr) || !freopen("/dev/null", "w", stdout)) {
        perror("redirect");
        return 1;
    }
    test_tst_stack_probe();
    test_restart_like_lisa_os();
    test_jsr_forms();
    test_jmp_forms();
    test_rts();
    test_rte();
    test_write_fault();
    test_opcode_fetch_fault();
    test_address_error();
    test_double_fault_halts();
    test_legacy_cpu_has_no_group0();
    test_byte_logic_to_memory_is_not_bcd();
    test_bcd_still_decodes();
    test_instruction_semantics(true);
    test_instruction_semantics(false);
    if (failures) {
        fprintf(out, "%d FAILED\n", failures);
        return 1;
    }
    fprintf(out, "CPU tests passed\n");
    return 0;
}

/* Tests for the accurate-hardware MMU rules that Apple's DO_AN_MMU
 * (source-LDASM.TEXT) depends on: it reprograms another context's
 * registers, including those of the segment it is executing in. */
#include "lisa_mmu.h"
#include <stdio.h>
#include <string.h>

/* Diagnostics state that lisa_mmu.c expects the emulator core to own. */
bool g_p128f_watch_armed, g_p128l_mmrb_watch_armed;
int g_emu_generation, g_vec_guard_active, mmu_write_count_global;
uint32_t g_hle_smt_base, g_last_cpu_pc, g_p128l_mmrb_addr;
uint32_t g_p128f_last_a0, g_p128f_last_a6, g_p128f_last_pc, g_p128f_last_sp;

#define SETUP_ON   0xFCE010
#define SETUP_OFF  0xFCE012
#define SEG1_OFF   0xFCE008
#define SEG1_ON    0xFCE00A
#define SEG2_OFF   0xFCE00C
#define SEG2_ON    0xFCE00E

#define SEG(n)     ((uint32_t)(n) << 17)
#define SLIM(n)    (SEG(n) + 0x8000)
#define SORG(n)    (SEG(n) + 0x8008)
#define CODE_SEG   84
#define CODE_ADDR  (SEG(CODE_SEG) + 0x4000)   /* where DO_AN_MMU lives */
#define CODE_PAGE  0x300                      /* physical page backing CODE_SEG */

static lisa_mem_t mem;
static int failures = 0;

#define CHECK(cond, ...) do { \
    if (!(cond)) { printf("  FAIL: "); printf(__VA_ARGS__); printf("\n"); failures++; } \
} while (0)

static void latch(uint32_t addr) { lisa_mem_write8(&mem, addr, 0); }

/* Power-on state plus a context-0 mapping for the code segment, as the loader leaves it. */
static void boot(bool faithful) {
    lisa_mem_init(&mem);
    mem.faithful_hw = faithful;
    for (int i = 0; i < LISA_ROM_SIZE; i++) mem.rom[i] = 0xA5;
    latch(SEG1_OFF);
    latch(SEG2_OFF);
    latch(SETUP_ON);
    lisa_mem_write16(&mem, SLIM(CODE_SEG), 0x700);
    lisa_mem_write16(&mem, SORG(CODE_SEG), CODE_PAGE);
    latch(SETUP_OFF);
    lisa_mem_write16(&mem, CODE_ADDR, 0x4E71);
}

static void test_supervisor_survives_reprogramming_own_segment(void) {
    boot(true);
    CHECK(mem.ram[(CODE_PAGE << 9) + 0x4000] == 0x4E, "context 0 must map the code segment");

    latch(SEG1_ON);
    CHECK(lisa_mem_read16(&mem, CODE_ADDR) == 0x4E71,
          "supervisor fetch must ignore SEG1 with setup off");
    latch(SETUP_ON);
    lisa_mem_write16(&mem, SLIM(CODE_SEG), 0xC00);
    lisa_mem_write16(&mem, SORG(CODE_SEG), 0x000);
    CHECK(lisa_mem_read16(&mem, CODE_ADDR) == 0x4E71,
          "supervisor fetch must survive unmapping the same segment in context 1");
    CHECK(mem.segments[2][CODE_SEG].slr == 0xC00, "register write must land in the SEG1 context");
    CHECK(mem.segments[1][CODE_SEG].slr == 0x700 && mem.segments[1][CODE_SEG].sor == CODE_PAGE,
          "context 0 registers must be untouched");
    latch(SETUP_OFF);
    CHECK(lisa_mem_read16(&mem, CODE_ADDR) == 0x4E71, "supervisor fetch after setup off");
    latch(SEG1_OFF);
}

static void test_user_state_uses_selected_context(void) {
    boot(true);
    latch(SETUP_ON);
    lisa_mem_write16(&mem, SLIM(2), 0x700);
    lisa_mem_write16(&mem, SORG(2), 0x100);
    latch(SEG2_ON);
    lisa_mem_write16(&mem, SLIM(2), 0x700);
    lisa_mem_write16(&mem, SORG(2), 0x200);
    latch(SETUP_OFF);
    mem.ram[0x100 << 9] = 0x11;
    mem.ram[0x200 << 9] = 0x22;

    CHECK(lisa_mem_read8(&mem, SEG(2)) == 0x11, "supervisor must translate through context 0");
    lisa_mem_set_supervisor(&mem, false);
    CHECK(lisa_mem_read8(&mem, SEG(2)) == 0x22, "user state must translate through context 2");
    lisa_mem_set_supervisor(&mem, true);
    CHECK(lisa_mem_read8(&mem, SEG(2)) == 0x11, "exception entry must return to context 0");
}

static void test_setup_address_decode(void) {
    boot(true);
    mem.rom[0x123] = 0x5A;
    latch(SETUP_ON);
    CHECK(lisa_mem_read8(&mem, SEG(40) + 0x0123) == 0x5A, "A15=A14=0 must read ROM in any segment");
    CHECK(lisa_mem_read16(&mem, SLIM(CODE_SEG)) == 0x700, "limit register must read back");
    CHECK(lisa_mem_read16(&mem, SORG(CODE_SEG)) == CODE_PAGE, "origin register must read back");
    CHECK(lisa_mem_read16(&mem, CODE_ADDR) == 0x4E71,
          "A14=1 must go through the MMU");
    lisa_mem_write16(&mem, SEG(CODE_SEG) + 0x0010, 0xFFFF);
    CHECK(mem.ram[(CODE_PAGE << 9) + 0x10] == 0, "ROM space must not be writable");
    latch(SETUP_OFF);
    CHECK(lisa_mem_read8(&mem, SEG(CODE_SEG) + 0x0123) == 0, "setup off must expose RAM again");
}

static void test_legacy_mode_ignores_supervisor(void) {
    boot(false);
    latch(SEG1_ON);
    int ctx = mem.current_context;
    lisa_mem_set_supervisor(&mem, false);
    CHECK(mem.current_context == ctx, "legacy mode must not derive the context from the S bit");
    lisa_mem_set_supervisor(&mem, true);
    CHECK(mem.current_context == ctx, "legacy mode must not derive the context from the S bit");
}

/* Records what the MMU reports instead of aborting, like a debugger peek. */
static int fault_count;
static uint32_t fault_addr;
static bool fault_write;

static void record_fault(uint32_t addr, bool write) {
    fault_count++;
    fault_addr = addr;
    fault_write = write;
}

static void program(int seg, uint16_t slr, uint16_t sor) {
    latch(SETUP_ON);
    lisa_mem_write16(&mem, SLIM(seg), slr);
    lisa_mem_write16(&mem, SORG(seg), sor);
    latch(SETUP_OFF);
}

static int faults_on_read(uint32_t addr) {
    fault_count = 0;
    (void)lisa_mem_read8(&mem, addr);
    return fault_count;
}

static int faults_on_write(uint32_t addr) {
    fault_count = 0;
    lisa_mem_write8(&mem, addr, 0x55);
    return fault_count;
}

static void test_access_table(void) {
    CHECK(lisa_mmu_access_ok(0x7F9, 6 << 9, true), "RW mem: last page in limit");
    CHECK(!lisa_mmu_access_ok(0x7F9, 7 << 9, false), "RW mem: first page past limit");
    CHECK(lisa_mmu_access_ok(0x700, 0x1FFFF, true), "RW mem: limit 0 means the whole 128 KB");
    CHECK(lisa_mmu_access_ok(0x5F9, 0, false), "RO mem: read");
    CHECK(!lisa_mmu_access_ok(0x5F9, 0, true), "RO mem: write");
    CHECK(lisa_mmu_access_ok(0x603, 0x1FFFF, true), "RW stack: top of segment");
    CHECK(lisa_mmu_access_ok(0x603, 252 << 9, true), "RW stack: lowest page of a 4-page stack");
    CHECK(!lisa_mmu_access_ok(0x603, (252 << 9) - 1, false), "RW stack: below the stack");
    CHECK(lisa_mmu_access_ok(0x403, 0x1FFFF, false), "RO stack: read");
    CHECK(!lisa_mmu_access_ok(0x403, 0x1FFFF, true), "RO stack: write");
    CHECK(!lisa_mmu_access_ok(0xC00, 0, false), "unused: read");
    CHECK(!lisa_mmu_access_ok(0xC00, 0, true), "unused: write");
    CHECK(lisa_mmu_access_ok(0x900, 0x1FFFF, true), "I/O space has no limit");
    CHECK(lisa_mmu_access_ok(0xF00, 0x1FFFF, true), "special I/O space has no limit");
    CHECK(!lisa_mmu_access_ok(0x000, 0, false), "undefined access code permits nothing");
}

static void test_faults_reported(void) {
    boot(true);
    mem.bus_fault = record_fault;

    program(3, 0xC00, 0x000);
    CHECK(faults_on_read(SEG(3) + 0x4000) == 1, "read of an unused segment must fault");
    CHECK(fault_addr == SEG(3) + 0x4000 && !fault_write, "fault must carry the logical address");
    CHECK(faults_on_write(SEG(3) + 0x4000) == 1 && fault_write, "write to an unused segment must fault");

    program(4, 0x7F9, 0x100);
    CHECK(faults_on_read(SEG(4) + 0x200) == 0, "read inside the limit must not fault");
    CHECK(faults_on_write(SEG(4) + (7 << 9) - 1) == 0, "last byte inside the limit must not fault");
    CHECK(faults_on_read(SEG(4) + (7 << 9)) == 1, "first byte past the limit must fault");

    program(5, 0x5F9, 0x100);
    CHECK(faults_on_read(SEG(5) + 0x200) == 0, "read of a read-only segment must not fault");
    CHECK(faults_on_write(SEG(5) + 0x200) == 1, "write to a read-only segment must fault");

    program(6, 0x603, 0x100);
    CHECK(faults_on_write(SEG(6) + 0x1FFFE) == 0, "top of a stack segment must not fault");
    CHECK(faults_on_read(SEG(6) + (252 << 9) - 2) == 1, "below the stack limit must fault");

    CHECK(faults_on_read(SEG(7) + 0x4000) == 0, "a segment never programmed passes through");

    /* A 16-bit access reports the byte that crossed the limit. */
    fault_count = 0;
    (void)lisa_mem_read32(&mem, SEG(4) + (7 << 9) - 2);
    CHECK(fault_count == 2 && fault_addr == SEG(4) + (7 << 9) + 1,
          "long straddling the limit must fault on its second word only");
}

static void test_user_context_faults(void) {
    boot(true);
    mem.bus_fault = record_fault;
    program(2, 0x700, 0x100);
    latch(SEG1_ON);
    program(2, 0xC00, 0x000);
    CHECK(faults_on_read(SEG(2) + 0x4000) == 0, "supervisor uses context 0, where the segment is mapped");
    lisa_mem_set_supervisor(&mem, false);
    CHECK(faults_on_read(SEG(2) + 0x4000) == 1, "user state uses context 1, where it is unused");
    lisa_mem_set_supervisor(&mem, true);
}

static void test_legacy_mode_never_faults(void) {
    boot(false);
    mem.bus_fault = record_fault;
    program(3, 0xC00, 0x000);
    program(5, 0x5F9, 0x100);
    CHECK(faults_on_read(SEG(3) + 0x4000) == 0, "legacy mode must not report unused segments");
    CHECK(faults_on_write(SEG(5) + 0x200) == 0, "legacy mode must not report read-only writes");
}

static void test_latches_strobe_on_read(void) {
    boot(true);
    (void)lisa_mem_read8(&mem, SETUP_ON);
    CHECK(mem.setup_mode, "reading the setup-on latch must turn setup on");
    (void)lisa_mem_read8(&mem, SETUP_OFF);
    CHECK(!mem.setup_mode, "reading the setup-off latch must turn setup off");
    (void)lisa_mem_read8(&mem, SEG1_ON);
    (void)lisa_mem_read8(&mem, SEG2_ON);
    CHECK(mem.segment1 == 1 && mem.segment2 == 2, "reading the SEG latches must set them");
    lisa_mem_set_supervisor(&mem, false);
    CHECK(mem.current_context == 4, "user state must follow latches set by reads");
    lisa_mem_set_supervisor(&mem, true);
    (void)lisa_mem_read8(&mem, SEG1_OFF);
    (void)lisa_mem_read8(&mem, SEG2_OFF);
    CHECK(mem.segment1 == 0 && mem.segment2 == 0, "reading the SEG latches must clear them");

    boot(false);
    (void)lisa_mem_read8(&mem, SETUP_ON);
    CHECK(!mem.setup_mode, "legacy mode keeps write-only latches");
}

int main(void) {
    /* lisa_mmu.c traces every register write; keep test output readable. */
    if (!freopen("/dev/null", "w", stderr)) { perror("freopen"); return 1; }
    test_supervisor_survives_reprogramming_own_segment();
    test_user_state_uses_selected_context();
    test_setup_address_decode();
    test_legacy_mode_ignores_supervisor();
    test_access_table();
    test_faults_reported();
    test_user_context_faults();
    test_legacy_mode_never_faults();
    test_latches_strobe_on_read();
    if (failures) {
        printf("%d FAILED\n", failures);
        return 1;
    }
    printf("MMU tests passed\n");
    return 0;
}

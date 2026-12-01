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

int main(void) {
    /* lisa_mmu.c traces every register write; keep test output readable. */
    if (!freopen("/dev/null", "w", stderr)) { perror("freopen"); return 1; }
    test_supervisor_survives_reprogramming_own_segment();
    test_user_state_uses_selected_context();
    test_setup_address_decode();
    test_legacy_mode_ignores_supervisor();
    if (failures) {
        printf("%d FAILED\n", failures);
        return 1;
    }
    printf("MMU tests passed\n");
    return 0;
}

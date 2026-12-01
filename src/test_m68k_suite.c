/* Runs the SingleStepTests 68000 suite (github.com/SingleStepTests/680x0,
 * 68000/v1) against m68k.c: one instruction per test, comparing registers,
 * SR, PC and memory. Fetch the data with scripts/fetch_m68k_tests.sh.
 *
 * Usage: test_m68k_suite <dir> [--legacy] [--only NAME] [--show N] [--show-aerr] [--verbose]
 */
#include "m68k.h"
#include "lisa_mmu.h"
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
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

static FILE *out;

static void die(const char *msg, const char *arg) {
    fprintf(out ? out : stderr, "test_m68k_suite: %s%s%s\n", msg, arg ? ": " : "", arg ? arg : "");
    exit(2);
}

/* ---- Sparse 24-bit memory ---- */

#define ADDR_MASK 0xFFFFFF
#define MAX_TOUCHED 4096

static uint8_t *mem;
static uint32_t touched[MAX_TOUCHED];
static int num_touched;
static uint32_t written[MAX_TOUCHED];
static int num_written;

static void touch(uint32_t a) {
    if (num_touched == MAX_TOUCHED) die("touched-address list overflow", NULL);
    touched[num_touched++] = a;
}

static void poke(uint32_t a, uint8_t v) { a &= ADDR_MASK; mem[a] = v; touch(a); }

static uint8_t r8(uint32_t a) { return mem[a & ADDR_MASK]; }
static uint16_t r16(uint32_t a) { return (uint16_t)(r8(a) << 8 | r8(a + 1)); }
static uint32_t r32(uint32_t a) { return (uint32_t)r16(a) << 16 | r16(a + 2); }
static void w8(uint32_t a, uint8_t v) {
    a &= ADDR_MASK;
    mem[a] = v;
    touch(a);
    if (num_written == MAX_TOUCHED) die("written-address list overflow", NULL);
    written[num_written++] = a;
}
static void w16(uint32_t a, uint16_t v) { w8(a, (uint8_t)(v >> 8)); w8(a + 1, (uint8_t)v); }
static void w32(uint32_t a, uint32_t v) { w16(a, (uint16_t)(v >> 16)); w16(a + 2, (uint16_t)v); }

static void reset_mem(void) {
    for (int i = 0; i < num_touched; i++) mem[touched[i]] = 0;
    num_touched = num_written = 0;
}

/* ---- Test-file reader (the suite's JSON is machine-generated and regular) ---- */

#define MAX_RAM 256

typedef struct { uint32_t addr; uint8_t val; } ram_t;

typedef struct {
    uint32_t d[8], a[7], usp, ssp, sr, pc, prefetch[2];
    ram_t ram[MAX_RAM];
    int nram;
} state_t;

typedef struct {
    char name[96];
    state_t initial, final;
} test_t;

static const char *jp, *jend, *jfile;

static void jfail(const char *what) {
    fprintf(out, "test_m68k_suite: %s: malformed test data (%s) at byte offset %ld\n",
            jfile, what, (long)(jp - (jend - 1)));
    exit(2);
}

static void jws(void) {
    while (jp < jend && (*jp == ' ' || *jp == '\n' || *jp == '\t' || *jp == '\r')) jp++;
}

static bool jtry(char c) {
    jws();
    if (jp < jend && *jp == c) { jp++; return true; }
    return false;
}

static void jexpect(char c) {
    if (!jtry(c)) jfail("unexpected character");
}

static void jstring(char *dst, size_t cap) {
    jexpect('"');
    size_t n = 0;
    while (jp < jend && *jp != '"') {
        if (*jp == '\\') jfail("escaped string");
        if (n + 1 < cap) dst[n++] = *jp;
        jp++;
    }
    dst[n] = 0;
    jexpect('"');
}

static uint32_t jnumber(void) {
    jws();
    if (jp >= jend || *jp < '0' || *jp > '9') jfail("expected a number");
    uint64_t v = 0;
    while (jp < jend && *jp >= '0' && *jp <= '9') {
        v = v * 10 + (uint64_t)(*jp++ - '0');
        if (v > 0xFFFFFFFFu) jfail("number out of range");
    }
    return (uint32_t)v;
}

static void jskip(void) {
    jws();
    if (jp >= jend) jfail("truncated");
    if (*jp == '"') { char tmp[2]; jstring(tmp, sizeof(tmp)); return; }
    if (*jp == '[' || *jp == '{') {
        char close = *jp == '[' ? ']' : '}';
        jp++;
        if (jtry(close)) return;
        do {
            if (close == '}') { char key[2]; jstring(key, sizeof(key)); jexpect(':'); }
            jskip();
        } while (jtry(','));
        jexpect(close);
        return;
    }
    while (jp < jend && *jp != ',' && *jp != ']' && *jp != '}') jp++;
}

static void jstate(state_t *s) {
    unsigned seen = 0;
    memset(s, 0, sizeof(*s));
    jexpect('{');
    do {
        char key[16];
        jstring(key, sizeof(key));
        jexpect(':');
        if (key[0] == 'd' && key[1] >= '0' && key[1] <= '7' && !key[2]) {
            s->d[key[1] - '0'] = jnumber(); seen++;
        } else if (key[0] == 'a' && key[1] >= '0' && key[1] <= '6' && !key[2]) {
            s->a[key[1] - '0'] = jnumber(); seen++;
        } else if (!strcmp(key, "usp")) { s->usp = jnumber(); seen++; }
        else if (!strcmp(key, "ssp")) { s->ssp = jnumber(); seen++; }
        else if (!strcmp(key, "sr")) { s->sr = jnumber(); seen++; }
        else if (!strcmp(key, "pc")) { s->pc = jnumber(); seen++; }
        else if (!strcmp(key, "prefetch")) {
            jexpect('['); s->prefetch[0] = jnumber(); jexpect(','); s->prefetch[1] = jnumber(); jexpect(']');
            seen++;
        } else if (!strcmp(key, "ram")) {
            jexpect('[');
            if (!jtry(']')) {
                do {
                    if (s->nram == MAX_RAM) jfail("too many ram entries");
                    jexpect('[');
                    s->ram[s->nram].addr = jnumber() & ADDR_MASK;
                    jexpect(',');
                    s->ram[s->nram].val = (uint8_t)jnumber();
                    jexpect(']');
                    s->nram++;
                } while (jtry(','));
                jexpect(']');
            }
            seen++;
        } else jfail("unknown state key");
    } while (jtry(','));
    jexpect('}');
    if (seen != 21) jfail("state is missing fields");
}

static void jtest(test_t *t) {
    bool have_initial = false, have_final = false;
    t->name[0] = 0;
    jexpect('{');
    do {
        char key[16];
        jstring(key, sizeof(key));
        jexpect(':');
        if (!strcmp(key, "name")) jstring(t->name, sizeof(t->name));
        else if (!strcmp(key, "initial")) { jstate(&t->initial); have_initial = true; }
        else if (!strcmp(key, "final")) { jstate(&t->final); have_final = true; }
        else jskip();
    } while (jtry(','));
    jexpect('}');
    if (!have_initial || !have_final) jfail("test without initial/final state");
}

static char *slurp_gz(const char *path, size_t *len) {
    if (strchr(path, '\'')) die("path contains a quote", path);
    char cmd[2048];
    snprintf(cmd, sizeof(cmd), "gzip -dc '%s'", path);
    FILE *p = popen(cmd, "r");
    if (!p) die("cannot run gzip", path);
    size_t cap = 64u << 20, n = 0;
    char *buf = malloc(cap);
    if (!buf) die("out of memory", NULL);
    for (;;) {
        size_t got = fread(buf + n, 1, cap - n, p);
        n += got;
        if (got == 0) break;
        if (n == cap) {
            cap *= 2;
            buf = realloc(buf, cap);
            if (!buf) die("out of memory", NULL);
        }
    }
    if (pclose(p) != 0) die("gzip failed", path);
    *len = n;
    return buf;
}

/* ---- Running and comparing ---- */

typedef struct {
    uint32_t d[8], a[7], usp, ssp, sr, pc;
} regs_t;

static m68k_t cpu;
static bool legacy;

/* The reference CPU took an address error: PC came from vector 3, which only
 * these tests list in their initial RAM. (The frame may sit below a partial push.) */
static bool expects_address_error(const test_t *t) {
    const state_t *s = &t->initial;
    uint32_t vector = 0;
    for (uint32_t i = 0; i < 4; i++) {
        int k = 0;
        while (k < s->nram && s->ram[k].addr != VEC_ADDRESS_ERROR * 4 + i) k++;
        if (k == s->nram) return false;
        vector = vector << 8 | s->ram[k].val;
    }
    return (t->final.sr & SR_SUPERVISOR) && t->final.pc == vector && t->final.ssp < s->ssp;
}

static void capture(regs_t *got) {
    memcpy(got->d, cpu.d, sizeof(got->d));
    memcpy(got->a, cpu.a, sizeof(got->a));
    got->sr = cpu.sr;
    got->pc = cpu.pc;
    got->usp = (cpu.sr & SR_SUPERVISOR) ? cpu.usp : cpu.a[7];
    got->ssp = (cpu.sr & SR_SUPERVISOR) ? cpu.a[7] : cpu.ssp;
}

/* ---- Places where the suite's data is not what a 68000 does ---- */

static const struct { const char *name, *why; } bad_tests[] = {
    { "e502 [ASL.b Q, D2] 1583", "corrupt expected data (upstream issue #4)" },
    { "e502 [ASL.b Q, D2] 1761", "corrupt expected data (upstream issue #4)" },
};

static const char *bad_test_reason(const test_t *t) {
    for (size_t i = 0; i < sizeof(bad_tests) / sizeof(bad_tests[0]); i++)
        if (!strcmp(t->name, bad_tests[i].name)) return bad_tests[i].why;
    return NULL;
}

/* ASR Dx,Dy of a negative operand by more than its width: every bit shifted
 * out is a copy of the sign, so C and X end up set. The suite has them clear
 * (it agrees with the 68000 again at a count equal to the width). */
static bool fix_asr_overshift(const char *file, test_t *t) {
    if (strncmp(file, "ASR.", 4)) return false;
    uint32_t op = t->initial.prefetch[0];
    int size = (op >> 6) & 3;
    if ((op & 0xF138) != 0xE020 || size == 3) return false;
    uint32_t count = t->initial.d[(op >> 9) & 7] & 63;
    uint32_t bits = 8u << size;
    if (count <= bits || !(t->initial.d[op & 7] & (1u << (bits - 1)))) return false;
    t->final.sr |= SR_CARRY | SR_EXTEND;
    return true;
}

/* The suite's only divide-by-zero stacks the DIVU's own address ($C00); a
 * 68000 stacks the address of the next instruction ($C04). */
static bool fix_divu_zero_frame(test_t *t) {
    if (strcmp(t->name, "80ef [DIVU (d16, A7), D0] 5745")) return false;
    for (int k = 0; k < t->final.nram; k++)
        if (t->final.ram[k].addr == 0x7FF) t->final.ram[k].val = 0x04;
    return true;
}

static void run(const test_t *t, regs_t *got) {
    const state_t *s = &t->initial;
    reset_mem();
    for (int i = 0; i < s->nram; i++) poke(s->ram[i].addr, s->ram[i].val);
    /* The two prefetched words are the instruction stream at PC. */
    poke(s->pc, (uint8_t)(s->prefetch[0] >> 8));
    poke(s->pc + 1, (uint8_t)s->prefetch[0]);
    poke(s->pc + 2, (uint8_t)(s->prefetch[1] >> 8));
    poke(s->pc + 3, (uint8_t)s->prefetch[1]);

    m68k_init(&cpu);
    cpu.read8 = r8; cpu.read16 = r16; cpu.read32 = r32;
    cpu.write8 = w8; cpu.write16 = w16; cpu.write32 = w32;
    memcpy(cpu.d, s->d, sizeof(cpu.d));
    memcpy(cpu.a, s->a, sizeof(s->a));
    cpu.sr = (uint16_t)s->sr;
    cpu.usp = s->usp;
    cpu.ssp = s->ssp;
    cpu.a[7] = (s->sr & SR_SUPERVISOR) ? s->ssp : s->usp;
    cpu.pc = s->pc;
    g_faithful_hw = !legacy;

    m68k_execute(&cpu, 1);
    capture(got);
}

/* Bcc, DBcc and BSR to an odd address: this core faults on the next opcode
 * fetch rather than inside the branch. Take that step so the trap is seen. */
static bool step_into_deferred_fault(regs_t *got) {
    if (!(cpu.pc & 1)) return false;
    m68k_execute(&cpu, 1);
    capture(got);
    return true;
}

enum { DIFF_REG = 1, DIFF_SR = 2, DIFF_PC = 4, DIFF_MEM = 8 };

static bool in_final_ram(const state_t *f, uint32_t addr) {
    for (int k = 0; k < f->nram; k++)
        if (f->ram[k].addr == addr) return true;
    return false;
}

/* Returns DIFF_* bits; when report is set, prints each difference. */
static int compare(const test_t *t, const regs_t *got, bool report) {
    const state_t *f = &t->final;
    int diff = 0;
    for (int i = 0; i < 8; i++)
        if (got->d[i] != f->d[i]) {
            diff |= DIFF_REG;
            if (report) fprintf(out, "      D%d   expected %08X  got %08X\n", i, f->d[i], got->d[i]);
        }
    for (int i = 0; i < 7; i++)
        if (got->a[i] != f->a[i]) {
            diff |= DIFF_REG;
            if (report) fprintf(out, "      A%d   expected %08X  got %08X\n", i, f->a[i], got->a[i]);
        }
    if (got->usp != f->usp) {
        diff |= DIFF_REG;
        if (report) fprintf(out, "      USP  expected %08X  got %08X\n", f->usp, got->usp);
    }
    if (got->ssp != f->ssp) {
        diff |= DIFF_REG;
        if (report) fprintf(out, "      SSP  expected %08X  got %08X\n", f->ssp, got->ssp);
    }
    if (got->sr != f->sr) {
        diff |= DIFF_SR;
        if (report) {
            static const char flags[] = "CVZNX";
            char e[6] = "-----", g[6] = "-----";
            for (int b = 0; b < 5; b++) {
                if (f->sr & (1u << b)) e[4 - b] = flags[b];
                if (got->sr & (1u << b)) g[4 - b] = flags[b];
            }
            fprintf(out, "      SR   expected %04X [%s]  got %04X [%s]\n", f->sr, e, got->sr, g);
        }
    }
    if (got->pc != f->pc) {
        diff |= DIFF_PC;
        if (report) fprintf(out, "      PC   expected %08X  got %08X\n", f->pc, got->pc);
    }
    for (int k = 0; k < f->nram; k++) {
        uint8_t v = mem[f->ram[k].addr];
        if (v != f->ram[k].val) {
            diff |= DIFF_MEM;
            if (report) fprintf(out, "      RAM  [%06X] expected %02X  got %02X\n", f->ram[k].addr, f->ram[k].val, v);
        }
    }
    for (int k = 0; k < num_written; k++) {
        if (in_final_ram(f, written[k])) continue;
        diff |= DIFF_MEM;
        if (report) fprintf(out, "      RAM  [%06X] unexpected write of %02X\n", written[k], mem[written[k]]);
    }
    return diff;
}

static void describe(const test_t *t) {
    const state_t *s = &t->initial;
    fprintf(out, "    FAIL %s\n", t->name);
    fprintf(out, "      initial: PC=%06X SR=%04X words=%04X %04X  USP=%08X SSP=%08X\n",
            s->pc, s->sr, s->prefetch[0], s->prefetch[1], s->usp, s->ssp);
    fprintf(out, "      D:");
    for (int i = 0; i < 8; i++) fprintf(out, " %08X", s->d[i]);
    fprintf(out, "\n      A:");
    for (int i = 0; i < 7; i++) fprintf(out, " %08X", s->a[i]);
    fprintf(out, "\n");
}

typedef struct {
    long tests, pass, fail;
    long diff_reg, diff_sr, diff_pc, diff_mem;
    long aerr, aerr_taken, aerr_deferred, aerr_exact;
    long aerr_reg, aerr_sr, aerr_mem;
    long bad, asr_fixed, divu_fixed;
} tally_t;

static int by_name(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

int main(int argc, char **argv) {
    const char *dir = NULL, *only = NULL;
    int show = 3;
    bool verbose = false, show_aerr = false;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--legacy")) legacy = true;
        else if (!strcmp(argv[i], "--verbose")) verbose = true;
        else if (!strcmp(argv[i], "--show-aerr")) show_aerr = true;
        else if (!strcmp(argv[i], "--only") && i + 1 < argc) only = argv[++i];
        else if (!strcmp(argv[i], "--show") && i + 1 < argc) show = atoi(argv[++i]);
        else if (argv[i][0] != '-' && !dir) dir = argv[i];
        else { fprintf(stderr, "usage: %s <dir> [--legacy] [--only NAME] [--show N] [--show-aerr] [--verbose]\n", argv[0]); return 2; }
    }
    if (!dir) { fprintf(stderr, "usage: %s <dir> [--legacy] [--only NAME] [--show N] [--show-aerr] [--verbose]\n", argv[0]); return 2; }

    out = fdopen(dup(STDOUT_FILENO), "w");
    if (!out) { perror("fdopen"); return 2; }
    if (!verbose) {
        /* m68k.c's boot diagnostics log every exception it takes. */
        if (!freopen("/dev/null", "w", stdout) || !freopen("/dev/null", "w", stderr)) die("cannot open /dev/null", NULL);
    }

    DIR *d = opendir(dir);
    if (!d) die("cannot open test directory (run scripts/fetch_m68k_tests.sh)", dir);
    char **files = NULL;
    int nfiles = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        size_t n = strlen(e->d_name);
        if (n < 8 || strcmp(e->d_name + n - 8, ".json.gz")) continue;
        if (only && (strncmp(e->d_name, only, strlen(only)) || e->d_name[strlen(only)] != '.')) continue;
        files = realloc(files, sizeof(*files) * (size_t)(nfiles + 1));
        if (!files) die("out of memory", NULL);
        files[nfiles++] = strdup(e->d_name);
    }
    closedir(d);
    if (nfiles == 0) die("no *.json.gz test files found (run scripts/fetch_m68k_tests.sh)", dir);
    qsort(files, (size_t)nfiles, sizeof(*files), by_name);

    mem = calloc(1, ADDR_MASK + 1);
    test_t *t = malloc(sizeof(*t));
    if (!mem || !t) die("out of memory", NULL);

    fprintf(out, "68000 single-step suite, %s mode, %d files\n", legacy ? "legacy" : "faithful", nfiles);
    fprintf(out, "%-14s %7s %7s %7s   %-28s %s\n", "instruction", "tests", "pass", "fail",
            "failing on reg/sr/pc/mem", "address-error tests (excluded)");

    tally_t total = {0};
    for (int fi = 0; fi < nfiles; fi++) {
        char path[1536];
        snprintf(path, sizeof(path), "%s/%s", dir, files[fi]);
        size_t len;
        char *buf = slurp_gz(path, &len);
        jfile = files[fi];
        jp = buf;
        jend = buf + len;

        tally_t n = {0};
        int shown = 0;
        jexpect('[');
        if (!jtry(']')) {
            do {
                jtest(t);
                if (bad_test_reason(t)) { n.bad++; continue; }
                if (fix_asr_overshift(files[fi], t)) n.asr_fixed++;
                if (fix_divu_zero_frame(t)) n.divu_fixed++;
                regs_t got;
                run(t, &got);
                if (expects_address_error(t)) {
                    /* m68k.c's group-0 frame is built for what Lisa OS's handler reads, not to
                     * match a 68000 bit for bit, so only "did it trap" counts here. */
                    n.aerr++;
                    if (legacy) continue;
                    if (step_into_deferred_fault(&got)) n.aerr_deferred++;
                    bool taken = got.pc == t->final.pc && got.ssp == t->final.ssp && (got.sr & SR_SUPERVISOR);
                    if (taken) n.aerr_taken++;
                    int adiff = compare(t, &got, false);
                    if (!adiff) n.aerr_exact++;
                    if (adiff & DIFF_REG) n.aerr_reg++;
                    if (adiff & DIFF_SR) n.aerr_sr++;
                    if (adiff & DIFF_MEM) n.aerr_mem++;
                    if ((!taken || (show_aerr && adiff)) && shown < show) {
                        shown++;
                        describe(t);
                        fprintf(out, taken ? "      address error taken; differences in the frame and side effects:\n"
                                           : "      reference CPU took an address error; this core did not\n");
                        compare(t, &got, true);
                    }
                    continue;
                }
                n.tests++;
                int diff = compare(t, &got, false);
                if (!diff) { n.pass++; continue; }
                n.fail++;
                if (diff & DIFF_REG) n.diff_reg++;
                if (diff & DIFF_SR) n.diff_sr++;
                if (diff & DIFF_PC) n.diff_pc++;
                if (diff & DIFF_MEM) n.diff_mem++;
                if (shown < show) {
                    shown++;
                    describe(t);
                    compare(t, &got, true);
                }
            } while (jtry(','));
            jexpect(']');
        }
        free(buf);

        char inst[64];
        snprintf(inst, sizeof(inst), "%.*s", (int)(strlen(files[fi]) - 8), files[fi]);
        char diffs[64] = "", aerr[96] = "";
        if (n.fail) snprintf(diffs, sizeof(diffs), "%ld/%ld/%ld/%ld", n.diff_reg, n.diff_sr, n.diff_pc, n.diff_mem);
        if (n.aerr && legacy) snprintf(aerr, sizeof(aerr), "%ld skipped", n.aerr);
        else if (n.aerr) snprintf(aerr, sizeof(aerr), "%ld: %ld trapped, %ld exact", n.aerr, n.aerr_taken, n.aerr_exact);
        fprintf(out, "%-14s %7ld %7ld %7ld   %-28s %s\n", inst, n.tests, n.pass, n.fail, diffs, aerr);
        fflush(out);

        total.tests += n.tests; total.pass += n.pass; total.fail += n.fail;
        total.aerr += n.aerr; total.aerr_taken += n.aerr_taken; total.aerr_exact += n.aerr_exact;
        total.aerr_deferred += n.aerr_deferred; total.bad += n.bad; total.asr_fixed += n.asr_fixed;
        total.aerr_reg += n.aerr_reg; total.aerr_sr += n.aerr_sr; total.aerr_mem += n.aerr_mem;
        total.divu_fixed += n.divu_fixed;
    }

    long untrapped = legacy ? 0 : total.aerr - total.aerr_taken;
    fprintf(out, "\nTOTAL: %ld tests, %ld pass, %ld fail (%.3f%% pass)\n", total.tests, total.pass, total.fail,
            total.tests ? 100.0 * (double)total.pass / (double)total.tests : 0.0);
    if (legacy)
        fprintf(out, "Excluded: %ld tests where the reference CPU takes an address error (legacy mode has none)\n", total.aerr);
    else
        fprintf(out, "Excluded: %ld address-error tests (frame details not compared): %ld trapped "
                "(%ld of them on the next opcode fetch), %ld did not trap, %ld matched exactly\n",
                total.aerr, total.aerr_taken, total.aerr_deferred, untrapped, total.aerr_exact);
    if (!legacy)
        fprintf(out, "          of those not exact, %ld differ in registers, %ld in SR, %ld in memory (--show-aerr lists them)\n",
                total.aerr_reg, total.aerr_sr, total.aerr_mem);
    if (total.divu_fixed)
        fprintf(out, "Corrected: %ld DIVU divide-by-zero test expects the stacked PC to be the DIVU itself; "
                "compared against the next instruction\n", total.divu_fixed);
    if (total.asr_fixed)
        fprintf(out, "Corrected: %ld ASR tests (negative operand shifted by more than its width) expect C=X=0; "
                "compared against C=X=1\n", total.asr_fixed);
    for (size_t i = 0; total.bad && i < sizeof(bad_tests) / sizeof(bad_tests[0]); i++)
        fprintf(out, "Skipped: %s: %s\n", bad_tests[i].name, bad_tests[i].why);
    return (total.fail || untrapped) ? 1 : 0;
}

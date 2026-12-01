/*
 * LisaEm - Standalone SDL2 frontend
 * For testing outside Xcode
 *
 * Usage: lisaemu [rom_path] [profile_image] [floppy_image]
 */

#include "lisa.h"
#include "boot_progress.h"
#include "toolchain/toolchain_bridge.h"
#include "toolchain/bootrom.h"
#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#define WINDOW_SCALE 2

static lisa_t lisa;

/* Map SDL scancodes to Lisa keycodes */
/* Lisa physical keycodes from Lisa_Source/LISA_OS/LIBS/LIBHW/LIBHW-LEGENDS.TEXT
 * (Final US layout, Primary section, keycodes $20-$7F). */
/* ---- Developer trace for a kernel we linked ourselves -------------------
 * LISA_KMAP=<segments.map> names the code; LISA_KTRACE=<file> then saves
 * the last routine entries and exceptions of the run. Observation only:
 * nothing here feeds back into the emulated machine. */
enum { KT_FIRST_SEG_ADDR = 17 * 0x20000, KT_MAX_SEGS = 48, KT_RING = 16384 };
static struct { uint32_t addr; char name[44]; } *kt_syms;
static int kt_num_syms;
static int32_t *kt_sym_at;                  /* [(addr - first) / 2] -> symbol index + 1 */
static struct { uint32_t pc, sp, fault; int16_t vector; int32_t sym; uint32_t args[4]; bool has_args; uint8_t pointee[4][44]; } kt_ring[KT_RING];
/* LISA_KARGS=name,name: routines whose stacked arguments are recorded on entry. */
static const char *kt_args_list;
static unsigned kt_ring_next;
static int32_t kt_last_sym = -1;
/* Events still to record once a fatal-looking exception was seen (-1 = unlimited),
 * so the error report that follows does not push the cause out of the ring. */
static int kt_budget = -1;
static bool kt_keep_all;

static int kt_nearest(uint32_t addr) {
    int best = -1;
    for (int i = 0; i < kt_num_syms; i++)
        if (kt_syms[i].addr <= addr && (best < 0 || kt_syms[i].addr > kt_syms[best].addr)) best = i;
    return best;
}

static void kt_describe(FILE *f, uint32_t addr) {
    int i = kt_nearest(addr);
    if (i >= 0 && (kt_syms[i].addr & 0xFE0000) == (addr & 0xFE0000))
        fprintf(f, "$%06X %s+$%X", addr, kt_syms[i].name, addr - kt_syms[i].addr);
    else
        fprintf(f, "$%06X", addr);
}

/* LISA_LDRTRACE=1 logs every call a kernel makes back into the boot loader
 * (ENTER_LOADER -> the entry at low-memory $204), with the file name of an
 * open. The loader is the same binary whichever kernel runs, so this
 * compares our kernel with Apple's without needing symbols. */
static bool kt_loader_trace;

/* LISA_DISKTRACE=<path> lists the ProFile blocks the guest read, in order of
 * first read; `scripts/lisafs.py usage` turns that into files. */
#define DT_MAX_BLOCKS 0x10000
static uint8_t dt_seen[DT_MAX_BLOCKS];
static uint32_t dt_order[DT_MAX_BLOCKS];
static int dt_count;

static void dt_read(uint32_t block) {
    if (block >= DT_MAX_BLOCKS) {
        fprintf(stderr, "LISA_DISKTRACE: block $%X is beyond the trace table\n", block);
        exit(1);
    }
    if (!dt_seen[block]) { dt_seen[block] = 1; dt_order[dt_count++] = block; }
}

static bool dt_save(const char *path) {
    FILE *f = fopen(path, "w");
    if (!f) { perror(path); return false; }
    for (int i = 0; i < dt_count; i++) fprintf(f, "%u\n", dt_order[i]);
    return fclose(f) == 0;
}
static uint32_t kt_loader_entry;

static void kt_loader_call(m68k_t *cpu) {
    enum { OPCODE = 2, PATH = 30 };     /* fake_parms in SOURCE-CD.TEXT, Apple's layout */
    uint32_t parms = cpu->d[2] & 0xFFFFFF;
    unsigned opcode = lisa_mem_read16(&lisa.mem, parms + OPCODE);
    fprintf(stderr, "LDR-CALL opcode=%u", opcode);
    if (opcode == 0) {
        unsigned len = lisa_mem_read8(&lisa.mem, parms + PATH);
        fprintf(stderr, " open '");
        for (unsigned i = 1; i <= len && i <= 40; i++)
            fputc(lisa_mem_read8(&lisa.mem, parms + PATH + i), stderr);
        fputc('\'', stderr);
    }
    fputc('\n', stderr);
}

static void kt_insn(m68k_t *cpu) {
    uint32_t pc = cpu->pc & 0xFFFFFF;
    if (kt_loader_trace && pc == kt_loader_entry && (cpu->sr & 0x2000)) kt_loader_call(cpu);
    if (!kt_sym_at) return;
    if (pc < KT_FIRST_SEG_ADDR || pc >= KT_FIRST_SEG_ADDR + KT_MAX_SEGS * 0x20000u) return;
    int32_t sym = kt_sym_at[(pc - KT_FIRST_SEG_ADDR) >> 1];
    if (sym == 0 || sym == kt_last_sym || kt_budget == 0) return;
    if (kt_budget > 0) kt_budget--;
    else if (!kt_keep_all && strcmp(kt_syms[sym - 1].name, "SYSTEM_ERROR") == 0) kt_budget = 400;
    kt_last_sym = sym;
    kt_ring[kt_ring_next % KT_RING].pc = pc;
    kt_ring[kt_ring_next % KT_RING].sp = cpu->a[7];
    kt_ring[kt_ring_next % KT_RING].vector = -1;
    kt_ring[kt_ring_next % KT_RING].sym = sym - 1;
    kt_ring[kt_ring_next % KT_RING].has_args = false;
    if (kt_args_list) {
        const char *name = kt_syms[sym - 1].name;
        size_t len = strlen(name);
        for (const char *p = kt_args_list; p && *p; p = strchr(p, ',') ? strchr(p, ',') + 1 : NULL) {
            if (strncasecmp(p, name, len) != 0 || (p[len] != ',' && p[len] != '\0')) continue;
            /* The 16 bytes above the return address: the last arguments pushed. */
            for (int i = 0; i < 4; i++)
                kt_ring[kt_ring_next % KT_RING].args[i] = lisa_mem_read32(&lisa.mem, (cpu->a[7] + 4 + 4 * (uint32_t)i) & 0xFFFFFF);
            kt_ring[kt_ring_next % KT_RING].has_args = true;
            /* What each argument points at, should it be a pointer. I/O space is
             * not read: reading a device register would change the machine. */
            for (int a = 0; a < 4; a++) {
                uint32_t at = kt_ring[kt_ring_next % KT_RING].args[a] & 0xFFFFFF;
                for (unsigned i = 0; i < sizeof(kt_ring[0].pointee[0]); i++)
                    kt_ring[kt_ring_next % KT_RING].pointee[a][i] =
                        at + i < 0xFC0000 ? lisa_mem_read8(&lisa.mem, at + i) : 0;
            }
            break;
        }
    }
    kt_ring_next++;
}

static void kt_exception(m68k_t *cpu, int vector) {
    /* ENTER_LOADER raises TRAP #7 just before it calls through $204. */
    if (kt_loader_trace && vector == 39) kt_loader_entry = lisa_mem_read32(&lisa.mem, 0x204) & 0xFFFFFF;
    if (!kt_sym_at) return;
    /* TRAP instructions (hardware-interface calls, mode switches) would drown the rest. */
    if (kt_budget == 0 || (!kt_keep_all && vector >= 32 && vector <= 47)) return;
    if (kt_budget > 0) kt_budget--;
    else if (!kt_keep_all && vector >= 2 && vector <= 11) kt_budget = 400;
    kt_ring[kt_ring_next % KT_RING].pc = cpu->pc & 0xFFFFFF;
    kt_ring[kt_ring_next % KT_RING].sp = cpu->a[7];
    kt_ring[kt_ring_next % KT_RING].vector = (int16_t)vector;
    kt_ring[kt_ring_next % KT_RING].fault = cpu->fault_addr;
    kt_ring[kt_ring_next % KT_RING].sym = -1;
    kt_ring_next++;
    kt_last_sym = -1;
}

static bool kt_load(const char *map_path) {
    FILE *f = fopen(map_path, "r");
    if (!f) { perror(map_path); return false; }
    int cap = 4096;
    kt_syms = malloc((size_t)cap * sizeof(kt_syms[0]));
    kt_sym_at = calloc(KT_MAX_SEGS * 0x10000u, sizeof(int32_t));
    if (!kt_syms || !kt_sym_at) { fclose(f); return false; }
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        int seg;
        unsigned off;
        char name[64];
        if (sscanf(line, "%d %x %63s", &seg, &off, name) != 3) continue;   /* SEG and JT lines */
        if (seg < 1 || seg > KT_MAX_SEGS || off >= 0x20000 - 8) continue;
        if (kt_num_syms == cap) {
            cap *= 2;
            void *grown = realloc(kt_syms, (size_t)cap * sizeof(kt_syms[0]));
            if (!grown) { fclose(f); return false; }
            kt_syms = grown;
        }
        /* Code offset 0 of segment n runs at MMU segment 16+n, past the 8-byte block header. */
        kt_syms[kt_num_syms].addr = (uint32_t)(16 + seg) * 0x20000 + 8 + off;
        snprintf(kt_syms[kt_num_syms].name, sizeof(kt_syms[0].name), "%s", name);
        kt_sym_at[(kt_syms[kt_num_syms].addr - KT_FIRST_SEG_ADDR) >> 1] = kt_num_syms + 1;
        kt_num_syms++;
    }
    fclose(f);
    fprintf(stderr, "KTRACE: %d symbols from %s\n", kt_num_syms, map_path);
    return kt_num_syms > 0;
}

static bool kt_save(const char *path) {
    FILE *f = fopen(path, "w");
    if (!f) { perror(path); return false; }
    unsigned count = kt_ring_next < KT_RING ? kt_ring_next : KT_RING;
    for (unsigned i = kt_ring_next - count; i != kt_ring_next; i++) {
        if (kt_ring[i % KT_RING].vector >= 0) {
            fprintf(f, "  EXC v=%d at ", kt_ring[i % KT_RING].vector);
            kt_describe(f, kt_ring[i % KT_RING].pc);
            fprintf(f, " SP=$%06X", kt_ring[i % KT_RING].sp);
            if (kt_ring[i % KT_RING].vector == 2 || kt_ring[i % KT_RING].vector == 3)
                fprintf(f, " access=$%06X", kt_ring[i % KT_RING].fault);
            fprintf(f, "\n");
        } else {
            fprintf(f, "%s SP=$%06X", kt_syms[kt_ring[i % KT_RING].sym].name, kt_ring[i % KT_RING].sp);
            if (kt_ring[i % KT_RING].has_args)
                fprintf(f, " stack: %08X %08X %08X %08X", kt_ring[i % KT_RING].args[0], kt_ring[i % KT_RING].args[1],
                        kt_ring[i % KT_RING].args[2], kt_ring[i % KT_RING].args[3]);
            if (kt_ring[i % KT_RING].has_args) {
                for (int a = 0; a < 4; a++) {
                    fprintf(f, "\n    (%06X):", kt_ring[i % KT_RING].args[a] & 0xFFFFFF);
                    for (unsigned b = 0; b < sizeof(kt_ring[0].pointee[0]); b++)
                        fprintf(f, "%s%02X", b % 2 ? "" : " ", kt_ring[i % KT_RING].pointee[a][b]);
                    fprintf(f, "  ");
                    for (unsigned b = 0; b < sizeof(kt_ring[0].pointee[0]); b++) {
                        int c = kt_ring[i % KT_RING].pointee[a][b];
                        fputc(c >= 32 && c < 127 ? c : '.', f);
                    }
                }
            }
            fprintf(f, "\n");
        }
    }
    return fclose(f) == 0;
}

static int sdl_to_lisa_key(SDL_Scancode sc) {
    switch (sc) {
        case SDL_SCANCODE_A: return 0x70;
        case SDL_SCANCODE_B: return 0x6E;
        case SDL_SCANCODE_C: return 0x6D;
        case SDL_SCANCODE_D: return 0x7B;
        case SDL_SCANCODE_E: return 0x60;
        case SDL_SCANCODE_F: return 0x69;
        case SDL_SCANCODE_G: return 0x6A;
        case SDL_SCANCODE_H: return 0x6B;
        case SDL_SCANCODE_I: return 0x53;
        case SDL_SCANCODE_J: return 0x54;
        case SDL_SCANCODE_K: return 0x55;
        case SDL_SCANCODE_L: return 0x59;
        case SDL_SCANCODE_M: return 0x58;
        case SDL_SCANCODE_N: return 0x6F;
        case SDL_SCANCODE_O: return 0x5F;
        case SDL_SCANCODE_P: return 0x44;
        case SDL_SCANCODE_Q: return 0x75;
        case SDL_SCANCODE_R: return 0x65;
        case SDL_SCANCODE_S: return 0x76;
        case SDL_SCANCODE_T: return 0x66;
        case SDL_SCANCODE_U: return 0x52;
        case SDL_SCANCODE_V: return 0x6C;
        case SDL_SCANCODE_W: return 0x77;
        case SDL_SCANCODE_X: return 0x7A;
        case SDL_SCANCODE_Y: return 0x67;
        case SDL_SCANCODE_Z: return 0x79;

        case SDL_SCANCODE_1: return 0x74;
        case SDL_SCANCODE_2: return 0x71;
        case SDL_SCANCODE_3: return 0x72;
        case SDL_SCANCODE_4: return 0x73;
        case SDL_SCANCODE_5: return 0x64;
        case SDL_SCANCODE_6: return 0x61;
        case SDL_SCANCODE_7: return 0x62;
        case SDL_SCANCODE_8: return 0x63;
        case SDL_SCANCODE_9: return 0x50;
        case SDL_SCANCODE_0: return 0x51;

        case SDL_SCANCODE_MINUS:        return 0x40;
        case SDL_SCANCODE_EQUALS:       return 0x41;
        case SDL_SCANCODE_BACKSLASH:    return 0x42;
        case SDL_SCANCODE_LEFTBRACKET:  return 0x56;
        case SDL_SCANCODE_RIGHTBRACKET: return 0x57;
        case SDL_SCANCODE_SEMICOLON:    return 0x5A;
        case SDL_SCANCODE_APOSTROPHE:   return 0x5B;
        case SDL_SCANCODE_COMMA:        return 0x5D;
        case SDL_SCANCODE_PERIOD:       return 0x5E;
        case SDL_SCANCODE_SLASH:        return 0x4C;
        case SDL_SCANCODE_GRAVE:        return 0x68;

        case SDL_SCANCODE_RETURN:    return 0x48;
        case SDL_SCANCODE_ESCAPE:    return 0x20;  /* Clear */
        case SDL_SCANCODE_BACKSPACE: return 0x45;
        case SDL_SCANCODE_TAB:       return 0x78;
        case SDL_SCANCODE_SPACE:     return 0x5C;

        case SDL_SCANCODE_LSHIFT: return 0x7E;
        case SDL_SCANCODE_RSHIFT: return 0x7E;
        case SDL_SCANCODE_CAPSLOCK: return 0x7D;
        case SDL_SCANCODE_LALT:   return 0x7C;  /* L-Option */
        case SDL_SCANCODE_RALT:   return 0x7C;
        case SDL_SCANCODE_LGUI:   return 0x7F;  /* Command */
        case SDL_SCANCODE_RGUI:   return 0x7F;

        case SDL_SCANCODE_LEFT:  return 0x22;
        case SDL_SCANCODE_RIGHT: return 0x23;
        case SDL_SCANCODE_DOWN:  return 0x2B;
        case SDL_SCANCODE_UP:    return 0x27;

        default: return -1;
    }
}

int main(int argc, char *argv[]) {
    printf("LisaEm - Apple Lisa Emulator\n");
    printf("720x364 monochrome display, Motorola 68000 @ 5MHz\n\n");

    lisa_init(&lisa);

    if (argc < 2) {
        printf("Usage: %s <Lisa_Source_dir>    (build from source)\n", argv[0]);
        printf("       %s --image <profile_image>  (boot pre-built disk image)\n", argv[0]);
        printf("       %s --headless --image <profile_image> [frames]  (no SDL)\n", argv[0]);
        printf("       %s <rom_file> [profile_image] [floppy_image]\n", argv[0]);
        return 1;
    }

    int headless = 0;
    int headless_frames = 600;
    if (strcmp(argv[1], "--headless") == 0) {
        headless = 1;
        argv++; argc--;
        /* Optional trailing frame count. Post-shift, form is:
         *   [--image <image> <frames>]  → argc==4, frames at argv[3]
         *   [<Lisa_Source> <frames>]    → argc==3, frames at argv[2] */
        if (argc >= 4 && strcmp(argv[1], "--image") == 0) {
            headless_frames = atoi(argv[3]); argc = 3;
        } else if (argc >= 3 && strcmp(argv[1], "--image") != 0) {
            int n = atoi(argv[2]);
            if (n > 0) { headless_frames = n; argc = 2; }
        }
    }

    /* Check for --image flag: boot directly from a pre-built ProFile image */
    if (argc >= 3 && strcmp(argv[1], "--image") == 0) {
        printf("Booting from pre-built disk image: %s\n", argv[2]);

        /* Generate boot ROM in memory and load it directly */
        {
            uint8_t *rom = bootrom_generate();
            if (rom) {
                lisa_mem_load_rom(&lisa.mem, rom, ROM_SIZE);
                free(rom);
                printf("Boot ROM generated (%d bytes)\n", ROM_SIZE);
            } else {
                fprintf(stderr, "Failed to generate boot ROM\n");
                return 1;
            }
        }

        /* Mount the pre-built disk image */
        lisa_mount_profile(&lisa, argv[2]);

        /* No HLE addresses — the pre-built OS has unknown symbol locations.
         * We'll detect SYSTEM_ERROR by exception vector pattern later. */
        fprintf(stderr, "HLE: disabled for pre-built image (no symbol table)\n");
        lisa_set_faithful_hw(&lisa, true);
    } else if (toolchain_validate_source(argv[1])) {
        /* Build from source */
        printf("Building from source: %s\n", argv[1]);
        build_result_t br = toolchain_build(argv[1], "build", NULL);
        if (!br.success || br.files_compiled == 0) {
            fprintf(stderr, "Toolchain build failed: %s\n", br.error_message);
            return 1;
        }
        printf("Build OK: %d compiled, %d assembled, %d linked\n",
               br.files_compiled, br.files_assembled, br.files_linked);

        /* Load generated ROM. Toolchain writes the fresh ROM to
         * build/rom/lisa_boot.rom; fall back to the legacy flat path. */
        if (!lisa_load_rom(&lisa, "build/rom/lisa_boot.rom") &&
            !lisa_load_rom(&lisa, "build/lisa_boot.rom")) {
            fprintf(stderr, "Failed to load generated ROM\n");
            return 1;
        }
        /* Mount generated disk image (bundle path first, then legacy). */
        if (!lisa_mount_profile(&lisa, "build/LisaOS.lisa/profile.image"))
            lisa_mount_profile(&lisa, "build/lisa_profile.image");

        /* Load HLE addresses from toolchain globals (set during linking) */
        if (hle_addr_calldriver || hle_addr_system_error) {
            lisa_hle_set_addresses(&lisa, hle_addr_calldriver, 0,
                                   0, 0,
                                   hle_addr_system_error, 0, 0, 0);
            fprintf(stderr, "HLE: CALLDRIVER=$%X SYSTEM_ERROR=$%X\n",
                    hle_addr_calldriver, hle_addr_system_error);
        } else {
            fprintf(stderr, "HLE: no addresses found, HLE disabled\n");
        }
    } else {
        /* Legacy: treat as ROM file */
        if (!lisa_load_rom(&lisa, argv[1])) {
            fprintf(stderr, "Failed to load ROM: %s\n", argv[1]);
            return 1;
        }
        if (argc > 2) lisa_mount_profile(&lisa, argv[2]);
        if (argc > 3) lisa_mount_floppy(&lisa, argv[3]);
    }

    /* Load boot-progress symbol map. The toolchain writes the fresh map
     * to build/LisaOS.lisa/linked.map; fall back to the legacy path
     * build/lisa_linked.map if the bundle path doesn't exist (e.g. --image
     * mode with no build). */
    /* Our symbol map describes our own build; applying it to a foreign
     * image would fire address-keyed probes and HLEs on unrelated code. */
    if (!lisa.faithful_hw &&
        !boot_progress_init("build/LisaOS.lisa/linked.map"))
        boot_progress_init("build/lisa_linked.map");

    const char *kmap_path = getenv("LISA_KMAP");
    const char *ktrace_path = getenv("LISA_KTRACE");
    if (ktrace_path && !kmap_path) {
        fprintf(stderr, "LISA_KTRACE needs LISA_KMAP=<segments.map>\n");
        return 1;
    }
    const char *disktrace_path = getenv("LISA_DISKTRACE");
    if (disktrace_path) profile_read_hook = dt_read;
    kt_loader_trace = getenv("LISA_LDRTRACE") != NULL;
    if (kt_loader_trace && !kmap_path) {
        m68k_trace_insn_hook = kt_insn;
        m68k_trace_exception_hook = kt_exception;
    }
    if (kmap_path) {
        if (!kt_load(kmap_path)) return 1;
        kt_keep_all = getenv("LISA_KTRACE_ALL") != NULL;
        kt_args_list = getenv("LISA_KARGS");
        m68k_trace_insn_hook = kt_insn;
        m68k_trace_exception_hook = kt_exception;
    }

    if (headless) {
        lisa_reset(&lisa);
        /* LISA_KEYS="<frame>:<lisa keycode hex>,..." presses each key at
         * its frame and releases it three frames later. */
        enum { MAX_SCRIPT_KEYS = 64, KEY_HOLD_FRAMES = 3 };
        int key_frame[MAX_SCRIPT_KEYS], key_code[MAX_SCRIPT_KEYS], num_keys = 0;
        const char *key_script = getenv("LISA_KEYS");
        while (key_script && *key_script) {
            int kf, kc, used;
            if (num_keys == MAX_SCRIPT_KEYS ||
                sscanf(key_script, "%d:%x%n", &kf, &kc, &used) != 2) {
                fprintf(stderr, "LISA_KEYS: cannot parse at '%s'\n", key_script);
                return 1;
            }
            key_frame[num_keys] = kf;
            key_code[num_keys++] = kc;
            key_script += used;
            if (*key_script == ',') key_script++;
        }
        /* LISA_MOUSE="<frame>:m<dx>/<dy>,<frame>:d,<frame>:u,..." moves the
         * mouse by a relative amount (fed in small per-frame steps), or
         * presses (d) / releases (u) the button. */
        enum { MAX_MOUSE_EVENTS = 64, MOUSE_STEP = 8 };
        struct { int frame; char kind; int dx, dy; } mouse_ev[MAX_MOUSE_EVENTS];
        int num_mouse = 0, pend_dx = 0, pend_dy = 0;
        const char *mouse_script = getenv("LISA_MOUSE");
        while (mouse_script && *mouse_script) {
            int mf, used = 0, dx = 0, dy = 0;
            char kind = 0;
            if (num_mouse == MAX_MOUSE_EVENTS ||
                sscanf(mouse_script, "%d:%c%n", &mf, &kind, &used) != 2 ||
                (kind != 'm' && kind != 'd' && kind != 'u')) {
                fprintf(stderr, "LISA_MOUSE: cannot parse at '%s'\n", mouse_script);
                return 1;
            }
            mouse_script += used;
            if (kind == 'm') {
                if (sscanf(mouse_script, "%d/%d%n", &dx, &dy, &used) != 2) {
                    fprintf(stderr, "LISA_MOUSE: bad move at '%s'\n", mouse_script);
                    return 1;
                }
                mouse_script += used;
            }
            mouse_ev[num_mouse].frame = mf;
            mouse_ev[num_mouse].kind = kind;
            mouse_ev[num_mouse].dx = dx;
            mouse_ev[num_mouse++].dy = dy;
            if (*mouse_script == ',') mouse_script++;
        }
        for (int f = 0; f < headless_frames; f++) {
            for (int m = 0; m < num_mouse; m++) {
                if (f != mouse_ev[m].frame) continue;
                if (mouse_ev[m].kind == 'm') { pend_dx += mouse_ev[m].dx; pend_dy += mouse_ev[m].dy; }
                else lisa_mouse_button(&lisa, mouse_ev[m].kind == 'd');
            }
            if (pend_dx || pend_dy) {
                int sx = pend_dx > MOUSE_STEP ? MOUSE_STEP : pend_dx < -MOUSE_STEP ? -MOUSE_STEP : pend_dx;
                int sy = pend_dy > MOUSE_STEP ? MOUSE_STEP : pend_dy < -MOUSE_STEP ? -MOUSE_STEP : pend_dy;
                lisa_mouse_move(&lisa, sx, sy);
                pend_dx -= sx;
                pend_dy -= sy;
            }
            for (int k = 0; k < num_keys; k++) {
                if (f == key_frame[k]) lisa_key_down(&lisa, key_code[k]);
                if (f == key_frame[k] + KEY_HOLD_FRAMES) lisa_key_up(&lisa, key_code[k]);
            }
            lisa_run_frame(&lisa);
            if (f % 50 == 0) {
                printf("[frame %4d] PC=$%06X SR=$%04X A7=$%06X\n",
                       f, lisa.cpu.pc, lisa.cpu.sr, lisa.cpu.a[7]);
                fflush(stdout);
            }
        }
        printf("headless: ran %d frames cleanly\n", headless_frames);
        printf("final: PC=$%06X SR=$%04X stopped=%d\n  code @PC-96:", lisa.cpu.pc, lisa.cpu.sr, lisa.cpu.stopped);
        for (int i = -96; i < 32; i += 2) {
            if (i == 0) printf(" |");
            printf(" %04X", lisa_mem_read16(&lisa.mem, (lisa.cpu.pc + i) & 0xFFFFFF));
        }
        /* LISA_DUMP_SEG=<path> saves the 128 KB logical segment holding PC. */
        const char *dump_path = getenv("LISA_DUMP_SEG");
        if (dump_path) {
            FILE *df = fopen(dump_path, "wb");
            if (!df) { perror(dump_path); return 1; }
            uint32_t base = lisa.cpu.pc & 0xFE0000;
            for (uint32_t a = 0; a < 0x20000; a++)
                fputc(lisa_mem_read8(&lisa.mem, base + a), df);
            fclose(df);
        }
        /* LISA_DUMP_RAM=<path> saves all physical RAM. */
        const char *ram_path = getenv("LISA_DUMP_RAM");
        if (ram_path) {
            FILE *rf = fopen(ram_path, "wb");
            if (!rf) { perror(ram_path); return 1; }
            fwrite(lisa.mem.ram, 1, sizeof(lisa.mem.ram), rf);
            fclose(rf);
        }
        /* LISA_DUMP_DISK=<path> saves the ProFile image as the guest left it. */
        const char *disk_path = getenv("LISA_DUMP_DISK");
        if (disk_path) {
            if (!lisa.prof.data) { fprintf(stderr, "LISA_DUMP_DISK: no ProFile image mounted\n"); return 1; }
            FILE *kf = fopen(disk_path, "wb");
            if (!kf) { perror(disk_path); return 1; }
            if (fwrite(lisa.prof.data, 1, lisa.prof.data_size, kf) != lisa.prof.data_size) {
                perror(disk_path);
                return 1;
            }
            fclose(kf);
        }
        if (disktrace_path && !dt_save(disktrace_path)) return 1;
        if (kmap_path) {
            printf("\n  PC is ");
            kt_describe(stdout, lisa.cpu.pc & 0xFFFFFF);
            if (ktrace_path && !kt_save(ktrace_path)) return 1;
        }
        printf("\n  regs:");
        for (int i = 0; i < 8; i++) printf(" D%d=%08X", i, lisa.cpu.d[i]);
        printf("\n       ");
        for (int i = 0; i < 8; i++) printf(" A%d=%08X", i, lisa.cpu.a[i]);
        printf("\n");
        boot_progress_report(stderr);
        return 0;
    }

    /* Initialize SDL */
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_TIMER) < 0) {
        fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }

    int win_w = LISA_SCREEN_WIDTH * WINDOW_SCALE;
    int win_h = LISA_SCREEN_HEIGHT * WINDOW_SCALE;

    SDL_Window *window = SDL_CreateWindow(
        "LisaEm - Apple Lisa",
        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
        win_w, win_h,
        SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE
    );
    if (!window) {
        fprintf(stderr, "SDL_CreateWindow failed: %s\n", SDL_GetError());
        return 1;
    }

    SDL_Renderer *renderer = SDL_CreateRenderer(window, -1,
        SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!renderer) {
        fprintf(stderr, "SDL_CreateRenderer failed: %s\n", SDL_GetError());
        return 1;
    }

    SDL_Texture *texture = SDL_CreateTexture(renderer,
        SDL_PIXELFORMAT_ARGB8888,
        SDL_TEXTUREACCESS_STREAMING,
        LISA_SCREEN_WIDTH, LISA_SCREEN_HEIGHT);
    if (!texture) {
        fprintf(stderr, "SDL_CreateTexture failed: %s\n", SDL_GetError());
        return 1;
    }

    /* Set logical size to maintain aspect ratio */
    SDL_RenderSetLogicalSize(renderer, LISA_SCREEN_WIDTH, LISA_SCREEN_HEIGHT);

    /* Reset and start */
    lisa_reset(&lisa);

    bool running = true;
    bool mouse_captured = false;
    uint32_t frame_start;

    while (running) {
        frame_start = SDL_GetTicks();

        /* Handle events */
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            switch (event.type) {
                case SDL_QUIT:
                    running = false;
                    break;

                case SDL_KEYDOWN:
                    if (event.key.keysym.sym == SDLK_ESCAPE && mouse_captured) {
                        SDL_SetRelativeMouseMode(SDL_FALSE);
                        mouse_captured = false;
                        break;
                    }
                    {
                        int lk = sdl_to_lisa_key(event.key.keysym.scancode);
                        if (lk >= 0) lisa_key_down(&lisa, lk);
                    }
                    break;

                case SDL_KEYUP: {
                    int lk = sdl_to_lisa_key(event.key.keysym.scancode);
                    if (lk >= 0) lisa_key_up(&lisa, lk);
                    break;
                }

                case SDL_MOUSEBUTTONDOWN:
                    if (!mouse_captured) {
                        SDL_SetRelativeMouseMode(SDL_TRUE);
                        mouse_captured = true;
                    }
                    if (event.button.button == SDL_BUTTON_LEFT)
                        lisa_mouse_button(&lisa, true);
                    break;

                case SDL_MOUSEBUTTONUP:
                    if (event.button.button == SDL_BUTTON_LEFT)
                        lisa_mouse_button(&lisa, false);
                    break;

                case SDL_MOUSEMOTION:
                    if (mouse_captured)
                        lisa_mouse_move(&lisa, event.motion.xrel, event.motion.yrel);
                    break;
            }
        }

        /* Run one frame of emulation */
        lisa_run_frame(&lisa);

        /* Update display */
        const uint32_t *fb = lisa_get_framebuffer(&lisa);
        SDL_UpdateTexture(texture, NULL, fb, LISA_SCREEN_WIDTH * 4);
        SDL_RenderClear(renderer);
        SDL_RenderCopy(renderer, texture, NULL, NULL);
        SDL_RenderPresent(renderer);

        /* Frame timing (~60fps) */
        uint32_t elapsed = SDL_GetTicks() - frame_start;
        if (elapsed < 16) {
            SDL_Delay(16 - elapsed);
        }
    }

    /* Cleanup */
    SDL_DestroyTexture(texture);
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();

    lisa_destroy(&lisa);
    printf("Goodbye.\n");
    return 0;
}

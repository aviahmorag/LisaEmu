/*
 * LisaEm Toolchain — C Bridge API
 *
 * Builds every target in compile_targets.c: gathers the target's sources
 * from Lisa_Source, compiles the Pascal, assembles the assembly, links, and
 * writes the result as an Apple object file.
 */

#include "toolchain_bridge.h"
#include "pascal_lexer.h"
#include "pascal_parser.h"
#include "pascal_codegen.h"
#include "asm68k.h"
#include "linker.h"
#include "toolchain_fileset.h"
#include "compile_targets.h"
#include "intrinsic_lib.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <sys/stat.h>


/* ========================================================================
 * File discovery
 * ======================================================================== */

#define MAX_SOURCE_FILES 2048

typedef struct {
    char path[512];
    bool is_assembly;  /* true = assembly, false = Pascal */
} source_file_t;

/* Exclusion rules shared with audit_toolchain.c — see toolchain_fileset.c. */
#define should_skip_dir(n)  tc_should_skip_dir(n)
#define should_skip_file(n) tc_should_skip_file(n)

static bool path_names_module(const char *path, const char *module);

/* Modules an Apple-ABI target names outright; they are sources even when
 * the general filter calls the file a utility (LIBHW's DRVRMAIN). */
static const char *const *g_listed_modules = NULL;

static bool is_listed_module(const char *name) {
    for (const char *const *m = g_listed_modules; m && *m; m++)
        if (path_names_module(name, *m)) return true;
    return false;
}

/* True if the first non-blank lines of `path` look like assembly source. */
static bool file_starts_like_assembly(const char *path) {
    bool is_asm = false;
    FILE *probe = fopen(path, "r");
    if (!probe) return false;
    char line[256];
    int lines_checked = 0;
    while (fgets(line, sizeof(line), probe) && lines_checked < 5) {
        const char *p = line;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (*p == '\0') continue;
        lines_checked++;
        if (*p == ';') { is_asm = true; break; }
        if (*p == '.' && strchr("IiPpDdTtMmSsEeRrFfBb", p[1])) {
            is_asm = true; break;
        }
        /* `DEBUGF .EQU 1` (INTRASM): a label followed by a directive. */
        const char *q = p;
        while (isalnum((unsigned char)*q) || *q == '_' || *q == '%') q++;
        if (q > p && (*q == ' ' || *q == '\t')) {
            while (*q == ' ' || *q == '\t') q++;
            if (*q == '.' && isalpha((unsigned char)q[1])) { is_asm = true; break; }
        }
        /* PAGE directive (common asm formatting) */
        if (strncasecmp(p, "PAGE", 4) == 0 && (p[4]=='\0'||p[4]==' '||p[4]=='\n'||p[4]=='\r'))
            continue;
        break;
    }
    fclose(probe);
    return is_asm;
}

static int find_source_files(const char *dir, source_file_t *files, int max_files) {
    int count = 0;
    DIR *d = opendir(dir);
    if (!d) return 0;

    struct dirent *entry;
    while ((entry = readdir(d)) != NULL && count < max_files) {
        if (entry->d_name[0] == '.') continue;

        char path[512];
        snprintf(path, sizeof(path), "%s/%s", dir, entry->d_name);

        struct stat st;
        if (stat(path, &st) != 0) continue;

        if (S_ISDIR(st.st_mode)) {
            if (should_skip_dir(entry->d_name)) continue;
            count += find_source_files(path, files + count, max_files - count);
        } else if (S_ISREG(st.st_mode)) {
            /* Must have .TEXT.unix.txt extension */
            const char *ext = strcasestr(entry->d_name, ".TEXT.unix.txt");
            if (!ext) continue;

            /* Skip non-source files */
            if (should_skip_file(entry->d_name) && !is_listed_module(entry->d_name)) continue;

            /* Determine if assembly or Pascal by checking file content */
            bool is_asm = (strcasestr(entry->d_name, "ASM") != NULL) ||
                          (strcasestr(entry->d_name, "QSORT") != NULL);
            if (!is_asm) is_asm = file_starts_like_assembly(path);

            /* LIBFP: skip assembly include-fragments (assembled via NEWFPSUB).
             * Keep NEWFPSUB itself and all Pascal files in LIBFP. */
            if (is_asm && strcasestr(entry->d_name, "libfp-") != NULL &&
                !strcasestr(entry->d_name, "NEWFPSUB")) {
                continue;  /* Assembly include fragment — skip */
            }

            strncpy(files[count].path, path, sizeof(files[count].path) - 1);
            files[count].is_assembly = is_asm;
            count++;
        }
    }
    closedir(d);
    return count;
}

/* ========================================================================
 * Compilation
 * ======================================================================== */

static char *read_file(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = malloc(size + 1);
    if (!buf) { fclose(f); return NULL; }
    fread(buf, 1, size, f);
    buf[size] = '\0';
    fclose(f);
    return buf;
}

/* Shared globals accumulated from all previously compiled units */
#define MAX_SHARED_GLOBALS 65536
static cg_symbol_t shared_globals[MAX_SHARED_GLOBALS];
static int num_shared_globals = 0;

/* Shared procedure signatures accumulated from all previously compiled units */
#define MAX_SHARED_PROC_SIGS 8192
static cg_proc_sig_t shared_proc_sigs[MAX_SHARED_PROC_SIGS];
static int num_shared_proc_sigs = 0;

/* All compiled modules are treated as kernel — they all get linked into the
 * output and their symbols are available for cross-module resolution. */
static bool is_kernel_module(const char *path) {
    if (strcasestr(path, "/OS/") != NULL) return true;
    if (strcasestr(path, "LIBPL") != NULL) return true;
    if (strcasestr(path, "LIBHW") != NULL) return true;
    if (strcasestr(path, "LIBFP") != NULL) return true;
    if (strcasestr(path, "LIBOS") != NULL) return true;
    return false;
}

/* Shared types accumulated from all previously compiled units */
#define MAX_SHARED_TYPES 8192
static type_desc_t shared_types[MAX_SHARED_TYPES];
static int num_shared_types = 0;

/* Unit name and USES list of a Pascal source, for dependency ordering. */
#define MAX_UNIT_USES 48
typedef struct {
    char unit[64];
    char uses[MAX_UNIT_USES][64];
    int num_uses;
} unit_deps_t;

static void collect_uses(const ast_node_t *n, unit_deps_t *out, int depth) {
    if (!n || depth > 3) return;
    if (n->type == AST_USES_ITEM && out->num_uses < MAX_UNIT_USES) {
        const char *slash = strrchr(n->name, '/');
        snprintf(out->uses[out->num_uses++], 64, "%s", slash ? slash + 1 : n->name);
        return;
    }
    for (int i = 0; i < n->num_children; i++) collect_uses(n->children[i], out, depth + 1);
}

static bool read_unit_deps(const char *path, unit_deps_t *out) {
    memset(out, 0, sizeof(*out));
    char *source = read_file(path);
    if (!source) return false;
    parser_t parser;
    parser_init(&parser, source, path);
    const char *marker = strcasestr(path, "/LISA_OS/");
    if (marker && (size_t)(marker - path) < sizeof(parser.lex.source_root)) {
        memcpy(parser.lex.source_root, path, (size_t)(marker - path));
        parser.lex.source_root[marker - path] = '\0';
    }
    ast_node_t *ast = parser_parse(&parser);
    if (ast) {
        snprintf(out->unit, sizeof(out->unit), "%s", ast->name);
        collect_uses(ast, out, 0);
    }
    parser_free(&parser);
    free(source);
    return ast != NULL;
}

/* Apple ABI: compile-time symbols ($SETC) each compiled unit ended with.
 * Apple's compiler hands a unit the symbols of the units it USES (this is
 * how DRIVERDEFS' DEBUG and OS15 reach the whole kernel). */
#define MAX_UNIT_SYMTABS 128
static struct {
    char unit[64];
    lex_symbol_t symbols[LEX_MAX_SYMBOLS];
    int num_symbols;
} *unit_symtabs;
static int num_unit_symtabs = 0;

static void seed_symbols_from_used_units(lexer_t *lex, const unit_deps_t *deps) {
    for (int u = 0; u < deps->num_uses; u++)
        for (int t = 0; t < num_unit_symtabs; t++)
            if (strcasecmp(unit_symtabs[t].unit, deps->uses[u]) == 0)
                for (int k = 0; k < unit_symtabs[t].num_symbols; k++)
                    lexer_define_symbol(lex, unit_symtabs[t].symbols[k].name,
                                        unit_symtabs[t].symbols[k].value);
}

static bool record_unit_symbols(const char *unit, const lexer_t *lex) {
    if (!unit_symtabs) unit_symtabs = calloc(MAX_UNIT_SYMTABS, sizeof(*unit_symtabs));
    if (!unit_symtabs) return false;
    int t = 0;
    while (t < num_unit_symtabs && strcasecmp(unit_symtabs[t].unit, unit) != 0) t++;
    if (t == num_unit_symtabs) {
        if (num_unit_symtabs >= MAX_UNIT_SYMTABS) return false;
        num_unit_symtabs++;
        snprintf(unit_symtabs[t].unit, sizeof(unit_symtabs[t].unit), "%s", unit);
    }
    memcpy(unit_symtabs[t].symbols, lex->symbols, sizeof(lex->symbols));
    unit_symtabs[t].num_symbols = lex->num_symbols;
    return true;
}

/* Apple ABI: bytes of code per segment name across a target's modules. */
#define MAX_SEG_TOTALS 256
static struct { char seg[16]; uint32_t bytes; } seg_totals[MAX_SEG_TOTALS];
static int num_seg_totals = 0;

static void add_segment_bytes(const char *seg, uint32_t bytes) {
    if (bytes == 0) return;
    int i = 0;
    while (i < num_seg_totals && strcasecmp(seg_totals[i].seg, seg) != 0) i++;
    if (i == num_seg_totals) {
        if (num_seg_totals >= MAX_SEG_TOTALS) {
            fprintf(stderr, "ERROR: more than %d segment names\n", MAX_SEG_TOTALS);
            return;
        }
        snprintf(seg_totals[i].seg, sizeof(seg_totals[i].seg), "%s", seg);
        seg_totals[i].bytes = 0;
        num_seg_totals++;
    }
    seg_totals[i].bytes += bytes;
}

/* Reorder Pascal files so every unit follows the units it USES (Apple's
 * compiler requires this; an Apple-ABI compile takes all types and
 * signatures from already-compiled interfaces). Stable: files keep their
 * relative order unless a dependency forces a move. False on a cycle. */
static bool order_units_by_uses(source_file_t *files, int num_files) {
    unit_deps_t *deps = calloc((size_t)num_files, sizeof(unit_deps_t));
    source_file_t *out = calloc((size_t)num_files, sizeof(source_file_t));
    bool *done = calloc((size_t)num_files, sizeof(bool));
    if (!deps || !out || !done) { free(deps); free(out); free(done); return false; }
    bool ok = true;
    for (int i = 0; i < num_files; i++)
        if (!files[i].is_assembly && !read_unit_deps(files[i].path, &deps[i])) ok = false;
    int n_out = 0;
    while (ok && n_out < num_files) {
        int pick = -1;
        for (int i = 0; i < num_files && pick < 0; i++) {
            if (done[i]) continue;
            bool ready = true;
            for (int u = 0; u < deps[i].num_uses && ready; u++)
                for (int j = 0; j < num_files; j++)
                    if (j != i && !done[j] && !files[j].is_assembly &&
                        strcasecmp(deps[j].unit, deps[i].uses[u]) == 0) { ready = false; break; }
            if (ready) pick = i;
        }
        if (pick < 0) {
            fprintf(stderr, "ERROR: circular USES among:");
            for (int i = 0; i < num_files; i++)
                if (!done[i]) fprintf(stderr, " %s", deps[i].unit);
            fprintf(stderr, "\n");
            ok = false;
            break;
        }
        done[pick] = true;
        out[n_out++] = files[pick];
    }
    if (ok) memcpy(files, out, (size_t)num_files * sizeof(source_file_t));
    free(deps); free(out); free(done);
    return ok;
}

/* When `types_only_pass` is true, parse the file and export its TYPE/CONST
 * decls to the shared tables so subsequent files can resolve cross-unit
 * named types (e.g. `semaphore` from source-procprims.text.unix.txt
 * referenced by source-MMPRIM.TEXT's mmrb record). Doesn't emit code
 * or push to the linker. Fixes the compile-order issue where a file
 * using another unit's types compiles BEFORE that unit, producing
 * records whose field types have `size=-1` (NULL type ptr), leading
 * to wrong overall record size and miscompiled sentinel stores. */
static bool compile_pascal_file_impl(const char *path, linker_t *lk, bool types_only_pass);

/* Where Apple's library entry tables are, or NULL. */
static const char *g_apple_libraries_dir = NULL;
/* The target being built. */
static const compile_target_t *g_target = NULL;
/* Apple ABI: bytes of unit-level variables allocated below A5 so far. */
static int g_apple_global_top = 0;
/* Apple ABI: unit ids, stable across the two compile passes. */
#define MAX_APPLE_UNITS 128
static char g_apple_unit_paths[MAX_APPLE_UNITS][256];
static int g_num_apple_units = 0;

static int apple_unit_id(const char *path) {
    for (int i = 0; i < g_num_apple_units; i++)
        if (strcmp(g_apple_unit_paths[i], path) == 0) return i + 1;
    if (g_num_apple_units >= MAX_APPLE_UNITS) {
        fprintf(stderr, "ERROR: more than %d units in one Apple-ABI target\n", MAX_APPLE_UNITS);
        return 0;
    }
    snprintf(g_apple_unit_paths[g_num_apple_units], sizeof(g_apple_unit_paths[0]), "%s", path);
    return ++g_num_apple_units;
}

/* Intrinsic libraries a program can be linked against: the ones linked
 * so far in this build, and Apple's own (tables written by `lisaobj.py
 * entries` from the reference disk, in the folder given to toolchain_build)
 * for libraries we do not build yet. */
#define MAX_KNOWN_LIBRARIES 16
#define MAX_LIBRARY_UNITS 64
#define MAX_LIBRARY_SEGS 64
typedef struct {
    char name[32];
    bool apples;            /* Apple's binary, not built from source */
    link_import_t *entries;
    int num_entries;
    struct { char name[9]; int number; int type; } units[MAX_LIBRARY_UNITS];
    int num_units;
    struct { char name[9]; int number; } segs[MAX_LIBRARY_SEGS];
    int num_segs;
} known_library_t;
static known_library_t g_libraries[MAX_KNOWN_LIBRARIES];
static int g_num_libraries = 0;

static void forget_libraries(void) {
    for (int i = 0; i < g_num_libraries; i++) free(g_libraries[i].entries);
    memset(g_libraries, 0, sizeof(g_libraries));
    g_num_libraries = 0;
}

static const known_library_t *find_library(const char *name) {
    for (int i = 0; i < g_num_libraries; i++)
        if (strcmp(g_libraries[i].name, name) == 0) return &g_libraries[i];
    return NULL;
}

static bool remember_built_library(const compile_target_t *target, const linker_t *lk) {
    if (g_num_libraries >= MAX_KNOWN_LIBRARIES) return false;
    known_library_t *lib = &g_libraries[g_num_libraries];
    memset(lib, 0, sizeof(*lib));
    snprintf(lib->name, sizeof(lib->name), "%s", target->name);
    lib->entries = calloc((size_t)lk->num_lib_entries + 1, sizeof(*lib->entries));
    if (!lib->entries) return false;
    for (int i = 0; i < lk->num_lib_entries; i++) {
        memcpy(lib->entries[i].name, lk->lib_entries[i].user_name, sizeof(lib->entries[i].name));
        lib->entries[i].address = linker_shared_seg_address(lk->out_seg_number[lk->lib_entries[i].seg],
                                                            lk->lib_entries[i].slot);
    }
    lib->num_entries = lk->num_lib_entries;
    for (const target_unit_t *u = target->lib_units; u->name; u++) {
        if (lib->num_units >= MAX_LIBRARY_UNITS) { free(lib->entries); return false; }
        snprintf(lib->units[lib->num_units].name, 9, "%s", u->name);
        lib->units[lib->num_units].number = u->number;
        lib->units[lib->num_units].type = u->type;
        lib->num_units++;
    }
    for (const target_seg_t *g = target->lib_segments; g->name; g++) {
        if (lib->num_segs >= MAX_LIBRARY_SEGS) { free(lib->entries); return false; }
        snprintf(lib->segs[lib->num_segs].name, 9, "%s", g->name);
        lib->segs[lib->num_segs].number = g->number;
        lib->num_segs++;
    }
    g_num_libraries++;
    return true;
}

/* Read `<dir>/<name>.entries` (lines `U unit number type size`, `S segment
 * number`, `E name hexaddress`). Returns 1 if loaded, 0 if there is no such
 * file, -1 if the file is malformed. */
static int load_apple_library(const char *name) {
    const char *dir = g_apple_libraries_dir;
    if (!dir || !dir[0]) return 0;
    char path[512];
    snprintf(path, sizeof(path), "%s/%s.entries", dir, name);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    if (g_num_libraries >= MAX_KNOWN_LIBRARIES) { fclose(f); return -1; }
    known_library_t *lib = &g_libraries[g_num_libraries];
    memset(lib, 0, sizeof(*lib));
    snprintf(lib->name, sizeof(lib->name), "%s", name);
    lib->apples = true;
    int cap = 0, line_no = 0;
    bool ok = true;
    char line[128];
    while (ok && fgets(line, sizeof(line), f)) {
        line_no++;
        char item[16];
        unsigned a = 0, b = 0, c = 0;
        if (sscanf(line, "U %8s %u %u %u", item, &a, &b, &c) == 4 && lib->num_units < MAX_LIBRARY_UNITS) {
            snprintf(lib->units[lib->num_units].name, 9, "%s", item);
            lib->units[lib->num_units].number = (int)a;
            lib->units[lib->num_units].type = (int)b;
            lib->num_units++;
        } else if (sscanf(line, "S %8s %u", item, &a) == 2 && line[0] == 'S' && lib->num_segs < MAX_LIBRARY_SEGS) {
            snprintf(lib->segs[lib->num_segs].name, 9, "%s", item);
            lib->segs[lib->num_segs].number = (int)a;
            lib->num_segs++;
        } else if (sscanf(line, "E %8s %x", item, &a) == 2 && line[0] == 'E') {
            if (lib->num_entries >= cap) {
                cap = cap ? cap * 2 : 256;
                link_import_t *grown = realloc(lib->entries, (size_t)cap * sizeof(*grown));
                if (!grown) { ok = false; break; }
                lib->entries = grown;
            }
            memset(&lib->entries[lib->num_entries], 0, sizeof(lib->entries[0]));
            snprintf(lib->entries[lib->num_entries].name, 9, "%s", item);
            lib->entries[lib->num_entries].address = a;
            lib->num_entries++;
        } else if (line[0] == 'R' && line[1] == ' ') {
            /* where an entry's routine is: used only to locate Apple's segments */
        } else {
            fprintf(stderr, "ERROR: %s:%d: not a U, S, E or R line\n", path, line_no);
            ok = false;
        }
    }
    fclose(f);
    if (!ok || lib->num_entries == 0) { free(lib->entries); memset(lib, 0, sizeof(*lib)); return -1; }
    fprintf(stderr, "LIBRARY %s: Apple's binary (%s): %d entries, %d units, %d segments\n",
            name, path, lib->num_entries, lib->num_units, lib->num_segs);
    g_num_libraries++;
    return 1;
}

/* The libraries `target` links against, their entries joined in *out
 * (malloc'd). False, with the missing name in *missing, if one is neither
 * built nor available as Apple's. */
static bool gather_imports(const compile_target_t *target, link_import_t **out, int *count,
                           const char **missing) {
    *out = NULL;
    *count = 0;
    for (const char *const *name = target->link_libraries; name && *name; name++) {
        const known_library_t *lib = find_library(*name);
        if (!lib && load_apple_library(*name) == 1) lib = find_library(*name);
        if (!lib) { *missing = *name; free(*out); *out = NULL; return false; }
        link_import_t *grown = realloc(*out, (size_t)(*count + lib->num_entries + 1) * sizeof(**out));
        if (!grown) { *missing = "(out of memory)"; free(*out); *out = NULL; return false; }
        *out = grown;
        memcpy(*out + *count, lib->entries, (size_t)lib->num_entries * sizeof(**out));
        *count += lib->num_entries;
    }
    return true;
}

/* Addresses, in Apple's file, of the routines of the library segments
 * `target` leaves as Apple's: entries from `<dir>/<target>.entries`, the
 * other routines from Apple's link map of the library.
 *
 * The map need not be of exactly the build on the disk (LOS 3.0's
 * Sys1Lib has every entry where the map says, but its GRAFSEG is 16 bytes
 * shorter from some point on and its `alert` drifts by a few bytes). So
 * every jump-table address the map gives is compared with the entry table,
 * and a routine that is not an entry is located only between entries that
 * agree: its map address plus the difference (file minus map) of the
 * nearest entry routine before it and after it, which must be the same.
 * Returns a malloc'd array, NULL after printing why. */
typedef struct { char seg[9]; char name[9]; uint32_t at; int entry; long delta; bool anchor; } map_module_t;

static int map_module_order(const void *a, const void *b) {
    const map_module_t *x = a, *y = b;
    int c = strcmp(x->seg, y->seg);
    if (c) return c;
    return x->at < y->at ? -1 : x->at > y->at;
}

static link_extern_t *load_apple_segment_addresses(const compile_target_t *target, const char *source_dir,
                                                   int *count) {
    *count = 0;
    char path[600];
    if (!g_apple_libraries_dir || !g_apple_libraries_dir[0]) {
        fprintf(stderr, "ERROR: target %s keeps some of Apple's segments and needs Apple's %s.entries; "
                "`make disk` provides it\n", target->name, target->name);
        return NULL;
    }
    snprintf(path, sizeof(path), "%s/%s.entries", g_apple_libraries_dir, target->name);
    FILE *f = fopen(path, "r");
    if (!f) {
        fprintf(stderr, "ERROR: target %s keeps some of Apple's segments and needs %s; `make disk` provides it\n",
                target->name, path);
        return NULL;
    }
    int cap = 4096, n = 0;
    link_extern_t *out = calloc((size_t)cap, sizeof(*out));
    uint32_t *routine = calloc((size_t)cap, sizeof(*routine));   /* behind entry i's slot, 0 = unknown */
    struct { char name[9]; unsigned number; } segs[LINK_MAX_SEGMENTS];
    int nsegs = 0;
    char line[256];
    bool ok = out != NULL && routine != NULL;
    while (ok && fgets(line, sizeof(line), f)) {
        char item[16];
        unsigned a = 0;
        if (line[0] == 'S' && sscanf(line, "S %8s %u", item, &a) == 2 && nsegs < LINK_MAX_SEGMENTS) {
            snprintf(segs[nsegs].name, 9, "%s", item);
            segs[nsegs++].number = a;
        } else if (line[0] == 'E' && sscanf(line, "E %8s %x", item, &a) == 2 && n < cap) {
            snprintf(out[n].name, 9, "%s", item);
            out[n].address = a;
            out[n].entry = true;
            n++;
        } else if (line[0] == 'R' && sscanf(line, "R %8s %x", item, &a) == 2) {
            for (int i = 0; i < n; i++)
                if (strcmp(out[i].name, item) == 0) routine[i] = a;
        }
    }
    fclose(f);
    int num_entries = n;
    for (int i = 0; ok && i < num_entries; i++) {
        for (int k = 0; k < nsegs; k++)
            if (segs[k].number == out[i].address >> 17) snprintf(out[i].seg, 9, "%s", segs[k].name);
        if (!out[i].seg[0]) { fprintf(stderr, "ERROR: %s: entry %s is in no segment\n", path, out[i].name); ok = false; }
    }
    snprintf(path, sizeof(path), "%s/%s", source_dir, target->apple_linkmap ? target->apple_linkmap : "");
    f = ok && target->apple_linkmap ? fopen(path, "r") : NULL;
    if (ok && !f) { fprintf(stderr, "ERROR: target %s: cannot read Apple's link map %s\n", target->name, path); ok = false; }
    int checked = 0, mcap = 4096, nm = 0;
    map_module_t *mods = calloc((size_t)mcap, sizeof(*mods));
    if (!mods) ok = false;
    while (ok && fgets(line, sizeof(line), f)) {
        char seg[16], name[16], user[16];
        unsigned a = 0, jt = 0;
        if (sscanf(line, "%8[^ :] : %8s at %8x", seg, name, &a) == 3 && strstr(line, " at ")) {
            if (nm >= mcap) {
                mcap *= 2;
                map_module_t *grown = realloc(mods, (size_t)mcap * sizeof(*mods));
                if (!grown) { ok = false; break; }
                mods = grown;
            }
            memset(&mods[nm], 0, sizeof(mods[nm]));
            snprintf(mods[nm].seg, 9, "%s", seg);
            snprintf(mods[nm].name, 9, "%s", name);
            mods[nm].at = a;
            mods[nm].entry = -1;
            nm++;
        } else if (sscanf(line, "%8s - %8s @ %8[^ :] : %x JT: %x", name, user, seg, &a, &jt) == 5) {
            bool same = false;
            for (int i = 0; i < num_entries; i++)
                if (strcmp(out[i].name, user) == 0 && out[i].address == jt) same = true;
            if (!same) {
                fprintf(stderr, "ERROR: %s: entry %s at $%X is not in Apple's file at that address: "
                        "the link map is of another library\n", path, user, jt);
                ok = false;
            }
            checked++;
        }
    }
    if (f) fclose(f);
    if (ok && checked != num_entries) {
        fprintf(stderr, "ERROR: %s lists %d entries, Apple's file has %d\n", path, checked, num_entries);
        ok = false;
    }
    int located = 0, unlocated = 0;
    if (ok) {
        qsort(mods, (size_t)nm, sizeof(*mods), map_module_order);
        /* Anchors: entry routines whose name the map has once in the segment. */
        for (int i = 0; i < nm; i++) {
            int same_name = 0;
            for (int k = 0; k < nm; k++)
                if (strcmp(mods[k].seg, mods[i].seg) == 0 && strcmp(mods[k].name, mods[i].name) == 0) same_name++;
            unsigned number = 0;
            for (int k = 0; k < nsegs; k++) if (strcmp(segs[k].name, mods[i].seg) == 0) number = segs[k].number;
            if (!number) continue;
            for (int e = 0; e < num_entries && same_name == 1; e++)
                if (strcmp(out[e].name, mods[i].name) == 0 && strcmp(out[e].seg, mods[i].seg) == 0 && routine[e]) {
                    mods[i].entry = e;
                    mods[i].anchor = true;
                    mods[i].delta = (long)routine[e] - (long)(number * 0x20000u + mods[i].at);
                }
        }
        for (int i = 0; ok && i < nm; i++) {
            if (mods[i].anchor) continue;
            unsigned number = 0;
            for (int k = 0; k < nsegs; k++) if (strcmp(segs[k].name, mods[i].seg) == 0) number = segs[k].number;
            if (!number) continue;
            int before = -1, after = -1;
            for (int k = i - 1; k >= 0 && strcmp(mods[k].seg, mods[i].seg) == 0 && before < 0; k--)
                if (mods[k].anchor) before = k;
            for (int k = i + 1; k < nm && strcmp(mods[k].seg, mods[i].seg) == 0 && after < 0; k++)
                if (mods[k].anchor) after = k;
            if ((before < 0 && after < 0) ||
                (before >= 0 && after >= 0 && mods[before].delta != mods[after].delta)) {
                unlocated++;
                continue;
            }
            if (n >= cap) {
                cap *= 2;
                link_extern_t *grown = realloc(out, (size_t)cap * sizeof(*out));
                if (!grown) { ok = false; break; }
                out = grown;
            }
            memset(&out[n], 0, sizeof(out[n]));
            snprintf(out[n].seg, 9, "%s", mods[i].seg);
            snprintf(out[n].name, 9, "%s", mods[i].name);
            out[n].address = (uint32_t)((long)(number * 0x20000u + mods[i].at) +
                                        mods[before >= 0 ? before : after].delta);
            n++;
            located++;
        }
    }
    free(mods);
    free(routine);
    if (!ok) { free(out); return NULL; }
    fprintf(stderr, "LIBRARY %s: %d entries of Apple's file; of the other routines in its link map %d are "
            "located, %d are not (between entries that the map and the file place differently)\n",
            target->name, num_entries, located, unlocated);
    *count = n;
    return out;
}

static bool string_in_list_nocase(const char *const *list, const char *s) {
    for (; list && *list; list++)
        if (strcasecmp(*list, s) == 0) return true;
    return false;
}

/* Developer aid (LISAEMU_DUMP_MODULES=<dir>): each Apple-ABI module's
 * unlinked code as <dir>/<target>.<source file name>.bin, for comparing
 * with Apple's binaries. */
static void dump_module_code(const char *path, const uint8_t *code, uint32_t size) {
    const char *dir = getenv("LISAEMU_DUMP_MODULES");
    if (!dir || !dir[0]) return;
    const char *slash = strrchr(path, '/');
    char out[768];
    snprintf(out, sizeof(out), "%s/%s.%s.bin", dir, g_target->name, slash ? slash + 1 : path);
    FILE *f = fopen(out, "wb");
    if (!f || fwrite(code, 1, size, f) != size) fprintf(stderr, "ERROR: cannot write %s\n", out);
    if (f) fclose(f);
}

/* True when the target's link places code by segment name. */
static bool target_is_segmented(const compile_target_t *t) {
    return t && (t->segment_order || t->lib_segments);
}

/* Intrinsic library targets: the units compiled so far, for the file writer. */
#define MAX_LIB_UNITS 64
static struct {
    char name[64];          /* as written in the source */
    char path[512];
    uint32_t data_size;     /* bytes of unit-level variables */
} g_lib_units[MAX_LIB_UNITS];
static int g_num_lib_units = 0;

static int intrinsic_unit_number(const char *name) {
    const target_unit_t *u = intrinsic_unit_by_name(name);
    return u ? u->number : 0;
}

/* Give every routine declared in the unit's INTERFACE a jump-table entry,
 * and the unit's own body if the compiler made one. */
static void export_interface_routines(linker_t *lk, const ast_node_t *unit) {
    for (int i = 0; i < unit->num_children; i++) {
        const ast_node_t *sec = unit->children[i];
        if (!sec || sec->type != AST_INTERFACE) continue;
        for (int k = 0; k < sec->num_children; k++) {
            const ast_node_t *d = sec->children[k];
            if (!d || (d->type != AST_PROC_DECL && d->type != AST_FUNC_DECL)) continue;
            /* A declaration with no body in this library is an interface to something else. */
            (void)linker_export_symbol(lk, d->name, false);
        }
    }
    (void)linker_export_symbol(lk, unit->name, true);
}

/* Segment names are 8 significant characters in an object file. */
static void set_piece_segment(link_piece_t *p, const char *seg) {
    snprintf(p->seg, sizeof(p->seg), "%.8s", seg);
}

/* True if `module` appears as a whole word in the file name of `path`. */
static bool path_names_module(const char *path, const char *module) {
    const char *slash = strrchr(path, '/');
    const char *base = slash ? slash + 1 : path;
    size_t mlen = strlen(module);
    for (const char *p = base; *p; p++) {
        if (strncasecmp(p, module, mlen) != 0) continue;
        if (p != base && isalnum((unsigned char)p[-1])) continue;
        if (isalnum((unsigned char)p[mlen])) continue;
        return true;
    }
    return false;
}

/* True if `path` is one of the target's interface-only sources. */
static bool is_interface_only(const char *path) {
    size_t plen = strlen(path);
    for (const char *const *f = g_target->interface_only; f && *f; f++) {
        size_t flen = strlen(*f);
        if (plen >= flen && strcmp(path + plen - flen, *f) == 0) return true;
    }
    return false;
}

static bool compile_pascal_file(const char *path, linker_t *lk) {
    return compile_pascal_file_impl(path, lk, false);
}

static bool compile_pascal_file_impl(const char *path, linker_t *lk, bool types_only_pass) {
    char *source = read_file(path);
    if (!source) return false;
    bool interface_only = is_interface_only(path);
    if (interface_only) tc_truncate_to_interface(source);

    bool is_startup = (strcasestr(path, "SOURCE-STARTUP") != NULL);

    parser_t parser;
    parser_init(&parser, source, path);

    /* Set source_root for {$I} include resolution.
     * Derive from path: .../Lisa_Source/LISA_OS/LIBS/FOO/file → .../Lisa_Source */
    {
        const char *marker = strcasestr(path, "/LISA_OS/");
        if (marker) {
            size_t rlen = (size_t)(marker - path);
            if (rlen < sizeof(parser.lex.source_root))  {
                memcpy(parser.lex.source_root, path, rlen);
                parser.lex.source_root[rlen] = '\0';
            }
        }
    }

    bool apple_ok = true;
    unit_deps_t *deps = calloc(1, sizeof(unit_deps_t));
    if (!deps || !read_unit_deps(path, deps)) apple_ok = false;
    else seed_symbols_from_used_units(&parser.lex, deps);
    free(deps);
    parser.lex.strict_symbols = true;

    ast_node_t *ast = parser_parse(&parser);

    if (parser.lex.undefined_symbol[0]) {
        fprintf(stderr, "%s: error: undefined compile-time symbol '%s'\n",
                path, parser.lex.undefined_symbol);
        apple_ok = false;
    }
    if (parser.lex.include_failures > 0 || parser.num_errors > 0) {
        fprintf(stderr, "%s: error: %d parse errors, %d missing include files\n",
                path, parser.num_errors, parser.lex.include_failures);
        apple_ok = false;
    }
    if (ast && ast->name[0] && !record_unit_symbols(ast->name, &parser.lex)) apple_ok = false;

    (void)is_startup;
    if (parser.num_errors > 0) {
        /* Log errors but continue — partial code is better than no code.
         * Previously we discarded the entire file, losing all its symbols. */
        const char *basename = strrchr(path, '/');
        basename = basename ? basename + 1 : path;
        fprintf(stderr, "  PARSE: %d errors in %s (line %d) — continuing with partial AST\n",
                parser.num_errors, basename, parser.lex.line);
    }

    codegen_t *cg = calloc(1, sizeof(codegen_t));
    if (!cg) {
        parser_free(&parser);
        free(source);
        return false;
    }
    codegen_init(cg);
    cg->apple_global_top = &g_apple_global_top;
    cg->apple_unit_id = apple_unit_id(path);
    cg->apple_main_program = true;
    if (cg->apple_unit_id == 0) apple_ok = false;
    if ((g_target->lib_segments || g_target->link_libraries)) {
        /* Code that runs in a user process: intrinsic unit data and a stack the OS grows. */
        cg->apple_iu_number_of = intrinsic_unit_number;
        cg->apple_stack_probe = true;
    }
    strncpy(cg->current_file, path, sizeof(cg->current_file) - 1);
    cg->imported_globals = shared_globals;
    cg->imported_globals_count = num_shared_globals;
    cg->imported_types = shared_types;
    cg->imported_types_count = num_shared_types;
    cg->imported_proc_sigs = shared_proc_sigs;
    cg->imported_proc_sigs_count = num_shared_proc_sigs;
    if (is_startup) {
        fprintf(stderr, "STARTUP: imported %d proc sigs, %d globals, %d types\n",
                num_shared_proc_sigs, num_shared_globals, num_shared_types);
        /* Check for critical constants */
        {
            const char *check_names[] = {"sysglobmmu", "syslocmmu", "maxpgmmu",
                                          "hmempgsize", "maxmmusize", "mempgsize", NULL};
            for (int ci = 0; check_names[ci]; ci++) {
                int found = 0;
                for (int i = 0; i < num_shared_globals; i++) {
                    if (strcasecmp(shared_globals[i].name, check_names[ci]) == 0) {
                        fprintf(stderr, "  CONST %s=%d\n", check_names[ci], shared_globals[i].offset);
                        found = 1;
                        break;
                    }
                }
                if (!found) fprintf(stderr, "  MISSING CONST: %s\n", check_names[ci]);
            }
        }
    }

    codegen_generate(cg, ast);

    if (is_startup && !types_only_pass) {
        fprintf(stderr, "STARTUP CODEGEN: %u bytes code, %d globals, %d relocs\n",
                cg->code_size, cg->num_globals, cg->num_relocs);
    }

    /* Export this file's globals (including CONSTs) to the shared table.
     * P79: CONSTs must also be exported during the types-only pre-pass so
     * that record types with string[CONST_NAME] fields (e.g. DCB.name using
     * string[max_ename]) resolve correctly. Without this, max_ename isn't
     * found during pre-pass record resolution, string[max_ename] falls back
     * to string[255], and DCB is 344 bytes instead of ~120.
     * On the real pass, only export non-duplicates (check by name). */
    for (int i = 0; i < cg->num_globals && num_shared_globals < MAX_SHARED_GLOBALS; i++) {
        if (!cg->globals[i].is_external && !cg->globals[i].is_forward) {
            /* On real pass, skip if already exported from pre-pass */
            if (!types_only_pass) {
                bool dup = false;
                for (int j = 0; j < num_shared_globals; j++) {
                    if (strcasecmp(shared_globals[j].name, cg->globals[i].name) == 0) {
                        dup = true;
                        break;
                    }
                }
                if (dup) continue;
            }
            shared_globals[num_shared_globals++] = cg->globals[i];
        }
    }

    /* Export this file's types to the shared table for cross-unit type casts.
     * On the types-only pre-pass, this is where the whole scheme pays off.
     * On the real (second) pass, types for this file are already in
     * shared_types from the pre-pass — re-exporting would duplicate them
     * and find_type's first-match could pick up the new copy that still
     * has stale NULL pointers from AST nodes destined for reparse. So
     * only export on the pre-pass; the second pass uses the pre-pass's
     * fully-resolved types by reference. */
    int types_base = num_shared_types;  /* index where this file's types start */
    if (!types_only_pass) goto skip_type_export;
    {
        /* Phase 1: copy all types */
        for (int i = 0; i < cg->num_types && num_shared_types < MAX_SHARED_TYPES; i++) {
            shared_types[num_shared_types++] = cg->types[i];
        }
        /* Helper: check if a pointer is within the cg->types array */
        #define IN_CG_TYPES(ptr) ((ptr) >= &cg->types[0] && (ptr) < &cg->types[cg->num_types])
        #define REMAP_TYPE_PTR(ptr) do { \
            if ((ptr) && IN_CG_TYPES(ptr)) { \
                ptrdiff_t _idx = (ptr) - cg->types; \
                (ptr) = &shared_types[types_base + _idx]; \
            } \
            /* If ptr is already in shared_types or elsewhere, leave it alone */ \
        } while(0)

        /* Phase 2: remap internal type pointers within the newly exported types */
        for (int i = types_base; i < num_shared_types; i++) {
            type_desc_t *t = &shared_types[i];
            REMAP_TYPE_PTR(t->element_type);
            REMAP_TYPE_PTR(t->base_type);
            REMAP_TYPE_PTR(t->set_base);
            for (int fi = 0; fi < t->num_fields; fi++) {
                REMAP_TYPE_PTR(t->fields[fi].type);
            }
        }
        /* Phase 3: remap type pointers in globals exported from this file.
         * We need to fix globals that were just added (they point into cg->types). */
        for (int i = 0; i < num_shared_globals; i++) {
            REMAP_TYPE_PTR(shared_globals[i].type);
        }
        #undef IN_CG_TYPES
        #undef REMAP_TYPE_PTR
    }
skip_type_export:;

    /* Export this file's procedure signatures to the shared table.
     * Skip on types-only pass — re-exporting on second pass would
     * duplicate entries.
     *
     * P30-followup: remap sig->param_type pointers from cg->types into
     * shared_types BY NAME. Previously we used `types_base + idx`, but
     * on the real (second) pass types aren't re-copied (skip_type_export
     * above), so types_base points past valid shared_types entries and
     * the remap lands in uninitialized slots — causing proc sigs to
     * report size=0 kind=0 for int2/int4/etc., which defaults param
     * sizes to 4 bytes in RECONST. Name-based lookup is stable across
     * passes. */
    /* P79c: Export proc sigs on BOTH passes. During the types-only pre-pass,
     * this ensures that cross-unit calls in later-compiled units can find
     * the non-external body sig (via find_proc_sig's preference logic).
     * Without this, DS2.TEXT→BLD_SEG only sees the EXTERNAL sig from
     * MMPRIM (DS2 compiles before MM0), making is_callee_clean=true and
     * pushing args in the wrong direction. On the real pass, skip sigs
     * that were already exported from the pre-pass by name check. */
    if (cg->proc_sigs) {
        for (int i = 0; i < cg->num_proc_sigs && num_shared_proc_sigs < MAX_SHARED_PROC_SIGS; i++) {
            /* Apple ABI: nested procedures are private to their module. */
            if (cg->proc_sigs[i].owner_scope) continue;
            cg_proc_sig_t *sig = &shared_proc_sigs[num_shared_proc_sigs++];
            *sig = cg->proc_sigs[i];
            for (int j = 0; j < sig->num_params; j++) {
                type_desc_t *pt = sig->param_type[j];
                if (pt && pt >= &cg->types[0] && pt < &cg->types[cg->num_types] && pt->name[0]) {
                    /* Look up the same type by name in shared_types */
                    type_desc_t *found = NULL;
                    for (int k = 0; k < num_shared_types; k++) {
                        if (strcasecmp(shared_types[k].name, pt->name) == 0) {
                            found = &shared_types[k];
                            break;
                        }
                    }
                    if (found) sig->param_type[j] = found;
                    /* If not found by name (anonymous type), clear so RECONST's
                     * name-lookup fallback doesn't hit a dangling pointer. */
                    else sig->param_type[j] = NULL;
                } else if (pt && pt >= &cg->types[0] && pt < &cg->types[cg->num_types]) {
                    /* Anonymous type (no name) — can't remap safely, clear. */
                    sig->param_type[j] = NULL;
                }
                /* If already in shared_types (imported), leave as-is */
            }
        }
    }

    if (!types_only_pass) {
        /* Whatever no procedure extent covers (the main program body) is
         * the blank segment. */
        uint32_t covered = 0;
        for (int i = 0; i < cg->num_seg_extents; i++) {
            add_segment_bytes(cg->seg_extents[i].seg, cg->seg_extents[i].end - cg->seg_extents[i].start);
            covered += cg->seg_extents[i].end - cg->seg_extents[i].start;
        }
        add_segment_bytes("", cg->code_size - covered);
    }

    bool ok = true;
    if (cg->code_size > 0 && !types_only_pass) {
        ok = linker_load_codegen(lk, path,
                                  cg->code, cg->code_size,
                                  cg->globals, cg->num_globals,
                                  cg->relocs, cg->num_relocs);
        dump_module_code(path, cg->code, cg->code_size);
        if (ok && lk->num_modules > 0 && !is_kernel_module(path))
            lk->modules[lk->num_modules - 1]->is_kernel = false;
        if (ok && lk->num_modules > 0 && ast && ast->type == AST_PROGRAM)
            lk->modules[lk->num_modules - 1]->is_program = true;
        if (ok && target_is_segmented(g_target)) {
            /* One piece per top-level routine, in its {$S} segment. */
            link_piece_t *pieces = calloc((size_t)cg->num_seg_extents + 1, sizeof(link_piece_t));
            if (!pieces) ok = false;
            for (int i = 0; ok && i < cg->num_seg_extents; i++) {
                pieces[i].start = cg->seg_extents[i].start;
                pieces[i].end = cg->seg_extents[i].end;
                set_piece_segment(&pieces[i], cg->seg_extents[i].seg);
            }
            if (ok) ok = linker_set_module_pieces(lk, lk->num_modules - 1, pieces, cg->num_seg_extents);
            free(pieces);
        }
        if (ok && ast && ast->type == AST_PROGRAM)
            lk->modules[lk->num_modules - 1]->program_entry_off = cg->program_entry;
        if (ok && g_target->lib_segments && ast && ast->type == AST_UNIT)
            export_interface_routines(lk, ast);
    }
    if (g_target->lib_segments && !types_only_pass && ast && ast->type == AST_UNIT) {
        if (g_num_lib_units >= MAX_LIB_UNITS) {
            fprintf(stderr, "ERROR: more than %d units in a library\n", MAX_LIB_UNITS);
            apple_ok = false;
        } else {
            snprintf(g_lib_units[g_num_lib_units].name, sizeof(g_lib_units[0].name), "%s", ast->name);
            snprintf(g_lib_units[g_num_lib_units].path, sizeof(g_lib_units[0].path), "%s", path);
            g_lib_units[g_num_lib_units].data_size = (uint32_t)cg->apple_iu_data_size;
            g_num_lib_units++;
            fprintf(stderr, "UNIT DATA %s %d\n", ast->name, cg->apple_iu_data_size);
        }
    }
    if ((cg->num_errors > 0 || !apple_ok)) ok = false;

    codegen_free(cg);
    free(cg);
    parser_free(&parser);
    free(source);
    return ok;
}

static void note_pascaldefs_equates(const asm68k_t *as);

/* A .PROC with no code of its own (OSINTPASLIB's %_TERM in the OS
 * configuration). Apple's linker makes it an empty module: its entry
 * points get an address but bring in nothing, in particular not the
 * procedure that follows in the source. Only single-segment Apple-ABI
 * links model this. */
static bool asm_symbol_in_empty_proc(const asm68k_t *as, const asm_symbol_t *s) {
    if (target_is_segmented(g_target) || s->external || !s->defined) return false;
    int i = s->proc_index;
    if (i < 0 || i >= as->num_proc_starts) return false;
    uint32_t end = i + 1 < as->num_proc_starts ? as->proc_starts[i + 1] : as->output_size;
    return end == as->proc_starts[i];
}

/* One empty linker module per empty .PROC, carrying its entry points. */
static bool load_empty_procs(linker_t *lk, const char *path, const asm68k_t *as) {
    for (int i = 0; i < as->num_proc_starts; i++) {
        cg_symbol_t syms[16];
        int n = 0;
        for (int k = 0; k < as->num_symbols; k++) {
            const asm_symbol_t *s = &as->symbols[k];
            if (s->proc_index != i || !asm_symbol_in_empty_proc(as, s)) continue;
            if (!s->exported && s->type != SYM_PROC && s->type != SYM_FUNC) continue;
            if (n >= 16) { fprintf(stderr, "ERROR: %s: too many entry points in an empty .PROC\n", path); return false; }
            memset(&syms[n], 0, sizeof(syms[n]));
            strncpy(syms[n].name, s->name, sizeof(syms[n].name) - 1);
            syms[n].is_global = true;
            n++;
        }
        if (n == 0) continue;
        char name[256];
        snprintf(name, sizeof(name), "%s#%s", path, syms[0].name);
        if (!linker_load_codegen(lk, name, NULL, 0, syms, n, NULL, 0)) return false;
        lk->modules[lk->num_modules - 1]->is_kernel = false;
    }
    return true;
}

/* Apple's linker takes each .PROC/.FUNC as a module of its own and leaves
 * out the unreferenced ones (a driver gets only the OSINTPASLIB routines it
 * calls). Procedures the assembler joined with a reference it resolved
 * itself must stay together, so those ranges become one piece. */
static bool set_asm_proc_pieces(linker_t *lk, int mod_idx, const asm68k_t *as) {
    int n = as->num_proc_starts;
    if (n == 0) return true;
    link_piece_t *pieces = calloc((size_t)n, sizeof(link_piece_t));
    int *group = calloc((size_t)n, sizeof(int));
    if (!pieces || !group) { free(pieces); free(group); return false; }
    for (int i = 0; i < n; i++) group[i] = i;
    for (int r = 0; r < as->num_local_refs; r++) {
        int a = -1, b = -1;
        for (int i = 0; i < n; i++) {
            if (as->proc_starts[i] <= as->local_refs[r].site) a = i;
            if (as->proc_starts[i] <= as->local_refs[r].target) b = i;
        }
        if (a < 0 || b < 0 || a == b) continue;
        int lo = a < b ? a : b, hi = a < b ? b : a;
        for (int i = lo + 1; i <= hi; i++) group[i] = group[lo];
    }
    int np = 0;
    for (int i = 0; i < n; i++) {
        uint32_t end = i + 1 < n ? as->proc_starts[i + 1] : as->output_size;
        /* group[] only ever points at an earlier procedure, so chase it. */
        int g = i;
        while (group[g] != g) g = group[g];
        if (g != i) { pieces[np - 1].end = end; continue; }
        if (end == as->proc_starts[i]) continue;
        pieces[np].start = as->proc_starts[i];
        pieces[np].end = end;
        np++;
    }
    bool ok = linker_set_module_pieces(lk, mod_idx, pieces, np);
    free(pieces);
    free(group);
    return ok;
}

static bool assemble_file(const char *path, linker_t *lk, const char *source_root) {
    asm68k_t *as = calloc(1, sizeof(asm68k_t));
    if (!as) return false;
    asm68k_init(as);

    /* Set base dir for includes */
    char *slash = strrchr(path, '/');
    if (slash) {
        char dir[256];
        size_t len = slash - path;
        if (len > 255) len = 255;
        strncpy(dir, path, len);
        dir[len] = '\0';
        asm68k_set_base_dir(as, dir);
    }

    /* Add cross-library include paths */
    if (source_root) {
        char inc[512];
        snprintf(inc, sizeof(inc), "%s/LISA_OS/LIBS", source_root);
        asm68k_add_include_path(as, inc);
        snprintf(inc, sizeof(inc), "%s/LISA_OS/OS", source_root);
        asm68k_add_include_path(as, inc);
    }

    bool ok = asm68k_assemble_file(as, path);
    if (ok && g_target->segment_order) note_pascaldefs_equates(as);
    if (ok) {
        /* Code before the first .SEG is the blank segment. */
        uint32_t at = 0;
        const char *seg = "";
        for (int i = 0; i < as->num_seg_marks; i++) {
            add_segment_bytes(seg, as->seg_marks[i].start - at);
            at = as->seg_marks[i].start;
            seg = as->seg_marks[i].seg;
        }
        add_segment_bytes(seg, as->output_size - at);
    }

    if (ok && as->output_size > 0) {
        /* Convert assembler symbols to codegen format for the linker.
         * Export .PROC, .FUNC, .DEF symbols AND .REF symbols.
         * .PROC/.FUNC are entry points even without a .DEF directive. */
        /* Names the assembler could not take (the target's asm_renames). */
        for (const char *const *r = g_target->asm_renames; r && r[0]; r += 2)
            for (int i = 0; i < as->num_symbols; i++)
                if (strcasecmp(as->symbols[i].name, r[0]) == 0)
                    snprintf(as->symbols[i].name, sizeof(as->symbols[i].name), "%s", r[1]);
        int num_exported = 0;
        for (int i = 0; i < as->num_symbols; i++) {
            if (as->symbols[i].exported || as->symbols[i].external ||
                as->symbols[i].type == SYM_PROC || as->symbols[i].type == SYM_FUNC)
                num_exported++;
        }

        cg_symbol_t *syms = NULL;
        cg_reloc_t *rels = NULL;
        int nsyms = 0, nrels = 0;

        if (num_exported > 0) {
            syms = calloc(num_exported, sizeof(cg_symbol_t));
            if (syms) {
                for (int i = 0; i < as->num_symbols; i++) {
                    asm_symbol_t *s = &as->symbols[i];
                    if (!s->exported && !s->external &&
                        s->type != SYM_PROC && s->type != SYM_FUNC) continue;
                    if (asm_symbol_in_empty_proc(as, s)) continue;
                    strncpy(syms[nsyms].name, s->name, 63);
                    syms[nsyms].offset = s->value;
                    /* .PROC/.FUNC are global entry points even without .DEF */
                    syms[nsyms].is_global = s->exported ||
                        s->type == SYM_PROC || s->type == SYM_FUNC;
                    syms[nsyms].is_external = s->external;
                    nsyms++;
                }
            }
        }

        /* Convert assembler relocations */
        if (as->num_relocs > 0) {
            rels = calloc(as->num_relocs, sizeof(cg_reloc_t));
            if (rels) {
                for (int i = 0; i < as->num_relocs; i++) {
                    rels[nrels].offset = as->relocs[i].offset;
                    rels[nrels].size = as->relocs[i].size;
                    rels[nrels].pc_relative = as->relocs[i].pc_relative;
                    if (as->relocs[i].symbol_idx == -2) {
                        /* Self-relocation: linker adds module base_addr */
                        strncpy(rels[nrels].symbol, "$SELF", 63);
                    } else if (as->relocs[i].symbol_idx >= 0 &&
                        as->relocs[i].symbol_idx < as->num_symbols) {
                        strncpy(rels[nrels].symbol,
                                as->symbols[as->relocs[i].symbol_idx].name, 63);
                    }
                    nrels++;
                }
            }
        }

        if (nsyms > 0 || as->output_size > 0) {
            fprintf(stderr, "  ASM: %s — %u bytes code, %d exported symbols\n",
                    path, as->output_size, nsyms);
        }
        bool loaded = linker_load_codegen(lk, path,
                            asm68k_get_output(as, NULL), as->output_size,
                            syms, nsyms, rels, nrels);
        dump_module_code(path, asm68k_get_output(as, NULL), as->output_size);
        if (lk->num_modules > 0 && !is_kernel_module(path))
            lk->modules[lk->num_modules - 1]->is_kernel = false;
        if (!loaded) ok = false;
        if (ok && target_is_segmented(g_target)) {
            /* The module's CHANGESEG segment up to the first .SEG, then
             * one piece per .SEG range. */
            const char *seg = "";
            for (const char *const *m = g_target->asm_segments; m && m[0]; m += 2)
                if (path_names_module(path, m[0])) seg = m[1];
            link_piece_t *pieces = calloc((size_t)as->num_seg_marks + 1, sizeof(link_piece_t));
            if (!pieces) ok = false;
            int np = 0;
            uint32_t at = 0;
            for (int i = 0; ok && i <= as->num_seg_marks; i++) {
                uint32_t end = i < as->num_seg_marks ? as->seg_marks[i].start : as->output_size;
                if (end > at) {
                    pieces[np].start = at;
                    pieces[np].end = end;
                    set_piece_segment(&pieces[np], seg);
                    np++;
                }
                at = end;
                if (i < as->num_seg_marks) seg = as->seg_marks[i].seg;
            }
            if (ok) ok = linker_set_module_pieces(lk, lk->num_modules - 1, pieces, np);
            free(pieces);
        }
        if (ok && !target_is_segmented(g_target))
            ok = set_asm_proc_pieces(lk, lk->num_modules - 1, as) && load_empty_procs(lk, path, as);
        /* Every .PROC, .FUNC and .DEF name of a library's assembly is an entry. */
        for (int i = 0; ok && g_target->lib_segments && i < nsyms; i++)
            if (!syms[i].is_external && !string_in_list_nocase(g_target->unexported, syms[i].name) &&
                !linker_export_symbol(lk, syms[i].name, false)) {
                fprintf(stderr, "ERROR: %s: cannot export '%s'\n", path, syms[i].name);
                ok = false;
            }
        free(syms);
        free(rels);
    }

    asm68k_free(as);
    free(as);
    return ok;
}

/* ========================================================================
 * Apple object file (executable) writer
 * ======================================================================== */

static void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void put32(uint8_t *p, uint32_t v) { put16(p, v >> 16); put16(p + 2, v); }

/* Wrap one linked code segment as the executable object file Apple's
 * linker writes for a configurable driver. Block layouts are the records
 * in source-OBJIO.TEXT (iVersionCtrl, iExecutable + JTSegVariant +
 * JumpTVariant, iModuleName, iCodeBlock, iEndBlock); block order and the
 * fixed header values follow Apple's own system.cd_* files. The kernel's
 * LOADCD only reads the CodeBlock and EndBlock.
 *
 * Returns a malloc'd buffer padded to whole 512-byte pages, or NULL. */
static uint8_t *build_driver_object(const uint8_t *code, uint32_t code_size,
                                    uint32_t main_entry, uint32_t data_size,
                                    const compile_target_t *target, uint32_t *out_size) {
    enum {
        VERSION_SIZE = 4 + 24, EXEC_SIZE = 4 + 40 + 2 + 12 + 2 + 6 + 6,
        MODNAME_SIZE = 4 + 20, START_SIZE = 4 + 8, CODE_HDR = 8, END_SIZE = 8, EOF_SIZE = 4
    };
    /* LOADCD reads the block size as a signed 16-bit integer. */
    if (code_size == 0 || (code_size & 1) || code_size + CODE_HDR > 32767) return NULL;

    /* A program linked against intrinsic libraries names their units and
     * segments (UnitTable before the Executable block, SegmentTable after,
     * as in Apple's system.lld). The loader puts one data pointer per unit
     * number between A5's link area and the jump table. */
    int num_units = 0, num_segs = 0, max_unit = 0;
    for (const char *const *name = target->link_libraries; name && *name; name++) {
        const known_library_t *lib = find_library(*name);
        if (!lib) return NULL;
        num_units += lib->num_units;
        num_segs += lib->num_segs;
        for (int i = 0; i < lib->num_units; i++)
            if (lib->units[i].number > max_unit) max_unit = lib->units[i].number;
    }
    bool intrinsic = num_units > 0;
    uint32_t unittab_size = intrinsic ? 4 + 4 + (uint32_t)num_units * 12 : 0;
    uint32_t segtab_size = intrinsic ? 4 + 2 + (uint32_t)num_segs * 18 : 0;
    /* MMU segment 17 is where Apple's linker bases a lone segment; with
     * intrinsic segments in the link (PASLIB1 is 17) Apple's system.lld
     * has it at 18. */
    uint32_t seg_memloc = intrinsic ? 0x240000 : 0x220000;

    uint32_t code_block = VERSION_SIZE + unittab_size + EXEC_SIZE + segtab_size + MODNAME_SIZE + START_SIZE;
    uint32_t used = code_block + CODE_HDR + code_size + END_SIZE + EOF_SIZE;
    uint32_t total = (used + 511) & ~511u;
    uint8_t *obj = calloc(1, total);
    if (!obj) return NULL;
    uint8_t *p = obj;

    p[0] = 0x99; put16(p + 2, VERSION_SIZE);              /* VersionCtrl: zero for a driver */
    if (intrinsic) {
        /* As in Apple's intrinsic-linked files (system 4.0, level 4.1). */
        static const uint8_t version[24] = {
            0, 0, 0, 0, 0, 0, 0, 0, 0x00, 0x04, 0x00, 0x00,
            0x00, 0x04, 0x7F, 0xFF, 0x00, 0x04, 0x00, 0x01, 0, 0, 0, 0
        };
        memcpy(p + 4, version, sizeof(version));
    }
    p += VERSION_SIZE;

    if (intrinsic) {
        /* By ascending unit number, as Apple's tables are. */
        p[0] = 0x9B; put16(p + 2, unittab_size);
        put16(p + 4, (uint32_t)num_units);
        put16(p + 6, (uint32_t)max_unit);
        uint8_t *e = p + 8;
        for (int number = 1; number <= max_unit; number++)
            for (const char *const *name = target->link_libraries; *name; name++) {
                const known_library_t *lib = find_library(*name);
                for (int i = 0; i < lib->num_units; i++) {
                    if (lib->units[i].number != number) continue;
                    memset(e, ' ', 8);
                    memcpy(e, lib->units[i].name, strnlen(lib->units[i].name, 8));
                    put16(e + 8, (uint32_t)number);
                    put16(e + 10, (uint32_t)lib->units[i].type);
                    e += 12;
                }
            }
        p += unittab_size;
    }

    p[0] = 0x98; put16(p + 2, EXEC_SIZE);                 /* Executable */
    put32(p + 4, 0x00F80100 + 4u * (uint32_t)max_unit);   /* JTLaddr: after the unit data pointers */
    put32(p + 8, 0x1C);                                   /* JTSize */
    put32(p + 12, data_size);                             /* DataSize: unit-level and program variables */
    put32(p + 16, 0);                                     /* MainSize */
    put32(p + 20, 0x100);                                 /* JTSegDelta */
    put32(p + 24, 0x100);                                 /* StkSegDelta */
    put32(p + 28, 0x2800);                                /* DynStack */
    put32(p + 32, 0x20000);                               /* MaxStack */
    put32(p + 36, 0x1000);                                /* MinHeap */
    put32(p + 40, 0x20000);                               /* MaxHeap */
    put16(p + 44, 1);                                     /* one segment */
    put32(p + 46, code_block);                            /*   SegmentAddr (file offset) */
    put16(p + 50, 0);                                     /*   SizePacked */
    put16(p + 52, CODE_HDR + code_size);                  /*   SizeUnpacked */
    put32(p + 54, seg_memloc);                            /*   MemLoc */
    put16(p + 58, 1);                                     /* one jump-table descriptor */
    put16(p + 60, 0x4EF9);                                /*   JMP abs.L */
    /* The CodeBlock header is loaded with the code (Apple's system.cd_Sony:
     * main program at code offset $4D0, entry $2204D8); PWBT takes this
     * address minus 8 as the boot loader's entry offset. */
    put32(p + 62, seg_memloc + CODE_HDR + main_entry);
    put16(p + 66, 0x2258);                                /* jump-table tail: MOVEA.L (A0)+,A1 */
    put16(p + 68, 0x2F08);                                /*   MOVE.L A0,-(SP) */
    put16(p + 70, 0x4ED1);                                /*   JMP (A1) */
    p += EXEC_SIZE;

    if (intrinsic) {
        p[0] = 0x9A; put16(p + 2, segtab_size);           /* SegmentTable, by ascending number */
        put16(p + 4, (uint32_t)num_segs);
        uint8_t *e = p + 6;
        for (int number = 1; number < 128; number++)
            for (const char *const *name = target->link_libraries; *name; name++) {
                const known_library_t *lib = find_library(*name);
                for (int i = 0; i < lib->num_segs; i++) {
                    if (lib->segs[i].number != number) continue;
                    memset(e, ' ', 8);
                    memcpy(e, lib->segs[i].name, strnlen(lib->segs[i].name, 8));
                    put16(e + 8, (uint32_t)number);
                    e += 18;
                }
            }
        p += segtab_size;
    }

    p[0] = 0x80; put16(p + 2, MODNAME_SIZE);              /* ModuleName */
    memcpy(p + 4, "MainProg        ", 16);
    p += MODNAME_SIZE;

    p[0] = 0x84; put16(p + 2, START_SIZE);                /* start address + global size, zero */
    p += START_SIZE;

    p[0] = 0x85; put16(p + 2, CODE_HDR + code_size);      /* CodeBlock */
    put32(p + 4, seg_memloc);
    memcpy(p + CODE_HDR, code, code_size);
    p += CODE_HDR + code_size;

    p[0] = 0x81; put16(p + 2, END_SIZE);                  /* EndBlock */
    put32(p + 4, code_size);
    p += END_SIZE;

    put16(p + 2, EOF_SIZE);                               /* EOFMark */

    *out_size = total;
    return obj;
}

/* The intrinsic library file for a linked library target: every unit on
 * the target's list must have been compiled, with its data size known. */
static uint8_t *build_library_file(const compile_target_t *target, const linker_t *lk, uint32_t *out_size) {
    lib_unit_t units[MAX_LIB_UNITS];
    uint8_t *texts[MAX_LIB_UNITS];
    int n = 0;
    bool ok = true;
    memset(units, 0, sizeof(units));
    memset(texts, 0, sizeof(texts));
    for (const target_unit_t *u = target->lib_units; ok && u->name; u++) {
        int found = -1;
        for (int i = 0; i < g_num_lib_units; i++)
            if (strncasecmp(g_lib_units[i].name, u->name, 8) == 0 &&
                strnlen(g_lib_units[i].name, 8) == strlen(u->name))
                found = i;
        if (found < 0) {
            fprintf(stderr, "ERROR: target %s: unit %s was not compiled\n", target->name, u->name);
            ok = false;
            break;
        }
        char *source = read_file(g_lib_units[found].path);
        texts[n] = source ? pascal_interface_text(source, &units[n].interface_len) : NULL;
        free(source);
        if (!texts[n]) {
            fprintf(stderr, "ERROR: %s: no interface text (UNIT header to IMPLEMENTATION)\n", g_lib_units[found].path);
            ok = false;
            break;
        }
        snprintf(units[n].name, sizeof(units[n].name), "%s", u->name);
        units[n].number = u->number;
        units[n].type = u->type;
        units[n].data_size = g_lib_units[found].data_size;
        units[n].interface_text = texts[n];
        n++;
    }
    uint8_t *obj = ok ? intrinsic_library_build(lk, target->lib_file_number, units, n, out_size) : NULL;
    for (int i = 0; i < MAX_LIB_UNITS; i++) free(texts[i]);
    return obj;
}

/* Write a segmented link as the executable object file Apple's linker
 * produces for system.os and Apple's loader (LOADER.TEXT BUILD_SYSGLOBAL,
 * LOADCODE, LOADSEG) reads: VersionCtrl; an Executable block with the
 * segment table and the jump table; then per segment a ModuleName block
 * ("MainProg" + segment name), a CodeBlock and an EndBlock. Segment n is
 * mapped at MMU segment 16+n; its 8-byte CodeBlock header is loaded too,
 * so code offset 0 runs at MemLoc+8 (Apple's first jump-table entry,
 * $220A7C, is the main program at code offset $A74).
 *
 * Returns a malloc'd buffer padded to whole 512-byte pages, or NULL after
 * printing why. */
/* Unit and segment tables of the libraries a program links against, by
 * ascending number as Apple's are. Each returns the bytes written. */
static int library_unit_count(const compile_target_t *target, int *max_unit) {
    int n = 0;
    *max_unit = 0;
    for (const char *const *name = target->link_libraries; name && *name; name++) {
        const known_library_t *lib = find_library(*name);
        if (!lib) return -1;
        n += lib->num_units;
        for (int i = 0; i < lib->num_units; i++)
            if (lib->units[i].number > *max_unit) *max_unit = lib->units[i].number;
    }
    return n;
}

static int library_seg_count(const compile_target_t *target) {
    int n = 0;
    for (const char *const *name = target->link_libraries; name && *name; name++) {
        const known_library_t *lib = find_library(*name);
        if (!lib) return -1;
        n += lib->num_segs;
    }
    return n;
}

static uint32_t put_unit_table(uint8_t *p, const compile_target_t *target, int num_units, int max_unit) {
    uint32_t size = 4 + 4 + (uint32_t)num_units * 12;
    p[0] = 0x9B; put16(p + 2, size);
    put16(p + 4, (uint32_t)num_units);
    put16(p + 6, (uint32_t)max_unit);
    uint8_t *e = p + 8;
    for (int number = 1; number <= max_unit; number++)
        for (const char *const *name = target->link_libraries; *name; name++) {
            const known_library_t *lib = find_library(*name);
            for (int i = 0; i < lib->num_units; i++) {
                if (lib->units[i].number != number) continue;
                memset(e, ' ', 8);
                memcpy(e, lib->units[i].name, strnlen(lib->units[i].name, 8));
                put16(e + 8, (uint32_t)number);
                put16(e + 10, (uint32_t)lib->units[i].type);
                e += 12;
            }
        }
    return size;
}

static uint32_t put_segment_table(uint8_t *p, const compile_target_t *target, int num_segs) {
    uint32_t size = 4 + 2 + (uint32_t)num_segs * 18;
    p[0] = 0x9A; put16(p + 2, size);
    put16(p + 4, (uint32_t)num_segs);
    uint8_t *e = p + 6;
    for (int number = 1; number < 128; number++)
        for (const char *const *name = target->link_libraries; *name; name++) {
            const known_library_t *lib = find_library(*name);
            for (int i = 0; i < lib->num_segs; i++) {
                if (lib->segs[i].number != number) continue;
                memset(e, ' ', 8);
                memcpy(e, lib->segs[i].name, strnlen(lib->segs[i].name, 8));
                put16(e + 8, (uint32_t)number);
                e += 18;
            }
        }
    return size;
}

/* VersionCtrl of Apple's intrinsic-linked files (system 4.0, level 4.1). */
static const uint8_t INTRINSIC_VERSION[24] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0x00, 0x04, 0x00, 0x00,
    0x00, 0x04, 0x7F, 0xFF, 0x00, 0x04, 0x00, 0x01, 0, 0, 0, 0
};

static uint8_t *build_kernel_object(const linker_t *lk, uint32_t data_size,
                                    const compile_target_t *target, uint32_t *out_size) {
    enum {
        VERSION_SIZE = 4 + 24, MODNAME_SIZE = 4 + 20, START_SIZE = 4 + 8,
        CODE_HDR = 8, END_SIZE = 8, EOF_SIZE = 4, MMU_SEG_SIZE = 0x20000
    };
    /* The kernel's segments are MMU segments 17 up. A user program's are 1
     * up (Apple's system.shell: $20000, $40000), it names the units and
     * segments of its libraries, and its jump table comes after one data
     * pointer per unit number. */
    int max_unit = 0;
    int num_units = target->link_libraries ? library_unit_count(target, &max_unit) : 0;
    int num_segs = target->link_libraries ? library_seg_count(target) : 0;
    if (num_units < 0 || num_segs < 0) return NULL;
    bool user = target->link_libraries != NULL;
    int first_mmu = user ? 1 : 17;
    uint32_t unittab_size = user ? 4 + 4 + (uint32_t)num_units * 12 : 0;
    uint32_t segtab_size = user ? 4 + 2 + (uint32_t)num_segs * 18 : 0;

    int nsegs = lk->num_out_segs;
    uint32_t jt_size = 2 + 12 * (uint32_t)nsegs + 2 + 6 * (uint32_t)lk->num_jt;
    uint32_t exec_size = 4 + 40 + jt_size;
    if (nsegs < 1 || lk->num_jt < 1 || exec_size > 0xFFFF) {
        fprintf(stderr, "ERROR: cannot write a program object with %d segments and %d jump-table entries\n",
                nsegs, lk->num_jt);
        return NULL;
    }
    uint32_t used = VERSION_SIZE + unittab_size + exec_size + segtab_size;
    for (int i = 0; i < nsegs; i++) {
        /* The loader keeps a segment's size in a 16-bit signed integer. */
        if (lk->out_segs[i].size == 0 || (lk->out_segs[i].size & 1) || lk->out_segs[i].size + CODE_HDR > 32767) {
            fprintf(stderr, "ERROR: segment '%s' is %u bytes; a code segment must be 2..%d bytes\n",
                    lk->out_segs[i].name, lk->out_segs[i].size, 32767 - CODE_HDR);
            return NULL;
        }
        used += MODNAME_SIZE + (i == 0 ? START_SIZE : 0) + CODE_HDR + lk->out_segs[i].size + END_SIZE;
    }
    used += EOF_SIZE;
    uint32_t total = (used + 511) & ~511u;
    uint8_t *obj = calloc(1, total);
    if (!obj) return NULL;
    uint8_t *p = obj;

    p[0] = 0x99; put16(p + 2, VERSION_SIZE);              /* VersionCtrl: zero for the kernel */
    if (user) memcpy(p + 4, INTRINSIC_VERSION, sizeof(INTRINSIC_VERSION));
    p += VERSION_SIZE;

    if (user) p += put_unit_table(p, target, num_units, max_unit);

    p[0] = 0x98; put16(p + 2, exec_size);                 /* Executable */
    put32(p + 4, 0x00F80100 + 4u * (uint32_t)max_unit);   /* JTLaddr */
    put32(p + 8, jt_size);                                /* JTSize */
    put32(p + 12, data_size);                             /* DataSize: unit-level variables */
    put32(p + 16, 0);                                     /* MainSize */
    put32(p + 20, 0x100);                                 /* JTSegDelta */
    put32(p + 24, 0x100);                                 /* StkSegDelta */
    put32(p + 28, 0x2800);                                /* DynStack */
    put32(p + 32, 0x20000);                               /* MaxStack */
    put32(p + 36, 0x1000);                                /* MinHeap */
    put32(p + 40, 0x20000);                               /* MaxHeap */
    put16(p + 44, (uint32_t)nsegs);
    uint8_t *seg_table = p + 46;
    uint8_t *jt = seg_table + 12 * nsegs;
    put16(jt, (uint32_t)lk->num_jt);
    for (int i = 0; i < lk->num_jt; i++) {
        put16(jt + 2 + 6 * i, 0x4EF9);                    /* JMP abs.L */
        put32(jt + 4 + 6 * i, (uint32_t)(first_mmu + lk->jt[i].seg) * MMU_SEG_SIZE + CODE_HDR + lk->jt[i].offset);
    }
    p += exec_size;

    if (user) p += put_segment_table(p, target, num_segs);

    for (int i = 0; i < nsegs; i++) {
        uint32_t size = lk->out_segs[i].size;
        uint32_t memloc = (uint32_t)(first_mmu + i) * MMU_SEG_SIZE;
        p[0] = 0x80; put16(p + 2, MODNAME_SIZE);          /* ModuleName */
        memcpy(p + 4, "MainProg        ", 16);
        memcpy(p + 12, lk->out_segs[i].name, strlen(lk->out_segs[i].name));
        p += MODNAME_SIZE;
        if (i == 0 && !user) {
            p[0] = 0x84; put16(p + 2, START_SIZE);        /* start address + global size, zero */
            p += START_SIZE;
        }
        put32(seg_table + 12 * i, (uint32_t)(p - obj));   /* SegmentAddr: file offset of the CodeBlock */
        put16(seg_table + 12 * i + 4, 0);                 /* SizePacked */
        put16(seg_table + 12 * i + 6, CODE_HDR + size);   /* SizeUnpacked */
        put32(seg_table + 12 * i + 8, memloc);            /* MemLoc */
        p[0] = 0x85; put16(p + 2, CODE_HDR + size);       /* CodeBlock */
        put32(p + 4, memloc);
        memcpy(p + CODE_HDR, lk->out_segs[i].code, size);
        p += CODE_HDR + size;
        p[0] = 0x81; put16(p + 2, END_SIZE);              /* EndBlock */
        put32(p + 4, size);
        p += END_SIZE;
    }
    put16(p + 2, EOF_SIZE);                               /* EOFMark */

    *out_size = total;
    return obj;
}

/* PASCALDEFS.TEXT hard-codes where SYSGLOBAL's variables are, either as an
 * offset from A5 or as a "sysglobal displacement" from b_sysglobal_ptr,
 * which POOL_INIT sets to ord(@sg_free_pool_addr)+24575. Kernel assembly
 * uses those equates, so the compiler's allocation must agree. */
#define SYSGLOBAL_PTR_BIAS 24575
static const struct { const char *equ; const char *var; bool a5_relative; } PASCALDEFS_VARS[] = {
    { "SG_FREE_POOL_ADDR", "sg_free_pool_addr", false }, { "SIZE_SYSGLOBAL", "size_sglobal", false },
    { "PORT_CB_PTRS", "port_cb_ptrs", false }, { "SYSA5", "sysA5", false },
    { "C_PCB_PTR", "c_pcb_ptr", false }, { "PC_PCB_P", "c_pcb_ptr", true },
    { "SCT_PTR", "sct_ptr", false }, { "B_SYSLOCAL_PTR", "b_syslocal_ptr", false },
    { "INVOKE_SCHED", "Invoke_sched", false }, { "PINVOKE_", "Invoke_sched", true },
    { "PARAM_MEM", "param_mem", false }, { "DCT", "DCT", false },
    { "SMT_ADDR", "smt_addr", false }, { "PSMT_ADD", "smt_addr", true },
    { "PE_LOC1", "pe_loc1", false }, { "PE_LOC2", "pe_loc2", false },
    { "PE_PHASE", "pe_phase", false }, { "PE_ACCESS", "pe_access", false },
    { "MEMBASE", "membase", false }, { "MEMLENG", "memleng", false },
    { "SCHDADDR", "SchdAddr", false }, { "STATADDR", "stataddr", false },
    { "SCTAB", "sctab", false }, { "LB_LOADED", "lb_loaded", false },
    { "LB_ENABLED", "lb_enabled", false }, { "DOMAINLR", "domainLRU", true },
    { "DOMSMTBA", "domSMTBase", false }, { "PDOMSMTB", "domSMTBase", true },
    { "PFWD_BLO", "fwd_BlockQ", true }, { "PFWD_REA", "fwd_ReadyQ", true },
    { "MMRB_ADDR", "mmrb_addr", false },
};
#define NUM_PASCALDEFS_VARS ((int)(sizeof(PASCALDEFS_VARS) / sizeof(PASCALDEFS_VARS[0])))
static int32_t g_pascaldefs_value[NUM_PASCALDEFS_VARS];
static bool g_pascaldefs_seen[NUM_PASCALDEFS_VARS];

/* Collect the PASCALDEFS equates an assembly module was assembled with. */
static void note_pascaldefs_equates(const asm68k_t *as) {
    for (int i = 0; i < as->num_symbols; i++) {
        const asm_symbol_t *sym = &as->symbols[i];
        if (sym->type != SYM_EQU) continue;
        for (int k = 0; k < NUM_PASCALDEFS_VARS; k++) {
            if (strcasecmp(sym->name, PASCALDEFS_VARS[k].equ) != 0) continue;
            g_pascaldefs_value[k] = (int32_t)sym->value;
            g_pascaldefs_seen[k] = true;
        }
    }
}

static const cg_symbol_t *find_unit_var(const char *name) {
    for (int i = 0; i < num_shared_globals; i++)
        if (shared_globals[i].var_unit && !shared_globals[i].var_private &&
            strcasecmp(shared_globals[i].name, name) == 0)
            return &shared_globals[i];
    return NULL;
}

/* Compare the compiler's SYSGLOBAL layout with PASCALDEFS. Returns the
 * number of disagreements (each one printed). */
static int check_pascaldefs_layout(void) {
    int bad = 0, checked = 0;
    const cg_symbol_t *pool = find_unit_var("sg_free_pool_addr");
    if (!pool) {
        fprintf(stderr, "ERROR: PASCALDEFS check: SYSGLOBAL variable sg_free_pool_addr not found\n");
        return 1;
    }
    for (int k = 0; k < NUM_PASCALDEFS_VARS; k++) {
        if (!g_pascaldefs_seen[k]) {
            fprintf(stderr, "ERROR: PASCALDEFS check: equate %s was never assembled\n", PASCALDEFS_VARS[k].equ);
            bad++;
            continue;
        }
        const cg_symbol_t *v = find_unit_var(PASCALDEFS_VARS[k].var);
        if (!v) {
            fprintf(stderr, "ERROR: PASCALDEFS check: variable %s not found\n", PASCALDEFS_VARS[k].var);
            bad++;
            continue;
        }
        int32_t ours = PASCALDEFS_VARS[k].a5_relative
            ? v->offset : v->offset - (pool->offset + SYSGLOBAL_PTR_BIAS);
        /* The assembler keeps `$FFFFFFD2`-style equates as 32-bit values. */
        if (ours != g_pascaldefs_value[k]) {
            fprintf(stderr, "ERROR: PASCALDEFS %s = %d but the compiler placed %s at %d (%s)\n",
                    PASCALDEFS_VARS[k].equ, g_pascaldefs_value[k], PASCALDEFS_VARS[k].var, ours,
                    PASCALDEFS_VARS[k].a5_relative ? "offset from A5" : "sysglobal displacement");
            bad++;
        }
        checked++;
    }
    fprintf(stderr, "PASCALDEFS check: %d equates compared, %d disagree\n", checked, bad);
    return bad;
}

/* ========================================================================
 * Public API
 * ======================================================================== */

/* ========================================================================
 * Explicit source lists (compile_target_t.source_files / excerpts)
 * ======================================================================== */

static bool string_in_list(const char *const *list, const char *s) {
    for (; list && *list; list++)
        if (strcmp(*list, s) == 0) return true;
    return false;
}

/* Copy `src` to `dst` with CR and CR-LF line ends turned into LF (the
 * supplied files are Lisa text: CR only). */
static bool copy_with_unix_newlines(const char *src, const char *dst) {
    char *text = read_file(src);
    if (!text) return false;
    FILE *out = fopen(dst, "w");
    if (!out) { free(text); return false; }
    for (const char *p = text; *p; p++) {
        if (*p == '\r') {
            fputc('\n', out);
            if (p[1] == '\n') p++;
        } else {
            fputc(*p, out);
        }
    }
    free(text);
    return fclose(out) == 0;
}

/* Write the excerpt `ex` of its file to `dst`. Both markers must occur. */
static bool write_excerpt(const target_excerpt_t *ex, const char *source_dir, const char *dst) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", source_dir, ex->file);
    char *text = read_file(path);
    if (!text) { fprintf(stderr, "ERROR: cannot read %s\n", path); return false; }
    char *more = NULL;
    if (ex->append) {
        char more_path[512];
        snprintf(more_path, sizeof(more_path), "%s/%s", source_dir, ex->append);
        more = read_file(more_path);
        if (!more) { fprintf(stderr, "ERROR: cannot read %s\n", more_path); free(text); return false; }
    }
    char *result = tc_excerpt_text(text, ex->from, ex->to, ex->prelude, ex->replace, more);
    free(text);
    free(more);
    if (!result) {
        fprintf(stderr, "ERROR: %s: a marker of the %s excerpt was not found\n", path, ex->module);
        return false;
    }
    FILE *out = fopen(dst, "w");
    bool ok = out && fputs(result, out) >= 0;
    if (out && fclose(out) != 0) ok = false;
    free(result);
    return ok;
}

/* Fill `files` from the target's explicit list. Returns the count, -1 on
 * error, or -2 when a supplied (non-Apple) file is absent. */
static int gather_explicit_sources(const compile_target_t *target, const char *source_dir,
                                   const char *target_dir, source_file_t *files, int max_files) {
    char derived_dir[512];
    snprintf(derived_dir, sizeof(derived_dir), "%s/src", target_dir);
    (void)mkdir(derived_dir, 0755);
    int n = 0;
    for (const char *const *f = target->source_files; *f; f++) {
        if (n >= max_files) return -1;
        char path[512];
        snprintf(path, sizeof(path), "%s/%s", source_dir, *f);
        struct stat st;
        bool supplied = string_in_list(target->supplied_files, *f);
        if (stat(path, &st) != 0) {
            if (supplied) {
                fprintf(stderr, "ERROR: target %s: %s is missing. Apple's release does not contain this "
                        "source; ours is in the project's gapfill folder, which must sit next to the "
                        "source folder.\n", target->name, path);
                return -2;
            }
            fprintf(stderr, "ERROR: target %s: source file %s not found\n", target->name, path);
            return -1;
        }
        if (supplied) {
            const char *slash = strrchr(*f, '/');
            char copy[512];
            snprintf(copy, sizeof(copy), "%s/%s", derived_dir, slash ? slash + 1 : *f);
            if (!copy_with_unix_newlines(path, copy)) {
                fprintf(stderr, "ERROR: cannot copy %s to %s\n", path, copy);
                return -1;
            }
            snprintf(path, sizeof(path), "%s", copy);
        }
        snprintf(files[n].path, sizeof(files[n].path), "%s", path);
        files[n].is_assembly = file_starts_like_assembly(path);
        n++;
    }
    for (const target_excerpt_t *ex = target->excerpts; ex && ex->module; ex++) {
        if (n >= max_files) return -1;
        char path[512];
        struct stat st;
        snprintf(path, sizeof(path), "%s/%s", source_dir, ex->append ? ex->append : ex->file);
        if (ex->append && stat(path, &st) != 0) {
            fprintf(stderr, "ERROR: target %s: %s is missing. Apple's release does not contain this "
                    "source; ours is in the project's gapfill folder, which must sit next to the "
                    "source folder.\n", target->name, path);
            return -2;
        }
        snprintf(path, sizeof(path), "%s/%s.TEXT", derived_dir, ex->module);
        if (!write_excerpt(ex, source_dir, path)) return -1;
        snprintf(files[n].path, sizeof(files[n].path), "%s", path);
        files[n].is_assembly = true;
        n++;
    }
    return n;
}

bool toolchain_validate_source(const char *source_dir) {
    char path[512];

    /* Check for expected directories */
    snprintf(path, sizeof(path), "%s/LISA_OS", source_dir);
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) return false;

    snprintf(path, sizeof(path), "%s/LISA_OS/OS", source_dir);
    if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) return false;

    snprintf(path, sizeof(path), "%s/LISA_OS/LIBS", source_dir);
    if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) return false;

    return true;
}

build_result_t toolchain_build(const char *source_dir,
                                const char *output_dir,
                                const char *apple_libraries_dir,
                                build_progress_fn progress) {
    build_result_t result;
    memset(&result, 0, sizeof(result));
    g_apple_libraries_dir = apple_libraries_dir;

    if (!toolchain_validate_source(source_dir)) {
        snprintf(result.error_message, sizeof(result.error_message),
                 "Invalid source directory: expected LISA_OS subdirectory");
        return result;
    }

    /* Each target's files go to <output>/<target name>/. */
    if (mkdir(output_dir, 0755) != 0 && errno != EEXIST) {
        snprintf(result.error_message, sizeof(result.error_message),
                 "Cannot create the output folder %s", output_dir);
        return result;
    }

    if (progress) progress("Finding source files...", 0, 100);

    /* Find all source files */
    source_file_t *files = calloc(MAX_SOURCE_FILES, sizeof(source_file_t));
    if (!files) {
        snprintf(result.error_message, sizeof(result.error_message), "Out of memory");
        return result;
    }

    /* Each target is compiled on its own: only its own interface units
     * define its types, constants and signatures. */
    int targets_built = 0;
    const compile_target_t *const *all_targets = compile_targets_all();
    forget_libraries();
    for (int ti = 0; all_targets[ti]; ti++) {
    const compile_target_t *target = all_targets[ti];
    fprintf(stderr, "\n=== COMPILE TARGET %d: %s ===\n", ti, target->name);

    g_target = target;
    g_listed_modules = target->modules;
    g_apple_global_top = 0;
    g_num_apple_units = 0;
    memset(g_pascaldefs_seen, 0, sizeof(g_pascaldefs_seen));
    num_shared_types = 0;
    num_shared_globals = 0;
    num_shared_proc_sigs = 0;
    num_unit_symtabs = 0;
    num_seg_totals = 0;
    g_num_lib_units = 0;

    char target_dir[512];
    snprintf(target_dir, sizeof(target_dir), "%s/%s", output_dir, target->name);
    if (mkdir(target_dir, 0755) != 0 && errno != EEXIST) {
        snprintf(result.error_message, sizeof(result.error_message),
                 "Cannot create the output folder %s", target_dir);
        free(files);
        return result;
    }

    int num_files = 0;
    if (target->source_files) {
        num_files = gather_explicit_sources(target, source_dir, target_dir, files, MAX_SOURCE_FILES);
        if (num_files < 0) {
            snprintf(result.error_message, sizeof(result.error_message),
                     num_files == -2
                         ? "target %s needs the project's gapfill folder next to the source folder"
                         : "target %s: cannot gather its sources", target->name);
            free(files);
            return result;
        }
        fprintf(stderr, "COMPILE TARGET '%s': %d listed source files\n", target->name, num_files);
    }
    source_file_t *candidates = calloc(MAX_SOURCE_FILES, sizeof(source_file_t));
    int num_cand = 0;
    for (int d = 0; !target->source_files && target->search_dirs[d]; d++) {
        char subdir[512];
        snprintf(subdir, sizeof(subdir), "%s/%s", source_dir, target->search_dirs[d]);
        num_cand += find_source_files(subdir, candidates + num_cand,
                                       MAX_SOURCE_FILES - num_cand);
    }

    int modules_requested = 0;
    while (target->modules[modules_requested]) modules_requested++;

    if (!target->source_files) {
        /* Filter candidates through the module list. */
        for (int c = 0; c < num_cand; c++) {
            const char *slash = strrchr(candidates[c].path, '/');
            const char *base = slash ? slash + 1 : candidates[c].path;
            bool matched = false;
            const char *matched_mod = NULL;
            for (int m = 0; target->modules[m] && !matched; m++) {
                const char *mod = target->modules[m];
                size_t mlen = strlen(mod);
                for (const char *p = base; *p; p++) {
                    if (strncasecmp(p, mod, mlen) != 0) continue;
                    if (p != base) {
                        char prev = *(p - 1);
                        if (isalnum((unsigned char)prev)) continue;
                    }
                    char next = p[mlen];
                    if (isalnum((unsigned char)next)) continue;
                    matched = true;
                    matched_mod = mod;
                    break;
                }
            }
            if (matched && num_files < MAX_SOURCE_FILES) {
                files[num_files++] = candidates[c];
                fprintf(stderr, "  [keep] %s (matches %s)\n", base, matched_mod);
            }
        }
        fprintf(stderr, "COMPILE TARGET '%s': %d modules, %d files matched (from %d candidates)\n",
                target->name, modules_requested, num_files, num_cand);
    }
    free(candidates);

    /* Sort files: interface/definition files first, then primitives, then
     * alphabetically.  Files containing "GLOBAL", "DEFS", or "SYSCALL"
     * have INTERFACE declarations that must be processed before their
     * implementation files.  Files containing "PRIM" define primitive types
     * (sdb, mmrb, pcb, etc.) used by higher-level units (MM0, DS0, etc.)
     * and must also be compiled early so their types are available. */
    for (int a = 0; a < num_files - 1; a++)
        for (int b = a + 1; b < num_files; b++) {
            /* Priority: 0 = GLOBAL/DEFS/SYSCALL, 1 = PRIM, 2 = everything else */
            int a_pri = (strcasestr(files[a].path, "GLOBAL") ||
                         strcasestr(files[a].path, "DEFS") ||
                         strcasestr(files[a].path, "SYSCALL")) ? 0 :
                        (strcasestr(files[a].path, "PRIM")) ? 1 : 2;
            int b_pri = (strcasestr(files[b].path, "GLOBAL") ||
                         strcasestr(files[b].path, "DEFS") ||
                         strcasestr(files[b].path, "SYSCALL")) ? 0 :
                        (strcasestr(files[b].path, "PRIM")) ? 1 : 2;
            if (a_pri != b_pri ? (a_pri > b_pri) :
                (strcasecmp(files[a].path, files[b].path) > 0)) {
                source_file_t tmp = files[a]; files[a] = files[b]; files[b] = tmp;
            }
        }

    if (!order_units_by_uses(files, num_files)) {
        snprintf(result.error_message, sizeof(result.error_message),
                 "target %s: cannot order units by their USES clauses", target->name);
        free(files);
        return result;
    }

    if (progress) progress("Found source files", 1, 100);

    /* Create linker */
    linker_t *lk = calloc(1, sizeof(linker_t));
    linker_init(lk);
    lk->segmented = target->segment_order != NULL;
    lk->segment_order = target->segment_order;
    link_import_t *imports = NULL;
    {
        const char *missing = NULL;
        if (!gather_imports(target, &imports, &lk->num_imports, &missing)) {
            snprintf(result.error_message, sizeof(result.error_message),
                     "target %s links against %s, which was not built and whose entry table "
                     "(%s.entries) is not in the Apple libraries folder; `make disk` provides it",
                     target->name, missing, missing);
            fprintf(stderr, "ERROR: %s\n", result.error_message);
            linker_free(lk);
            free(lk);
            free(files);
            return result;
        }
        lk->imports = imports;
        int max_unit = 0;
        if (target->link_libraries && library_unit_count(target, &max_unit) > 0)
            lk->jt_a5_extra = 4 * max_unit;
    }
    lk->intrinsic_lib = target->lib_segments != NULL;
    /* target_seg_t and link_lib_seg_t are the same {name, number} pair. */
    lk->lib_segments = (const link_lib_seg_t *)target->lib_segments;
    lk->segment_map = target->segment_map;
    link_extern_t *externals = NULL;
    if (target->apple_segments && target->apple_segments[0]) {
        externals = load_apple_segment_addresses(target, source_dir, &lk->num_externals);
        if (!externals) {
            snprintf(result.error_message, sizeof(result.error_message),
                     "target %s: cannot locate the routines of Apple's segments", target->name);
            linker_free(lk);
            free(lk);
            free(files);
            return result;
        }
        lk->externals = externals;
        lk->external_segments = target->apple_segments;
    }

    /* Sort files: boot-entry module must be COMPILED LAST (so it sees
     * all other units' exported globals via the shared table) but
     * LINKED FIRST (moved to module slot 0, so the linker places it
     * at $400 where the ROM / boot-block path jumps to). Target
     * declares its boot-entry module via target->boot_entry. */
    int startup_idx = -1;
    if (target->boot_entry) {
        size_t be_len = strlen(target->boot_entry);
        for (int i = 0; i < num_files; i++) {
            const char *slash = strrchr(files[i].path, '/');
            const char *base = slash ? slash + 1 : files[i].path;
            /* Match e.g. "SOURCE-STARTUP.TEXT..." or "source-LDPROF.TEXT..."
             * against boot_entry == "STARTUP" or "LDPROF". We look for the
             * boot_entry name appearing as a word anywhere in the basename. */
            for (const char *p = base; *p; p++) {
                if (strncasecmp(p, target->boot_entry, be_len) != 0) continue;
                if (p != base) {
                    char prev = *(p - 1);
                    if (isalnum((unsigned char)prev)) continue;
                }
                char next = p[be_len];
                if (isalnum((unsigned char)next)) continue;
                startup_idx = i;
                break;
            }
            if (startup_idx >= 0) {
                fprintf(stderr, "Boot entry for '%s': %s (module '%s' — compiled last, linked first at $400)\n",
                        target->name, files[i].path, target->boot_entry);
                break;
            }
        }
        if (startup_idx < 0) {
            fprintf(stderr, "WARN: target '%s' declares boot_entry='%s' but no matching source file found in candidates — linker placement will use source-order default\n",
                    target->name, target->boot_entry);
        }
    }

    /* Phase 0: types-only pre-pass. Without this, units that reference
     * types declared in later-compiled units (e.g. source-MMPRIM.TEXT's
     * mmrb field `seg_wait_sem: semaphore` — semaphore is in
     * source-procprims.text which compiles later) produce records
     * whose field types are NULL. Record layout degrades: each unknown
     * field occupies only 2 bytes, so hd_sdscb_list's offset is 14
     * bytes short of the real layout and all its sentinel-init stores
     * land in wrong slots. By pre-running every Pascal file in
     * types-only mode, shared_types is fully populated before the
     * real code-emit pass. */
    for (int i = 0; i < num_files; i++) {
        if (files[i].is_assembly) continue;
        if (i == startup_idx) continue;
        compile_pascal_file_impl(files[i].path, lk, true);
    }
    /* An assembly boot entry has no Pascal declarations to pre-scan. */
    if (startup_idx >= 0 && !files[startup_idx].is_assembly) {
        compile_pascal_file_impl(files[startup_idx].path, lk, true);
    }
    fprintf(stderr, "Types-only pre-pass complete: %d shared types, %d shared globals (constants)\n",
            num_shared_types, num_shared_globals);


    /* Phase 1: Compile Pascal files — STARTUP last */
    int pascal_count = 0, pascal_ok = 0, pascal_fail = 0;
    for (int i = 0; i < num_files; i++) {
        if (files[i].is_assembly) continue;
        if (i == startup_idx) continue;  /* skip STARTUP for now */
        pascal_count++;
        if (compile_pascal_file(files[i].path, lk)) {
            pascal_ok++;
        } else {
            pascal_fail++;
            if (pascal_fail <= 20) /* Limit output */
                fprintf(stderr, "PASCAL FAIL: %s\n", files[i].path);
        }
        if (progress && pascal_count % 20 == 0) {
            char msg[128];
            snprintf(msg, sizeof(msg), "Compiling Pascal: %d/%d", pascal_ok, pascal_count);
            progress(msg, 10 + (pascal_count * 30 / num_files), 100);
        }
    }
    /* Now compile the Pascal boot-entry (if any) last — it needs
     * globals from all other units. For ASM boot-entry targets
     * (e.g. SYSTEM.BT_PROFILE's LDPROF), this block is skipped and
     * the asm-last path below handles it. */
    bool boot_entry_is_asm = (startup_idx >= 0 && files[startup_idx].is_assembly);
    if (startup_idx >= 0 && !boot_entry_is_asm) {
        pascal_count++;
        /* Remember how many modules are loaded before boot-entry */
        int modules_before_startup = lk->num_modules;
        if (compile_pascal_file(files[startup_idx].path, lk)) {
            pascal_ok++;
            /* Move boot-entry module to position 0 so linker places it at $400 */
            if (lk->num_modules > modules_before_startup && modules_before_startup > 0) {
                int startup_old_idx = lk->num_modules - 1;
                link_module_t *startup_mod = lk->modules[startup_old_idx];
                for (int j = lk->num_modules - 1; j > 0; j--)
                    lk->modules[j] = lk->modules[j - 1];
                lk->modules[0] = startup_mod;

                /* Fix symbol table module_idx references after swap.
                 * Boot-entry moved from last → 0; all others shifted +1. */
                for (int s = 0; s < lk->num_symbols; s++) {
                    if (lk->symbols[s].module_idx == startup_old_idx) {
                        lk->symbols[s].module_idx = 0;
                    } else if (lk->symbols[s].module_idx >= 0 &&
                               lk->symbols[s].module_idx < startup_old_idx) {
                        lk->symbols[s].module_idx++;
                    }
                }
            }
        } else {
            pascal_fail++;
            fprintf(stderr, "PASCAL FAIL: %s\n", files[startup_idx].path);
        }
    }

    fprintf(stderr, "Pascal: %d/%d succeeded, %d failed\n", pascal_ok, pascal_count, pascal_fail);
    result.files_compiled += pascal_ok;

    /* Phase 2: Assemble assembly files. If the target's boot-entry is
     * an asm module, skip it here and compile it last below. */
    int asm_count = 0, asm_ok = 0;
    for (int i = 0; i < num_files; i++) {
        if (!files[i].is_assembly) continue;
        if (boot_entry_is_asm && i == startup_idx) continue;
        asm_count++;
        bool aok = assemble_file(files[i].path, lk, source_dir);
        if (aok) asm_ok++;
        else fprintf(stderr, "ASM FAIL: %s\n", files[i].path);
    }
    /* Now assemble the asm boot-entry last and move its module to
     * slot 0 so the linker places it at the lowest address — boot-
     * block placement for SYSTEM.BT_PROFILE etc. depends on this. */
    if (boot_entry_is_asm) {
        asm_count++;
        int modules_before_boot = lk->num_modules;
        bool aok = assemble_file(files[startup_idx].path, lk, source_dir);
        if (aok) {
            asm_ok++;
            if (lk->num_modules > modules_before_boot && modules_before_boot > 0) {
                int boot_old_idx = lk->num_modules - 1;
                link_module_t *boot_mod = lk->modules[boot_old_idx];
                for (int j = lk->num_modules - 1; j > 0; j--)
                    lk->modules[j] = lk->modules[j - 1];
                lk->modules[0] = boot_mod;
                for (int s = 0; s < lk->num_symbols; s++) {
                    if (lk->symbols[s].module_idx == boot_old_idx) {
                        lk->symbols[s].module_idx = 0;
                    } else if (lk->symbols[s].module_idx >= 0 &&
                               lk->symbols[s].module_idx < boot_old_idx) {
                        lk->symbols[s].module_idx++;
                    }
                }
                fprintf(stderr, "Asm boot-entry '%s' moved to module slot 0 (→ $400)\n",
                        files[startup_idx].path);
            }
        } else {
            fprintf(stderr, "ASM FAIL: %s\n", files[startup_idx].path);
        }
    }
    fprintf(stderr, "Assembly: %d/%d succeeded\n", asm_ok, asm_count);
    result.files_assembled += asm_ok;

    if (progress) progress("Linking...", 60, 100);

    /* Phase 3: Link */
    bool link_ok = linker_link(lk);
    if (link_ok) {
        result.files_linked += lk->num_modules;
    }

    if (num_seg_totals > 1) {
        uint32_t total = 0;
        fprintf(stderr, "=== CODE BY SEGMENT (%s; before dead-module removal) ===\n", target->name);
        for (int i = 0; i < num_seg_totals; i++) {
            fprintf(stderr, "  %-12s %7u bytes\n", seg_totals[i].seg[0] ? seg_totals[i].seg : "(blank)",
                    seg_totals[i].bytes);
            total += seg_totals[i].bytes;
        }
        fprintf(stderr, "  %-12s %7u bytes\n=== END CODE BY SEGMENT ===\n", "total", total);
    }

    /* No partial output: a driver with a miscompiled or missing piece
     * must never reach a disk. */
    uint32_t code_size = 0;
    uint32_t obj_size = 0;
    uint8_t *obj = NULL;
    bool sources_ok = pascal_fail == 0 && asm_ok == asm_count;
    if (target->lib_segments) {
        if (!link_ok && sources_ok && lk->num_out_segs > 0) {
            /* The map of a link that failed says which routines fill a segment that is too big. */
            char map_path[512];
            snprintf(map_path, sizeof(map_path), "%s/segments.map", target_dir);
            (void)linker_write_segment_map(lk, map_path);
        }
        const char *dump = getenv("LISAEMU_DUMP_SEGMENTS");
        for (int i = 0; dump && dump[0] == '1' && sources_ok && i < lk->num_out_segs; i++) {
            char seg_path[512];
            snprintf(seg_path, sizeof(seg_path), "%s/seg%02d.bin", target_dir, i + 1);
            FILE *sf = lk->out_segs[i].code ? fopen(seg_path, "wb") : NULL;
            if (!sf || fwrite(lk->out_segs[i].code, 1, lk->out_segs[i].size, sf) != lk->out_segs[i].size)
                fprintf(stderr, "ERROR: cannot write %s\n", seg_path);
            if (sf) fclose(sf);
        }
        if (link_ok && sources_ok) {
            char map_path[512];
            snprintf(map_path, sizeof(map_path), "%s/segments.map", target_dir);
            if (!linker_write_segment_map(lk, map_path)) link_ok = false;
            for (int i = 0; i < lk->num_out_segs; i++) code_size += lk->out_segs[i].size;
            obj = build_library_file(target, lk, &obj_size);
            if (obj && target->apple_segments && target->apple_segments[0]) {
                char relink_path[600];
                snprintf(relink_path, sizeof(relink_path), "%s/%s.relink", target_dir, target->out_path);
                if (!linker_write_relink_table(lk, relink_path)) { free(obj); obj = NULL; }
            }
            /* A library that is only partly ours is used through Apple's
             * entry table: the layout of its Apple segments here is not
             * the one on the disk. */
            bool partly = target->apple_segments && target->apple_segments[0];
            if (obj && !partly && !remember_built_library(target, lk)) { free(obj); obj = NULL; }
        }
    } else if (target->segment_order) {
        /* PASCALDEFS describes the kernel's globals; a user program has none of them. */
        int layout_errors = sources_ok && !target->link_libraries ? check_pascaldefs_layout() : 0;
        if (link_ok && sources_ok && layout_errors == 0) {
            /* The map comes first: it is what explains a segment that is too big. */
            char map_path[512];
            snprintf(map_path, sizeof(map_path), "%s/segments.map", target_dir);
            if (!linker_write_segment_map(lk, map_path)) link_ok = false;
            const char *dump = getenv("LISAEMU_DUMP_SEGMENTS");
            for (int i = 0; dump && dump[0] == '1' && i < lk->num_out_segs; i++) {
                char seg_path[512];
                snprintf(seg_path, sizeof(seg_path), "%s/seg%02d.bin", target_dir, i + 1);
                FILE *sf = fopen(seg_path, "wb");
                if (!sf || fwrite(lk->out_segs[i].code, 1, lk->out_segs[i].size, sf) != lk->out_segs[i].size)
                    fprintf(stderr, "ERROR: cannot write %s\n", seg_path);
                if (sf) fclose(sf);
            }
        }
        if (link_ok && sources_ok && layout_errors == 0) {
            for (int i = 0; i < lk->num_out_segs; i++) code_size += lk->out_segs[i].size;
            obj = build_kernel_object(lk, ((uint32_t)g_apple_global_top + 1) & ~1u, target, &obj_size);
            fprintf(stderr, "TARGET '%s': %d bytes of unit-level variables, %d jump-table entries\n",
                    target->name, g_apple_global_top, lk->num_jt);
        }
    } else {
        const uint8_t *code = link_ok ? linker_get_output(lk, &code_size) : NULL;
        if (code && sources_ok) {
            uint32_t data_size = ((uint32_t)g_apple_global_top + 1) & ~1u;
            obj = build_driver_object(code, code_size, lk->program_entry, data_size, target, &obj_size);
            fprintf(stderr, "TARGET '%s': %u bytes of variables, main program at code offset $%X\n",
                    target->name, data_size, lk->program_entry);
        }
    }
    char obj_path[512];
    snprintf(obj_path, sizeof(obj_path), "%s/%s", target_dir, target->out_path);
    FILE *of = obj ? fopen(obj_path, "wb") : NULL;
    bool written = of && fwrite(obj, 1, obj_size, of) == obj_size;
    if (of && fclose(of) != 0) written = false;
    free(obj);
    if (!written) {
        snprintf(result.error_message, sizeof(result.error_message),
                 "target %s failed (pascal failures %d, asm %d/%d, link %s)",
                 target->name, pascal_fail, asm_ok, asm_count, link_ok ? "ok" : "FAILED");
        fprintf(stderr, "ERROR: %s\n", result.error_message);
        free(files);
        return result;
    }
    fprintf(stderr, "TARGET '%s': wrote %s (%u bytes; %u bytes of code)\n",
            target->name, obj_path, obj_size, code_size);

    targets_built++;
    linker_free(lk);
    free(lk);
    free(imports);
    free(externals);
    } /* per-target loop */

    free(files);
    result.success = targets_built > 0;
    if (!result.success)
        snprintf(result.error_message, sizeof(result.error_message), "No target could be built");

    if (progress) progress("Build complete!", 100, 100);

    return result;
}

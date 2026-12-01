/*
 * Toolchain Audit — Unified diagnostic tool
 *
 * Runs the parser, code generator and assembler over every file of the
 * source tree, outside any build target, and reports per-stage statistics:
 * a survey of what the toolchain cannot handle yet.
 *
 * Usage:
 *   audit_toolchain <Lisa_Source_root>          # Full report (all stages)
 *   audit_toolchain <Lisa_Source_root> parser    # Stage 1 only
 *   audit_toolchain <Lisa_Source_root> codegen   # Stage 2 only
 *   audit_toolchain <Lisa_Source_root> asm       # Stage 3 only
 *
 * Output: summary to stdout, detailed errors to stderr.
 * Pipe stdout to a file for tracking over time.
 */

#include "pascal_parser.h"
#include "pascal_codegen.h"
#include "asm68k.h"
#include "toolchain_fileset.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>

/* Forward declarations */
static void set_parser_source_root(parser_t *p);

/* ========================================================================
 * File discovery (shared across all stages)
 * ======================================================================== */

typedef struct {
    char path[512];
    bool is_assembly;
} source_file_t;

/* Exclusion rules live in toolchain_fileset.c so audit_toolchain and
 * toolchain_bridge can't drift apart. */
#define should_skip_dir(n)  tc_should_skip_dir(n)
#define should_skip_file(n) tc_should_skip_file(n)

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
            const char *ext = strcasestr(entry->d_name, ".TEXT.unix.txt");
            if (!ext) continue;
            if (should_skip_file(entry->d_name)) continue;
            /* Detect assembly vs Pascal */
            bool is_asm = (strcasestr(entry->d_name, "ASM") != NULL) ||
                          (strcasestr(entry->d_name, "QSORT") != NULL);
            if (!is_asm) {
                FILE *probe = fopen(path, "r");
                if (probe) {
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
                        /* PAGE directive (common asm formatting) */
                        if (strncasecmp(p, "PAGE", 4) == 0 && (p[4] == '\0' || p[4] == ' ' || p[4] == '\n' || p[4] == '\r'))
                            continue;  /* Skip PAGE, check next line */
                        break;  /* Non-asm line, stop */
                    }
                    fclose(probe);
                }
            }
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

static const char *basename_of(const char *path) {
    const char *b = strrchr(path, '/');
    return b ? b + 1 : path;
}

/* ========================================================================
 * AST counting helpers
 * ======================================================================== */

static int count_all_nodes(ast_node_t *node) {
    if (!node) return 0;
    int n = 1;
    for (int i = 0; i < node->num_children; i++)
        n += count_all_nodes(node->children[i]);
    return n;
}

/* ========================================================================
 * Stage 1: Parser Audit
 * ======================================================================== */

static void audit_parser(source_file_t *files, int num_files) {
    printf("========================================\n");
    printf("STAGE 1: PARSER\n");
    printf("========================================\n\n");

    int total = 0, ok = 0, fail = 0, total_errors = 0;
    int units = 0, programs = 0, fragments = 0;
    int total_nodes = 0;

    for (int i = 0; i < num_files; i++) {
        if (files[i].is_assembly) continue;
        total++;

        char *source = read_file(files[i].path);
        if (!source) { fail++; continue; }

        parser_t parser;
        parser_init(&parser, source, files[i].path);
        set_parser_source_root(&parser);
        ast_node_t *ast = parser_parse(&parser);

        if (parser.num_errors == 0) {
            ok++;
            if (ast) {
                total_nodes += count_all_nodes(ast);
                if (ast->type == AST_UNIT) units++;
                else if (ast->type == AST_PROGRAM) programs++;
                else fragments++;
            }
        } else {
            fail++;
            total_errors += parser.num_errors;
            /* Only log errors for files that have code (not empty build scripts) */
            if (ast && count_all_nodes(ast) > 1) {
                fprintf(stderr, "PARSER FAIL: %s (%d errors)\n",
                        basename_of(files[i].path), parser.num_errors);
                int show = parser.num_errors < 5 ? parser.num_errors : 5;
                for (int e = 0; e < show; e++)
                    fprintf(stderr, "  %s\n", parser.errors[e]);
            }
        }

        parser_free(&parser);
        free(source);
    }

    printf("Pascal files:   %d\n", total);
    printf("Parse OK:       %d (%.1f%%)\n", ok, total ? 100.0 * ok / total : 0);
    printf("Parse FAIL:     %d (%.1f%%)\n", fail, total ? 100.0 * fail / total : 0);
    printf("Total errors:   %d\n", total_errors);
    printf("AST nodes:      %d\n", total_nodes);
    printf("Units: %d  Programs: %d  Fragments: %d\n\n", units, programs, fragments);
}

/* ========================================================================
 * Stage 2: Codegen Audit
 * ======================================================================== */

/* Shared globals for cross-unit imports */
#define MAX_SHARED_GLOBALS 32768
static cg_symbol_t shared_globals[MAX_SHARED_GLOBALS];
static int num_shared_globals = 0;

/* Shared types for cross-unit type casts */
#define MAX_SHARED_TYPES 8192
static type_desc_t shared_types[MAX_SHARED_TYPES];
static int num_shared_types = 0;

/* Track relocation targets */
#define MAX_TARGETS 65536
typedef struct { char name[64]; int refs; bool defined; } target_t;
static target_t targets[MAX_TARGETS];
static int num_targets = 0;

static target_t *find_or_add_target(const char *name) {
    for (int i = 0; i < num_targets; i++)
        if (strcasecmp(targets[i].name, name) == 0) return &targets[i];
    if (num_targets >= MAX_TARGETS) return NULL;
    target_t *t = &targets[num_targets++];
    memset(t, 0, sizeof(*t));
    strncpy(t->name, name, sizeof(t->name) - 1);
    return t;
}

static void audit_codegen(source_file_t *files, int num_files) {
    printf("========================================\n");
    printf("STAGE 2: CODEGEN\n");
    printf("========================================\n\n");

    /* Reset shared state */
    num_shared_globals = 0;
    num_targets = 0;

    int startup_idx = -1;
    for (int i = 0; i < num_files; i++) {
        if (!files[i].is_assembly && strcasestr(files[i].path, "SOURCE-STARTUP.TEXT"))
            startup_idx = i;
    }

    int total = 0, total_code = 0, total_globals = 0, total_relocs = 0;

    /* Helper: compile one Pascal file */
    #define COMPILE_PASCAL(idx) do { \
        char *src = read_file(files[idx].path); \
        if (!src) break; \
        parser_t p; parser_init(&p, src, files[idx].path); \
        set_parser_source_root(&p); \
        ast_node_t *ast = parser_parse(&p); \
        codegen_t *cg = calloc(1, sizeof(codegen_t)); \
        codegen_init(cg); \
        strncpy(cg->current_file, files[idx].path, sizeof(cg->current_file)-1); \
        cg->imported_globals = shared_globals; \
        cg->imported_globals_count = num_shared_globals; \
        cg->imported_types = shared_types; \
        cg->imported_types_count = num_shared_types; \
        codegen_generate(cg, ast); \
        total++; total_code += cg->code_size; \
        total_globals += cg->num_globals; total_relocs += cg->num_relocs; \
        for (int g = 0; g < cg->num_globals; g++) { \
            if (!cg->globals[g].is_external && !cg->globals[g].is_forward) { \
                target_t *t = find_or_add_target(cg->globals[g].name); \
                if (t) t->defined = true; \
            } \
        } \
        for (int r = 0; r < cg->num_relocs; r++) { \
            target_t *t = find_or_add_target(cg->relocs[r].symbol); \
            if (t) t->refs++; \
        } \
        for (int g = 0; g < cg->num_globals && num_shared_globals < MAX_SHARED_GLOBALS; g++) { \
            if (!cg->globals[g].is_external && !cg->globals[g].is_forward) \
                shared_globals[num_shared_globals++] = cg->globals[g]; \
        } \
        for (int t2 = 0; t2 < cg->num_types && num_shared_types < MAX_SHARED_TYPES; t2++) { \
            if (cg->types[t2].name[0]) \
                shared_types[num_shared_types++] = cg->types[t2]; \
        } \
        /* Log files with unresolved relocations to stderr */ \
        if (cg->num_relocs > 0) { \
            int unres = 0; \
            for (int r2 = 0; r2 < cg->num_relocs; r2++) { \
                bool found2 = false; \
                for (int g2 = 0; g2 < cg->num_globals; g2++) { \
                    if (strcasecmp(cg->globals[g2].name, cg->relocs[r2].symbol) == 0) \
                        { found2 = true; break; } \
                } \
                if (!found2) unres++; \
            } \
            if (unres > 5) \
                fprintf(stderr, "  CODEGEN: %s — %u bytes, %d globals, %d relocs (%d unresolved)\n", \
                        basename_of(files[idx].path), cg->code_size, cg->num_globals, cg->num_relocs, unres); \
        } \
        codegen_free(cg); free(cg); parser_free(&p); free(src); \
    } while(0)

    for (int i = 0; i < num_files; i++) {
        if (files[i].is_assembly || i == startup_idx) continue;
        COMPILE_PASCAL(i);
    }
    if (startup_idx >= 0) COMPILE_PASCAL(startup_idx);

    int resolved = 0, unresolved = 0, resolved_refs = 0, unresolved_refs = 0;
    for (int i = 0; i < num_targets; i++) {
        if (targets[i].defined) { resolved++; resolved_refs += targets[i].refs; }
        else { unresolved++; unresolved_refs += targets[i].refs; }
    }

    printf("Files compiled:     %d\n", total);
    printf("Total code bytes:   %d (%.1f KB)\n", total_code, total_code / 1024.0);
    printf("Total globals:      %d\n", total_globals);
    printf("Shared globals:     %d\n", num_shared_globals);
    printf("Total relocations:  %d\n", total_relocs);
    printf("Unique targets:     %d\n", num_targets);
    printf("  Resolved:         %d symbols → %d refs\n", resolved, resolved_refs);
    printf("  UNRESOLVED:       %d symbols → %d refs\n", unresolved, unresolved_refs);
    printf("  Resolution rate:  %.1f%% symbols, %.1f%% refs\n",
           num_targets > 0 ? 100.0 * resolved / num_targets : 0,
           total_relocs > 0 ? 100.0 * resolved_refs / total_relocs : 0);

    /* Top 20 unresolved */
    printf("\nTop 20 unresolved symbols:\n");
    bool used[MAX_TARGETS]; memset(used, 0, sizeof(used));
    for (int rank = 0; rank < 20; rank++) {
        int best = -1, best_c = 0;
        for (int i = 0; i < num_targets; i++) {
            if (used[i] || targets[i].defined) continue;
            if (targets[i].refs > best_c) { best = i; best_c = targets[i].refs; }
        }
        if (best < 0) break;
        used[best] = true;
        printf("  %4d refs  %s\n", targets[best].refs, targets[best].name);
    }
    printf("\n");
}

/* ========================================================================
 * Stage 3: Assembler Audit
 * ======================================================================== */

static void audit_asm(source_file_t *files, int num_files, const char *root) {
    printf("========================================\n");
    printf("STAGE 3: ASSEMBLER\n");
    printf("========================================\n\n");

    int total = 0, ok = 0, fail = 0, total_errors = 0;
    int total_code = 0, total_defs = 0, total_procs = 0;

    for (int i = 0; i < num_files; i++) {
        if (!files[i].is_assembly) continue;
        total++;

        asm68k_t *as = calloc(1, sizeof(asm68k_t));
        asm68k_init(as);

        char *slash = strrchr(files[i].path, '/');
        if (slash) {
            char dir[256];
            size_t len = (size_t)(slash - files[i].path);
            if (len >= sizeof(dir)) len = sizeof(dir) - 1;
            memcpy(dir, files[i].path, len); dir[len] = '\0';
            asm68k_set_base_dir(as, dir);
        }
        char inc[512];
        snprintf(inc, sizeof(inc), "%s/LISA_OS/LIBS", root);
        asm68k_add_include_path(as, inc);
        snprintf(inc, sizeof(inc), "%s/LISA_OS/OS", root);
        asm68k_add_include_path(as, inc);

        bool aok = asm68k_assemble_file(as, files[i].path);

        uint32_t code_bytes = 0;
        for (int s = 0; s < as->num_sections; s++)
            code_bytes += as->sections[s].size;

        if (aok) { ok++; total_code += code_bytes; }
        else {
            fail++; total_errors += as->num_errors;
            fprintf(stderr, "ASM FAIL: %s (%d errors)\n",
                    basename_of(files[i].path), as->num_errors);
            int show = as->num_errors < 3 ? as->num_errors : 3;
            for (int e = 0; e < show; e++)
                fprintf(stderr, "  %s\n", as->errors[e].message);
        }

        for (int s = 0; s < as->num_symbols; s++) {
            if (as->symbols[s].exported) total_defs++;
            if (as->symbols[s].type == SYM_PROC || as->symbols[s].type == SYM_FUNC) total_procs++;
        }

        asm68k_free(as); free(as);
    }

    printf("Assembly files:    %d\n", total);
    printf("Assemble OK:       %d (%.1f%%)\n", ok, total ? 100.0 * ok / total : 0);
    printf("Assemble FAIL:     %d (%.1f%%)\n", fail, total ? 100.0 * fail / total : 0);
    printf("Total errors:      %d\n", total_errors);
    printf("Total code bytes:  %d (%.1f KB)\n", total_code, total_code / 1024.0);
    printf("Total .DEF exports: %d\n", total_defs);
    printf("Total .PROC/.FUNC: %d\n\n", total_procs);
}

/* ========================================================================
 * Stage 4: Linker Audit (full pipeline)
 * ======================================================================== */

/* Set source_root on parser for {$I} include resolution */
static void set_parser_source_root(parser_t *p) {
    const char *marker = strcasestr(p->lex.filename, "/LISA_OS/");
    if (marker) {
        size_t rlen = (size_t)(marker - p->lex.filename);
        if (rlen < sizeof(p->lex.source_root)) {
            memcpy(p->lex.source_root, p->lex.filename, rlen);
            p->lex.source_root[rlen] = '\0';
        }
    }
}

/* ========================================================================
 * File sorting: units before fragments
 * ======================================================================== */

/* Extract a sort key from a filename that puts base units before fragments.
 * "libtk-UABC.TEXt" → "libtk-uabc" (no digit suffix)
 * "LIBTK-UABC2.TEXT" → "libtk-uabc2" (has digit suffix, sorts after)
 * Case-insensitive. */
static int file_priority(const char *path) {
    /* Priority: 0 = GLOBAL/DEFS/SYSCALL, 1 = PRIM, 2 = everything else */
    if (strcasestr(path, "GLOBAL") || strcasestr(path, "DEFS") ||
        strcasestr(path, "SYSCALL")) return 0;
    if (strcasestr(path, "PRIM")) return 1;
    return 2;
}

static int compare_source_files(const void *a, const void *b) {
    const source_file_t *fa = (const source_file_t *)a;
    const source_file_t *fb = (const source_file_t *)b;
    int pa = file_priority(fa->path);
    int pb = file_priority(fb->path);
    if (pa != pb) return pa - pb;
    return strcasecmp(fa->path, fb->path);
}

/* ========================================================================
 * Main
 * ======================================================================== */

int main(int argc, char *argv[]) {
    if (argc < 2) {
        fprintf(stderr, "Usage: audit_toolchain <Lisa_Source_root> [parser|codegen|asm]\n");
        return 1;
    }

    const char *root = argv[1];
    const char *stage = (argc > 2) ? argv[2] : "all";

    char subdir[512];
    snprintf(subdir, sizeof(subdir), "%s/LISA_OS", root);

    source_file_t *files = calloc(2048, sizeof(source_file_t));
    int num_files = find_source_files(subdir, files, 2048);

    /* Sort Pascal files: base units before numbered fragments.
     * e.g., libtk-UABC.TEXt before LIBTK-UABC2.TEXT
     * This ensures types defined in UNIT INTERFACE are available
     * when compiling continuation fragments. */
    qsort(files, num_files, sizeof(source_file_t), compare_source_files);

    int n_pascal = 0, n_asm = 0;
    for (int i = 0; i < num_files; i++) {
        if (files[i].is_assembly) n_asm++; else n_pascal++;
    }

    printf("========================================\n");
    printf("TOOLCHAIN AUDIT\n");
    printf("========================================\n");
    printf("Source: %s\n", root);
    printf("Files:  %d total (%d Pascal, %d Assembly)\n\n", num_files, n_pascal, n_asm);

    bool all = (strcmp(stage, "all") == 0);

    if (all || strcmp(stage, "parser") == 0)
        audit_parser(files, num_files);

    if (all || strcmp(stage, "codegen") == 0)
        audit_codegen(files, num_files);

    if (all || strcmp(stage, "asm") == 0)
        audit_asm(files, num_files, root);


    free(files);
    return 0;
}

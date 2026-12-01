/*
 * LisaEm Toolchain — Linker
 *
 * Links multiple .OBJ files into a single executable or library.
 * Resolves symbols across modules and applies relocations.
 */

#include "linker.h"
#include "pascal_codegen.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <stdarg.h>

/* ========================================================================
 * Helpers
 * ======================================================================== */

static void link_error(linker_t *lk, const char *fmt, ...) {
    if (lk->num_errors >= 100) return;
    va_list args;
    va_start(args, fmt);
    vsnprintf(lk->errors[lk->num_errors], 256, fmt, args);
    va_end(args);
    fprintf(stderr, "linker: %s\n", lk->errors[lk->num_errors]);
    lk->num_errors++;
}

static bool str_eq_nocase(const char *a, const char *b) {
    while (*a && *b) {
        if (toupper((unsigned char)*a) != toupper((unsigned char)*b)) return false;
        a++; b++;
    }
    return *a == *b;
}

/* ========================================================================
 * Symbol table
 * ======================================================================== */

static int find_global_symbol(linker_t *lk, const char *name) {
    /* Exact match (case-insensitive), preferring ENTRY over EXTERN */
    int extern_match = -1;
    for (int i = 0; i < lk->num_symbols; i++) {
        if (str_eq_nocase(lk->symbols[i].name, name)) {
            if (lk->symbols[i].type == LSYM_ENTRY)
                return i;  /* ENTRY always wins */
            if (extern_match < 0)
                extern_match = i;  /* Remember first EXTERN match */
        }
    }
    /* P128k: dot-mangled names are private to the module that emitted
     * them (nested Pascal procedures use `Parent.Child` mangling to
     * disambiguate same-named nested procs across different parents,
     * e.g. MAKE_DATASEG.Recover vs Get_Resources.Recover). Such names
     * must only match via EXACT strcasecmp — never via the 8-char
     * prefix fallback below, which would prefix-match them against
     * the parent's unmangled entry (e.g. "Get_Resources.Recover" would
     * LCP-match "Get_Resources" and steal the resolution). If exact
     * match above failed for a dot-mangled name, the reference is
     * genuinely unresolvable; return -1. */
    if (strchr(name, '.') != NULL) return -1;

    /* 8-char prefix match — Lisa assembler truncates symbols to 8 significant
     * characters. Apple's rule: two identifiers are the same iff their
     * first-8-char truncations are equal. Short names (< 8 chars) are
     * only equal to other names via exact strcasecmp — never to a longer
     * name's first-N-char prefix.
     *
     * P102b: when multiple ENTRY symbols share the first 8 chars with the
     * reference (e.g. STARTUP calls INIT_TWIGGGLOB which 8-prefix-matches
     * BOTH INIT_TWIGGLOB and INIT_TWIG_TABLE), pick the one whose full
     * name has the longest case-insensitive common prefix with the
     * reference. INIT_TWIGGGLOB shares 10 chars with INIT_TWIGGLOB but
     * only 9 with INIT_TWIG_TABLE, so the Pascal proc wins over the asm.
     *
     * P102c: require BOTH the reference and the candidate to be >= 8
     * chars before the prefix match applies. Without this, a WITH-field
     * identifier like `Dimcont` (7 chars, appearing in SET_PREFERENCES'
     * `SETDIMCONTRAST(DimConert(Dimcont))`) LCP-matches `DimContrast`
     * (11 chars, a LIBHW global) — which injects a spurious JSR into
     * the compiled call site and corrupts the sysglobal free list
     * downstream. `Dimcont` is NOT the 8-char-significance sibling of
     * `DimContrast` (7 vs 8 significant chars — Apple would treat them
     * as distinct identifiers). */
    size_t len = strlen(name);
    if (len >= 8) {
        int best_i = -1;
        size_t best_lcp = 0;
        for (int i = 0; i < lk->num_symbols; i++) {
            if (lk->symbols[i].type != LSYM_ENTRY) continue;
            if (strlen(lk->symbols[i].name) < 8) continue;
            if (strncasecmp(lk->symbols[i].name, name, 8) != 0) continue;
            const char *a = lk->symbols[i].name;
            const char *b = name;
            size_t lcp = 0;
            while (a[lcp] && b[lcp] &&
                   toupper((unsigned char)a[lcp]) == toupper((unsigned char)b[lcp]))
                lcp++;
            if (best_i < 0 || lcp > best_lcp) { best_i = i; best_lcp = lcp; }
        }
        if (best_i >= 0) return best_i;
    }
    /* Lisa Pascal compiler intrinsic name mappings.
     * The compiler emits human-readable names but the runtime uses
     * mangled %_ prefixed names. */
    static const struct { const char *from; const char *to; } name_map[] = {
        /* Compiler intrinsics → runtime */
        {"InClass",   "%_InObCN"},
        {"HALT",      "%_HALT"},
        {"WRITELN",   "%_WriteLn"},
        {"READLN",    "%_ReadLn"},
        {"NEW",       "%_New"},
        {"DISPOSE",   "%_Dispose"},
        /* FPLIB 3-operand extended wrappers → NEWFPSUB 2-operand */
        {"fpaddx",    "%f_ADD"},
        {"fpsubx",    "%f_SUB"},
        {"fpmulx",    "%f_MUL"},
        {"fpdivx",    "%f_DIV"},
        {"fpcomx",    "%f_EQ"},
        {"fpmovex",   "FP68K"},     /* move extended via FP dispatch */
        {"fpnegx",    "%f_neg"},
        {"fpabsx",    "%f_abs"},
        {"fpremx",    "FP68K"},     /* remainder via FP dispatch */
        {"fpintx",    "FP68K"},     /* integral part via FP dispatch */
        {"fpsqrtx",   "%_SQRT"},
        /* FPLIB register-based ops (no args, operate on fpcb) */
        {"fpadd",     "%f_ADD"},
        {"fpmul",     "%f_MUL"},
        {"fpdiv",     "%f_DIV"},
        {"fpint",     "FP68K"},
        {"fpsqrt",    "%_SQRT"},
        /* FPLIB move/convert functions */
        {"xmovefp",   "FP68K"},     /* extended → FP register */
        {"xmovefp1",  "FP68K"},     /* extended → FP1 register */
        {"smovex",    "FP68K"},     /* single → extended */
        {"wmovex",    "%I_FLT"},    /* integer → extended (float int) */
        {"dmovex",    "FP68K"},     /* double → extended */
        {"cmovefp",   "FP68K"},     /* BCD → FP register */
        {"xmoves",    "FP68K"},     /* extended → single */
        {"xmovew",    "%_trunc"},   /* extended → integer (truncate) */
        {"xmoved",    "FP68K"},     /* extended → double */
        {"xmovel",    "%_trunc"},   /* extended → longint */
        {"wmovefp1",  "FP68K"},     /* integer → FP1 */
        {"fpmoved",   "FP68K"},     /* FP0 → double */
        /* FPLIB internal helpers */
        {"fp%normalize",  "FP68K"},
        {"fp%cnormalize", "FP68K"},
        {"fp%execute",    "FP68K"},
        {"fp%hex",        "FP68K"},
        {"fp%i64",        "FP68K"},
        {"i64neg",        "%f_neg"},
        {"f32_minus",     "%f_neg"},
        {"f32_kind",      "FP68K"},
        {"f32_integral",  "FP68K"},
        {"f32_fraction",  "FP68K"},
        {"x80_break",     "FP68K"},
        {"x80_integral",  "FP68K"},
        {"x80%paddr",     "FP68K"},
        {"x80%todec",     "FP68K"},
        {"x48%todec",     "FP68K"},
        {"str2dec",       "FP68K"},
        /* X48 internal arithmetic (48-bit packed decimal) */
        {"x%pot",     "FP68K"},
        {"x%int",     "FP68K"},
        {"x%tos",     "FP68K"},
        {"x%sto",     "FP68K"},
        {"x%mul",     "FP68K"},
        {"x%div",     "FP68K"},
        {"x%dec",     "FP68K"},
        {"x%comp",    "FP68K"},
        /* MATHLIB fetch/store helpers */
        {"afetch",    "FP68K"},
        {"bfetch",    "FP68K"},
        {"xfetch",    "FP68K"},
        {"xstore",    "FP68K"},
        {"bstore",    "FP68K"},
        {"rstore",    "FP68K"},
        {"payment",   "FP68K"},     /* financial function */
        /* Math functions */
        {"SINx",      "%_SIN"},
        {"COSx",      "%_COS"},
        {"EXPx",      "%_EXP"},
        {"LNx",       "%_LN"},
        {"ATANx",     "%_ATAN"},
        {NULL, NULL}
    };
    for (int m = 0; name_map[m].from; m++) {
        if (strcasecmp(name, name_map[m].from) == 0) {
            int mapped = find_global_symbol(lk, name_map[m].to);
            if (mapped >= 0 && lk->symbols[mapped].type == LSYM_ENTRY)
                return mapped;
        }
    }

    /* Clascal method match: "AddImage" → "TDialogImage.AddImage"
     * When a method call uses just the method name, try to find an ENTRY
     * whose name ends with ".MethodName" */
    if (len >= 3) {
        char suffix[70];
        snprintf(suffix, sizeof(suffix), ".%s", name);
        size_t slen = strlen(suffix);
        int method_match = -1;
        for (int i = 0; i < lk->num_symbols; i++) {
            if (lk->symbols[i].type != LSYM_ENTRY) continue;
            size_t symlen = strlen(lk->symbols[i].name);
            if (symlen > slen &&
                strncasecmp(lk->symbols[i].name + symlen - slen, suffix, slen) == 0) {
                method_match = i;
                break;  /* Take first match — imperfect but functional */
            }
        }
        if (method_match >= 0) return method_match;
    }
    return extern_match;  /* Fall back to EXTERN if no ENTRY found */
}

/* Strict lookup: exact case-insensitive match only. Used for add_global_symbol
 * to avoid the 8-char prefix / method suffix heuristics destroying symbols. */
static int find_global_symbol_exact(linker_t *lk, const char *name) {
    int extern_match = -1;
    for (int i = 0; i < lk->num_symbols; i++) {
        if (str_eq_nocase(lk->symbols[i].name, name)) {
            if (lk->symbols[i].type == LSYM_ENTRY)
                return i;
            if (extern_match < 0)
                extern_match = i;
        }
    }
    return extern_match;
}

static int add_global_symbol(linker_t *lk, const char *name, link_sym_type_t type,
                              int32_t value, int module_idx) {
    int existing = find_global_symbol_exact(lk, name);
    if (existing >= 0) {
        /* Duplicate symbol handling: first ENTRY wins.
         * DRIVERASM exports thunks (GETSPACE, SYSTEM_ERROR, etc.) that
         * read the driver jump table at $210 and indirect through it.
         * The real implementations are in Pascal units compiled earlier.
         * If we let DRIVERASM's thunks overwrite the real implementations,
         * any call before INIT_JTDRIVER populates $210 will crash. */
        if (type == LSYM_ENTRY) {
            if (lk->symbols[existing].type != LSYM_ENTRY) {
                /* Promote EXTERN to ENTRY */
                lk->symbols[existing].type = LSYM_ENTRY;
                lk->symbols[existing].value = value;
                lk->symbols[existing].module_idx = module_idx;
            } else {
                /* Both ENTRY.
                 *
                 * Priority rules:
                 *
                 * 1. A built-in stub (module_idx == -1) is a fallback for
                 *    symbols that have no real implementation in source.
                 *    It must ALWAYS yield to a real module providing the
                 *    symbol — otherwise QuickDraw's MoveTo / SetPort /
                 *    DrawString etc. all stay stuck on the stub and every
                 *    caller reports unresolved in Phase 3 (the stub has
                 *    no module to take a base address from in Phase 2).
                 *
                 * 2. DRIVERASM thunks (GETSPACE, INTSOFF, ...) indirect
                 *    through the driver jump table at $210. Real Pascal
                 *    implementations compiled earlier must not be shadowed
                 *    by these thunks, so any non-DRIVERASM entry replaces
                 *    a DRIVERASM one.
                 *
                 * 3. LOADER.TEXT is the bootloader. It defines helper
                 *    routines (SETMMU, TERMINATE, RANGEERR, BGETSPACE…)
                 *    with signatures that differ from the kernel's.
                 *    STARTUP.TEXT re-declares SETMMU with the kernel's
                 *    5-param signature, and kernel callers pass 5 args.
                 *    We skip LOADER's BOOTINIT entirely in emulation, so
                 *    LOADER's routines should never win collision — let
                 *    any non-LOADER entry replace a LOADER one.
                 *
                 * 4. Otherwise: first non-DRIVERASM, non-stub, non-LOADER
                 *    ENTRY wins.
                 */
                int ex_mod = lk->symbols[existing].module_idx;
                bool existing_is_stub = (ex_mod < 0);
                bool new_is_real      = (module_idx >= 0);
                bool existing_is_driverasm = false;
                bool new_is_driverasm = false;
                bool existing_is_loader = false;
                bool new_is_loader = false;
                if (ex_mod >= 0 && ex_mod < lk->num_modules) {
                    existing_is_driverasm = (strcasestr(lk->modules[ex_mod]->filename, "DRIVERASM") != NULL);
                    existing_is_loader    = (strcasestr(lk->modules[ex_mod]->filename, "LOADER")    != NULL);
                }
                if (module_idx >= 0 && module_idx < lk->num_modules) {
                    new_is_driverasm = (strcasestr(lk->modules[module_idx]->filename, "DRIVERASM") != NULL);
                    new_is_loader    = (strcasestr(lk->modules[module_idx]->filename, "LOADER")    != NULL);
                }

                if (existing_is_stub && new_is_real) {
                    lk->symbols[existing].value = value;
                    lk->symbols[existing].module_idx = module_idx;
                } else if (existing_is_driverasm && !new_is_driverasm) {
                    lk->symbols[existing].value = value;
                    lk->symbols[existing].module_idx = module_idx;
                } else if (existing_is_loader && !new_is_loader) {
                    lk->symbols[existing].value = value;
                    lk->symbols[existing].module_idx = module_idx;
                }
                /* else: keep existing. */
            }
        }
        return existing;
    }

    if (lk->num_symbols >= LINK_MAX_SYMBOLS) {
        link_error(lk, "symbol table full");
        return -1;
    }

    int idx = lk->num_symbols++;
    strncpy(lk->symbols[idx].name, name, 63);
    lk->symbols[idx].type = type;
    lk->symbols[idx].value = value;
    lk->symbols[idx].module_idx = module_idx;
    lk->symbols[idx].resolved = false;  /* Phase 2 resolves kernel module symbols */
    return idx;
}

/* ========================================================================
 * OBJ file loading
 * ======================================================================== */

/* Load directly from codegen output */
bool linker_load_codegen(linker_t *lk, const char *name,
                         const uint8_t *code, uint32_t code_size,
                         const void *sym_data, int num_symbols,
                         const void *rel_data, int num_relocs) {
    link_module_t *mod = calloc(1, sizeof(link_module_t));
    if (!mod) return false;
    mod->program_entry_off = -1;

    mod->is_kernel = true;  /* Default: include in output. Caller can override. */
    strncpy(mod->name, name, sizeof(mod->name) - 1);
    strncpy(mod->filename, name, sizeof(mod->filename) - 1);

    /* Copy code */
    mod->code = malloc(code_size);
    if (mod->code && code_size > 0) {
        memcpy(mod->code, code, code_size);
        mod->code_size = code_size;
    }

    /* Copy symbols from codegen format */
    const cg_symbol_t *cg_syms = (const cg_symbol_t *)sym_data;
    for (int i = 0; i < num_symbols && mod->num_symbols < 16384; i++) {
        if (!cg_syms[i].name[0]) continue;
        int si = mod->num_symbols++;
        strncpy(mod->symbols[si].name, cg_syms[i].name, 63);
        mod->symbols[si].type = cg_syms[i].is_external ? 1 : 0;
        mod->symbols[si].is_const = cg_syms[i].is_const ? 1 : 0;
        mod->symbols[si].value = cg_syms[i].offset;
    }

    /* Copy relocations from codegen format */
    const cg_reloc_t *cg_rels = (const cg_reloc_t *)rel_data;
    for (int i = 0; i < num_relocs && mod->num_relocs < 16384; i++) {
        int ri = mod->num_relocs++;
        mod->relocs[ri].offset = cg_rels[i].offset;
        strncpy(mod->relocs[ri].symbol, cg_rels[i].symbol, 63);
        mod->relocs[ri].size = cg_rels[i].size;
        mod->relocs[ri].pc_relative = cg_rels[i].pc_relative;
    }

    if (lk->num_modules >= LINK_MAX_OBJECTS) {
        link_error(lk, "too many modules");
        free(mod->code);
        free(mod);
        return false;
    }

    int mod_idx = lk->num_modules++;
    lk->modules[mod_idx] = mod;

    /* Register symbols */
    for (int i = 0; i < mod->num_symbols; i++) {
        link_sym_type_t st = (mod->symbols[i].type == 1) ? LSYM_EXTERN : LSYM_ENTRY;
        int gidx = add_global_symbol(lk, mod->symbols[i].name, st, mod->symbols[i].value, mod_idx);
        if (gidx >= 0 && mod->symbols[i].is_const)
            lk->symbols[gidx].is_const = true;
    }

    return true;
}

/* ========================================================================
 * Layout and linking
 * ======================================================================== */

/* Module that defines `name`, or -1. Constants and the built-in stubs
 * registered by linker_init have no module. */
static int pic_defining_module(linker_t *lk, const char *name, int *sym_idx) {
    int idx = find_global_symbol(lk, name);
    *sym_idx = idx;
    if (idx < 0) return -1;
    link_symbol_t *sym = &lk->symbols[idx];
    if (sym->type != LSYM_ENTRY || sym->is_const) return -1;
    if (sym->module_idx < 0 || sym->module_idx >= lk->num_modules) return -1;
    return sym->module_idx;
}

static link_piece_t *piece_at(link_module_t *mod, uint32_t offset);

/* The intrinsic library entry `name` (8 significant characters, any case) names, or NULL. */
static const link_import_t *find_import(const linker_t *lk, const char *name) {
    for (int i = 0; i < lk->num_imports; i++) {
        const char *a = lk->imports[i].name;
        int k = 0;
        while (k < 8 && a[k] && name[k] && a[k] == (char)toupper((unsigned char)name[k])) k++;
        if (k == 8 || (a[k] == '\0' && name[k] == '\0')) return &lk->imports[i];
    }
    return NULL;
}

/* Turn the PC-relative JSR/JMP/PEA/LEA whose displacement is at `off` into
 * an intrinsic word with a 24-bit absolute address. The forms are what the
 * handler in INTRINSIC.LIB decodes: $A0 call, $A4 jump, $AC push the
 * address, and for "load the address into An" the long
 * $A8000000 + n<<23 + address/2. */
static bool patch_intrinsic_word(linker_t *lk, link_module_t *mod, uint32_t off, uint32_t address,
                                 const char *symbol) {
    uint16_t op = off >= 2 ? (uint16_t)((mod->code[off - 2] << 8) | mod->code[off - 1]) : 0;
    uint8_t iu;
    if (op == 0x4EBA) iu = 0xA0;            /* JSR -> IUJSR */
    else if (op == 0x4EFA) iu = 0xA4;       /* JMP -> IUJMP */
    else if (op == 0x487A) iu = 0xAC;       /* PEA -> IUPEA */
    else if ((op & 0xF1FF) == 0x41FA && !(address & 1)) {
        uint32_t word = 0xA8000000u | ((uint32_t)((op >> 9) & 7) << 23) | (address >> 1);   /* LEA -> IULEA */
        mod->code[off - 2] = (uint8_t)(word >> 24);
        mod->code[off - 1] = (uint8_t)(word >> 16);
        mod->code[off]     = (uint8_t)(word >> 8);
        mod->code[off + 1] = (uint8_t)word;
        return true;
    } else {
        link_error(lk, "%s+$%X: opcode $%04X cannot refer to '%s' in an intrinsic segment",
                   mod->name, off, op, symbol);
        return false;
    }
    mod->code[off - 2] = iu;
    mod->code[off - 1] = (uint8_t)(address >> 16);
    mod->code[off]     = (uint8_t)(address >> 8);
    mod->code[off + 1] = (uint8_t)address;
    return true;
}

/* The piece that defines a relocation's symbol; reports unresolved names. */
static link_piece_t *pic_reloc_target(linker_t *lk, link_module_t *from, int r,
                                      link_module_t **def_mod, int *sym_idx) {
    const char *name = from->relocs[r].symbol;
    int def = pic_defining_module(lk, name, sym_idx);
    if (def < 0) {
        if (!find_import(lk, name))
            link_error(lk, "%s+$%X: unresolved external '%s'", from->name, from->relocs[r].offset, name);
        return NULL;
    }
    link_module_t *mod = lk->modules[def];
    /* An empty module has an address and nothing to keep alive. */
    if (mod->code_size == 0) return NULL;
    link_piece_t *p = piece_at(mod, (uint32_t)lk->symbols[*sym_idx].value);
    if (!p) {
        link_error(lk, "%s+$%X: '%s' is outside the code of %s",
                   from->name, from->relocs[r].offset, name, mod->name);
        return NULL;
    }
    *def_mod = mod;
    return p;
}

static bool linker_link_pic(linker_t *lk) {
    /* A module nobody split is one piece. */
    int total_pieces = 0;
    for (int i = 0; i < lk->num_modules; i++) {
        link_module_t *mod = lk->modules[i];
        if (!mod->pieces && mod->code_size > 0 && !linker_set_module_pieces(lk, i, NULL, 0)) return false;
        for (int k = 0; k < mod->num_pieces; k++) mod->pieces[k].live = false;
        total_pieces += mod->num_pieces;
    }
    link_piece_t **work = calloc((size_t)total_pieces + 1, sizeof(*work));
    link_module_t **work_mod = calloc((size_t)total_pieces + 1, sizeof(*work_mod));
    if (!work || !work_mod) {
        link_error(lk, "out of memory");
        free(work); free(work_mod);
        return false;
    }
    int nwork = 0;
#define PIC_PUSH(m, p) do { \
        if (!(p)->live) { (p)->live = true; work[nwork] = (p); work_mod[nwork] = (m); nwork++; } \
    } while (0)

    /* Roots: the entry (first code of module 0), plus the main program.
     * Apple's linker keeps the PROGRAM even though a driver is never
     * entered through it, and drops every routine nothing references. */
    int program = -1;
    if (lk->num_modules > 0 && lk->modules[0]->num_pieces > 0)
        PIC_PUSH(lk->modules[0], &lk->modules[0]->pieces[0]);
    for (int i = 0; i < lk->num_modules; i++) {
        link_module_t *mod = lk->modules[i];
        if (!mod->is_program) continue;
        if (program >= 0) link_error(lk, "more than one main program");
        program = i;
        for (int k = 0; k < mod->num_pieces; k++) PIC_PUSH(mod, &mod->pieces[k]);
    }
    if (program < 0) link_error(lk, "no main program (PROGRAM module) to link");
    while (nwork > 0) {
        nwork--;
        link_piece_t *p = work[nwork];
        link_module_t *mod = work_mod[nwork];
        for (int r = 0; r < mod->num_relocs; r++) {
            uint32_t off = mod->relocs[r].offset;
            if (off < p->start || off >= p->end) continue;
            if (!mod->relocs[r].pc_relative) {
                link_error(lk, "%s+$%X: absolute reference to '%s' in a position-independent link",
                           mod->name, off, mod->relocs[r].symbol);
                continue;
            }
            link_module_t *dm;
            int sym_idx;
            link_piece_t *t = pic_reloc_target(lk, mod, r, &dm, &sym_idx);
            if (t) PIC_PUSH(dm, t);
        }
    }
#undef PIC_PUSH
    free(work);
    free(work_mod);

    uint32_t addr = 0;
    fprintf(stderr, "=== MODULE MAP (position-independent) ===\n");
    for (int i = 0; i < lk->num_modules; i++) {
        link_module_t *mod = lk->modules[i];
        uint32_t live_bytes = 0, dead_bytes = 0, first = addr;
        for (int k = 0; k < mod->num_pieces; k++) {
            link_piece_t *p = &mod->pieces[k];
            if (!p->live) { dead_bytes += p->end - p->start; continue; }
            if (live_bytes == 0) first = addr;
            p->addr = addr;
            addr += (p->end - p->start + 1) & ~1u;
            live_bytes += p->end - p->start;
        }
        mod->is_kernel = live_bytes > 0;
        mod->base_addr = mod->code_size == 0 ? addr : first;
        if (live_bytes > 0)
            fprintf(stderr, "  $%06X-$%06X (%6u bytes, %u unreferenced) %s\n", first, addr - 1,
                    live_bytes, dead_bytes, mod->name);
        else
            fprintf(stderr, "  (unreferenced, not linked: %u bytes) %s\n", mod->code_size, mod->name);
    }
    fprintf(stderr, "=== END MODULE MAP (total $%X = %u bytes) ===\n", addr, addr);

    for (int i = 0; i < lk->num_symbols; i++) {
        link_symbol_t *sym = &lk->symbols[i];
        if (sym->type != LSYM_ENTRY || sym->is_const || sym->module_idx < 0 ||
            sym->module_idx >= lk->num_modules)
            continue;
        if (lk->modules[sym->module_idx]->code_size == 0) {
            sym->value = (int32_t)lk->modules[sym->module_idx]->base_addr;
            sym->resolved = true;
            continue;
        }
        link_piece_t *p = piece_at(lk->modules[sym->module_idx], (uint32_t)sym->value);
        if (!p || !p->live) continue;
        sym->value = (int32_t)(p->addr + ((uint32_t)sym->value - p->start));
        sym->resolved = true;
    }

    int out_of_range = 0;
    for (int m = 0; m < lk->num_modules && lk->num_errors == 0; m++) {
        link_module_t *mod = lk->modules[m];
        for (int r = 0; r < mod->num_relocs; r++) {
            uint32_t offset = mod->relocs[r].offset;
            link_piece_t *p = piece_at(mod, offset);
            if (!p || !p->live) continue;
            int sym_idx;
            if (pic_defining_module(lk, mod->relocs[r].symbol, &sym_idx) < 0) {
                const link_import_t *imp = find_import(lk, mod->relocs[r].symbol);
                if (imp && mod->relocs[r].size == 2 && offset + 2 <= p->end &&
                    patch_intrinsic_word(lk, mod, offset, imp->address, mod->relocs[r].symbol))
                    lk->imports_used++;
                continue;
            }
            if (mod->relocs[r].size != 2 || offset + 2 > p->end) {
                link_error(lk, "%s+$%X: PC-relative reference to '%s' must be a 16-bit field inside the routine",
                           mod->name, offset, mod->relocs[r].symbol);
                continue;
            }
            int32_t disp = lk->symbols[sym_idx].value - (int32_t)(p->addr + (offset - p->start));
            if (disp < -32768 || disp > 32767) {
                if (out_of_range++ < 5)
                    fprintf(stderr, "linker: %s+$%X: '%s' is %d bytes away, out of 16-bit PC-relative range\n",
                            mod->name, offset, mod->relocs[r].symbol, disp);
                continue;
            }
            mod->code[offset]     = (uint8_t)((disp >> 8) & 0xFF);
            mod->code[offset + 1] = (uint8_t)(disp & 0xFF);
        }
    }

    if (out_of_range > 0)
        link_error(lk, "%d references are out of 16-bit PC-relative range: "
                   "this code does not fit one segment", out_of_range);
    if (lk->num_errors > 0) return false;

    lk->output = calloc(1, addr ? addr : 1);
    if (!lk->output) {
        link_error(lk, "cannot allocate %u bytes for output", addr);
        return false;
    }
    lk->output_size = addr;
    lk->output_capacity = addr;
    for (int i = 0; i < lk->num_modules; i++) {
        link_module_t *mod = lk->modules[i];
        for (int k = 0; k < mod->num_pieces; k++) {
            link_piece_t *p = &mod->pieces[k];
            if (p->live) memcpy(lk->output + p->addr, mod->code + p->start, p->end - p->start);
        }
    }
    lk->segments[0].size = addr;
    /* Without a recorded entry the program module is nothing but its body. */
    link_module_t *pm = lk->modules[program];
    lk->program_entry = pm->base_addr;
    if (pm->program_entry_off >= 0) {
        link_piece_t *ep = piece_at(pm, (uint32_t)pm->program_entry_off);
        if (!ep) { link_error(lk, "%s: main program entry is outside the module's code", pm->name); return false; }
        lk->program_entry = ep->addr + ((uint32_t)pm->program_entry_off - ep->start);
    }
    return true;
}

/* ========================================================================
 * Segmented position-independent link (Apple's system.os layout)
 * ======================================================================== */

bool linker_set_module_pieces(linker_t *lk, int mod_idx, const link_piece_t *pieces, int num_pieces) {
    if (mod_idx < 0 || mod_idx >= lk->num_modules) {
        link_error(lk, "linker_set_module_pieces: no module %d", mod_idx);
        return false;
    }
    link_module_t *mod = lk->modules[mod_idx];
    /* Worst case: a blank gap before every range and one after the last. */
    link_piece_t *out = calloc((size_t)num_pieces * 2 + 1, sizeof(link_piece_t));
    if (!out) { link_error(lk, "out of memory"); return false; }
    int n = 0;
    uint32_t at = 0;
    for (int i = 0; i < num_pieces; i++) {
        if (pieces[i].start < at || pieces[i].end < pieces[i].start || pieces[i].end > mod->code_size ||
            (pieces[i].start & 1)) {
            link_error(lk, "%s: bad code range $%X-$%X", mod->name, pieces[i].start, pieces[i].end);
            free(out);
            return false;
        }
        if (pieces[i].start > at) {
            out[n].start = at;
            out[n].end = pieces[i].start;
            n++;
        }
        if (pieces[i].end > pieces[i].start) out[n++] = pieces[i];
        at = pieces[i].end;
    }
    if (at < mod->code_size) {
        out[n].start = at;
        out[n].end = mod->code_size;
        n++;
    }
    free(mod->pieces);
    mod->pieces = out;
    mod->num_pieces = n;
    return true;
}

int32_t linker_jt_a5_offset(int num_segments, int index) {
    /* 32 bytes of A5 links + $1E0 of intrinsic pointers, then the table:
     * segment count, 12 bytes per segment, descriptor count, 6 per entry. */
    return 0x200 + 2 + 12 * num_segments + 2 + 6 * index;
}

static link_piece_t *piece_at(link_module_t *mod, uint32_t offset) {
    for (int i = 0; i < mod->num_pieces; i++)
        if (offset >= mod->pieces[i].start && offset < mod->pieces[i].end) return &mod->pieces[i];
    return NULL;
}

/* The piece a relocation's target symbol lives in. */
static link_piece_t *seg_reloc_target(linker_t *lk, link_module_t *from, int r,
                                      link_module_t **def_mod, uint32_t *def_off) {
    const char *name = from->relocs[r].symbol;
    int sym_idx;
    int def = pic_defining_module(lk, name, &sym_idx);
    if (def < 0) {
        if (!find_import(lk, name))
            link_error(lk, "%s+$%X: unresolved external '%s'", from->name, from->relocs[r].offset, name);
        return NULL;
    }
    link_module_t *mod = lk->modules[def];
    /* Symbol values are still module offsets until the layout is final. */
    uint32_t off = (uint32_t)lk->symbols[sym_idx].value;
    link_piece_t *p = piece_at(mod, off);
    if (!p) {
        link_error(lk, "%s+$%X: '%s' (%s+$%X) is outside the module's code",
                   from->name, from->relocs[r].offset, name, mod->name, off);
        return NULL;
    }
    *def_mod = mod;
    *def_off = off;
    return p;
}

static int seg_jt_entry(linker_t *lk, int seg, uint32_t offset, int *capacity) {
    for (int i = 0; i < lk->num_jt; i++)
        if (lk->jt[i].seg == seg && lk->jt[i].offset == offset) return i;
    if (lk->num_jt >= *capacity) {
        int cap = *capacity ? *capacity * 2 : 256;
        void *grown = realloc(lk->jt, (size_t)cap * sizeof(lk->jt[0]));
        if (!grown) { link_error(lk, "out of memory"); return -1; }
        lk->jt = grown;
        *capacity = cap;
    }
    lk->jt[lk->num_jt].seg = seg;
    lk->jt[lk->num_jt].offset = offset;
    return lk->num_jt++;
}

static bool linker_link_segmented(linker_t *lk) {
    if (!lk->segment_order) {
        link_error(lk, "segmented link without a segment order");
        return false;
    }
    int program = -1;
    for (int i = 0; i < lk->num_modules; i++) {
        link_module_t *mod = lk->modules[i];
        if (!mod->pieces) {
            link_error(lk, "%s: no segment ranges for a segmented link", mod->name);
            return false;
        }
        if (!mod->is_program) continue;
        if (program >= 0) link_error(lk, "more than one main program");
        program = i;
    }
    if (program < 0) link_error(lk, "no main program (PROGRAM module) to link");
    else if (lk->modules[program]->program_entry_off < 0)
        link_error(lk, "%s: main program has no entry point", lk->modules[program]->name);
    if (lk->num_errors > 0) return false;

    /* Liveness by piece, as Apple's linker drops unreferenced routines. */
    link_piece_t **work = NULL;
    link_module_t **work_mod = NULL;
    int nwork = 0, work_cap = 0;
#define SEG_PUSH(m, p) do { \
        if (!(p)->live) { \
            (p)->live = true; \
            if (nwork >= work_cap) { \
                work_cap = work_cap ? work_cap * 2 : 1024; \
                work = realloc(work, (size_t)work_cap * sizeof(*work)); \
                work_mod = realloc(work_mod, (size_t)work_cap * sizeof(*work_mod)); \
                if (!work || !work_mod) { link_error(lk, "out of memory"); return false; } \
            } \
            work[nwork] = (p); work_mod[nwork] = (m); nwork++; \
        } \
    } while (0)

    link_module_t *pm = lk->modules[program];
    link_piece_t *entry_piece = piece_at(pm, (uint32_t)pm->program_entry_off);
    if (!entry_piece) {
        link_error(lk, "%s: main program entry is outside the module's code", pm->name);
        return false;
    }
    SEG_PUSH(pm, entry_piece);
    while (nwork > 0) {
        nwork--;
        link_piece_t *p = work[nwork];
        link_module_t *mod = work_mod[nwork];
        for (int r = 0; r < mod->num_relocs; r++) {
            uint32_t off = mod->relocs[r].offset;
            if (off < p->start || off >= p->end) continue;
            if (!mod->relocs[r].pc_relative) {
                link_error(lk, "%s+$%X: absolute reference to '%s' in a position-independent link",
                           mod->name, off, mod->relocs[r].symbol);
                continue;
            }
            link_module_t *dm;
            uint32_t doff;
            link_piece_t *t = seg_reloc_target(lk, mod, r, &dm, &doff);
            if (t) SEG_PUSH(dm, t);
        }
    }
#undef SEG_PUSH
    free(work);
    free(work_mod);
    if (lk->num_errors > 0) return false;

    /* Segments in the given order; empty ones are left out. */
    lk->num_out_segs = 0;
    for (int o = 0; lk->segment_order[o]; o++) {
        if (lk->num_out_segs >= LINK_MAX_SEGMENTS) { link_error(lk, "too many segments"); return false; }
        uint32_t size = 0;
        bool used = false;
        for (int m = 0; m < lk->num_modules; m++) {
            link_module_t *mod = lk->modules[m];
            for (int i = 0; i < mod->num_pieces; i++) {
                link_piece_t *p = &mod->pieces[i];
                if (!p->live || strcasecmp(p->seg, lk->segment_order[o]) != 0) continue;
                p->seg_idx = lk->num_out_segs;
                p->addr = size;
                size += (p->end - p->start + 1) & ~1u;
                used = true;
            }
        }
        if (!used) continue;
        snprintf(lk->out_segs[lk->num_out_segs].name, sizeof(lk->out_segs[0].name), "%s", lk->segment_order[o]);
        lk->out_segs[lk->num_out_segs].size = size;
        lk->out_segs[lk->num_out_segs].code = calloc(1, size ? size : 1);
        if (!lk->out_segs[lk->num_out_segs].code) { link_error(lk, "out of memory"); return false; }
        lk->num_out_segs++;
    }
    for (int m = 0; m < lk->num_modules; m++) {
        link_module_t *mod = lk->modules[m];
        bool any = false;
        for (int i = 0; i < mod->num_pieces; i++) {
            link_piece_t *p = &mod->pieces[i];
            if (!p->live) continue;
            any = true;
            bool known = false;
            for (int o = 0; lk->segment_order[o]; o++)
                if (strcasecmp(p->seg, lk->segment_order[o]) == 0) known = true;
            if (!known)
                link_error(lk, "%s+$%X: segment '%s' is not in the target's segment order",
                           mod->name, p->start, p->seg);
        }
        mod->is_kernel = any;
    }
    if (lk->num_errors > 0) return false;

    /* Entry 0 of the jump table is the main program. */
    int jt_cap = 0;
    lk->num_jt = 0;
    if (seg_jt_entry(lk, entry_piece->seg_idx,
                     entry_piece->addr + ((uint32_t)pm->program_entry_off - entry_piece->start), &jt_cap) != 0)
        return false;

    int out_of_range = 0;
    for (int m = 0; m < lk->num_modules; m++) {
        link_module_t *mod = lk->modules[m];
        for (int r = 0; r < mod->num_relocs; r++) {
            uint32_t off = mod->relocs[r].offset;
            link_piece_t *p = piece_at(mod, off);
            if (!p || !p->live) continue;
            if (mod->relocs[r].size != 2 || off < 2 || off + 2 > p->end) {
                link_error(lk, "%s+$%X: PC-relative reference to '%s' must be a 16-bit field inside the routine",
                           mod->name, off, mod->relocs[r].symbol);
                continue;
            }
            link_module_t *dm;
            uint32_t doff;
            const link_import_t *imp = find_import(lk, mod->relocs[r].symbol);
            int unused_idx;
            if (imp && pic_defining_module(lk, mod->relocs[r].symbol, &unused_idx) < 0) {
                if (patch_intrinsic_word(lk, mod, off, imp->address, mod->relocs[r].symbol)) lk->imports_used++;
                continue;
            }
            link_piece_t *t = seg_reloc_target(lk, mod, r, &dm, &doff);
            if (!t) continue;
            uint32_t target = t->addr + (doff - t->start);
            int32_t disp;
            if (t->seg_idx == p->seg_idx) {
                disp = (int32_t)target - (int32_t)(p->addr + (off - p->start));
                if (disp < -32768 || disp > 32767) {
                    if (out_of_range++ < 5)
                        fprintf(stderr, "linker: %s+$%X: '%s' is %d bytes away in segment '%s', out of 16-bit PC-relative range\n",
                                mod->name, off, mod->relocs[r].symbol, disp, lk->out_segs[p->seg_idx].name);
                    continue;
                }
            } else {
                /* Another segment: go through the jump table at d16(A5).
                 * Only a call, a jump or taking an address can; a data
                 * read through a jump-table slot would be meaningless. */
                uint16_t op = (uint16_t)((mod->code[off - 2] << 8) | mod->code[off - 1]);
                bool ok = op == 0x4EBA || op == 0x4EFA || op == 0x487A || (op & 0xF1FF) == 0x41FA;
                if (!ok) {
                    link_error(lk, "%s+$%X: opcode $%04X cannot reach '%s' in segment '%s' from segment '%s'",
                               mod->name, off, op, mod->relocs[r].symbol,
                               lk->out_segs[t->seg_idx].name, lk->out_segs[p->seg_idx].name);
                    continue;
                }
                int k = seg_jt_entry(lk, t->seg_idx, target, &jt_cap);
                if (k < 0) continue;
                disp = linker_jt_a5_offset(lk->num_out_segs, k) + lk->jt_a5_extra;
                if (disp > 32767) {
                    link_error(lk, "jump table too large for 16-bit A5 offsets");
                    continue;
                }
                op = (uint16_t)((op & ~0x3Fu) | 0x2D);          /* d16(PC) -> d16(A5) */
                mod->code[off - 2] = (uint8_t)(op >> 8);
                mod->code[off - 1] = (uint8_t)op;
            }
            mod->code[off]     = (uint8_t)((disp >> 8) & 0xFF);
            mod->code[off + 1] = (uint8_t)(disp & 0xFF);
        }
    }
    if (out_of_range > 0)
        link_error(lk, "%d references are out of 16-bit PC-relative range within their segment", out_of_range);
    if (lk->num_errors > 0) return false;

    uint32_t live_bytes = 0, dead_bytes = 0;
    for (int m = 0; m < lk->num_modules; m++) {
        link_module_t *mod = lk->modules[m];
        for (int i = 0; i < mod->num_pieces; i++) {
            link_piece_t *p = &mod->pieces[i];
            if (!p->live) { dead_bytes += p->end - p->start; continue; }
            live_bytes += p->end - p->start;
            memcpy(lk->out_segs[p->seg_idx].code + p->addr, mod->code + p->start, p->end - p->start);
        }
    }

    /* Symbols: value becomes the offset within the symbol's segment. */
    for (int i = 0; i < lk->num_symbols; i++) {
        link_symbol_t *sym = &lk->symbols[i];
        if (sym->type != LSYM_ENTRY || sym->is_const || sym->module_idx < 0 ||
            sym->module_idx >= lk->num_modules)
            continue;
        link_piece_t *p = piece_at(lk->modules[sym->module_idx], (uint32_t)sym->value);
        if (!p || !p->live) continue;
        sym->value = (int32_t)(p->addr + ((uint32_t)sym->value - p->start));
        sym->segment_idx = p->seg_idx;
        sym->resolved = true;
    }

    fprintf(stderr, "=== SEGMENT MAP ===\n");
    for (int i = 0; i < lk->num_out_segs; i++)
        fprintf(stderr, "  %2d %-10s %6u bytes\n", i + 1,
                lk->out_segs[i].name[0] ? lk->out_segs[i].name : "(blank)", lk->out_segs[i].size);
    fprintf(stderr, "=== END SEGMENT MAP (%u bytes linked, %u bytes unreferenced, %d jump-table entries) ===\n",
            live_bytes, dead_bytes, lk->num_jt);
    return true;
}

/* ========================================================================
 * Intrinsic library link
 * ======================================================================== */

bool linker_export_symbol(linker_t *lk, const char *name, bool keep_case) {
    int sym_idx;
    if (pic_defining_module(lk, name, &sym_idx) < 0) return false;
    link_symbol_t *sym = &lk->symbols[sym_idx];
    sym->exported = true;
    memset(sym->link_name, 0, sizeof(sym->link_name));
    for (int i = 0; i < 8 && sym->name[i]; i++)
        sym->link_name[i] = keep_case ? sym->name[i] : (char)toupper((unsigned char)sym->name[i]);
    return true;
}

static int entry_char_rank(char c) {
    if (c == ' ' || c == '\0') return 257;
    if (c == '%') return 256;
    return (unsigned char)c;
}

int linker_entry_name_cmp(const char *a, const char *b) {
    bool a_end = false, b_end = false;
    for (int i = 0; i < 8; i++) {
        char ca = a_end ? ' ' : a[i], cb = b_end ? ' ' : b[i];
        if (ca == '\0') { a_end = true; ca = ' '; }
        if (cb == '\0') { b_end = true; cb = ' '; }
        int d = entry_char_rank(ca) - entry_char_rank(cb);
        if (d != 0) return d;
    }
    return 0;
}

uint32_t linker_shared_seg_address(int number, uint32_t offset) {
    /* The loader copies the CodeBlock's 8 header bytes too. */
    return (uint32_t)number * 0x20000u + 8u + offset;
}

static const char *lib_mapped_segment(const linker_t *lk, const char *seg) {
    for (const char *const *m = lk->segment_map; m && m[0]; m += 2)
        if (strcmp(m[0], seg) == 0) return m[1];
    return seg;
}

static int lib_entry_order(const void *a, const void *b) {
    const link_lib_entry_t *x = a, *y = b;
    if (x->seg != y->seg) return x->seg - y->seg;
    return linker_entry_name_cmp(x->link_name, y->link_name);
}

static link_lib_entry_t *lib_find_entry(linker_t *lk, int seg, uint32_t target) {
    for (int i = 0; i < lk->num_lib_entries; i++)
        if (lk->lib_entries[i].seg == seg && lk->lib_entries[i].target == target) return &lk->lib_entries[i];
    return NULL;
}

static bool lib_add_entry(linker_t *lk, int *capacity, int seg, uint32_t target,
                          const char *link_name) {
    for (int i = 0; i < lk->num_lib_entries; i++) {
        link_lib_entry_t *e = &lk->lib_entries[i];
        if (linker_entry_name_cmp(e->link_name, link_name) != 0) continue;
        if (e->seg == seg && e->target == target) return true;
        link_error(lk, "two entries share the 8-character link name '%.8s'", link_name);
        return false;
    }
    if (lk->num_lib_entries >= *capacity) {
        int cap = *capacity ? *capacity * 2 : 512;
        void *grown = realloc(lk->lib_entries, (size_t)cap * sizeof(lk->lib_entries[0]));
        if (!grown) { link_error(lk, "out of memory"); return false; }
        lk->lib_entries = grown;
        *capacity = cap;
    }
    link_lib_entry_t *e = &lk->lib_entries[lk->num_lib_entries++];
    memset(e, 0, sizeof(*e));
    e->seg = seg;
    e->target = target;
    for (int i = 0; i < 8 && link_name[i]; i++) {
        e->link_name[i] = link_name[i];
        e->user_name[i] = (char)toupper((unsigned char)link_name[i]);
    }
    return true;
}

/* The name Apple's linkmap has for our symbol: its first 8 characters in
 * upper case, without what follows a dot (a nested procedure or a method
 * carries its owner after one). */
static void lib_map_name(const char *symbol, char name[9]) {
    size_t n = 0;
    for (; symbol[n] && symbol[n] != '.' && n < 8; n++) name[n] = (char)toupper((unsigned char)symbol[n]);
    name[n] = '\0';
}

/* The address in Apple's file of the routine at `target` of external
 * segment t->seg_idx: its slot if it is an entry there, else the routine
 * itself, which must be the start of a routine Apple's linkmap names.
 * When the linkmap has several routines of the name in the segment
 * (methods: UT has three FREEs), ours and Apple's are paired in address
 * order, and there must be as many of one as of the other. */
static bool lib_external_address(linker_t *lk, const link_piece_t *t, uint32_t target, const char *symbol,
                                 const link_module_t *from, uint32_t off, uint32_t *address) {
    const char *seg = lk->out_segs[t->seg_idx].name;
    link_lib_entry_t *e = lib_find_entry(lk, t->seg_idx, target);
    char name[9];
    if (e) memcpy(name, e->user_name, 9);
    else lib_map_name(symbol, name);
    /* Where ours stands among our routines of that name in the segment. */
    int ours = 0, before = 0;
    for (int i = 0; !e && i < lk->num_symbols; i++) {
        link_symbol_t *sym = &lk->symbols[i];
        if (sym->type != LSYM_ENTRY || sym->is_const || sym->module_idx < 0 || sym->module_idx >= lk->num_modules)
            continue;
        char other[9];
        lib_map_name(sym->name, other);
        if (strcmp(other, name) != 0) continue;
        link_piece_t *sp = piece_at(lk->modules[sym->module_idx], (uint32_t)sym->value);
        if (!sp || sp->seg_idx != t->seg_idx || lib_find_entry(lk, sp->seg_idx, sp->addr + ((uint32_t)sym->value - sp->start)))
            continue;
        uint32_t at = sp->addr + ((uint32_t)sym->value - sp->start);
        ours++;
        if (at < target) before++;
    }
    const link_extern_t *found = NULL;
    int matches = 0;
    for (int i = 0; i < lk->num_externals; i++) {
        const link_extern_t *x = &lk->externals[i];
        if (x->entry != (e != NULL) || strcmp(x->seg, seg) != 0 || strcmp(x->name, name) != 0) continue;
        bool seen = false;
        for (int k = 0; k < i; k++) {
            const link_extern_t *y = &lk->externals[k];
            if (y->entry == x->entry && strcmp(y->seg, seg) == 0 && strcmp(y->name, name) == 0 && y->address == x->address)
                seen = true;
        }
        if (!seen) matches++;
    }
    if (matches == 1 || (!e && matches > 1 && matches == ours)) {
        /* The one whose address has `before` others of the name below it. */
        for (int i = 0; i < lk->num_externals && !found; i++) {
            const link_extern_t *x = &lk->externals[i];
            if (x->entry != (e != NULL) || strcmp(x->seg, seg) != 0 || strcmp(x->name, name) != 0) continue;
            int below = 0;
            for (int k = 0; k < lk->num_externals; k++) {
                const link_extern_t *y = &lk->externals[k];
                if (y->entry == x->entry && strcmp(y->seg, seg) == 0 && strcmp(y->name, name) == 0 &&
                    y->address < x->address) {
                    bool dup = false;
                    for (int j = 0; j < k; j++)
                        if (lk->externals[j].entry == y->entry && strcmp(lk->externals[j].seg, seg) == 0 &&
                            strcmp(lk->externals[j].name, name) == 0 && lk->externals[j].address == y->address)
                            dup = true;
                    if (!dup) below++;
                }
            }
            if (matches == 1 || below == before) found = x;
        }
    }
    if (!found) {
        link_error(lk, "%s+$%X: '%s' is in segment '%s', which is still Apple's, and Apple's link map has %d "
                   "routines named %s there (we have %d)", from->name, off, symbol, seg, matches, name, ours);
        return false;
    }
    *address = found->address;
    return true;
}

static bool linker_link_intrinsic(linker_t *lk) {
    if (!lk->lib_segments) {
        link_error(lk, "intrinsic library link without a segment list");
        return false;
    }
    for (int i = 0; i < lk->num_modules; i++) {
        link_module_t *mod = lk->modules[i];
        if (mod->is_program) link_error(lk, "%s: a main program cannot be linked into an intrinsic library", mod->name);
        if (!mod->pieces && mod->code_size > 0) link_error(lk, "%s: no segment ranges for a library link", mod->name);
        for (int k = 0; k < mod->num_pieces; k++) {
            link_piece_t *p = &mod->pieces[k];
            p->live = false;
            snprintf(p->seg, sizeof(p->seg), "%s", lib_mapped_segment(lk, p->seg));
        }
    }
    if (lk->num_errors > 0) return false;

    /* Liveness from every exported entry, as Apple's linker drops the
     * modules nothing reaches. */
    link_piece_t **work = NULL;
    link_module_t **work_mod = NULL;
    int nwork = 0, work_cap = 0;
#define LIB_PUSH(m, p) do { \
        if (!(p)->live) { \
            (p)->live = true; \
            if (nwork >= work_cap) { \
                work_cap = work_cap ? work_cap * 2 : 1024; \
                work = realloc(work, (size_t)work_cap * sizeof(*work)); \
                work_mod = realloc(work_mod, (size_t)work_cap * sizeof(*work_mod)); \
                if (!work || !work_mod) { link_error(lk, "out of memory"); return false; } \
            } \
            work[nwork] = (p); work_mod[nwork] = (m); nwork++; \
        } \
    } while (0)
    int num_exports = 0;
    for (int i = 0; i < lk->num_symbols; i++) {
        link_symbol_t *sym = &lk->symbols[i];
        if (!sym->exported) continue;
        link_module_t *mod = lk->modules[sym->module_idx];
        link_piece_t *p = piece_at(mod, (uint32_t)sym->value);
        if (!p) {
            link_error(lk, "exported entry '%s' is outside the code of %s", sym->name, mod->name);
            continue;
        }
        LIB_PUSH(mod, p);
        num_exports++;
    }
    if (num_exports == 0) link_error(lk, "an intrinsic library needs at least one exported entry");
    while (nwork > 0) {
        nwork--;
        link_piece_t *p = work[nwork];
        link_module_t *mod = work_mod[nwork];
        for (int r = 0; r < mod->num_relocs; r++) {
            uint32_t off = mod->relocs[r].offset;
            if (off < p->start || off >= p->end) continue;
            if (!mod->relocs[r].pc_relative) {
                link_error(lk, "%s+$%X: absolute reference to '%s' in a position-independent link",
                           mod->name, off, mod->relocs[r].symbol);
                continue;
            }
            link_module_t *dm;
            uint32_t doff;
            link_piece_t *t = seg_reloc_target(lk, mod, r, &dm, &doff);
            if (t) LIB_PUSH(dm, t);
        }
    }
#undef LIB_PUSH
    free(work);
    free(work_mod);
    if (lk->num_errors > 0) return false;

    /* Which segment each live piece is in. Names are case-sensitive. */
    lk->num_out_segs = 0;
    for (const link_lib_seg_t *g = lk->lib_segments; g->name; g++) {
        if (lk->num_out_segs >= LINK_MAX_SEGMENTS) { link_error(lk, "too many segments"); return false; }
        snprintf(lk->out_segs[lk->num_out_segs].name, sizeof(lk->out_segs[0].name), "%s", g->name);
        lk->out_seg_number[lk->num_out_segs] = g->number;
        lk->out_seg_external[lk->num_out_segs] = false;
        for (const char *const *x = lk->external_segments; x && *x; x++)
            if (strcmp(*x, g->name) == 0) lk->out_seg_external[lk->num_out_segs] = true;
        lk->num_out_segs++;
    }
    for (int m = 0; m < lk->num_modules; m++) {
        link_module_t *mod = lk->modules[m];
        bool any = false;
        for (int i = 0; i < mod->num_pieces; i++) {
            link_piece_t *p = &mod->pieces[i];
            if (!p->live) continue;
            any = true;
            p->seg_idx = -1;
            for (int s = 0; s < lk->num_out_segs; s++)
                if (strcmp(p->seg, lk->out_segs[s].name) == 0) p->seg_idx = s;
            if (p->seg_idx < 0)
                link_error(lk, "%s+$%X: segment '%s' is not one of the library's segments",
                           mod->name, p->start, p->seg);
        }
        mod->is_kernel = any;
    }
    if (lk->num_errors > 0) return false;

    /* Entries: the exported symbols. */
    int entry_cap = 0;
    lk->num_lib_entries = 0;
    for (int i = 0; i < lk->num_symbols; i++) {
        link_symbol_t *sym = &lk->symbols[i];
        if (!sym->exported) continue;
        link_piece_t *p = piece_at(lk->modules[sym->module_idx], (uint32_t)sym->value);
        /* Routine offsets are module offsets until the layout is known. */
        if (!lib_add_entry(lk, &entry_cap, p->seg_idx, (uint32_t)i, sym->link_name)) return false;
    }
    if (lk->num_lib_entries == 0) return false;
    qsort(lk->lib_entries, (size_t)lk->num_lib_entries, sizeof(lk->lib_entries[0]), lib_entry_order);

    /* Layout: each segment is its jump table, then its pieces. */
    bool too_big = false;
    for (int s = 0; s < lk->num_out_segs; s++) {
        uint32_t size = 0;
        for (int i = 0; i < lk->num_lib_entries; i++) {
            if (lk->lib_entries[i].seg != s) continue;
            lk->lib_entries[i].slot = size;
            size += 4;
        }
        for (int m = 0; m < lk->num_modules; m++) {
            link_module_t *mod = lk->modules[m];
            for (int i = 0; i < mod->num_pieces; i++) {
                link_piece_t *p = &mod->pieces[i];
                if (!p->live || p->seg_idx != s) continue;
                p->addr = size;
                size += (p->end - p->start + 1) & ~1u;
            }
        }
        /* The loader keeps a segment's size, header included, in a signed
         * 16-bit integer (LOAD: SegDirEntry.sSegSize); no segment of Apple's
         * libraries exceeds it. */
        if (size + 8 > 32767 && !lk->out_seg_external[s]) {
            link_error(lk, "segment '%s' is %u bytes; a shared segment holds at most 32759", lk->out_segs[s].name, size);
            too_big = true;                     /* go on: the map explains what is too big */
        }
        lk->out_segs[s].size = size;
        lk->out_segs[s].code = calloc(1, size ? size : 1);
        if (!lk->out_segs[s].code) { link_error(lk, "out of memory"); return false; }
    }
    int size_errors = lk->num_errors;
    for (int i = 0; i < lk->num_lib_entries; i++) {
        link_lib_entry_t *e = &lk->lib_entries[i];
        link_symbol_t *sym = &lk->symbols[e->target];
        link_piece_t *p = piece_at(lk->modules[sym->module_idx], (uint32_t)sym->value);
        e->target = p->addr + ((uint32_t)sym->value - p->start);
        int32_t disp = (int32_t)e->target - (int32_t)(e->slot + 2);
        if (lk->out_seg_external[e->seg]) continue;       /* not written */
        if (disp > 32767) {
            link_error(lk, "entry '%.8s' is %d bytes from its jump-table slot", e->link_name, disp);
            continue;
        }
        uint8_t *slot = lk->out_segs[e->seg].code + e->slot;
        slot[0] = 0x4E; slot[1] = 0xFA;
        slot[2] = (uint8_t)(disp >> 8); slot[3] = (uint8_t)disp;
    }
    if (!too_big && lk->num_errors > size_errors) return false;
    size_errors = lk->num_errors;

    int out_of_range = 0;
    for (int m = 0; m < lk->num_modules; m++) {
        link_module_t *mod = lk->modules[m];
        for (int r = 0; r < mod->num_relocs; r++) {
            uint32_t off = mod->relocs[r].offset;
            link_piece_t *p = piece_at(mod, off);
            if (!p || !p->live) continue;
            if (mod->relocs[r].size != 2 || off < 2 || off + 2 > p->end) {
                link_error(lk, "%s+$%X: PC-relative reference to '%s' must be a 16-bit field inside the routine",
                           mod->name, off, mod->relocs[r].symbol);
                continue;
            }
            if (lk->out_seg_external[p->seg_idx]) continue;   /* not written */
            link_module_t *dm;
            uint32_t doff;
            link_piece_t *t = seg_reloc_target(lk, mod, r, &dm, &doff);
            if (!t) {
                /* An entry of another library (the Pascal runtime). */
                const link_import_t *imp = find_import(lk, mod->relocs[r].symbol);
                if (imp && patch_intrinsic_word(lk, mod, off, imp->address, mod->relocs[r].symbol))
                    lk->imports_used++;
                continue;
            }
            uint32_t target = t->addr + (doff - t->start);
            if (lk->out_seg_external[t->seg_idx]) {
                /* Apple's code is still in that segment: its address there. */
                uint32_t address;
                if (lib_external_address(lk, t, target, mod->relocs[r].symbol, mod, off, &address))
                    (void)patch_intrinsic_word(lk, mod, off, address, mod->relocs[r].symbol);
                continue;
            }
            if (t->seg_idx == p->seg_idx) {
                int32_t disp = (int32_t)target - (int32_t)(p->addr + (off - p->start));
                if (disp < -32768 || disp > 32767) {
                    if (out_of_range++ < 5)
                        fprintf(stderr, "linker: %s+$%X: '%s' is %d bytes away in segment '%s', out of 16-bit PC-relative range\n",
                                mod->name, off, mod->relocs[r].symbol, disp, lk->out_segs[p->seg_idx].name);
                    continue;
                }
                mod->code[off]     = (uint8_t)((disp >> 8) & 0xFF);
                mod->code[off + 1] = (uint8_t)(disp & 0xFF);
                continue;
            }
            /* Another segment: an intrinsic call word and the address of
             * the target's jump-table slot replace opcode and displacement. */
            /* An entry is reached through its slot; a routine that is not
             * an entry by its own address (Apple's library calls CLAFail in
             * PASIOLIB from SgPASini with IUJSR $C044BE, not a slot). */
            link_lib_entry_t *e = lib_find_entry(lk, t->seg_idx, target);
            (void)patch_intrinsic_word(lk, mod, off,
                                       linker_shared_seg_address(lk->out_seg_number[t->seg_idx], e ? e->slot : target),
                                       mod->relocs[r].symbol);
        }
    }
    if (out_of_range > 0)
        link_error(lk, "%d references are out of 16-bit PC-relative range within their segment", out_of_range);
    if (lk->num_errors > size_errors) return false;

    uint32_t live_bytes = 0, dead_bytes = 0;
    for (int m = 0; m < lk->num_modules; m++) {
        link_module_t *mod = lk->modules[m];
        for (int i = 0; i < mod->num_pieces; i++) {
            link_piece_t *p = &mod->pieces[i];
            if (!p->live) { dead_bytes += p->end - p->start; continue; }
            live_bytes += p->end - p->start;
            memcpy(lk->out_segs[p->seg_idx].code + p->addr, mod->code + p->start, p->end - p->start);
        }
    }
    for (int i = 0; i < lk->num_symbols; i++) {
        link_symbol_t *sym = &lk->symbols[i];
        if (sym->type != LSYM_ENTRY || sym->is_const || sym->module_idx < 0 ||
            sym->module_idx >= lk->num_modules)
            continue;
        link_piece_t *p = piece_at(lk->modules[sym->module_idx], (uint32_t)sym->value);
        if (!p || !p->live) continue;
        sym->value = (int32_t)(p->addr + ((uint32_t)sym->value - p->start));
        sym->segment_idx = p->seg_idx;
        sym->resolved = true;
    }

    fprintf(stderr, "=== LIBRARY SEGMENT MAP ===\n");
    for (int s = 0; s < lk->num_out_segs; s++) {
        int n = 0;
        for (int i = 0; i < lk->num_lib_entries; i++) n += lk->lib_entries[i].seg == s;
        fprintf(stderr, "  #%-3d %-10s %6u bytes, %d entries\n", lk->out_seg_number[s],
                lk->out_segs[s].name, lk->out_segs[s].size, n);
    }
    fprintf(stderr, "=== END LIBRARY SEGMENT MAP (%u bytes linked, %u bytes unreferenced) ===\n",
            live_bytes, dead_bytes);
    return !too_big;
}

bool linker_write_relink_table(linker_t *lk, const char *filename) {
    FILE *f = fopen(filename, "w");
    if (!f) { link_error(lk, "cannot create '%s'", filename); return false; }
    for (int i = 0; i < lk->num_externals; i++) {
        const link_extern_t *x = &lk->externals[i];
        if (x->entry) continue;
        int seg = -1;
        for (int s = 0; s < lk->num_out_segs; s++)
            if (strcmp(lk->out_segs[s].name, x->seg) == 0) seg = s;
        if (seg < 0 || lk->out_seg_external[seg]) continue;
        /* One routine of that name in Apple's map of the segment, and one in ours. */
        int apple_count = 0, our_count = 0;
        uint32_t ours = 0;
        for (int k = 0; k < lk->num_externals; k++)
            if (!lk->externals[k].entry && strcmp(lk->externals[k].seg, x->seg) == 0 &&
                strcmp(lk->externals[k].name, x->name) == 0)
                apple_count++;
        for (int k = 0; k < lk->num_symbols; k++) {
            const link_symbol_t *sym = &lk->symbols[k];
            if (sym->type != LSYM_ENTRY || !sym->resolved || sym->is_const || sym->segment_idx != seg) continue;
            char name[9];
            size_t n = 0;
            /* A nested procedure is `Name.Parent...`: Apple's map has its own name. */
            for (; sym->name[n] && sym->name[n] != '.' && n < 8; n++) name[n] = (char)toupper((unsigned char)sym->name[n]);
            name[n] = '\0';
            if (strcmp(name, x->name) != 0) continue;
            our_count++;
            ours = linker_shared_seg_address(lk->out_seg_number[seg], (uint32_t)sym->value);
        }
        if (apple_count == 1 && our_count == 1) fprintf(f, "%06X %06X %s\n", x->address, ours, x->name);
    }
    return fclose(f) == 0;
}

bool linker_write_segment_map(linker_t *lk, const char *filename) {
    FILE *f = fopen(filename, "w");
    if (!f) { link_error(lk, "cannot create '%s'", filename); return false; }
    for (int s = 0; s < lk->num_out_segs; s++) {
        fprintf(f, "SEG %d %s %u\n", s + 1, lk->out_segs[s].name, lk->out_segs[s].size);
        for (int i = 0; i < lk->num_symbols; i++) {
            link_symbol_t *sym = &lk->symbols[i];
            if (sym->type != LSYM_ENTRY || !sym->resolved || sym->is_const || sym->module_idx < 0 ||
                sym->segment_idx != s)
                continue;
            fprintf(f, "%d %04X %s\n", s + 1, (uint32_t)sym->value, sym->name);
        }
    }
    for (int i = 0; i < lk->num_jt; i++)
        fprintf(f, "JT %d %d %04X\n", i, lk->jt[i].seg + 1, lk->jt[i].offset);
    return fclose(f) == 0;
}

bool linker_link(linker_t *lk) {
    if (lk->num_modules == 0) {
        link_error(lk, "no modules to link");
        return false;
    }

    if (lk->intrinsic_lib) {
        return linker_link_intrinsic(lk);
    }
    if (lk->segmented) {
        return linker_link_segmented(lk);
    }
    return linker_link_pic(lk);

}

/* ========================================================================
 * Output
 * ======================================================================== */

bool linker_write_binary(linker_t *lk, const char *filename) {
    if (!lk->output || lk->output_size == 0) {
        link_error(lk, "no output to write");
        return false;
    }

    FILE *f = fopen(filename, "wb");
    if (!f) {
        link_error(lk, "cannot create '%s'", filename);
        return false;
    }

    fwrite(lk->output, 1, lk->output_size, f);
    fclose(f);

    /* Also write a sorted symbol map: build/<filename>.map */
    char mapname[512];
    snprintf(mapname, sizeof(mapname), "%s.map", filename);
    FILE *mf = fopen(mapname, "w");
    if (mf) {
        int *order = (int*)malloc(sizeof(int) * lk->num_symbols);
        int n = 0;
        for (int i = 0; i < lk->num_symbols; i++) {
            if (lk->symbols[i].type == LSYM_ENTRY) order[n++] = i;
        }
        /* sort by value ascending */
        for (int i = 1; i < n; i++) {
            int key = order[i];
            uint32_t kv = lk->symbols[key].value;
            int j = i - 1;
            while (j >= 0 && (uint32_t)lk->symbols[order[j]].value > kv) {
                order[j+1] = order[j]; j--;
            }
            order[j+1] = key;
        }
        for (int i = 0; i < n; i++) {
            fprintf(mf, "$%06X  %s\n",
                    lk->symbols[order[i]].value,
                    lk->symbols[order[i]].name);
        }
        fclose(mf);
        free(order);
        printf("Symbol map: %s (%d entries)\n", mapname, n);
    }

    printf("Linked: %s (%u bytes, %d modules, %d symbols)\n",
           filename, lk->output_size, lk->num_modules, lk->num_symbols);
    return true;
}

const uint8_t *linker_get_output(linker_t *lk, uint32_t *size) {
    if (size) *size = lk->output_size;
    return lk->output;
}

int linker_get_error_count(linker_t *lk) {
    return lk->num_errors;
}

void linker_print_linkmap(linker_t *lk) {
    printf("=== Link Map ===\n");
    printf("Input summary:\n");
    printf("  %d Modules\n", lk->num_modules);
    printf("  %d Symbols\n", lk->num_symbols);
    printf("\n");

    for (int i = 0; i < lk->num_modules; i++) {
        printf("Module: %-20s  base=%06X  size=%u\n",
               lk->modules[i]->name, lk->modules[i]->base_addr,
               lk->modules[i]->code_size);
    }
    printf("\n");

    int entries = 0;
    for (int i = 0; i < lk->num_symbols; i++) {
        if (lk->symbols[i].type == LSYM_ENTRY && lk->symbols[i].resolved) {
            printf("  %-8s : %-16s at %08X\n",
                   lk->modules[lk->symbols[i].module_idx]->name,
                   lk->symbols[i].name,
                   (uint32_t)lk->symbols[i].value);
            entries++;
        }
    }
    printf("\nTotal: %u bytes code, %d entry points\n", lk->output_size, entries);
}

/* ========================================================================
 * Init / Free
 * ======================================================================== */

void linker_init(linker_t *lk) {
    memset(lk, 0, sizeof(linker_t));

    /* Register Pascal builtin symbols as resolved intrinsics.
     * These are compiled inline by the real Lisa Pascal compiler,
     * but our codegen emits calls that need resolution.
     * Value 0 = stub (the codegen already generated inline code). */
    static const char *builtins[] = {
        "ABS", "ORD", "ORD4", "CHR", "ODD", "SUCC", "PRED",
        "SIZEOF", "POINTER", "EXIT", "HALT",
        "LENGTH", "COPY", "CONCAT", "POS", "DELETE", "INSERT",
        "ROUND", "TRUNC", "SQR", "SQRT",
        "WRITE", "WRITELN", "READ", "READLN",
        "NEW", "DISPOSE", "MARK", "RELEASE",
        "MOVELEFT", "MOVERIGHT", "FILLCHAR", "SCANEQ", "SCANNE",
        "BLOCKREAD", "BLOCKWRITE", "UNITREAD", "UNITWRITE",
        "IORESULT", "UNITSTATUS", "UNITCLEAR", "UNITBUSY",
        "TIME", "KEYPRESS",
        "TpLONGINT", "LIntMulInt", "LIntDivLInt", "DistToLDist",
        "LRectToRect", "LPtToPt", "LPatToPat",
        /* QuickDraw basics */
        "SetPt", "SetRect", "EqualRect", "EmptyRect",
        "PenNormal", "PenMode", "PenSize", "PenPat",
        "MoveTo", "LineTo", "Move", "Line",
        "FrameRect", "PaintRect", "EraseRect", "InvertRect",
        "FrameRgn", "PaintRgn", "EraseRgn", "InvertRgn",
        "RectRgn", "DiffRgn", "SectRgn", "UnionRgn", "OffsetRgn",
        "ClipRect", "SetClip", "GetClip",
        "OpenPort", "ClosePort", "GetPort", "SetPort",
        "DrawString", "StringWidth", "TextFont", "TextFace", "TextSize",
        "GetFontInfo", "CharWidth",
        "NewRgn", "DisposeRgn", "CopyRgn",
        "SetPen", "GetPen",
        /* Toolkit */
        "InsFirst", "InsLast", "Scan", "ClipFurtherTo",
        "NewBreakLocation", "DistinguishScreenFeedback", "DoOnAPage",
        "StrUpperCased",
        /* Alert Manager / Font Catalog asm helper */
        "CallProc",
        /* Database recovery (LIBDB) */
        "MarksRevenge",
        /* MathLib sort callback */
        "sorted",
        NULL
    };
    for (int i = 0; builtins[i]; i++) {
        add_global_symbol(lk, builtins[i], LSYM_ENTRY, 0, -1);
    }
}

void linker_free(linker_t *lk) {
    for (int i = 0; i < lk->num_modules; i++) {
        if (lk->modules[i]) {
            free(lk->modules[i]->code);
            free(lk->modules[i]->pieces);
            free(lk->modules[i]);
        }
    }
    for (int i = 0; i < lk->num_out_segs; i++) free(lk->out_segs[i].code);
    free(lk->jt);
    free(lk->lib_entries);
    free(lk->output);
    memset(lk, 0, sizeof(linker_t));
}

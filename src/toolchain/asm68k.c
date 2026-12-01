/*
 * LisaEm Toolchain — 68000 Cross-Assembler
 *
 * Two-pass assembler for Lisa-style Motorola 68000 assembly.
 * Pass 1: Collect symbols, compute sizes
 * Pass 2: Generate code, resolve references
 */

#include "asm68k.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdarg.h>

/* ========================================================================
 * String utilities
 * ======================================================================== */

static void str_upper(char *s) {
    for (; *s; s++) *s = toupper((unsigned char)*s);
}

static void str_trim(char *s) {
    char *end = s + strlen(s) - 1;
    while (end > s && isspace((unsigned char)*end)) *end-- = '\0';
    char *start = s;
    while (isspace((unsigned char)*start)) start++;
    if (start != s) memmove(s, start, strlen(start) + 1);
}

static bool str_eq_nocase(const char *a, const char *b) {
    while (*a && *b) {
        if (toupper((unsigned char)*a) != toupper((unsigned char)*b)) return false;
        a++; b++;
    }
    return *a == *b;
}

/* ========================================================================
 * Error reporting
 * ======================================================================== */

static void asm_error(asm68k_t *as, const char *fmt, ...) {
    if (as->num_errors >= ASM_MAX_ERRORS) return;
    asm_error_t *err = &as->errors[as->num_errors++];
    err->line = as->line_num;
    strncpy(err->filename, as->current_file, sizeof(err->filename) - 1);

    va_list args;
    va_start(args, fmt);
    vsnprintf(err->message, sizeof(err->message), fmt, args);
    va_end(args);

    if (as->pass == 2) {
        fprintf(stderr, "%s:%d: error: %s\n", as->current_file, as->line_num, err->message);
    }
}

/* ========================================================================
 * Symbol table
 * ======================================================================== */

/* Lisa assembler truncates symbols to 8 significant characters for internal
 * matching (.REF/.DEF resolution). Exported symbols keep their full names
 * for Pascal interop — the truncation only affects the assembler's own
 * find_symbol lookups. */
#define ASM_SYM_SIGCHARS 8

/* @-labels (local labels like @1, @3) are scoped between major labels.
 * We mangle them to include the scope counter, e.g. "@3" becomes "@3__42".
 * This makes each @-label unique within its scope. */
static void mangle_local_label(const char *name, int scope, char *out, int out_size) {
    if (name[0] == '@') {
        snprintf(out, out_size, "%s__%d", name, scope);
    } else {
        strncpy(out, name, out_size - 1);
        out[out_size - 1] = '\0';
    }
}

/* Multi-definition table: tracks all PCs for labels defined multiple times.
 * Used to resolve references to the nearest definition (handles duplicate
 * labels across .include files in the FP library). */
#define MAX_MULTIDEF 512
#define MULTIDEF_MAX_PCS 64
#define MULTIDEF_LEGACY_PCS 8   /* the legacy targets' output depends on this cap */
static struct {
    char name[ASM_MAX_LABEL];
    int32_t pcs[MULTIDEF_MAX_PCS];
    int count;
} multidef[MAX_MULTIDEF];
static int num_multidef = 0;
/* Pass 1 found more definitions than the table holds (reported in pass 2). */
static bool multidef_overflow = false;

static void multidef_add(asm68k_t *as, const char *name, int32_t pc) {
    int cap = as->pc_relative_refs ? MULTIDEF_MAX_PCS : MULTIDEF_LEGACY_PCS;
    /* Find existing entry */
    for (int i = 0; i < num_multidef; i++) {
        if (strncasecmp(multidef[i].name, name, ASM_SYM_SIGCHARS) == 0) {
            if (multidef[i].count < cap)
                multidef[i].pcs[multidef[i].count++] = pc;
            else if (as->pc_relative_refs)
                multidef_overflow = true;
            return;
        }
    }
    /* Create new entry */
    if (num_multidef >= MAX_MULTIDEF && as->pc_relative_refs) multidef_overflow = true;
    if (num_multidef < MAX_MULTIDEF) {
        strncpy(multidef[num_multidef].name, name, ASM_MAX_LABEL - 1);
        multidef[num_multidef].pcs[0] = pc;
        multidef[num_multidef].count = 1;
        num_multidef++;
    }
}

/* Find the nearest definition of a multiply-defined label to ref_pc.
 * Prefers the nearest FORWARD definition, then nearest backward. */
static int32_t multidef_resolve(asm68k_t *as, const char *name, int32_t ref_pc) {
    for (int i = 0; i < num_multidef; i++) {
        if (strncasecmp(multidef[i].name, name, ASM_SYM_SIGCHARS) == 0 &&
            multidef[i].count > 1) {
            if (as->pc_relative_refs) {
                /* Apple's assembler scopes a label to its .PROC/.FUNC. */
                uint32_t lo = 0, hi = 0xFFFFFFFFu;
                for (int p = 0; p < as->num_proc_starts; p++) {
                    if (as->proc_starts[p] <= (uint32_t)ref_pc) lo = as->proc_starts[p];
                    else if (as->proc_starts[p] < hi) hi = as->proc_starts[p];
                }
                int32_t found = -1;
                for (int j = 0; j < multidef[i].count; j++) {
                    uint32_t def = (uint32_t)multidef[i].pcs[j];
                    if (def < lo || def >= hi) continue;
                    if (found >= 0 && found != multidef[i].pcs[j]) {
                        asm_error(as, "label '%s' is defined twice in one procedure", name);
                        return found;
                    }
                    found = multidef[i].pcs[j];
                }
                if (found < 0)
                    asm_error(as, "label '%s' is defined in other procedures but not in this one", name);
                return found;
            }
            /* Find nearest forward definition */
            int32_t best = -1;
            int32_t best_dist = 0x7FFFFFFF;
            for (int j = 0; j < multidef[i].count; j++) {
                int32_t dist = multidef[i].pcs[j] - ref_pc;
                if (dist >= 0 && dist < best_dist) {
                    best = multidef[i].pcs[j];
                    best_dist = dist;
                }
            }
            if (best >= 0) return best;
            /* No forward def — use nearest backward */
            for (int j = 0; j < multidef[i].count; j++) {
                int32_t dist = ref_pc - multidef[i].pcs[j];
                if (dist >= 0 && dist < best_dist) {
                    best = multidef[i].pcs[j];
                    best_dist = dist;
                }
            }
            return best;
        }
    }
    return -1;  /* Not a multi-defined label */
}

static int find_symbol(asm68k_t *as, const char *name) {
    /* Mangle @-labels with scope */
    char mangled[ASM_MAX_LABEL + 16];
    mangle_local_label(name, as->local_scope, mangled, sizeof(mangled));
    const char *lookup = mangled;

    /* @-labels use full name match (mangled names are longer than 8 chars) */
    int sigchars = (name[0] == '@') ? (int)strlen(lookup) : ASM_SYM_SIGCHARS;

    for (int i = 0; i < as->num_symbols; i++) {
        if (strncasecmp(as->symbols[i].name, lookup, sigchars) == 0 &&
            (name[0] != '@' || strlen(as->symbols[i].name) == strlen(lookup)))
            return i;
    }
    return -1;
}

static int add_symbol(asm68k_t *as, const char *name, sym_type_t type, int32_t value) {
    /* Mangle @-labels with scope */
    char mangled[ASM_MAX_LABEL + 16];
    mangle_local_label(name, as->local_scope, mangled, sizeof(mangled));
    const char *effective_name = mangled;

    int idx = find_symbol(as, name);  /* find_symbol already mangles */
    if (idx >= 0) {
        /* Update existing symbol */
        if (as->pass == 1 && as->symbols[idx].defined && type == SYM_LABEL) {
            /* Track multiply-defined labels for proximity resolution.
             * Record BOTH the previous definition and the new one. */
            if (name[0] != '@') {
                /* A `.DEF name` ahead of the label is a declaration, not a definition. */
                if (!(as->pc_relative_refs && as->symbols[idx].type == SYM_DEF))
                    multidef_add(as, effective_name, as->symbols[idx].value); /* previous */
                multidef_add(as, effective_name, value);                  /* new */
            }
        }
        as->symbols[idx].value = value;
        as->symbols[idx].defined = true;
        if (as->pass == 1 && (type == SYM_LABEL || type == SYM_PROC || type == SYM_FUNC))
            as->symbols[idx].proc_index = as->num_proc_starts - 1;
        if (type != SYM_REF) {
            as->symbols[idx].type = type;
            /* When upgrading from REF to PROC/FUNC/DEF, fix the flags.
             * A .REF followed by .PROC means "this symbol IS defined here". */
            if (type == SYM_PROC || type == SYM_FUNC || type == SYM_DEF) {
                as->symbols[idx].exported = true;
                as->symbols[idx].external = false;
            }
        }
        return idx;
    }

    if (as->num_symbols >= ASM_MAX_SYMBOLS) {
        asm_error(as, "symbol table full");
        return -1;
    }

    idx = as->num_symbols++;
    strncpy(as->symbols[idx].name, effective_name, ASM_MAX_LABEL - 1);
    /* Note: symbol names are stored in full for linker export.
     * The 8-char significant comparison happens in find_symbol(). */
    as->symbols[idx].type = type;
    as->symbols[idx].value = value;
    as->symbols[idx].defined = (type != SYM_REF);
    as->symbols[idx].exported = (type == SYM_DEF || type == SYM_PROC || type == SYM_FUNC);
    as->symbols[idx].external = (type == SYM_REF);
    as->symbols[idx].section = as->current_section;
    as->symbols[idx].proc_index = as->pass == 1 ? as->num_proc_starts - 1 : -1;
    return idx;
}

static int32_t get_symbol_value(asm68k_t *as, const char *name) {
    int idx = find_symbol(as, name);
    if (idx < 0) {
        as->expr_unknown++;
        if (as->pass == 2) asm_error(as, "undefined symbol '%s'", name);
        return 0;
    }
    if (!as->symbols[idx].defined) as->expr_unknown++;
    /* For multiply-defined labels (e.g., UNPNRM in multiple .include files),
     * resolve to the nearest definition to the current PC. This handles
     * duplicate label names across included files in the FP library. */
    if (as->pass == 2 && name[0] != '@') {
        int32_t resolved = multidef_resolve(as, name, as->pc);
        if (resolved >= 0)
            return resolved;
    }
    return as->symbols[idx].value;
}

/* ========================================================================
 * Output / Section management
 * ======================================================================== */

static void ensure_section(asm68k_t *as) {
    if (as->num_sections == 0) {
        /* Create default section */
        as->num_sections = 1;
        as->current_section = 0;
        strcpy(as->sections[0].name, "CODE");
        as->sections[0].data = malloc(ASM_MAX_OUTPUT);
        as->sections[0].capacity = ASM_MAX_OUTPUT;
        as->sections[0].size = 0;
        as->sections[0].origin = 0;
    }
}

static void emit8(asm68k_t *as, uint8_t val) {
    ensure_section(as);
    asm_section_t *sec = &as->sections[as->current_section];
    if (as->pass == 2 && sec->size < sec->capacity) {
        sec->data[sec->size] = val;
    }
    sec->size++;
    as->pc++;
}

static void emit16(asm68k_t *as, uint16_t val) {
    emit8(as, (val >> 8) & 0xFF);
    emit8(as, val & 0xFF);
}

static void emit32(asm68k_t *as, uint32_t val) {
    emit16(as, (val >> 16) & 0xFFFF);
    emit16(as, val & 0xFFFF);
}

/* ========================================================================
 * Expression parser
 *
 * Handles: decimal, hex ($), octal (@), binary (%), char ('x'),
 *          symbols, +, -, *, /, parentheses
 * ======================================================================== */

typedef struct {
    const char *p;
    asm68k_t *as;
} expr_ctx_t;

static int32_t parse_expr(expr_ctx_t *ctx);
static int32_t parse_add(expr_ctx_t *ctx);

static void skip_spaces(expr_ctx_t *ctx) {
    while (*ctx->p == ' ' || *ctx->p == '\t') ctx->p++;
}

static int32_t parse_number(expr_ctx_t *ctx) {
    skip_spaces(ctx);
    const char *p = ctx->p;

    if (*p == '$') {
        /* Hex */
        p++;
        int32_t val = 0;
        while (isxdigit((unsigned char)*p)) {
            val = val * 16 + (isdigit((unsigned char)*p) ? *p - '0' :
                  toupper((unsigned char)*p) - 'A' + 10);
            p++;
        }
        ctx->p = p;
        return val;
    }

    if (*p == '@') {
        /* @ followed by digits = local label reference (e.g., @1, @100).
         * Lisa assembler doesn't use @ for octal. */
        char name[ASM_MAX_LABEL];
        int i = 0;
        while (isalnum((unsigned char)*p) || *p == '@') {
            if (i < ASM_MAX_LABEL - 1) name[i++] = *p;
            p++;
        }
        name[i] = '\0';
        ctx->p = p;
        return get_symbol_value(ctx->as, name);
    }

    if (*p == '%') {
        /* Binary */
        p++;
        int32_t val = 0;
        while (*p == '0' || *p == '1') {
            val = val * 2 + (*p - '0');
            p++;
        }
        ctx->p = p;
        return val;
    }

    if (*p == '\'') {
        /* Character constant */
        p++;
        int32_t val = 0;
        while (*p && *p != '\'') {
            val = (val << 8) | (uint8_t)*p;
            p++;
        }
        if (*p == '\'') p++;
        ctx->p = p;
        return val;
    }

    if (isdigit((unsigned char)*p)) {
        int32_t val = 0;
        while (isdigit((unsigned char)*p)) {
            val = val * 10 + (*p - '0');
            p++;
        }
        ctx->p = p;
        return val;
    }

    /* Symbol name */
    if (isalpha((unsigned char)*p) || *p == '_' || *p == '.' || *p == '%' || *p == '@') {
        char name[ASM_MAX_LABEL];
        int i = 0;
        while (isalnum((unsigned char)*p) || *p == '_' || *p == '.' || *p == '%' || *p == '@') {
            if (i < ASM_MAX_LABEL - 1) name[i++] = *p;
            p++;
        }
        name[i] = '\0';
        ctx->p = p;

        /* Special: * means current PC */
        if (strcmp(name, "*") == 0) return ctx->as->pc;

        return get_symbol_value(ctx->as, name);
    }

    if (*p == '*') {
        ctx->p = p + 1;
        return ctx->as->pc;
    }

    return 0;
}

static int32_t parse_unary(expr_ctx_t *ctx) {
    skip_spaces(ctx);
    if (*ctx->p == '-') {
        ctx->p++;
        return -parse_unary(ctx);
    }
    if (*ctx->p == '+') {
        ctx->p++;
        return parse_unary(ctx);
    }
    if (*ctx->p == '~' || *ctx->p == '!') {
        ctx->p++;
        return ~parse_unary(ctx);
    }
    if (*ctx->p == '(') {
        ctx->p++;
        int32_t val = parse_expr(ctx);
        skip_spaces(ctx);
        if (*ctx->p == ')') ctx->p++;
        return val;
    }
    /* Apple's assembler groups with angle brackets: `Queue+<QueueSize*12>`. */
    if (*ctx->p == '<' && ctx->as->pc_relative_refs) {
        ctx->p++;
        int32_t val = parse_add(ctx);
        skip_spaces(ctx);
        if (*ctx->p == '>') ctx->p++;
        else asm_error(ctx->as, "missing '>' in expression");
        return val;
    }
    return parse_number(ctx);
}

static int32_t parse_mul(expr_ctx_t *ctx) {
    int32_t val = parse_unary(ctx);
    skip_spaces(ctx);
    while (*ctx->p == '*' || *ctx->p == '/') {
        char op = *ctx->p++;
        int32_t right = parse_unary(ctx);
        if (op == '*') val *= right;
        else if (right != 0) val /= right;
        skip_spaces(ctx);
    }
    return val;
}

/* Apple's assembler has no operator precedence: an expression is taken
 * left to right, and `|`, `&`, `^` are operators too. LIBHW lays out its
 * data area this way: `AlarmSetting+<Alarms+1*4>` is (Alarms+1)*4 bytes on,
 * `ToggleCode|1+1` the next even address (Apple's system.lld has GlobalsEnd
 * at $CC0868). */
static int32_t parse_left_to_right(expr_ctx_t *ctx) {
    int32_t val = parse_unary(ctx);
    for (;;) {
        skip_spaces(ctx);
        char op = *ctx->p;
        if (op != '+' && op != '-' && op != '*' && op != '/' && op != '|' && op != '&' && op != '^')
            return val;
        ctx->p++;
        int32_t right = parse_unary(ctx);
        switch (op) {
            case '+': val += right; break;
            case '-': val -= right; break;
            case '*': val *= right; break;
            case '|': val |= right; break;
            case '&': val &= right; break;
            case '^': val ^= right; break;
            default:
                if (right == 0) { if (ctx->as->pass == 2) asm_error(ctx->as, "division by zero"); }
                else val /= right;
                break;
        }
    }
}

static int32_t parse_add(expr_ctx_t *ctx) {
    if (ctx->as->pc_relative_refs) return parse_left_to_right(ctx);
    int32_t val = parse_mul(ctx);
    skip_spaces(ctx);
    while (*ctx->p == '+' || *ctx->p == '-') {
        char op = *ctx->p++;
        int32_t right = parse_mul(ctx);
        if (op == '+') val += right;
        else val -= right;
        skip_spaces(ctx);
    }
    return val;
}

static int32_t parse_expr(expr_ctx_t *ctx) {
    int32_t val = parse_add(ctx);
    skip_spaces(ctx);
    /* Comparison operators for .IF conditionals: =, <>, <, >, <=, >= */
    if (*ctx->p == '=') {
        ctx->p++;
        int32_t right = parse_add(ctx);
        return (val == right) ? 1 : 0;
    }
    if (*ctx->p == '<' && ctx->p[1] == '>') {
        ctx->p += 2;
        int32_t right = parse_add(ctx);
        return (val != right) ? 1 : 0;
    }
    if (*ctx->p == '<' && ctx->p[1] == '=') {
        ctx->p += 2;
        int32_t right = parse_add(ctx);
        return (val <= right) ? 1 : 0;
    }
    if (*ctx->p == '>' && ctx->p[1] == '=') {
        ctx->p += 2;
        int32_t right = parse_add(ctx);
        return (val >= right) ? 1 : 0;
    }
    if (*ctx->p == '<') {
        ctx->p++;
        int32_t right = parse_add(ctx);
        return (val < right) ? 1 : 0;
    }
    if (*ctx->p == '>') {
        ctx->p++;
        int32_t right = parse_add(ctx);
        return (val > right) ? 1 : 0;
    }
    return val;
}

static int32_t eval_expr(asm68k_t *as, const char *str) {
    expr_ctx_t ctx = { str, as };
    return parse_expr(&ctx);
}

/* ========================================================================
 * Operand parsing — 68000 addressing modes
 * ======================================================================== */

typedef enum {
    OP_NONE,
    OP_DATA_REG,       /* Dn */
    OP_ADDR_REG,       /* An */
    OP_ADDR_IND,       /* (An) */
    OP_POST_INC,       /* (An)+ */
    OP_PRE_DEC,        /* -(An) */
    OP_DISP_AN,        /* d(An) or d16(An) */
    OP_INDEX_AN,       /* d(An,Xn) */
    OP_ABS_SHORT,      /* abs.W */
    OP_ABS_LONG,       /* abs.L */
    OP_DISP_PC,        /* d(PC) */
    OP_INDEX_PC,       /* d(PC,Xn) */
    OP_IMMEDIATE,      /* #imm */
    OP_SR,             /* SR */
    OP_CCR,            /* CCR */
    OP_USP,            /* USP */
    OP_REG_LIST,       /* Register list for MOVEM */
} op_type_t;

typedef struct {
    op_type_t type;
    int reg;            /* Register number (0-7) */
    int xreg;           /* Index register number */
    bool xreg_is_addr;  /* Index reg is An (vs Dn) */
    bool xreg_is_long;  /* Index size .L (vs .W) */
    int32_t disp;       /* Displacement value */
    int32_t imm;        /* Immediate value */
    uint16_t regmask;   /* Register mask for MOVEM */
    char expr[256];     /* Raw expression text (for pass 2 resolution) */
    int ref_sym_idx;    /* Index of .REF symbol if operand references one, -1 otherwise */
    int pcrel_sym_idx;  /* External symbol a d16(PC) operand is relative to, -1 if none */
} operand_t;

/* Parse register: Dn or An, returns reg number or -1 */
static int parse_data_reg(const char *s) {
    if ((s[0] == 'D' || s[0] == 'd') && s[1] >= '0' && s[1] <= '7' && (s[2] == '\0' || !isalnum((unsigned char)s[2])))
        return s[1] - '0';
    return -1;
}

static int parse_addr_reg(const char *s) {
    if ((s[0] == 'A' || s[0] == 'a') && s[1] >= '0' && s[1] <= '7' && (s[2] == '\0' || !isalnum((unsigned char)s[2])))
        return s[1] - '0';
    /* SP = A7 */
    if ((str_eq_nocase(s, "SP") || str_eq_nocase(s, "A7")) && (s[2] == '\0' || !isalnum((unsigned char)s[2])))
        return 7;
    return -1;
}

/* Exactly a register name: D0-D7, A0-A7 or SP. */
static bool is_register_name(const char *s, size_t len) {
    if (len != 2) return false;
    char c = (char)toupper((unsigned char)s[0]), d = (char)toupper((unsigned char)s[1]);
    return ((c == 'D' || c == 'A') && d >= '0' && d <= '7') || (c == 'S' && d == 'P');
}

/* A MOVEM list: register names joined by '/' and '-', at least two of them. */
static bool is_register_list(const char *s) {
    int names = 0;
    while (*s) {
        size_t len = strcspn(s, "/-");
        if (!is_register_name(s, len)) return false;
        names++;
        s += len;
        if (*s) s++;
    }
    return names >= 2;
}

/* Parse a register list like D0-D3/A0-A2 for MOVEM */
static uint16_t parse_reglist(const char *s) {
    uint16_t mask = 0;
    const char *p = s;

    while (*p) {
        while (*p == '/' || *p == ' ') p++;
        if (!*p) break;

        int is_addr = 0;
        if (*p == 'D' || *p == 'd') is_addr = 0;
        else if (*p == 'A' || *p == 'a') is_addr = 1;
        else break;
        p++;

        if (!isdigit((unsigned char)*p)) break;
        int first = *p - '0';
        p++;

        if (*p == '-') {
            p++;
            if ((*p == 'D' || *p == 'd' || *p == 'A' || *p == 'a')) p++;
            if (!isdigit((unsigned char)*p)) break;
            int last = *p - '0';
            p++;
            for (int i = first; i <= last; i++) {
                mask |= (1 << (is_addr ? (i + 8) : i));
            }
        } else {
            mask |= (1 << (is_addr ? (first + 8) : first));
        }
    }
    return mask;
}

/* Remember a PC-relative reference to a label of this module. */
static void note_local_ref(asm68k_t *as, int32_t target) {
    if (!as->pc_relative_refs || as->pass != 2) return;
    if (as->num_local_refs >= as->local_refs_capacity) {
        int cap = as->local_refs_capacity ? as->local_refs_capacity * 2 : 256;
        void *grown = realloc(as->local_refs, (size_t)cap * sizeof(as->local_refs[0]));
        if (!grown) { asm_error(as, "out of memory"); return; }
        as->local_refs = grown;
        as->local_refs_capacity = cap;
    }
    as->local_refs[as->num_local_refs].site = as->pc;
    as->local_refs[as->num_local_refs].target = (uint32_t)target;
    as->local_refs[as->num_local_refs].line = as->line_num;
    as->num_local_refs++;
}

static bool parse_operand(asm68k_t *as, const char *str, operand_t *op) {
    memset(op, 0, sizeof(operand_t));
    op->ref_sym_idx = -1;
    op->pcrel_sym_idx = -1;
    strncpy(op->expr, str, sizeof(op->expr) - 1);

    char buf[256];
    strncpy(buf, str, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';
    str_trim(buf);

    if (buf[0] == '\0') {
        op->type = OP_NONE;
        return true;
    }

    /* SR, CCR, USP */
    if (str_eq_nocase(buf, "SR")) { op->type = OP_SR; return true; }
    if (str_eq_nocase(buf, "CCR")) { op->type = OP_CCR; return true; }
    if (str_eq_nocase(buf, "USP")) { op->type = OP_USP; return true; }

    /* Immediate: #expr */
    if (buf[0] == '#') {
        op->type = OP_IMMEDIATE;
        op->imm = eval_expr(as, buf + 1);
        return true;
    }

    /* Register list (for MOVEM) — must check BEFORE single register,
     * otherwise "D0-D7/A0-A6" matches as data register D0 (since '-'
     * terminates the register name check in parse_data_reg). */
    /* Apple-ABI code: only a whole operand made of register names is a
     * register or a list. `a7_field(sp)` (EXCEPASM) is a displacement, not
     * A7. The legacy targets keep the prefix test their output was built on. */
    bool strict = as->pc_relative_refs;
    if (strict ? is_register_list(buf)
               : (strchr(buf, '/') || (strchr(buf, '-') && (buf[0] == 'D' || buf[0] == 'd' || buf[0] == 'A' || buf[0] == 'a')))) {
        op->type = OP_REG_LIST;
        op->regmask = parse_reglist(buf);
        return true;
    }

    /* Data register: Dn */
    int r = (!strict || is_register_name(buf, strlen(buf))) ? parse_data_reg(buf) : -1;
    if (r >= 0) { op->type = OP_DATA_REG; op->reg = r; return true; }

    /* Address register: An or SP */
    r = (!strict || is_register_name(buf, strlen(buf))) ? parse_addr_reg(buf) : -1;
    if (r >= 0) { op->type = OP_ADDR_REG; op->reg = r; return true; }

    /* Pre-decrement: -(An) */
    if (buf[0] == '-' && buf[1] == '(') {
        char *inner = buf + 2;
        char *paren = strchr(inner, ')');
        if (paren) {
            *paren = '\0';
            r = parse_addr_reg(inner);
            if (r >= 0) { op->type = OP_PRE_DEC; op->reg = r; return true; }
        }
    }

    /* (An)+, (An), d(An), d(An,Xn) */
    if (buf[0] == '(') {
        char *inner = buf + 1;
        char *paren = strchr(inner, ')');
        if (paren) {
            char after = paren[1];
            *paren = '\0';

            /* Check for index: (An,Xn) */
            char *comma = strchr(inner, ',');
            if (comma) {
                *comma = '\0';
                char *idx_str = comma + 1;
                str_trim(inner);
                str_trim(idx_str);

                /* Could be (An,Dn.W) or (An,Dn.L) */
                r = parse_addr_reg(inner);
                if (r < 0 && str_eq_nocase(inner, "PC")) r = -2; /* PC */

                /* Parse index register */
                bool is_long = false;
                char *dot = strchr(idx_str, '.');
                if (dot) {
                    is_long = (toupper((unsigned char)dot[1]) == 'L');
                    *dot = '\0';
                }

                int xr = parse_data_reg(idx_str);
                bool xa = false;
                if (xr < 0) { xr = parse_addr_reg(idx_str); xa = true; }

                if (r == -2) {
                    op->type = OP_INDEX_PC;
                } else {
                    op->type = OP_INDEX_AN;
                    op->reg = r;
                }
                op->xreg = xr;
                op->xreg_is_addr = xa;
                op->xreg_is_long = is_long;
                op->disp = 0;
                return true;
            }

            r = parse_addr_reg(inner);
            if (r >= 0) {
                if (after == '+') {
                    op->type = OP_POST_INC;
                    op->reg = r;
                    return true;
                }
                op->type = OP_ADDR_IND;
                op->reg = r;
                return true;
            }
            if (str_eq_nocase(inner, "PC")) {
                op->type = OP_DISP_PC;
                op->disp = 0;
                return true;
            }
        }
    }

    /* d(An) or d(PC) or d(An,Xn) — displacement before parenthesis */
    char *paren = strchr(buf, '(');
    if (paren) {
        char disp_str[128];
        size_t disp_len = paren - buf;
        strncpy(disp_str, buf, disp_len);
        disp_str[disp_len] = '\0';
        str_trim(disp_str);

        int32_t disp = eval_expr(as, disp_str);

        char *inner = paren + 1;
        char *close = strchr(inner, ')');
        if (close) *close = '\0';

        /* Check for index reg */
        char *comma = strchr(inner, ',');
        if (comma) {
            *comma = '\0';
            char *idx_str = comma + 1;
            str_trim(inner);
            str_trim(idx_str);

            bool is_long = false;
            char *dot = strchr(idx_str, '.');
            if (dot) {
                is_long = (toupper((unsigned char)dot[1]) == 'L');
                *dot = '\0';
            }

            int xr = parse_data_reg(idx_str);
            bool xa = false;
            if (xr < 0) { xr = parse_addr_reg(idx_str); xa = true; }

            if (str_eq_nocase(inner, "PC")) {
                op->type = OP_INDEX_PC;
            } else {
                r = parse_addr_reg(inner);
                op->type = OP_INDEX_AN;
                op->reg = r;
            }
            op->xreg = xr;
            op->xreg_is_addr = xa;
            op->xreg_is_long = is_long;
            op->disp = disp;
            return true;
        }

        str_trim(inner);
        if (str_eq_nocase(inner, "PC")) {
            op->type = OP_DISP_PC;
            op->disp = disp;
            return true;
        }
        r = parse_addr_reg(inner);
        if (r >= 0) {
            op->type = OP_DISP_AN;
            op->reg = r;
            op->disp = disp;
            return true;
        }
        /* LABEL(Dn): PC-relative with index, d8(PC,Dn) — how Apple's
         * assembler encodes a jump/offset table lookup. */
        {
            bool is_long = false;
            char *dot = strchr(inner, '.');
            if (dot) {
                is_long = (toupper((unsigned char)dot[1]) == 'L');
                *dot = '\0';
            }
            int xr = parse_data_reg(inner);
            if (xr >= 0) {
                int32_t rel = disp - (int32_t)(as->pc + 2);
                note_local_ref(as, disp);
                if (as->pass == 2 && (rel < -128 || rel > 127))
                    asm_error(as, "'%s' is out of 8-bit PC-relative index range", disp_str);
                op->type = OP_INDEX_PC;
                op->xreg = xr;
                op->xreg_is_addr = false;
                op->xreg_is_long = is_long;
                op->disp = rel;
                return true;
            }
        }
    }

    /* Absolute address or forward reference */
    op->type = OP_ABS_LONG;
    op->disp = eval_expr(as, buf);

    /* Check if this references a symbol or uses * (current PC) */
    {
        char sym_name[ASM_MAX_LABEL];
        strncpy(sym_name, buf, ASM_MAX_LABEL - 1);
        sym_name[ASM_MAX_LABEL - 1] = '\0';
        str_trim(sym_name);

        /* Check for * (current PC) in the expression — needs $SELF relocation */
        bool has_star = false;
        for (const char *c = buf; *c; c++) {
            if (*c == '*' && (c == buf || !isalnum((unsigned char)c[-1]))) {
                has_star = true;
                break;
            }
        }

        int si = find_symbol(as, sym_name);
        if (si >= 0 && as->symbols[si].external) {
            /* External (.REF) symbol — need linker relocation */
            op->ref_sym_idx = si;
        } else if (si >= 0 && as->symbols[si].defined && !as->symbols[si].external &&
                   as->symbols[si].type == SYM_LABEL) {
            /* Local CODE label — needs $SELF relocation */
            op->ref_sym_idx = si;
        } else if (has_star) {
            /* Expression uses * (current PC) — best as PC-relative.
             * *+N is inherently relative to the current instruction.
             * Using PC-relative encoding (4 bytes) matches what the
             * original Lisa assembler produces, and makes *+6 return
             * addresses correct for lea/pea instructions. */
            int32_t pc_at_ext = as->pc + 2;  /* extension word follows opcode */
            int32_t d16 = op->disp - pc_at_ext;
            if (d16 >= -32768 && d16 <= 32767) {
                op->type = OP_DISP_PC;
                op->disp = d16;
                op->ref_sym_idx = -1;  /* No relocation needed */
            } else {
                /* Out of range — use $SELF relocation as fallback */
                op->ref_sym_idx = -2;
            }
        }
    }

    return true;
}

/* Encode effective address mode/reg fields for instruction */
static void encode_ea(operand_t *op, int *mode, int *reg) {
    switch (op->type) {
        case OP_DATA_REG:  *mode = 0; *reg = op->reg; break;
        case OP_ADDR_REG:  *mode = 1; *reg = op->reg; break;
        case OP_ADDR_IND:  *mode = 2; *reg = op->reg; break;
        case OP_POST_INC:  *mode = 3; *reg = op->reg; break;
        case OP_PRE_DEC:   *mode = 4; *reg = op->reg; break;
        case OP_DISP_AN:   *mode = 5; *reg = op->reg; break;
        case OP_INDEX_AN:  *mode = 6; *reg = op->reg; break;
        case OP_ABS_SHORT: *mode = 7; *reg = 0; break;
        case OP_ABS_LONG:  *mode = 7; *reg = 1; break;
        case OP_DISP_PC:   *mode = 7; *reg = 2; break;
        case OP_INDEX_PC:  *mode = 7; *reg = 3; break;
        case OP_IMMEDIATE: *mode = 7; *reg = 4; break;
        default:           *mode = 0; *reg = 0; break;
    }
}

/* Emit extension words for an effective address */
static void emit_ea_extension(asm68k_t *as, operand_t *op, int size) {
    switch (op->type) {
        case OP_DISP_AN:
            emit16(as, (uint16_t)(int16_t)op->disp);
            break;
        case OP_DISP_PC:
            if (op->pcrel_sym_idx >= 0 && as->pass == 2) {
                if (as->num_relocs >= ASM_MAX_RELOCS) {
                    asm_error(as, "too many relocations");
                } else {
                    asm_reloc_t *r = &as->relocs[as->num_relocs++];
                    r->offset = as->sections[as->current_section].size;
                    r->symbol_idx = op->pcrel_sym_idx;
                    r->size = 2;
                    r->pc_relative = true;
                }
            }
            emit16(as, (uint16_t)(int16_t)op->disp);
            break;
        case OP_INDEX_AN:
        case OP_INDEX_PC: {
            uint16_t ext = ((op->xreg_is_addr ? 1 : 0) << 15) |
                           (op->xreg << 12) |
                           ((op->xreg_is_long ? 1 : 0) << 11) |
                           (op->disp & 0xFF);
            emit16(as, ext);
            break;
        }
        case OP_ABS_SHORT:
            emit16(as, (uint16_t)(int16_t)op->disp);
            break;
        case OP_ABS_LONG:
            if ((op->ref_sym_idx >= 0 || op->ref_sym_idx == -2) && as->pass == 2) {
                if (op->ref_sym_idx == -2) {
                    /* PC-relative expression (*+N) — $SELF relocation */
                    if (as->num_relocs < ASM_MAX_RELOCS) {
                        asm_reloc_t *r = &as->relocs[as->num_relocs++];
                        r->offset = as->sections[as->current_section].size;
                        r->symbol_idx = -2;
                        r->size = 4;
                        r->pc_relative = false;
                    }
                } else if (as->symbols[op->ref_sym_idx].external) {
                    /* External (.REF) — standard linker relocation */
                    if (as->num_relocs < ASM_MAX_RELOCS) {
                        asm_reloc_t *r = &as->relocs[as->num_relocs++];
                        r->offset = as->sections[as->current_section].size;
                        r->symbol_idx = op->ref_sym_idx;
                        r->size = 4;
                        r->pc_relative = false;
                    }
                } else {
                    /* Local label — use special "$SELF" relocation.
                     * The code contains the section offset. The linker
                     * adds the module base_addr to it. No symbol lookup. */
                    if (as->num_relocs < ASM_MAX_RELOCS) {
                        asm_reloc_t *r = &as->relocs[as->num_relocs++];
                        r->offset = as->sections[as->current_section].size;
                        r->symbol_idx = -2;  /* Special: self-relocation */
                        r->size = 4;
                        r->pc_relative = false;
                    }
                }
            }
            emit32(as, (uint32_t)op->disp);
            break;
        case OP_IMMEDIATE:
            if (size == 1) emit16(as, op->imm & 0xFF);
            else if (size == 2) emit16(as, op->imm & 0xFFFF);
            else emit32(as, op->imm);
            break;
        default:
            break;
    }
}

static int seg_mark_at(const asm68k_t *as, uint32_t offset) {
    int at = -1;
    for (int i = 0; i < as->num_seg_marks; i++)
        if (as->seg_marks[i].start <= offset) at = i;
    return at;
}

/* Every self-resolved reference must stay inside one segment. */
static void check_local_refs(asm68k_t *as) {
    for (int i = 0; i < as->num_local_refs; i++) {
        int a = seg_mark_at(as, as->local_refs[i].site);
        int b = seg_mark_at(as, as->local_refs[i].target);
        const char *sa = a < 0 ? "" : as->seg_marks[a].seg;
        const char *sb = b < 0 ? "" : as->seg_marks[b].seg;
        if (strcmp(sa, sb) == 0) continue;
        as->line_num = as->local_refs[i].line;
        asm_error(as, "PC-relative reference from segment '%s' to a label in segment '%s'", sa, sb);
    }
}

static bool is_bare_symbol(const char *text) {
    if (!(isalpha((unsigned char)text[0]) || text[0] == '_' || text[0] == '%' || text[0] == '@'))
        return false;
    for (const char *c = text + 1; *c; c++)
        if (!(isalnum((unsigned char)*c) || *c == '_' || *c == '%' || *c == '.' || *c == '$'))
            return false;
    return true;
}

/* Instructions whose first operand is a source that may be d16(PC). */
static bool is_pc_readable_source(const char *base) {
    static const char *const ok[] = { "MOVE", "MOVEA", "ADD", "ADDA", "SUB", "SUBA", "AND", "OR",
                                      "CMP", "CMPA", "MULU", "MULS", "DIVU", "DIVS", "CHK", NULL };
    for (int i = 0; ok[i]; i++)
        if (strcmp(base, ok[i]) == 0) return true;
    return false;
}

static void make_pc_relative(asm68k_t *as, operand_t *op);

/* A data operand naming a label of this module becomes d16(PC). Unlike a
 * call target, an operand is often an EQU constant, so only a symbol
 * already known to be a relocatable label qualifies; a label defined
 * further down must be known from pass 1. */
static void make_pc_relative_data(asm68k_t *as, operand_t *op) {
    if (op->type != OP_ABS_LONG) return;
    char name[ASM_MAX_LABEL];
    strncpy(name, op->expr, ASM_MAX_LABEL - 1);
    name[ASM_MAX_LABEL - 1] = '\0';
    str_trim(name);
    if (!is_bare_symbol(name)) return;
    int seq = as->data_ref_seq++;
    if (seq >= as->data_ref_capacity) {
        int cap = as->data_ref_capacity ? as->data_ref_capacity * 2 : 256;
        while (cap <= seq) cap *= 2;
        uint8_t *grown = realloc(as->data_ref_is_label, (size_t)cap);
        if (!grown) { asm_error(as, "out of memory"); return; }
        memset(grown + as->data_ref_capacity, 0, (size_t)(cap - as->data_ref_capacity));
        as->data_ref_is_label = grown;
        as->data_ref_capacity = cap;
    }
    int si = find_symbol(as, name);
    bool is_label = si >= 0 && !as->symbols[si].external &&
        (as->symbols[si].type == SYM_LABEL || as->symbols[si].type == SYM_PROC ||
         as->symbols[si].type == SYM_FUNC);
    if (as->pass == 1 && si < 0) is_label = as->data_ref_is_label[seq];
    if (as->pass == 2 && is_label != (bool)as->data_ref_is_label[seq]) {
        /* Pass 1 sized this operand the other way: learn and start over. */
        as->data_ref_is_label[seq] = is_label;
        as->data_ref_retry = true;
    }
    if (is_label) make_pc_relative(as, op);
}

/* Turn an absolute reference to a code symbol into d16(PC). Constants
 * (EQUs) keep their absolute encoding. A symbol not yet seen in pass 1
 * is assumed to be a label so both passes agree on the 4-byte size. */
static void make_pc_relative(asm68k_t *as, operand_t *op) {
    if (op->type != OP_ABS_LONG) return;
    char name[ASM_MAX_LABEL];
    strncpy(name, op->expr, ASM_MAX_LABEL - 1);
    name[ASM_MAX_LABEL - 1] = '\0';
    str_trim(name);
    /* `label+n` / `label-n` (LIBHW's `LEA DKDTable-3,A0`): the label decides,
     * the whole expression is the target. */
    int32_t offset = 0;
    char *tail = name[0] ? name + 1 + strcspn(name + 1, "+-") : name;
    if (*tail) {
        char tail_expr[ASM_MAX_LABEL + 2];
        snprintf(tail_expr, sizeof(tail_expr), "0%s", tail);
        *tail = '\0';
        str_trim(name);
        offset = eval_expr(as, tail_expr);
    }
    if (!is_bare_symbol(name)) return;

    int si = find_symbol(as, name);
    if (si < 0) {
        if (as->pass == 2) {
            asm_error(as, "undefined symbol '%s'", name);
            return;
        }
    } else if (as->symbols[si].external) {
        if (offset != 0) {
            asm_error(as, "an offset from the external symbol '%s' is not supported", name);
            return;
        }
        op->pcrel_sym_idx = si;
    } else if (as->symbols[si].type == SYM_EQU) {
        return;
    }
    op->type = OP_DISP_PC;
    op->ref_sym_idx = -1;
    if (si >= 0 && !as->symbols[si].external) {
        int32_t disp = as->symbols[si].value + offset - (int32_t)(as->pc + 2);
        note_local_ref(as, as->symbols[si].value);
        if (as->pass == 2 && (disp < -32768 || disp > 32767))
            asm_error(as, "'%s' is out of 16-bit PC-relative range", name);
        op->disp = disp;
    } else {
        op->disp = 0;
    }
}

/* Size of EA extension in bytes */
static int __attribute__((unused)) ea_extension_size(operand_t *op, int size) {
    switch (op->type) {
        case OP_DISP_AN: case OP_DISP_PC: case OP_ABS_SHORT:
        case OP_INDEX_AN: case OP_INDEX_PC:
            return 2;
        case OP_ABS_LONG:
            return 4;
        case OP_IMMEDIATE:
            return (size == 4) ? 4 : 2;
        default:
            return 0;
    }
}

/* ========================================================================
 * Instruction size parsing (.B, .W, .L, .S)
 * ======================================================================== */

static int parse_size_suffix(const char *mnemonic, char *base_out) {
    size_t len = strlen(mnemonic);
    if (len >= 3 && mnemonic[len - 2] == '.') {
        strncpy(base_out, mnemonic, len - 2);
        base_out[len - 2] = '\0';
        char sz = toupper((unsigned char)mnemonic[len - 1]);
        switch (sz) {
            case 'B': return 1;
            case 'W': return 2;
            case 'L': return 4;
            case 'S': return 1; /* short branch */
        }
    }
    strcpy(base_out, mnemonic);
    return 2; /* default word */
}

/* ========================================================================
 * Instruction encoding
 * ======================================================================== */

/* Size encoding for most instructions: 00=byte, 01=word, 10=long */
static int size_enc(int size) {
    switch (size) {
        case 1: return 0;
        case 2: return 1;
        case 4: return 2;
    }
    return 1;
}

/* Condition code encoding */
static int parse_cc(const char *cc) {
    static const char *ccs[] = {
        "T","F","HI","LS","CC","CS","NE","EQ",
        "VC","VS","PL","MI","GE","LT","GT","LE"
    };
    /* Also: HS=CC, LO=CS */
    if (str_eq_nocase(cc, "HS")) return 4;
    if (str_eq_nocase(cc, "LO")) return 5;
    for (int i = 0; i < 16; i++) {
        if (str_eq_nocase(cc, ccs[i])) return i;
    }
    return -1;
}

/* Split operands by comma, respecting parentheses */
static void split_operands(const char *ops, char *op1, char *op2) {
    op1[0] = op2[0] = '\0';
    if (!ops || !ops[0]) return;

    int depth = 0;
    const char *p = ops;
    while (*p) {
        if (*p == '(') depth++;
        if (*p == ')') depth--;
        if (*p == ',' && depth == 0) {
            size_t len = p - ops;
            strncpy(op1, ops, len);
            op1[len] = '\0';
            strcpy(op2, p + 1);
            str_trim(op1);
            str_trim(op2);
            return;
        }
        p++;
    }
    strcpy(op1, ops);
    str_trim(op1);
}

/* Assemble one instruction */
/* Next zero-fold candidate: pass 1 records whether the value is a zero
 * built only from symbols already defined, pass 2 replays the answer. */
static bool zero_fold_decide(asm68k_t *as, bool known_zero) {
    int seq = as->zero_fold_seq++;
    if (as->pass == 1) {
        if (seq >= as->zero_fold_capacity) {
            int cap = as->zero_fold_capacity ? as->zero_fold_capacity * 2 : 1024;
            uint8_t *grown = realloc(as->zero_fold, (size_t)cap);
            if (!grown) { asm_error(as, "out of memory"); return false; }
            memset(grown + as->zero_fold_capacity, 0, (size_t)(cap - as->zero_fold_capacity));
            as->zero_fold = grown;
            as->zero_fold_capacity = cap;
        }
        as->zero_fold[seq] = known_zero;
        return known_zero;
    }
    if (seq >= as->zero_fold_capacity) {
        asm_error(as, "internal: pass 2 saw an operand pass 1 did not");
        return false;
    }
    return as->zero_fold[seq];
}

static bool assemble_instruction(asm68k_t *as, const char *mnemonic, const char *operands) {
    char base[64];
    int size = parse_size_suffix(mnemonic, base);
    str_upper(base);

    char op1_str[256] = "", op2_str[256] = "";
    split_operands(operands, op1_str, op2_str);

    operand_t op1, op2;
    int unknown0 = as->expr_unknown;
    parse_operand(as, op1_str, &op1);
    int unknown1 = as->expr_unknown;
    parse_operand(as, op2_str, &op2);
    int unknown2 = as->expr_unknown;

    if (as->pc_relative_refs) {
        /* MOVEP has no (An) form. */
        bool movep = strncasecmp(mnemonic, "MOVEP", 5) == 0;
        if (op1.type == OP_DISP_AN && !movep &&
            zero_fold_decide(as, op1.disp == 0 && unknown1 == unknown0))
            op1.type = OP_ADDR_IND;
        if (op2.type == OP_DISP_AN && !movep &&
            zero_fold_decide(as, op2.disp == 0 && unknown2 == unknown1))
            op2.type = OP_ADDR_IND;
        if (strcmp(base, "MOVE") == 0 && op1.type == OP_IMMEDIATE &&
            op2.type != OP_ADDR_REG && op2.type != OP_SR && op2.type != OP_CCR &&
            op2.type != OP_USP && op2.type != OP_NONE &&
            zero_fold_decide(as, op1.imm == 0 && unknown1 == unknown0)) {
            op1 = op2;
            memset(&op2, 0, sizeof(op2));
            op2_str[0] = '\0';
            strcpy(base, "CLR");
        }
        /* `MOVE.L #n,Dn` with a byte-sized n is MOVEQ (system.lld). */
        if (strcmp(base, "MOVE") == 0 && size == 4 && op1.type == OP_IMMEDIATE &&
            op2.type == OP_DATA_REG &&
            zero_fold_decide(as, op1.imm >= -128 && op1.imm <= 127 && unknown1 == unknown0))
            strcpy(base, "MOVEQ");
        /* `ADD #1..8` / `SUB #1..8` are the quick forms (system.lld:
         * `ADD.L #1,MsTimer` is ADDQ.L). */
        bool add = strcmp(base, "ADD") == 0 || strcmp(base, "ADDI") == 0;
        bool sub = strcmp(base, "SUB") == 0 || strcmp(base, "SUBI") == 0;
        if ((add || sub) && op1.type == OP_IMMEDIATE && op2.type != OP_NONE &&
            op2.type != OP_SR && op2.type != OP_CCR &&
            zero_fold_decide(as, op1.imm >= 1 && op1.imm <= 8 && unknown1 == unknown0))
            strcpy(base, add ? "ADDQ" : "SUBQ");
    }

    if (as->pc_relative_refs &&
        (strcmp(base, "JSR") == 0 || strcmp(base, "JMP") == 0 ||
         strcmp(base, "LEA") == 0 || strcmp(base, "PEA") == 0))
        make_pc_relative(as, &op1);
    /* Apple's assembler also reads a module's own data labels PC-relative
     * (FSASM's `AND.W low9,D2` is C47A d16 in Apple's kernel). Only a
     * source operand can be: d16(PC) is not a writable mode. */
    else if (as->pc_relative_refs && op2_str[0] && is_pc_readable_source(base))
        make_pc_relative_data(as, &op1);

    /* An absolute address known to fit 16 bits is the short form
     * (system.lld: `MOVE.L A0,$64` is 21C8 0064). */
    if (as->pc_relative_refs) {
        /* Every absolute operand is a candidate in both passes: whether it
         * names a label is only known once the label has been seen. */
        if (op1.type == OP_ABS_LONG &&
            zero_fold_decide(as, op1.ref_sym_idx < 0 && op1.pcrel_sym_idx < 0 &&
                                 op1.disp >= -32768 && op1.disp <= 32767 && unknown1 == unknown0))
            op1.type = OP_ABS_SHORT;
        if (op2.type == OP_ABS_LONG &&
            zero_fold_decide(as, op2.ref_sym_idx < 0 && op2.pcrel_sym_idx < 0 &&
                                 op2.disp >= -32768 && op2.disp <= 32767 && unknown2 == unknown1))
            op2.type = OP_ABS_SHORT;
    }

    int src_mode, src_reg, dst_mode, dst_reg;

    /* ---- NOP ---- */
    if (strcmp(base, "NOP") == 0) { emit16(as, 0x4E71); return true; }

    /* ---- RTS ---- */
    if (strcmp(base, "RTS") == 0) { emit16(as, 0x4E75); return true; }

    /* ---- RTE ---- */
    if (strcmp(base, "RTE") == 0) { emit16(as, 0x4E73); return true; }

    /* ---- RTR ---- */
    if (strcmp(base, "RTR") == 0) { emit16(as, 0x4E77); return true; }

    /* ---- RESET ---- */
    if (strcmp(base, "RESET") == 0) { emit16(as, 0x4E70); return true; }

    /* ---- TRAPV ---- */
    if (strcmp(base, "TRAPV") == 0) { emit16(as, 0x4E76); return true; }

    /* ---- ILLEGAL ---- */
    if (strcmp(base, "ILLEGAL") == 0) { emit16(as, 0x4AFC); return true; }

    /* ---- STOP #imm ---- */
    if (strcmp(base, "STOP") == 0) {
        emit16(as, 0x4E72);
        emit16(as, (uint16_t)op1.imm);
        return true;
    }

    /* ---- TRAP #vector ---- */
    if (strcmp(base, "TRAP") == 0) {
        emit16(as, 0x4E40 | (op1.imm & 0xF));
        return true;
    }

    /* ---- LINK An,#disp ---- */
    if (strcmp(base, "LINK") == 0) {
        emit16(as, 0x4E50 | op1.reg);
        emit16(as, (uint16_t)(int16_t)op2.imm);
        return true;
    }

    /* ---- UNLK An ---- */
    if (strcmp(base, "UNLK") == 0) {
        emit16(as, 0x4E58 | op1.reg);
        return true;
    }

    /* ---- MOVE ---- */
    if (strcmp(base, "MOVE") == 0) {
        /* MOVE to/from SR, CCR, USP */
        if (op1.type == OP_SR) {
            encode_ea(&op2, &dst_mode, &dst_reg);
            emit16(as, 0x40C0 | (dst_mode << 3) | dst_reg);
            emit_ea_extension(as, &op2, 2);
            return true;
        }
        if (op2.type == OP_SR) {
            encode_ea(&op1, &src_mode, &src_reg);
            emit16(as, 0x46C0 | (src_mode << 3) | src_reg);
            emit_ea_extension(as, &op1, 2);
            return true;
        }
        if (op2.type == OP_CCR) {
            encode_ea(&op1, &src_mode, &src_reg);
            emit16(as, 0x44C0 | (src_mode << 3) | src_reg);
            emit_ea_extension(as, &op1, 2);
            return true;
        }
        if (op1.type == OP_USP) {
            emit16(as, 0x4E68 | op2.reg);
            return true;
        }
        if (op2.type == OP_USP) {
            emit16(as, 0x4E60 | op1.reg);
            return true;
        }

        /* Regular MOVE */
        encode_ea(&op1, &src_mode, &src_reg);
        encode_ea(&op2, &dst_mode, &dst_reg);
        int sz_enc;
        switch (size) {
            case 1: sz_enc = 1; break;
            case 2: sz_enc = 3; break;
            case 4: sz_enc = 2; break;
            default: sz_enc = 3; break;
        }
        emit16(as, (sz_enc << 12) | (dst_reg << 9) | (dst_mode << 6) | (src_mode << 3) | src_reg);
        emit_ea_extension(as, &op1, size);
        emit_ea_extension(as, &op2, size);
        return true;
    }

    /* ---- ADDA, SUBA, CMPA ---- */
    if (strcmp(base, "ADDA") == 0 || strcmp(base, "SUBA") == 0 || strcmp(base, "CMPA") == 0) {
        encode_ea(&op1, &src_mode, &src_reg);
        int base_op;
        if (strcmp(base, "ADDA") == 0) base_op = 0xD000;
        else if (strcmp(base, "SUBA") == 0) base_op = 0x9000;
        else base_op = 0xB000;
        int sz = (size == 4) ? 7 : 3;
        emit16(as, base_op | (op2.reg << 9) | (sz << 6) | (src_mode << 3) | src_reg);
        emit_ea_extension(as, &op1, size);
        return true;
    }

    /* ---- MOVEA ---- */
    if (strcmp(base, "MOVEA") == 0) {
        encode_ea(&op1, &src_mode, &src_reg);
        int sz_enc = (size == 4) ? 2 : 3;
        emit16(as, (sz_enc << 12) | (op2.reg << 9) | (1 << 6) | (src_mode << 3) | src_reg);
        emit_ea_extension(as, &op1, size);
        return true;
    }

    /* ---- MOVEQ ---- */
    if (strcmp(base, "MOVEQ") == 0) {
        emit16(as, 0x7000 | (op2.reg << 9) | (op1.imm & 0xFF));
        return true;
    }

    /* ---- MOVEM ---- */
    if (strcmp(base, "MOVEM") == 0) {
        int sz = (size == 4) ? 1 : 0;
        /* A list of one register (LIBHW's `MOVEM.L (SP)+,A0`). Apple-ABI only. */
        for (operand_t *op = &op1; as->pc_relative_refs && op; op = (op == &op1) ? &op2 : NULL) {
            if (op->type != OP_DATA_REG && op->type != OP_ADDR_REG) continue;
            op->regmask = (uint16_t)(1u << (op->reg + (op->type == OP_ADDR_REG ? 8 : 0)));
            op->type = OP_REG_LIST;
        }
        if (op1.type == OP_REG_LIST) {
            /* Register to memory */
            encode_ea(&op2, &dst_mode, &dst_reg);
            emit16(as, 0x4880 | (sz << 6) | (dst_mode << 3) | dst_reg);
            uint16_t mask = op1.regmask;
            if (op2.type == OP_PRE_DEC) {
                /* Reverse bit order for predecrement */
                uint16_t rev = 0;
                for (int i = 0; i < 16; i++)
                    if (mask & (1 << i)) rev |= (1 << (15 - i));
                mask = rev;
            }
            emit16(as, mask);
            emit_ea_extension(as, &op2, size);
        } else {
            /* Memory to register */
            encode_ea(&op1, &src_mode, &src_reg);
            emit16(as, 0x4C80 | (sz << 6) | (src_mode << 3) | src_reg);
            emit16(as, op2.regmask);
            emit_ea_extension(as, &op1, size);
        }
        return true;
    }

    /* ---- LEA ea,An ---- */
    if (strcmp(base, "LEA") == 0) {
        encode_ea(&op1, &src_mode, &src_reg);
        emit16(as, 0x41C0 | (op2.reg << 9) | (src_mode << 3) | src_reg);
        emit_ea_extension(as, &op1, 4);
        return true;
    }

    /* ---- PEA ea ---- */
    if (strcmp(base, "PEA") == 0) {
        encode_ea(&op1, &src_mode, &src_reg);
        emit16(as, 0x4840 | (src_mode << 3) | src_reg);
        emit_ea_extension(as, &op1, 4);
        return true;
    }

    /* ---- CLR ---- */
    if (strcmp(base, "CLR") == 0) {
        encode_ea(&op1, &dst_mode, &dst_reg);
        emit16(as, 0x4200 | (size_enc(size) << 6) | (dst_mode << 3) | dst_reg);
        emit_ea_extension(as, &op1, size);
        return true;
    }

    /* ---- TST ---- */
    if (strcmp(base, "TST") == 0) {
        encode_ea(&op1, &dst_mode, &dst_reg);
        emit16(as, 0x4A00 | (size_enc(size) << 6) | (dst_mode << 3) | dst_reg);
        emit_ea_extension(as, &op1, size);
        return true;
    }

    /* ---- NEG, NEGX, NOT ---- */
    if (strcmp(base, "NEG") == 0 || strcmp(base, "NEGX") == 0 || strcmp(base, "NOT") == 0) {
        int op_base;
        if (strcmp(base, "NEGX") == 0) op_base = 0x4000;
        else if (strcmp(base, "NEG") == 0) op_base = 0x4400;
        else op_base = 0x4600;
        encode_ea(&op1, &dst_mode, &dst_reg);
        emit16(as, op_base | (size_enc(size) << 6) | (dst_mode << 3) | dst_reg);
        emit_ea_extension(as, &op1, size);
        return true;
    }

    /* ---- EXT ---- */
    if (strcmp(base, "EXT") == 0) {
        int opcode = (size == 4) ? 0x48C0 : 0x4880;
        emit16(as, opcode | op1.reg);
        return true;
    }

    /* ---- SWAP ---- */
    if (strcmp(base, "SWAP") == 0) {
        emit16(as, 0x4840 | op1.reg);
        return true;
    }

    /* ---- EXG ---- */
    if (strcmp(base, "EXG") == 0) {
        int opmode;
        if (op1.type == OP_DATA_REG && op2.type == OP_DATA_REG) opmode = 0x08;
        else if (op1.type == OP_ADDR_REG && op2.type == OP_ADDR_REG) opmode = 0x09;
        else opmode = 0x11;
        int rx = (op1.type == OP_DATA_REG || (op1.type == OP_ADDR_REG && opmode != 0x11)) ? op1.reg : op1.reg;
        int ry = op2.reg;
        emit16(as, 0xC100 | (rx << 9) | (opmode << 3) | ry);
        return true;
    }

    /* ---- ADD, SUB, AND, OR, CMP, EOR ---- */
    {
        static const struct { const char *name; int base_op; } alu_ops[] = {
            {"ADD", 0xD000}, {"SUB", 0x9000}, {"CMP", 0xB000},
            {"AND", 0xC000}, {"OR",  0x8000},
            {NULL, 0}
        };
        for (int i = 0; alu_ops[i].name; i++) {
            if (strcmp(base, alu_ops[i].name) != 0) continue;

            /* `CMP.L #1,24(A6)` (UNPACK.TEXT) is CMPI: there is no register
             * operand. Apple-ABI only; the legacy targets keep their output. */
            /* Apple's assembler also uses the immediate form for a data
             * register (`CMP.B #$80,D0` is 0C00 0080 in system.lld). */
            if (as->pc_relative_refs && op2.type != OP_ADDR_REG &&
                (op2.type != OP_DATA_REG || op1.type == OP_IMMEDIATE)) {
                if (op1.type == OP_IMMEDIATE) {
                    static const int imm_form[] = { 0x0600, 0x0400, 0x0C00, 0x0200, 0x0000 };
                    encode_ea(&op2, &dst_mode, &dst_reg);
                    emit16(as, imm_form[i] | (size_enc(size) << 6) | (dst_mode << 3) | dst_reg);
                    if (size == 1) emit16(as, op1.imm & 0xFF);
                    else if (size == 2) emit16(as, op1.imm & 0xFFFF);
                    else emit32(as, op1.imm);
                    emit_ea_extension(as, &op2, size);
                    return true;
                }
                if (op1.type != OP_DATA_REG || i == 2) {
                    asm_error(as, "%s needs a data register or an immediate source for a memory destination", base);
                    return true;
                }
            }

            /* Determine direction */
            int dn_reg;
            bool to_ea;
            if (op2.type == OP_DATA_REG) {
                dn_reg = op2.reg;
                to_ea = false; /* <ea> op Dn -> Dn */
            } else {
                dn_reg = op1.reg;
                to_ea = true;  /* Dn op <ea> -> <ea> */
            }

            operand_t *ea_op = to_ea ? &op2 : &op1;
            encode_ea(ea_op, &src_mode, &src_reg);

            int dir = to_ea ? 1 : 0;
            int sz = size_enc(size);

            /* ADDA/SUBA/CMPA */
            if (op2.type == OP_ADDR_REG) {
                sz = (size == 4) ? 7 : 3;
                encode_ea(&op1, &src_mode, &src_reg);
                emit16(as, alu_ops[i].base_op | (op2.reg << 9) | (sz << 6) | (src_mode << 3) | src_reg);
                emit_ea_extension(as, &op1, size);
                return true;
            }

            emit16(as, alu_ops[i].base_op | (dn_reg << 9) | (dir << 8) | (sz << 6) | (src_mode << 3) | src_reg);
            emit_ea_extension(as, ea_op, size);
            return true;
        }

        if (strcmp(base, "EOR") == 0) {
            if (as->pc_relative_refs && op1.type != OP_DATA_REG) {
                asm_error(as, "EOR needs a data register source");
                return true;
            }
            encode_ea(&op2, &dst_mode, &dst_reg);
            emit16(as, 0xB100 | (op1.reg << 9) | (size_enc(size) << 6) | (dst_mode << 3) | dst_reg);
            emit_ea_extension(as, &op2, size);
            return true;
        }
    }

    /* ---- ADDI, SUBI, CMPI, ANDI, ORI, EORI ---- */
    {
        static const struct { const char *name; int opcode; } imm_ops[] = {
            {"ORI",  0x0000}, {"ANDI", 0x0200}, {"SUBI", 0x0400},
            {"ADDI", 0x0600}, {"EORI", 0x0A00}, {"CMPI", 0x0C00},
            {NULL, 0}
        };
        for (int i = 0; imm_ops[i].name; i++) {
            if (strcmp(base, imm_ops[i].name) != 0) continue;
            /* ORI/ANDI/EORI to SR (word) or CCR (byte). Only for Apple-ABI
             * code: the legacy targets were tuned against the old encoding
             * (the immediate applied to D0) and must keep their output. */
            if (as->pc_relative_refs && (op2.type == OP_SR || op2.type == OP_CCR)) {
                if (imm_ops[i].opcode != 0x0000 && imm_ops[i].opcode != 0x0200 && imm_ops[i].opcode != 0x0A00) {
                    asm_error(as, "%s cannot target %s", base, op2.type == OP_SR ? "SR" : "CCR");
                    return true;
                }
                emit16(as, imm_ops[i].opcode | (op2.type == OP_SR ? 0x007C : 0x003C));
                emit16(as, op2.type == OP_SR ? (op1.imm & 0xFFFF) : (op1.imm & 0xFF));
                return true;
            }
            encode_ea(&op2, &dst_mode, &dst_reg);
            emit16(as, imm_ops[i].opcode | (size_enc(size) << 6) | (dst_mode << 3) | dst_reg);
            if (size == 1) emit16(as, op1.imm & 0xFF);
            else if (size == 2) emit16(as, op1.imm & 0xFFFF);
            else emit32(as, op1.imm);
            emit_ea_extension(as, &op2, size);
            return true;
        }
    }

    /* ---- ADDQ, SUBQ ---- */
    if (strcmp(base, "ADDQ") == 0 || strcmp(base, "SUBQ") == 0) {
        int data = op1.imm & 7;
        if (op1.imm == 8) data = 0;
        int sub = (strcmp(base, "SUBQ") == 0) ? 1 : 0;
        encode_ea(&op2, &dst_mode, &dst_reg);
        emit16(as, 0x5000 | (data << 9) | (sub << 8) | (size_enc(size) << 6) | (dst_mode << 3) | dst_reg);
        emit_ea_extension(as, &op2, size);
        return true;
    }

    /* ---- CMPM ---- */
    if (strcmp(base, "CMPM") == 0) {
        /* CMPM (Ay)+,(Ax)+  opcode: 1011 Ax 1 ss 001 Ay */
        int ax = op2.reg;
        int ay = op1.reg;
        emit16(as, 0xB108 | (ax << 9) | (size_enc(size) << 6) | ay);
        return true;
    }

    /* ---- ADDX, SUBX ---- */
    if (strcmp(base, "ADDX") == 0 || strcmp(base, "SUBX") == 0) {
        int sub = (strcmp(base, "SUBX") == 0) ? 1 : 0;
        int rm = (op1.type == OP_PRE_DEC) ? 1 : 0;
        int rx = op2.reg;
        int ry = op1.reg;
        /* ADDX: 1101 Rx 1 ss 00 rm Ry  SUBX: 1001 Rx 1 ss 00 rm Ry */
        uint16_t base_op = sub ? 0x9100 : 0xD100;
        emit16(as, base_op | (rx << 9) | (size_enc(size) << 6) | (rm << 3) | ry);
        return true;
    }

    /* ---- MULU, MULS, DIVU, DIVS ---- */
    if (strcmp(base, "MULU") == 0 || strcmp(base, "MULS") == 0 ||
        strcmp(base, "DIVU") == 0 || strcmp(base, "DIVS") == 0) {
        encode_ea(&op1, &src_mode, &src_reg);
        int base_op;
        if (strcmp(base, "MULU") == 0) base_op = 0xC0C0;
        else if (strcmp(base, "MULS") == 0) base_op = 0xC1C0;
        else if (strcmp(base, "DIVU") == 0) base_op = 0x80C0;
        else base_op = 0x81C0;
        emit16(as, base_op | (op2.reg << 9) | (src_mode << 3) | src_reg);
        emit_ea_extension(as, &op1, 2);
        return true;
    }

    /* ---- Shifts: ASL, ASR, LSL, LSR, ROL, ROR, ROXL, ROXR ---- */
    {
        static const struct { const char *name; int type; int dir; } shifts[] = {
            {"ASR", 0, 0}, {"ASL", 0, 1}, {"LSR", 1, 0}, {"LSL", 1, 1},
            {"ROXR", 2, 0}, {"ROXL", 2, 1}, {"ROR", 3, 0}, {"ROL", 3, 1},
            {NULL, 0, 0}
        };
        for (int i = 0; shifts[i].name; i++) {
            if (strcmp(base, shifts[i].name) != 0) continue;

            if (op2.type == OP_NONE || op2.type == OP_DATA_REG || op2.type == OP_ADDR_IND ||
                op2.type == OP_POST_INC || op2.type == OP_PRE_DEC || op2.type == OP_DISP_AN ||
                op2.type == OP_ABS_SHORT || op2.type == OP_ABS_LONG) {
                if (op2.type == OP_NONE) {
                    /* Memory shift: op ea */
                    encode_ea(&op1, &dst_mode, &dst_reg);
                    emit16(as, 0xE0C0 | (shifts[i].type << 9) | (shifts[i].dir << 8) | (dst_mode << 3) | dst_reg);
                    emit_ea_extension(as, &op1, 2);
                } else {
                    /* Register shift */
                    int count;
                    int ir;
                    if (op1.type == OP_IMMEDIATE) {
                        count = op1.imm & 7;
                        if (op1.imm == 8) count = 0;
                        ir = 0;
                    } else {
                        count = op1.reg;
                        ir = 1;
                    }
                    emit16(as, 0xE000 | (count << 9) | (shifts[i].dir << 8) | (size_enc(size) << 6) | (ir << 5) | (shifts[i].type << 3) | op2.reg);
                }
                return true;
            }
        }
    }

    /* ---- BTST, BCHG, BCLR, BSET ---- */
    {
        static const struct { const char *name; int type; } bits[] = {
            {"BTST", 0}, {"BCHG", 1}, {"BCLR", 2}, {"BSET", 3}, {NULL, 0}
        };
        for (int i = 0; bits[i].name; i++) {
            if (strcmp(base, bits[i].name) != 0) continue;
            encode_ea(&op2, &dst_mode, &dst_reg);
            if (op1.type == OP_IMMEDIATE) {
                /* Static */
                emit16(as, 0x0800 | (bits[i].type << 6) | (dst_mode << 3) | dst_reg);
                emit16(as, op1.imm & 0xFF);
            } else {
                /* Dynamic */
                emit16(as, 0x0100 | (op1.reg << 9) | (bits[i].type << 6) | (dst_mode << 3) | dst_reg);
            }
            emit_ea_extension(as, &op2, 1);
            return true;
        }
    }

    /* ---- Bcc, BRA, BSR ---- */
    if (base[0] == 'B' && strlen(base) >= 2) {
        int cc = -1;
        if (strcmp(base, "BRA") == 0) cc = 0;
        else if (strcmp(base, "BSR") == 0) cc = 1;
        else cc = parse_cc(base + 1);

        if (cc >= 0) {
            int32_t target = op1.disp;
            /* `BNE.S *+6`: the operand parser already made a `*` expression
             * relative to the extension word. */
            if (as->pc_relative_refs && op1.type == OP_DISP_PC) target = op1.disp + (int32_t)(as->pc + 2);
            int32_t disp = target - (as->pc + 2);
            note_local_ref(as, target);

            /* Check for .S suffix (byte displacement) */
            bool force_short = (mnemonic[strlen(mnemonic) - 1] == 'S' || mnemonic[strlen(mnemonic) - 1] == 's')
                               && mnemonic[strlen(mnemonic) - 2] == '.';

            /* Apple's assembler gives BLO the word form even with `.S`
             * (system.lld, KEYBD's `BLO.S @3` is 6500 xxxx). */
            if (as->pc_relative_refs && strcmp(base, "BLO") == 0) force_short = false;

            if (force_short) {
                int site = as->short_branch_seq++;
                if (site >= as->long_branch_capacity) {
                    int cap = as->long_branch_capacity ? as->long_branch_capacity * 2 : 1024;
                    while (cap <= site) cap *= 2;
                    uint8_t *grown = realloc(as->long_branch, (size_t)cap);
                    if (!grown) {
                        asm_error(as, "out of memory");
                        return false;
                    }
                    memset(grown + as->long_branch_capacity, 0,
                           (size_t)(cap - as->long_branch_capacity));
                    as->long_branch = grown;
                    as->long_branch_capacity = cap;
                }
                if (as->long_branch[site]) {
                    emit16(as, 0x6000 | (cc << 8));
                    emit16(as, (uint16_t)(int16_t)disp);
                    return true;
                }
                if (as->pass == 2 && (disp < -128 || disp > 127 || disp == 0)) {
                    as->long_branch[site] = 1;
                    as->branch_overflow = true;
                }
                emit16(as, 0x6000 | (cc << 8) | (disp & 0xFF));
            } else {
                /* Always use word displacement (4 bytes) to ensure
                 * consistent sizes between pass 1 and pass 2. Auto-
                 * optimizing to byte would cause size changes when
                 * forward @-label references resolve on pass 2. */
                emit16(as, 0x6000 | (cc << 8));
                emit16(as, (uint16_t)(int16_t)disp);
            }
            return true;
        }
    }

    /* ---- DBcc ---- */
    if (base[0] == 'D' && base[1] == 'B') {
        int cc = parse_cc(base + 2);
        /* DBRA and DBF are aliases — both encode cc=1 (False), so the loop
         * continues until D[reg] underflows. Encoding as cc=0 (DBT) causes
         * the loop to bail after a single iteration because DBT's condition
         * is always TRUE → fall through to next instruction. */
        if (cc < 0 && (str_eq_nocase(base + 2, "RA") ||
                       str_eq_nocase(base + 2, "F"))) cc = 1;
        if (cc >= 0) {
            int32_t target = op2.disp;
            if (as->pc_relative_refs && op2.type == OP_DISP_PC) target = op2.disp + (int32_t)(as->pc + 2);
            int32_t disp = target - (as->pc + 2);
            note_local_ref(as, target);
            emit16(as, 0x50C8 | (cc << 8) | op1.reg);
            emit16(as, (uint16_t)(int16_t)disp);
            return true;
        }
    }

    /* ---- Scc ---- */
    if (base[0] == 'S' && strlen(base) >= 2) {
        int cc = parse_cc(base + 1);
        if (cc >= 0) {
            encode_ea(&op1, &dst_mode, &dst_reg);
            emit16(as, 0x50C0 | (cc << 8) | (dst_mode << 3) | dst_reg);
            emit_ea_extension(as, &op1, 1);
            return true;
        }
    }

    /* ---- JMP, JSR ---- */
    if (strcmp(base, "JMP") == 0) {
        encode_ea(&op1, &dst_mode, &dst_reg);
        emit16(as, 0x4EC0 | (dst_mode << 3) | dst_reg);
        emit_ea_extension(as, &op1, 4);
        return true;
    }
    if (strcmp(base, "JSR") == 0) {
        encode_ea(&op1, &dst_mode, &dst_reg);
        emit16(as, 0x4E80 | (dst_mode << 3) | dst_reg);
        emit_ea_extension(as, &op1, 4);
        return true;
    }

    /* ---- CHK ---- */
    if (strcmp(base, "CHK") == 0) {
        encode_ea(&op1, &src_mode, &src_reg);
        emit16(as, 0x4180 | (op2.reg << 9) | (src_mode << 3) | src_reg);
        emit_ea_extension(as, &op1, 2);
        return true;
    }

    /* ---- TAS ---- */
    if (strcmp(base, "TAS") == 0) {
        encode_ea(&op1, &dst_mode, &dst_reg);
        emit16(as, 0x4AC0 | (dst_mode << 3) | dst_reg);
        emit_ea_extension(as, &op1, 1);
        return true;
    }

    /* ---- NBCD, ABCD, SBCD ---- */
    if (strcmp(base, "NBCD") == 0) {
        encode_ea(&op1, &dst_mode, &dst_reg);
        emit16(as, 0x4800 | (dst_mode << 3) | dst_reg);
        emit_ea_extension(as, &op1, 1);
        return true;
    }

    /* ---- MOVEP ---- */
    if (strcmp(base, "MOVEP") == 0) {
        int opmode;
        if (op1.type == OP_DATA_REG) {
            /* Dn -> d(An): register to memory */
            opmode = (size == 4) ? 7 : 6;
            emit16(as, 0x0008 | (op1.reg << 9) | (opmode << 6) | op2.reg);
            emit16(as, (uint16_t)(int16_t)op2.disp);
        } else {
            /* d(An) -> Dn: memory to register */
            opmode = (size == 4) ? 5 : 4;
            emit16(as, 0x0008 | (op2.reg << 9) | (opmode << 6) | op1.reg);
            emit16(as, (uint16_t)(int16_t)op1.disp);
        }
        return true;
    }

    /* If we failed with size suffix stripped, try with the original full mnemonic */
    if (strcmp(base, mnemonic) != 0) {
        /* Try again treating the whole thing as the base (e.g., MOVEQ, DBRA) */
        char orig[64];
        strncpy(orig, mnemonic, sizeof(orig) - 1);
        str_upper(orig);

        /* MOVEQ */
        if (strcmp(orig, "MOVEQ") == 0) {
            emit16(as, 0x7000 | (op2.reg << 9) | (op1.imm & 0xFF));
            return true;
        }

        /* DBRA = DBF */
        if (strcmp(orig, "DBRA") == 0) {
            int32_t target = op2.disp;
            if (op2.type == OP_ABS_LONG) target = op2.disp;
            int32_t disp = target - (as->pc + 2);
            note_local_ref(as, target);
            emit16(as, 0x51C8 | op1.reg);
            emit16(as, (uint16_t)(int16_t)disp);
            return true;
        }
    }

    asm_error(as, "unknown instruction: %s", mnemonic);
    return false;
}

/* ========================================================================
 * Directive handling
 * ======================================================================== */

/* Forward declaration — needed for .INCLUDE processing */
static void assemble_line(asm68k_t *as, const char *raw_line);

static bool handle_directive(asm68k_t *as, const char *directive, const char *args, const char *label) {
    char dir[64];
    strncpy(dir, directive, sizeof(dir) - 1);
    str_upper(dir);

    /* .PROC name[,stacksize] */
    if (strcmp(dir, ".PROC") == 0) {
        char name[ASM_MAX_LABEL];
        strncpy(name, args, ASM_MAX_LABEL - 1);
        /* Strip comma and anything after */
        char *comma = strchr(name, ',');
        if (comma) *comma = '\0';
        str_trim(name);
        if (name[0]) {
            as->local_scope++;  /* New scope for @-labels */
            if (as->pass == 1) {
                if (as->num_proc_starts >= (int)(sizeof(as->proc_starts) / sizeof(as->proc_starts[0])))
                    asm_error(as, "too many .PROC/.FUNC directives");
                else
                    as->proc_starts[as->num_proc_starts++] = as->pc;
            }
            add_symbol(as, name, SYM_PROC, as->pc);
        }
        return true;
    }

    /* .FUNC name[,stacksize] */
    if (strcmp(dir, ".FUNC") == 0) {
        char name[ASM_MAX_LABEL];
        strncpy(name, args, ASM_MAX_LABEL - 1);
        char *comma = strchr(name, ',');
        if (comma) *comma = '\0';
        str_trim(name);
        if (name[0]) {
            as->local_scope++;  /* New scope for @-labels */
            if (as->pass == 1) {
                if (as->num_proc_starts >= (int)(sizeof(as->proc_starts) / sizeof(as->proc_starts[0])))
                    asm_error(as, "too many .PROC/.FUNC directives");
                else
                    as->proc_starts[as->num_proc_starts++] = as->pc;
            }
            add_symbol(as, name, SYM_FUNC, as->pc);
        }
        return true;
    }

    /* .DEF name[,name,...] */
    if (strcmp(dir, ".DEF") == 0) {
        char buf[512];
        strncpy(buf, args, sizeof(buf) - 1);
        buf[sizeof(buf) - 1] = '\0';
        char *tok = strtok(buf, ",");
        while (tok) {
            while (*tok == ' ' || *tok == '\t') tok++;
            char name[ASM_MAX_LABEL];
            strncpy(name, tok, ASM_MAX_LABEL - 1);
            name[ASM_MAX_LABEL - 1] = '\0';
            str_trim(name);
            if (name[0]) {
                int idx = find_symbol(as, name);
                if (idx >= 0) {
                    as->symbols[idx].exported = true;
                    as->symbols[idx].external = false;  /* .DEF means defined HERE */
                } else {
                    add_symbol(as, name, SYM_DEF, 0);
                }
            }
            tok = strtok(NULL, ",");
        }
        return true;
    }

    /* .REF name[,name,...] */
    if (strcmp(dir, ".REF") == 0) {
        char buf[512];
        strncpy(buf, args, sizeof(buf) - 1);
        buf[sizeof(buf) - 1] = '\0';
        char *tok = strtok(buf, ",");
        while (tok) {
            while (*tok == ' ' || *tok == '\t') tok++;
            char name[ASM_MAX_LABEL];
            strncpy(name, tok, ASM_MAX_LABEL - 1);
            name[ASM_MAX_LABEL - 1] = '\0';
            str_trim(name);
            if (name[0]) {
                int idx = find_symbol(as, name);
                if (idx < 0) {
                    add_symbol(as, name, SYM_REF, 0);
                }
            }
            tok = strtok(NULL, ",");
        }
        return true;
    }

    /* .EQU or just EQU: label .EQU value */
    if (strcmp(dir, ".EQU") == 0 || strcmp(dir, "EQU") == 0) {
        if (label[0]) {
            int32_t val = eval_expr(as, args);
            add_symbol(as, label, SYM_EQU, val);
        }
        return true;
    }

    /* .INCLUDE filename */
    if (strcmp(dir, ".INCLUDE") == 0) {
        char inc_name[256];
        strncpy(inc_name, args, sizeof(inc_name) - 1);
        inc_name[sizeof(inc_name) - 1] = '\0';
        /* Strip trailing comment (everything after ;) */
        char *semi = strchr(inc_name, ';');
        if (semi) *semi = '\0';
        str_trim(inc_name);

        /* Resolve Lisa-style include path to archive path.
         * Lisa paths like "source/pascaldefs.text" map to archive names like
         * "source-PASCALDEFS.TEXT.unix.txt" in the same directory.
         * The convention: replace / with - and append .unix.txt */
        char resolved[512];
        bool found = false;

        /* Strategy 1: direct path under base_dir */
        snprintf(resolved, sizeof(resolved), "%s/%s", as->base_dir, inc_name);
        FILE *f = fopen(resolved, "r");
        if (f) { found = true; }

        /* Strategy 2: direct path + .unix.txt */
        if (!f) {
            snprintf(resolved, sizeof(resolved), "%s/%s.unix.txt", as->base_dir, inc_name);
            f = fopen(resolved, "r");
            if (f) found = true;
        }

        /* Strategy 3: convert Lisa path: source/file.text → source-FILE.TEXT.unix.txt */
        if (!f) {
            char mapped[256];
            strncpy(mapped, inc_name, sizeof(mapped) - 1);
            mapped[sizeof(mapped) - 1] = '\0';
            /* Replace / with - */
            for (char *c = mapped; *c; c++) {
                if (*c == '/') *c = '-';
            }
            /* Try exact case with .unix.txt */
            snprintf(resolved, sizeof(resolved), "%s/%s.unix.txt", as->base_dir, mapped);
            f = fopen(resolved, "r");
            if (f) found = true;
        }

        /* Strategy 4: uppercase the mapped name */
        if (!f) {
            char mapped[256];
            strncpy(mapped, inc_name, sizeof(mapped) - 1);
            mapped[sizeof(mapped) - 1] = '\0';
            for (char *c = mapped; *c; c++) {
                if (*c == '/') *c = '-';
                else *c = toupper((unsigned char)*c);
            }
            snprintf(resolved, sizeof(resolved), "%s/%s.unix.txt", as->base_dir, mapped);
            f = fopen(resolved, "r");
            if (f) found = true;
        }

        /* Strategy 5a: infer library prefix from base_dir (e.g. in LIBPL dir, paslibequs.text → libpl-PASLIBEQUS.TEXT.unix.txt) */
        if (!f) {
            /* Extract last directory component to use as prefix */
            const char *dir_end = as->base_dir + strlen(as->base_dir);
            const char *dir_start = dir_end - 1;
            while (dir_start > as->base_dir && *dir_start != '/') dir_start--;
            if (*dir_start == '/') dir_start++;
            char dir_prefix[64];
            size_t plen = dir_end - dir_start;
            if (plen < sizeof(dir_prefix)) {
                strncpy(dir_prefix, dir_start, plen);
                dir_prefix[plen] = '\0';
                char lower_pref[64];
                strncpy(lower_pref, dir_prefix, sizeof(lower_pref));
                for (char *c = lower_pref; *c; c++) *c = tolower((unsigned char)*c);

                /* Strip .text suffix from inc_name if present */
                char base_name[128];
                strncpy(base_name, inc_name, sizeof(base_name) - 1);
                base_name[sizeof(base_name) - 1] = '\0';
                char *dot = strcasestr(base_name, ".text");
                if (dot) *dot = '\0';

                const char *sfx5[] = { ".TEXT.unix.txt", ".text.unix.txt", NULL };
                for (int si = 0; sfx5[si] && !f; si++) {
                    /* Try: basedir/prefix-FILENAME.TEXT.unix.txt */
                    char upper_name[128];
                    strncpy(upper_name, base_name, sizeof(upper_name));
                    for (char *c = upper_name; *c; c++) *c = toupper((unsigned char)*c);
                    snprintf(resolved, sizeof(resolved), "%s/%s-%s%s",
                             as->base_dir, lower_pref, upper_name, sfx5[si]);
                    f = fopen(resolved, "r");
                    if (!f) {
                        /* Try original case */
                        snprintf(resolved, sizeof(resolved), "%s/%s-%s%s",
                                 as->base_dir, lower_pref, base_name, sfx5[si]);
                        f = fopen(resolved, "r");
                    }
                }
                if (f) found = true;
            }
        }

        /* Strategy 5b: same-directory self-reference (e.g. source/pascaldefs.text
         * from within OS dir → source-PASCALDEFS.TEXT.unix.txt) */
        if (!f) {
            char *sl = strchr(inc_name, '/');
            if (sl) {
                char prefix[64], filename[128];
                size_t dlen = sl - inc_name;
                if (dlen < sizeof(prefix)) {
                    strncpy(prefix, inc_name, dlen);
                    prefix[dlen] = '\0';
                    strncpy(filename, sl + 1, sizeof(filename) - 1);
                    filename[sizeof(filename) - 1] = '\0';

                    /* Strip .text suffix from filename if present (avoid double .text) */
                    char *dot = strcasestr(filename, ".text");
                    if (dot) *dot = '\0';

                    /* Lowercase prefix for filename convention */
                    char lower_prefix[64];
                    strncpy(lower_prefix, prefix, sizeof(lower_prefix));
                    for (char *c = lower_prefix; *c; c++) *c = tolower((unsigned char)*c);

                    /* Try: base_dir/prefix-filename.TEXT.unix.txt (various cases) */
                    const char *suffixes[] = {
                        ".TEXT.unix.txt", ".text.unix.txt", ".unix.txt", NULL
                    };
                    for (int si = 0; suffixes[si] && !f; si++) {
                        /* lowercase prefix - original case filename */
                        snprintf(resolved, sizeof(resolved), "%s/%s-%s%s",
                                 as->base_dir, lower_prefix, filename, suffixes[si]);
                        f = fopen(resolved, "r");
                        if (!f) {
                            /* lowercase prefix - UPPERCASE filename */
                            char upper_file[128];
                            strncpy(upper_file, filename, sizeof(upper_file));
                            for (char *c = upper_file; *c; c++) *c = toupper((unsigned char)*c);
                            snprintf(resolved, sizeof(resolved), "%s/%s-%s%s",
                                     as->base_dir, lower_prefix, upper_file, suffixes[si]);
                            f = fopen(resolved, "r");
                        }
                    }
                    if (f) found = true;
                }
            }
        }

        /* Strategy 6: try include paths with library convention */
        if (!f) {
            for (int i = 0; i < as->num_include_paths && !f; i++) {
                /* Direct */
                snprintf(resolved, sizeof(resolved), "%s/%s", as->include_paths[i], inc_name);
                f = fopen(resolved, "r");
                if (!f) {
                    snprintf(resolved, sizeof(resolved), "%s/%s.unix.txt", as->include_paths[i], inc_name);
                    f = fopen(resolved, "r");
                }
                /* Lisa library convention: LibXX/file.text → LIBXX/libxx-FILE.TEXT.unix.txt */
                if (!f) {
                    char *sl2 = strchr(inc_name, '/');
                    if (sl2) {
                        char libdir[64], filename2[128];
                        size_t dlen2 = sl2 - inc_name;
                        if (dlen2 < sizeof(libdir)) {
                            strncpy(libdir, inc_name, dlen2);
                            libdir[dlen2] = '\0';
                            strncpy(filename2, sl2 + 1, sizeof(filename2) - 1);
                            /* Strip .text suffix to avoid double .text */
                            char *dot6 = strcasestr(filename2, ".text");
                            if (dot6) *dot6 = '\0';
                            char upper_dir[64], lower_dir[64];
                            strncpy(upper_dir, libdir, sizeof(upper_dir));
                            for (char *c = upper_dir; *c; c++) *c = toupper((unsigned char)*c);
                            strncpy(lower_dir, libdir, sizeof(lower_dir));
                            for (char *c = lower_dir; *c; c++) *c = tolower((unsigned char)*c);

                            const char *sfx[] = { ".text.unix.txt", ".TEXT.unix.txt", ".unix.txt", NULL };
                            for (int si = 0; sfx[si] && !f; si++) {
                                snprintf(resolved, sizeof(resolved), "%s/%s/%s-%s%s",
                                         as->include_paths[i], upper_dir, lower_dir, filename2, sfx[si]);
                                f = fopen(resolved, "r");
                                if (!f) {
                                    char upper_file[128];
                                    strncpy(upper_file, filename2, sizeof(upper_file));
                                    for (char *c = upper_file; *c; c++) *c = toupper((unsigned char)*c);
                                    snprintf(resolved, sizeof(resolved), "%s/%s/%s-%s%s",
                                             as->include_paths[i], upper_dir, lower_dir, upper_file, sfx[si]);
                                    f = fopen(resolved, "r");
                                }
                            }
                        }
                    }
                }
                if (f) found = true;
            }
        }

        if (found && f) {
            /* Read and assemble the included file */
            fseek(f, 0, SEEK_END);
            long size = ftell(f);
            fseek(f, 0, SEEK_SET);
            char *inc_source = malloc(size + 1);
            if (inc_source) {
                fread(inc_source, 1, size, f);
                inc_source[size] = '\0';
                fclose(f);

                /* Save current state */
                char saved_file[256];
                int saved_line = as->line_num;
                strncpy(saved_file, as->current_file, sizeof(saved_file) - 1);
                strncpy(as->current_file, resolved, sizeof(as->current_file) - 1);

                /* Assemble included content line by line */
                const char *p = inc_source;
                char line[ASM_MAX_LINE];
                as->line_num = 0;
                while (*p) {
                    as->line_num++;
                    int li = 0;
                    while (*p && *p != '\n' && *p != '\r' && li < ASM_MAX_LINE - 1) {
                        line[li++] = *p++;
                    }
                    line[li] = '\0';
                    if (*p == '\r') p++;
                    if (*p == '\n') p++;
                    assemble_line(as, line);
                }

                /* Restore state */
                strncpy(as->current_file, saved_file, sizeof(as->current_file) - 1);
                as->line_num = saved_line;
                free(inc_source);
            } else {
                fclose(f);
            }
        } else {
            if (f) fclose(f);
            if (as->pass == 2) {
                asm_error(as, "cannot resolve .INCLUDE '%s'", inc_name);
            }
        }
        return true;
    }

    /* .IF / .ENDC / .ELSE */
    if (strcmp(dir, ".IF") == 0) {
        int32_t val = eval_expr(as, args);
        if (as->cond_depth < ASM_MAX_COND_DEPTH) {
            /* Inside a skipped region nothing assembles, whatever this
             * condition or its .ELSE says (LIBHW's TAIL macro nests them). */
            bool enclosing = !as->pc_relative_refs || as->cond_depth == 0 ||
                             as->cond_stack[as->cond_depth - 1].active;
            as->cond_stack[as->cond_depth].active = enclosing && (val != 0);
            as->cond_stack[as->cond_depth].had_true = !enclosing || (val != 0);
            as->cond_depth++;
        } else if (as->pc_relative_refs) {
            asm_error(as, ".IF nested deeper than %d", ASM_MAX_COND_DEPTH);
        }
        return true;
    }
    if (strcmp(dir, ".ELSE") == 0) {
        if (as->cond_depth > 0) {
            asm_cond_t *c = &as->cond_stack[as->cond_depth - 1];
            c->active = !c->had_true;
        }
        return true;
    }
    if (strcmp(dir, ".ENDC") == 0) {
        if (as->cond_depth > 0) as->cond_depth--;
        return true;
    }

    /* .MACRO / .ENDM */
    if (strcmp(dir, ".MACRO") == 0) {
        if (as->num_macros < ASM_MAX_MACROS) {
            as->in_macro_def = true;
            as->current_macro = as->num_macros++;
            /* Macro name can be in label field (name .MACRO) or args field (.MACRO name) */
            const char *mname = (label[0]) ? label : args;
            char macro_name[ASM_MAX_LABEL];
            strncpy(macro_name, mname, ASM_MAX_LABEL - 1);
            macro_name[ASM_MAX_LABEL - 1] = '\0';
            str_trim(macro_name);
            /* Strip any parameter list after the name */
            char *space = strchr(macro_name, ' ');
            if (space) *space = '\0';
            space = strchr(macro_name, '\t');
            if (space) *space = '\0';
            strncpy(as->macros[as->current_macro].name, macro_name, ASM_MAX_LABEL - 1);
            as->macros[as->current_macro].line_count = 0;
        }
        return true;
    }
    if (strcmp(dir, ".ENDM") == 0) {
        as->in_macro_def = false;
        return true;
    }

    /* Data directives */
    if (strcmp(dir, ".BYTE") == 0 || strcmp(dir, "DC.B") == 0) {
        /* Parse comma-separated byte values */
        char buf[256];
        strncpy(buf, args, sizeof(buf) - 1);
        char *tok = strtok(buf, ",");
        while (tok) {
            str_trim(tok);
            if (tok[0] == '\'' || tok[0] == '"') {
                /* String literal */
                char *p = tok + 1;
                while (*p && *p != tok[0]) { emit8(as, *p++); }
            } else {
                emit8(as, (uint8_t)eval_expr(as, tok));
            }
            tok = strtok(NULL, ",");
        }
        return true;
    }

    if (strcmp(dir, ".WORD") == 0 || strcmp(dir, "DC.W") == 0) {
        char buf[256];
        strncpy(buf, args, sizeof(buf) - 1);
        char *tok = strtok(buf, ",");
        while (tok) {
            str_trim(tok);
            emit16(as, (uint16_t)eval_expr(as, tok));
            tok = strtok(NULL, ",");
        }
        return true;
    }

    if (strcmp(dir, ".LONG") == 0 || strcmp(dir, "DC.L") == 0) {
        char buf[256];
        strncpy(buf, args, sizeof(buf) - 1);
        char *tok = strtok(buf, ",");
        while (tok) {
            str_trim(tok);
            emit32(as, (uint32_t)eval_expr(as, tok));
            tok = strtok(NULL, ",");
        }
        return true;
    }

    /* .BLOCK n — reserve n bytes */
    if (strcmp(dir, ".BLOCK") == 0 || strcmp(dir, "DS.B") == 0 ||
        strcmp(dir, "DS.W") == 0 || strcmp(dir, "DS.L") == 0) {
        int32_t count = eval_expr(as, args);
        int mult = 1;
        if (strcmp(dir, "DS.W") == 0) mult = 2;
        if (strcmp(dir, "DS.L") == 0) mult = 4;
        for (int32_t i = 0; i < count * mult; i++) emit8(as, 0);
        return true;
    }

    /* .ASCII 'string' */
    if (strcmp(dir, ".ASCII") == 0) {
        const char *p = args;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '\'' || *p == '"') {
            char delim = *p++;
            while (*p && *p != delim) emit8(as, *p++);
        }
        return true;
    }

    /* .ALIGN n — align to n-byte boundary */
    if (strcmp(dir, ".ALIGN") == 0 || strcmp(dir, "EVEN") == 0) {
        int align = (strcmp(dir, "EVEN") == 0) ? 2 : (int)eval_expr(as, args);
        if (align <= 0) align = 2;
        while (as->pc % align) emit8(as, 0);
        return true;
    }

    /* .SEG name — set segment name (for linker) */
    if (strcmp(dir, ".SEG") == 0) {
        if (as->pass == 2) {
            if (as->num_seg_marks >= 64) {
                asm_error(as, "more than 64 .SEG directives");
                return true;
            }
            const char *a = args;
            while (*a == ' ' || *a == '\t' || *a == '\'' || *a == '"') a++;
            size_t n = 0;
            while (a[n] && a[n] != '\'' && a[n] != '"' && a[n] != ' ' && a[n] != ';' &&
                   n < sizeof(as->seg_marks[0].seg) - 1)
                n++;
            memcpy(as->seg_marks[as->num_seg_marks].seg, a, n);
            as->seg_marks[as->num_seg_marks].seg[n] = '\0';
            as->seg_marks[as->num_seg_marks].start = as->pc;
            as->num_seg_marks++;
        }
        return true;
    }

    return false;
}

/* ========================================================================
 * Line parser
 * ======================================================================== */

static void assemble_line(asm68k_t *as, const char *raw_line) {
    char line[ASM_MAX_LINE];
    strncpy(line, raw_line, ASM_MAX_LINE - 1);
    line[ASM_MAX_LINE - 1] = '\0';

    /* Strip comment (;) */
    char *comment = strchr(line, ';');
    if (comment) *comment = '\0';

    /* Strip trailing whitespace only (preserve leading for column detection) */
    {
        char *end = line + strlen(line) - 1;
        while (end > line && isspace((unsigned char)*end)) *end-- = '\0';
    }
    /* Check if line is blank */
    {
        const char *check = line;
        while (isspace((unsigned char)*check)) check++;
        if (*check == '\0') return;
    }

    /* Check conditional assembly */
    if (as->cond_depth > 0 && !as->cond_stack[as->cond_depth - 1].active) {
        /* Only process .IF/.ELSE/.ENDC in inactive sections */
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '.') {
            char dir[64] = "";
            int i = 0;
            while (*p && !isspace((unsigned char)*p) && i < 63) dir[i++] = *p++;
            dir[i] = '\0';
            str_upper(dir);
            if (strcmp(dir, ".IF") == 0 || strcmp(dir, ".ELSE") == 0 || strcmp(dir, ".ENDC") == 0) {
                handle_directive(as, dir, p, "");
            }
        }
        return;
    }

    /* If in macro definition, collect lines */
    if (as->in_macro_def) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (p[0] == '.' && (str_eq_nocase(p, ".ENDM") || strncasecmp(p, ".ENDM", 5) == 0)) {
            as->in_macro_def = false;
            return;
        }
        asm_macro_t *m = &as->macros[as->current_macro];
        if (m->line_count < ASM_MAX_MACRO_LINES) {
            m->lines[m->line_count++] = strdup(line);
        }
        return;
    }

    /* Parse: [label] [directive/instruction] [operands] */
    char label[ASM_MAX_LABEL] = "";
    char *p = line;

    /* Label: starts at column 0, not whitespace, not directive.
     * Also handle @N local labels (e.g., @1, @100) at column 0. */
    if (!isspace((unsigned char)line[0]) && line[0] != '.') {
        int i = 0;
        while (*p && !isspace((unsigned char)*p) && *p != ':' && i < ASM_MAX_LABEL - 1) {
            label[i++] = *p++;
        }
        label[i] = '\0';
        if (*p == ':') p++;

        /* Check if next non-space is EQU */
        char *peek = p;
        while (*peek == ' ' || *peek == '\t') peek++;

        /* Handle: label EQU value (without dot) */
        if (strncasecmp(peek, "EQU", 3) == 0 && (peek[3] == ' ' || peek[3] == '\t')) {
            handle_directive(as, "EQU", peek + 3, label);
            return;
        }

        /* Handle: label .EQU value */
        if (strncasecmp(peek, ".EQU", 4) == 0 && (peek[4] == ' ' || peek[4] == '\t')) {
            handle_directive(as, ".EQU", peek + 4, label);
            return;
        }

        /* Define label at current PC */
        if (label[0]) {
            /* Non-@ labels start a new local scope for @-labels */
            if (label[0] != '@') {
                as->local_scope++;
            }
            add_symbol(as, label, SYM_LABEL, as->pc);
        }
    }

    /* Skip whitespace to get to mnemonic/directive */
    while (*p == ' ' || *p == '\t') p++;
    if (*p == '\0') return;

    /* Get mnemonic/directive */
    char mnemonic[64] = "";
    int mi = 0;
    while (*p && !isspace((unsigned char)*p) && mi < 63) {
        mnemonic[mi++] = *p++;
    }
    mnemonic[mi] = '\0';

    /* Skip whitespace to get operands */
    while (*p == ' ' || *p == '\t') p++;
    char *operands = p;
    str_trim(operands);

    /* @N local labels can appear indented (e.g., "     @1 SWAP D2").
     * If mnemonic starts with @, treat it as a label and re-parse the rest. */
    if (mnemonic[0] == '@') {
        add_symbol(as, mnemonic, SYM_LABEL, as->pc);
        /* The rest of the line (operands) is actually "INSTRUCTION OPERANDS" */
        if (operands[0]) {
            /* Re-parse: split operands into new mnemonic + new operands */
            char *np = operands;
            mi = 0;
            while (*np && !isspace((unsigned char)*np) && mi < 63) {
                mnemonic[mi++] = *np++;
            }
            mnemonic[mi] = '\0';
            while (*np == ' ' || *np == '\t') np++;
            operands = np;
            str_trim(operands);
            /* Fall through to process the actual instruction */
        } else {
            return; /* Label-only line */
        }
    }

    /* Is it a directive? (starts with . or is a known directive like DC.W, DS.B, EVEN) */
    if (mnemonic[0] == '.') {
        handle_directive(as, mnemonic, operands, label);
        return;
    }

    /* Check for EQU without dot */
    if (str_eq_nocase(mnemonic, "EQU")) {
        handle_directive(as, "EQU", operands, label);
        return;
    }

    /* DC.x and DS.x directives (no leading dot) */
    if (strncasecmp(mnemonic, "DC.", 3) == 0 || strncasecmp(mnemonic, "DS.", 3) == 0) {
        handle_directive(as, mnemonic, operands, label);
        return;
    }
    if (str_eq_nocase(mnemonic, "EVEN")) {
        handle_directive(as, "EVEN", operands, label);
        return;
    }

    /* Check if it's a macro invocation */
    for (int i = 0; i < as->num_macros; i++) {
        if (str_eq_nocase(as->macros[i].name, mnemonic)) {
            /* Parse macro arguments (comma-separated) */
            char *macro_args[16];
            int nargs = 0;
            if (operands[0]) {
                char argbuf[512];
                strncpy(argbuf, operands, sizeof(argbuf) - 1);
                argbuf[sizeof(argbuf) - 1] = '\0';
                char *tok = strtok(argbuf, ",");
                while (tok && nargs < 16) {
                    while (*tok == ' ' || *tok == '\t') tok++;
                    /* Trim trailing whitespace */
                    char *end = tok + strlen(tok) - 1;
                    while (end > tok && (*end == ' ' || *end == '\t')) *end-- = '\0';
                    macro_args[nargs] = strdup(tok);
                    nargs++;
                    tok = strtok(NULL, ",");
                }
            }
            /* Expand macro with parameter substitution */
            for (int j = 0; j < as->macros[i].line_count; j++) {
                const char *src = as->macros[i].lines[j];
                char expanded[ASM_MAX_LINE];
                int ei = 0;
                while (*src && ei < ASM_MAX_LINE - 1) {
                    if (*src == '%' && src[1] >= '1' && src[1] <= '9') {
                        int pn = src[1] - '1'; /* %1 = arg 0 */
                        if (pn < nargs && macro_args[pn]) {
                            const char *arg = macro_args[pn];
                            while (*arg && ei < ASM_MAX_LINE - 1) {
                                expanded[ei++] = *arg++;
                            }
                        }
                        src += 2;
                    } else {
                        expanded[ei++] = *src++;
                    }
                }
                expanded[ei] = '\0';
                assemble_line(as, expanded);
            }
            /* Free arg copies */
            for (int a = 0; a < nargs; a++) free(macro_args[a]);
            return;
        }
    }

    /* It's an instruction */
    assemble_instruction(as, mnemonic, operands);
}

/* Forward declaration for built-in macros */
static void add_builtin_macro(asm68k_t *as, const char *name, const char *line);

/* ========================================================================
 * Two-pass assembly driver
 * ======================================================================== */

static bool assemble_pass(asm68k_t *as, const char *source) {
    as->pc = 0;
    as->line_num = 0;
    as->cond_depth = 0;
    as->in_macro_def = false;

    /* Free and reset macros for this pass — they'll be re-collected.
     * This prevents the macro table from doubling on pass 2. */
    for (int i = 0; i < as->num_macros; i++) {
        for (int j = 0; j < as->macros[i].line_count; j++) {
            free(as->macros[i].lines[j]);
            as->macros[i].lines[j] = NULL;
        }
        as->macros[i].line_count = 0;
    }
    as->num_macros = 0;

    /* Re-add built-in macros */
    add_builtin_macro(as, "FCOMPOUND", "        FCOMPOUNDX");
    add_builtin_macro(as, "FANNUITY",  "        FANNUITYX");

    /* Reset sections for this pass */
    for (int i = 0; i < as->num_sections; i++) {
        as->sections[i].size = 0;
    }

    const char *p = source;
    char line[ASM_MAX_LINE];

    while (*p) {
        as->line_num++;
        int i = 0;
        while (*p && *p != '\n' && *p != '\r' && i < ASM_MAX_LINE - 1) {
            line[i++] = *p++;
        }
        line[i] = '\0';
        if (*p == '\r') p++;
        if (*p == '\n') p++;

        assemble_line(as, line);
    }

    return as->num_errors == 0;
}

/* ========================================================================
 * Public API
 * ======================================================================== */

static void add_builtin_macro(asm68k_t *as, const char *name, const char *line) {
    if (as->num_macros >= ASM_MAX_MACROS) return;
    int idx = as->num_macros++;
    strncpy(as->macros[idx].name, name, ASM_MAX_LABEL - 1);
    as->macros[idx].lines[0] = strdup(line);
    as->macros[idx].line_count = 1;
    as->macros[idx].param_count = 0;
}

void asm68k_init(asm68k_t *as) {
    memset(as, 0, sizeof(asm68k_t));

    /* Built-in macros for SANE floating-point library.
     * FCOMPOUND/FANNUITY are missing from sanemacs but used in elemsASM.
     * They're equivalent to the X (extended precision) variants. */
    add_builtin_macro(as, "FCOMPOUND", "        FCOMPOUNDX");
    add_builtin_macro(as, "FANNUITY",  "        FANNUITYX");
}

void asm68k_free(asm68k_t *as) {
    for (int i = 0; i < as->num_sections; i++) {
        free(as->sections[i].data);
    }
    for (int i = 0; i < as->num_macros; i++) {
        for (int j = 0; j < as->macros[i].line_count; j++) {
            free(as->macros[i].lines[j]);
        }
    }
    if (as->output) free(as->output);
    free(as->long_branch);
    free(as->data_ref_is_label);
    free(as->local_refs);
    free(as->zero_fold);
    memset(as, 0, sizeof(asm68k_t));
}

/* Back to a freshly initialized assembler, keeping the caller's settings
 * and the branches already known to need word form. */
static void asm_restart(asm68k_t *as) {
    asm68k_t *keep = malloc(sizeof(asm68k_t));
    if (!keep) return;
    memcpy(keep, as, sizeof(asm68k_t));
    as->long_branch = NULL;
    as->data_ref_is_label = NULL;
    asm68k_free(as);
    asm68k_init(as);
    as->pc_relative_refs = keep->pc_relative_refs;
    as->long_branch = keep->long_branch;
    as->long_branch_capacity = keep->long_branch_capacity;
    as->data_ref_is_label = keep->data_ref_is_label;
    as->data_ref_capacity = keep->data_ref_capacity;
    memcpy(as->base_dir, keep->base_dir, sizeof(as->base_dir));
    memcpy(as->include_paths, keep->include_paths, sizeof(as->include_paths));
    as->num_include_paths = keep->num_include_paths;
    free(keep);
}

void asm68k_set_base_dir(asm68k_t *as, const char *dir) {
    strncpy(as->base_dir, dir, sizeof(as->base_dir) - 1);
}

void asm68k_add_include_path(asm68k_t *as, const char *path) {
    if (as->num_include_paths < ASM_MAX_INCLUDES) {
        strncpy(as->include_paths[as->num_include_paths], path, 255);
        as->num_include_paths++;
    }
}

bool asm68k_assemble_string(asm68k_t *as, const char *source, const char *filename) {
    strncpy(as->current_file, filename, sizeof(as->current_file) - 1);
    as->num_errors = 0;

    /* Reset multi-definition tracker */
    num_multidef = 0;
    multidef_overflow = false;

    /* Each retry widens at least one more `.S` branch, so this ends. */
    for (;;) {
        /* Pass 1: collect symbols and sizes */
        as->pass = 1;
        as->num_proc_starts = 0;
        as->local_scope = 0;
        as->short_branch_seq = 0;
        as->data_ref_seq = 0;
        as->zero_fold_seq = 0;
        as->branch_overflow = false;
        as->data_ref_retry = false;
        assemble_pass(as, source);

        /* Pass 2: generate code */
        as->pass = 2;
        as->local_scope = 0;
        as->num_errors = 0;
        as->short_branch_seq = 0;
        as->data_ref_seq = 0;
        as->zero_fold_seq = 0;
        as->num_local_refs = 0;
        as->num_seg_marks = 0;
        assemble_pass(as, source);

        if (!as->branch_overflow && !as->data_ref_retry) break;
        asm_restart(as);
        strncpy(as->current_file, filename, sizeof(as->current_file) - 1);
        num_multidef = 0;
    }

    check_local_refs(as);
    if (multidef_overflow)
        asm_error(as, "too many multiply-defined labels (more than %d names or %d definitions of one)",
                  MAX_MULTIDEF, MULTIDEF_MAX_PCS);

    /* Consolidate output */
    if (as->num_sections > 0) {
        asm_section_t *sec = &as->sections[0];
        as->output = sec->data;
        as->output_size = sec->size;
        sec->data = NULL; /* Prevent double free */
    }

    return as->num_errors == 0;
}

bool asm68k_assemble_file(asm68k_t *as, const char *filename) {
    FILE *f = fopen(filename, "r");
    if (!f) {
        fprintf(stderr, "Cannot open: %s\n", filename);
        return false;
    }

    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);

    char *source = malloc(size + 1);
    fread(source, 1, size, f);
    source[size] = '\0';
    fclose(f);

    bool result = asm68k_assemble_string(as, source, filename);
    free(source);
    return result;
}

const uint8_t *asm68k_get_output(asm68k_t *as, uint32_t *size) {
    if (size) *size = as->output_size;
    return as->output;
}

int asm68k_get_error_count(asm68k_t *as) {
    return as->num_errors;
}

const char *asm68k_get_error(asm68k_t *as, int index) {
    if (index < 0 || index >= as->num_errors) return "";
    return as->errors[index].message;
}

void asm68k_dump_symbols(asm68k_t *as) {
    printf("=== Symbol Table (%d symbols) ===\n", as->num_symbols);
    for (int i = 0; i < as->num_symbols; i++) {
        asm_symbol_t *s = &as->symbols[i];
        const char *type_str;
        switch (s->type) {
            case SYM_LABEL: type_str = "LABEL"; break;
            case SYM_EQU:   type_str = "EQU  "; break;
            case SYM_DEF:   type_str = "DEF  "; break;
            case SYM_REF:   type_str = "REF  "; break;
            case SYM_PROC:  type_str = "PROC "; break;
            case SYM_FUNC:  type_str = "FUNC "; break;
            case SYM_MACRO: type_str = "MACRO"; break;
            default:        type_str = "?????"; break;
        }
        printf("  %s  %08X  %s%s%s\n", type_str, s->value, s->name,
               s->exported ? " [EXPORT]" : "",
               s->external ? " [EXTERN]" : "");
    }
}

bool asm68k_write_obj(asm68k_t *as, const char *filename) {
    /* Write a simple Lisa-compatible object file */
    FILE *f = fopen(filename, "wb");
    if (!f) return false;

    /* Simple object format header:
       Magic: "LOBJ"
       Version: 1
       Code size: 4 bytes
       Num symbols: 4 bytes
       Code data: ...
       Symbol table: ...
    */
    fwrite("LOBJ", 1, 4, f);
    uint32_t version = 1;
    fwrite(&version, 4, 1, f);
    fwrite(&as->output_size, 4, 1, f);
    uint32_t nsyms = as->num_symbols;
    fwrite(&nsyms, 4, 1, f);

    /* Code */
    if (as->output && as->output_size > 0) {
        fwrite(as->output, 1, as->output_size, f);
    }

    /* Symbols */
    for (int i = 0; i < as->num_symbols; i++) {
        asm_symbol_t *s = &as->symbols[i];
        uint8_t type = (uint8_t)s->type;
        uint8_t flags = (s->exported ? 1 : 0) | (s->external ? 2 : 0) | (s->defined ? 4 : 0);
        uint8_t namelen = (uint8_t)strlen(s->name);
        fwrite(&type, 1, 1, f);
        fwrite(&flags, 1, 1, f);
        fwrite(&namelen, 1, 1, f);
        fwrite(s->name, 1, namelen, f);
        fwrite(&s->value, 4, 1, f);
    }

    fclose(f);
    printf("Wrote object file: %s (%u bytes code, %d symbols)\n",
           filename, as->output_size, as->num_symbols);
    return true;
}

/*
 * LisaEm Toolchain — Lisa Pascal Code Generator
 *
 * Generates Motorola 68000 machine code from a Lisa Pascal AST.
 *
 * Lisa Pascal calling convention:
 *   - A5 = global data base
 *   - A6 = frame pointer
 *   - A7 = stack pointer
 *   - Parameters pushed right-to-left
 *   - Function result space allocated by caller
 *   - LINK A6,#-localsize at entry
 *   - UNLK A6; RTS at exit
 */

#include "pascal_codegen.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <ctype.h>

/* ========================================================================
 * Helpers
 * ======================================================================== */

static void cg_error(codegen_t *cg, int line, const char *fmt, ...) {
    if (cg->num_errors >= 100) return;
    char *buf = cg->errors[cg->num_errors++];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, 256, fmt, args);
    va_end(args);
    fprintf(stderr, "%s:%d: codegen error: %s\n", cg->current_file, line, buf);
}

/* Pascal runtime-builtin procedures that should NEVER emit an external JSR.
 * The Lisa OS Pascal runtime provides these through compiler-generated
 * `%_NAME` symbols that we don't ship; emit an inline stub instead so the
 * linker doesn't report false unresolved references. The list is the same
 * set handled inline in gen_expression()'s AST_FUNC_CALL for intrinsics
 * that also appear as bare statement calls.
 *
 * Anything in this list is emitted as:
 *   for each arg: gen_expression (side effects)
 *   (no JSR, no relocation)
 *
 * Returning true means the caller should NOT emit a call. */
static bool is_pascal_runtime_stub_proc(const char *name);
static void emit_ext_l_d0(codegen_t *cg);
static bool apple_take_zero_load(codegen_t *cg);
static void apple_unsupported(codegen_t *cg, int line, const char *what, const char *name);
static bool apple_gen_builtin_call(codegen_t *cg, ast_node_t *node);
static void set_sig_result_type(cg_proc_sig_t *sig, ast_node_t *decl);
#define APPLE_PACKED_CHAR "$packedchar"
#define APPLE_STRING_255 "$string255"

/* Lisa Pascal: identifiers are significant to 8 characters only.
 * "ordrefncbptr" and "ordrefncb" both resolve to the same variable
 * because their first 8 characters ("ordrefnc") match.
 * Compare case-insensitively, treating identifiers as equal if their
 * first 8 characters match (shorter strings must match exactly). */
static bool str_eq_nocase(const char *a, const char *b) {
    /* Dot-mangled "Parent.Child" names must match exactly, mirroring the
     * linker's P128k rule: otherwise "DS_CLOSE.RECOVER" 8-char-matches
     * "DS_CLOSE" and the parent's registration swallows its nested proc. */
    if (strchr(a, '.') || strchr(b, '.'))
        return strcasecmp(a, b) == 0;
    int n = 0;
    while (*a && *b) {
        if (toupper((unsigned char)*a) != toupper((unsigned char)*b)) return false;
        a++; b++;
        if (++n >= 8) return true;  /* 8-char significant match */
    }
    return *a == *b;
}

/* Apple ABI builds must never ship a guessed encoding: report the
 * construct the legacy path would paper over. */
static void apple_unsupported(codegen_t *cg, int line, const char *what, const char *name) {
    if (cg->apple_abi) cg_error(cg, line, "%s '%s' is not supported under the Apple ABI", what, name ? name : "");
}

static bool is_pascal_runtime_stub_proc(const char *name) {
    if (!name || !*name) return false;
    /* Console I/O — we have no real console so these are no-ops. */
    if (str_eq_nocase(name, "WRITE")) return true;
    if (str_eq_nocase(name, "WRITELN")) return true;
    if (str_eq_nocase(name, "READ")) return true;
    if (str_eq_nocase(name, "READLN")) return true;
    if (str_eq_nocase(name, "PAGE")) return true;
    /* Termination. */
    if (str_eq_nocase(name, "HALT")) return true;
    /* Debug trace — never wired to anything real. */
    if (str_eq_nocase(name, "LogCall")) return true;
    if (str_eq_nocase(name, "LogSeg")) return true;
    return false;
}

/* ========================================================================
 * Code emission (big-endian 68000)
 * ======================================================================== */

static void emit8(codegen_t *cg, uint8_t val) {
    if (cg->code_size < CODEGEN_MAX_OUTPUT)
        cg->code[cg->code_size] = val;
    cg->code_size++;
}

static void emit16(codegen_t *cg, uint16_t val) {
    emit8(cg, (val >> 8) & 0xFF);
    emit8(cg, val & 0xFF);
}

static void emit32(codegen_t *cg, uint32_t val) {
    emit16(cg, (val >> 16) & 0xFFFF);
    emit16(cg, val & 0xFFFF);
}

/* Ensure code is word-aligned (68000 requires even PC for instructions) */
static void align_code(codegen_t *cg) {
    if (cg->code_size & 1) {
        emit8(cg, 0);  /* Single pad byte to make even */
    }
}

/* Patch a 16-bit value at a given offset */
static void patch16(codegen_t *cg, uint32_t offset, uint16_t val) {
    if (offset + 1 < CODEGEN_MAX_OUTPUT) {
        cg->code[offset] = (val >> 8) & 0xFF;
        cg->code[offset + 1] = val & 0xFF;
    }
}



/* Record current code position as a label target */
#define HERE(cg) ((cg)->code_size)

/* ========================================================================
 * Type system
 * ======================================================================== */

static type_desc_t *find_type(codegen_t *cg, const char *name) {
    type_desc_t *local = NULL;
    /* P101: prefer an EXACT case-insensitive full-string match over the
     * 8-char-significant fallback. Apple Pascal's 8-char significance
     * rule is for identifiers at the source-language level, but our
     * implementation of str_eq_nocase treats `LogicalAddress` and
     * `logicaladr` as equal — and when a local type inside one proc
     * (e.g. `logicaladr` inside SOURCE-EXCEPRES's `showregs`) pollutes
     * the global type table, it can mask an unrelated global type of
     * longer name (e.g. `LogicalAddress = LongInt` in HWINT). That
     * collision caused `ord(@PARAMEM_WRITE)`'s param type to resolve
     * as TK_RECORD → ARG_BY_REF true → AlarmAssign's routine arg
     * got pushed as @routine instead of routine-value. Search for the
     * exact full-string match first, then fall back to significant-
     * match for the legitimate 8-char truncation case. */
    for (int i = 0; i < cg->num_types; i++) {
        if (strcasecmp(cg->types[i].name, name) == 0) {
            local = &cg->types[i];
            break;
        }
    }
    if (!local) {
        for (int i = 0; i < cg->num_types; i++) {
            if (str_eq_nocase(cg->types[i].name, name)) {
                local = &cg->types[i];
                break;
            }
        }
    }
    /* P80g: for RECORD types, prefer imported version if the local has
     * corrupt field offsets (all zeros). The local type gets its offsets
     * zeroed by dangling pointer reads after *existing = *t copies.
     * The imported version (from the pre-pass fixup) has correct offsets. */
    if (local && local->kind == TK_RECORD && local->num_fields > 1 &&
        local->fields[1].offset == 0 && cg->imported_types) {
        for (int i = 0; i < cg->imported_types_count; i++) {
            if (str_eq_nocase(cg->imported_types[i].name, name) &&
                cg->imported_types[i].kind == TK_RECORD &&
                cg->imported_types[i].num_fields > 1 &&
                cg->imported_types[i].fields[1].offset > 0) {
                return &cg->imported_types[i];
            }
        }
    }
    if (local) return local;
    /* Also search imported types — exact match first, then 8-char significant. */
    if (cg->imported_types) {
        for (int i = 0; i < cg->imported_types_count; i++) {
            if (strcasecmp(cg->imported_types[i].name, name) == 0)
                return &cg->imported_types[i];
        }
        for (int i = 0; i < cg->imported_types_count; i++) {
            if (str_eq_nocase(cg->imported_types[i].name, name))
                return &cg->imported_types[i];
        }
    }
    return NULL;
}

static type_desc_t *add_type(codegen_t *cg, const char *name, type_kind_t kind, int size) {
    if (cg->num_types >= CODEGEN_MAX_SYMBOLS) {
        static int overflow_warn = 0;
        if (overflow_warn++ < 3)
            fprintf(stderr, "WARNING: type table overflow at %d types (max %d)\n",
                    cg->num_types, CODEGEN_MAX_SYMBOLS);
        return NULL;
    }
    type_desc_t *t = &cg->types[cg->num_types++];
    memset(t, 0, sizeof(type_desc_t));
    t->kind = kind;
    t->size = size;
    strncpy(t->name, name, sizeof(t->name) - 1);
    return t;
}

static void init_builtin_types(codegen_t *cg) {
    add_type(cg, "integer", TK_INTEGER, 2);
    add_type(cg, "int1", TK_BYTE, 1);     /* P79f: int1 is naturally 1 byte.
                                           * Widening to 2 bytes for unpacked record
                                           * fields is done in the record resolver. The
                                           * P79 fix of TK_INTEGER/2 was too broad —
                                           * it doubled array[1..150] of int1 elements,
                                           * causing sc_par_no in sc_table to overflow
                                           * into b_syslocal_ptr (SCTAB2 corruption). */
    add_type(cg, "int2", TK_INTEGER, 2);
    add_type(cg, "int4", TK_LONGINT, 4);
    add_type(cg, "longint", TK_LONGINT, 4);
    add_type(cg, "boolean", TK_BOOLEAN, 2);  /* Lisa Pascal: word-sized on 68000 */
    add_type(cg, "char", TK_CHAR, 1);
    add_type(cg, "real", TK_REAL, 4);
    /* P95: Apple's Pascal source declares `byte = -128..127` (signed
     * subrange) in SOURCE-VMSTUFF, source-LOADER, source-TWIG, etc.
     * If we register `byte` as TK_BYTE (unsigned), byte reads zero-
     * extend and comparisons against signed int constants like
     * `codeblock = -123` fail — $0085 != $FF85. Apple's compiler
     * sign-extended `byte` reads because the declared range includes
     * negative values. Register as a signed subrange so our
     * type_is_signed_byte() catches it and emits EXT.W/EXT.L on load. */
    {
        type_desc_t *bt = add_type(cg, "byte", TK_SUBRANGE, 1);
        if (bt) { bt->range_low = -128; bt->range_high = 127; }
    }
    add_type(cg, "absptr", TK_LONGINT, 4);   /* Lisa OS: absolute pointer */
    add_type(cg, "ptr", TK_POINTER, 4);
    add_type(cg, "text", TK_FILE, 0);
}

static type_desc_t *find_type(codegen_t *cg, const char *name);
static type_desc_t *resolve_type(codegen_t *cg, ast_node_t *node);
static cg_symbol_t *find_local(codegen_t *cg, const char *name);
static cg_symbol_t *find_global(codegen_t *cg, const char *name);
static cg_symbol_t *find_imported(codegen_t *cg, const char *name);
static int apple_packed_bits(const type_desc_t *t);

void codegen_set_apple_abi(codegen_t *cg) {
    cg->apple_abi = true;
    /* Apple's compiler stores a boolean in one byte. */
    for (int i = 0; i < cg->num_types; i++) {
        type_desc_t *t = &cg->types[i];
        if (t->kind == TK_BOOLEAN) t->size = 1;
        /* An unpacked CHAR is a 16-bit word (Apple's SYSTEM_ERROR keeps its
         * `ch: char` local with MOVE.W/CMPI.W); packed, it is a byte. */
        if (t->kind == TK_CHAR) t->size = 2;
        /* The OS sources declare `int1 = -128..127`: a SIGNED byte. The
         * legacy built-in is unsigned, which turns `iochannel >= 0` into
         * a test that is always true. */
        if (strcasecmp(t->name, "int1") == 0) {
            t->kind = TK_SUBRANGE;
            t->range_low = -128;
            t->range_high = 127;
        }
    }
    add_type(cg, APPLE_PACKED_CHAR, TK_CHAR, 1);
    /* What CONCAT and COPY yield. */
    type_desc_t *s255 = add_type(cg, APPLE_STRING_255, TK_STRING, 256);
    if (s255) s255->max_length = 255;
    /* `ptr` is not predefined in Lisa Pascal; units declare their own. */
    type_desc_t *bp = find_type(cg, "ptr");
    if (bp) bp->name[0] = '\0';
}

/* Apple ABI: the type an element or field takes inside a PACKED structure. */
static type_desc_t *apple_packed_elem(codegen_t *cg, type_desc_t *t) {
    if (cg->apple_abi && t && t->kind == TK_CHAR && t->size == 2)
        return find_type(cg, APPLE_PACKED_CHAR);
    /* An unpacked 0..255 is a word; packed, it is one unsigned byte (the
     * loader's smtent, `packed record origin: integer; access: -128..127;
     * limit: 0..255 end`, is the 4 bytes PASCALDEFS' SMTESIZE shifts by). */
    if (cg->apple_abi && t && t->kind == TK_SUBRANGE && t->size == 2 &&
        t->range_low >= 0 && t->range_high <= 255) {
        type_desc_t *byte = add_type(cg, "", TK_SUBRANGE, 1);
        if (!byte) return t;
        byte->range_low = t->range_low;
        byte->range_high = t->range_high;
        return byte;
    }
    return t;
}

/* Apple ABI: evaluate a compile-time ordinal constant expression. */
static bool apple_const_eval(codegen_t *cg, ast_node_t *n, long *out) {
    long a, b;
    if (!n) return false;
    switch (n->type) {
        case AST_INT_LITERAL:
            *out = (long)n->int_val;
            return true;
        case AST_STRING_LITERAL:
            if (strlen(n->str_val) != 1) return false;
            *out = (unsigned char)n->str_val[0];
            return true;
        case AST_IDENT_EXPR: {
            if (str_eq_nocase(n->name, "true")) { *out = 1; return true; }
            if (str_eq_nocase(n->name, "false")) { *out = 0; return true; }
            if (str_eq_nocase(n->name, "maxint")) { *out = 32767; return true; }
            cg_symbol_t *cs = find_local(cg, n->name);
            if (!cs) cs = find_global(cg, n->name);
            if (!cs) cs = find_imported(cg, n->name);
            if (!cs || !cs->is_const || cs->is_str_const) return false;
            *out = cs->offset;
            return true;
        }
        case AST_UNARY_OP:
            if (n->num_children != 1 || !apple_const_eval(cg, n->children[0], &a)) return false;
            if (n->op == TOK_MINUS) { *out = -a; return true; }
            if (n->op == TOK_PLUS) { *out = a; return true; }
            if (n->op == TOK_NOT) { *out = !a; return true; }
            return false;
        case AST_BINARY_OP:
            if (n->num_children != 2 || !apple_const_eval(cg, n->children[0], &a) ||
                !apple_const_eval(cg, n->children[1], &b))
                return false;
            switch (n->op) {
                case TOK_PLUS:  *out = a + b; return true;
                case TOK_MINUS: *out = a - b; return true;
                case TOK_STAR:  *out = a * b; return true;
                case TOK_DIV:   if (b == 0) return false; *out = a / b; return true;
                case TOK_MOD:   if (b == 0) return false; *out = a % b; return true;
                default: return false;
            }
        case AST_FUNC_CALL:
            if (n->num_children == 1 &&
                (str_eq_nocase(n->name, "ORD") || str_eq_nocase(n->name, "CHR") ||
                 str_eq_nocase(n->name, "ORD4")))
                return apple_const_eval(cg, n->children[0], out);
            return false;
        default:
            return false;
    }
}

/* Apple ABI: value and type of a CONST declaration. Only ordinal constants
 * are representable; anything else is an error, never a silent zero. */
static void apple_const_decl(codegen_t *cg, cg_symbol_t *self, ast_node_t *decl, ast_node_t *v,
                             int *val, type_desc_t **type) {
    long cv;
    const char *str = NULL;
    if (v->type == AST_STRING_LITERAL && strlen(v->str_val) != 1) str = v->str_val;
    if (v->type == AST_IDENT_EXPR) {
        cg_symbol_t *ref = find_local(cg, v->name);
        if (!ref) ref = find_global(cg, v->name);
        if (!ref) ref = find_imported(cg, v->name);
        if (ref && ref->is_str_const) str = ref->str_const;
    }
    if (str) {
        if (!self || strlen(str) > CODEGEN_MAX_STR_CONST) {
            cg_error(cg, decl->line, "string constant '%s' is longer than %d characters", decl->name, CODEGEN_MAX_STR_CONST);
            return;
        }
        snprintf(self->str_const, sizeof(self->str_const), "%s", str);
        self->is_str_const = true;
        type_desc_t *st = add_type(cg, "", TK_STRING, (int)strlen(str) + 1);
        if (st) st->max_length = (int)strlen(str);
        *type = st;
        *val = 0;
        return;
    }
    if (!apple_const_eval(cg, v, &cv)) {
        cg_error(cg, decl->line, "constant '%s' is not an ordinal compile-time constant", decl->name);
        return;
    }
    *val = (int)cv;
    if (v->type == AST_STRING_LITERAL) *type = find_type(cg, "char");
    else if (v->type == AST_IDENT_EXPR) {
        cg_symbol_t *ref = find_local(cg, v->name);
        if (!ref) ref = find_global(cg, v->name);
        if (!ref) ref = find_imported(cg, v->name);
        if (ref && ref->type) *type = ref->type;
        else if (str_eq_nocase(v->name, "true") || str_eq_nocase(v->name, "false"))
            *type = find_type(cg, "boolean");
    } else if (cv < -32768 || cv > 32767) *type = find_type(cg, "longint");
}

/* Apple ABI: inclusive ordinal range of an index or set base type. */
static bool apple_ordinal_range(type_desc_t *t, long *lo, long *hi) {
    if (!t) return false;
    switch (t->kind) {
        case TK_BOOLEAN: *lo = 0; *hi = 1; return true;
        case TK_CHAR:    *lo = 0; *hi = 255; return true;
        case TK_ENUM:
        case TK_SUBRANGE: *lo = t->range_low; *hi = t->range_high; return *hi >= *lo;
        case TK_BYTE:    *lo = 0; *hi = 255; return true;
        default: return false;
    }
}

/* Apple ABI: resolve `array[dims] of T`. Each dimension is `lo..hi`
 * (two constant expressions) or the name of an ordinal type; several
 * dimensions nest as array-of-array. */
static type_desc_t *apple_resolve_array(codegen_t *cg, ast_node_t *node) {
    int ndim_children = node->num_children - 1;
    if (ndim_children < 1) {
        cg_error(cg, node->line, "array type without bounds");
        return NULL;
    }
    type_desc_t *elem = resolve_type(cg, node->children[node->num_children - 1]);
    if (cg->in_packed) elem = apple_packed_elem(cg, elem);
    if (!elem || elem->size <= 0) {
        cg_error(cg, node->line, "array element type is unresolved");
        return NULL;
    }
    bool bits = cg->in_packed && elem->kind == TK_BOOLEAN;
    if (cg->in_packed && !bits && apple_packed_bits(elem) > 0) {
        cg_error(cg, node->line, "PACKED ARRAY of sub-byte elements other than BOOLEAN is not supported under the Apple ABI");
        return NULL;
    }
    long lo[8], hi[8];
    int ndims = 0;
    for (int i = 0; i < ndim_children; ) {
        ast_node_t *d = node->children[i];
        long v;
        if (ndims >= 8) { cg_error(cg, node->line, "too many array dimensions"); return NULL; }
        type_desc_t *it = (d->type == AST_IDENT_EXPR && !apple_const_eval(cg, d, &v))
            ? find_type(cg, d->name) : NULL;
        if (it) {
            if (!apple_ordinal_range(it, &lo[ndims], &hi[ndims])) {
                cg_error(cg, node->line, "array index type '%s' is not an ordinal type", d->name);
                return NULL;
            }
            i += 1;
        } else {
            if (i + 1 >= ndim_children || !apple_const_eval(cg, d, &lo[ndims]) ||
                !apple_const_eval(cg, node->children[i + 1], &hi[ndims]) || hi[ndims] < lo[ndims]) {
                cg_error(cg, node->line, "array bounds are not compile-time constants");
                return NULL;
            }
            i += 2;
        }
        ndims++;
    }
    type_desc_t *t = NULL;
    for (int d = ndims - 1; d >= 0; d--) {
        t = add_type(cg, "", TK_ARRAY, 0);
        if (!t) return NULL;
        t->array_low = (int)lo[d];
        t->array_high = (int)hi[d];
        t->element_type = elem;
        long size = (hi[d] - lo[d] + 1) * (long)elem->size;
        if (bits && d == ndims - 1) {
            /* Apple: one bit per element, element i in bit i%8 of byte i/8
             * (its store is MOVEQ #$FE / ROL.B / AND.B / OR.B on that byte). */
            t->bit_packed = true;
            size = (hi[d] - lo[d] + 8) / 8;
        }
        if (size > 1 && (size & 1)) size++;
        t->size = (int)size;
        elem = t;
    }
    return t;
}

/* Width in bits of a field that Apple's compiler packs below a byte in a
 * PACKED record; 0 for types that keep whole bytes. */
static int apple_packed_bits(const type_desc_t *t) {
    if (!t) return 0;
    int bits = 0;
    if (t->kind == TK_BOOLEAN) {
        bits = 1;
    } else if (t->kind == TK_ENUM || (t->kind == TK_SUBRANGE && t->range_low >= 0)) {
        bits = 1;
        while (bits < 16 && (1 << bits) <= t->range_high) bits++;
    } else if (t->kind == TK_SUBRANGE) {
        bits = 1;
        while (bits < 16 && (t->range_low < -(1 << (bits - 1)) ||
                             t->range_high > (1 << (bits - 1)) - 1))
            bits++;
    }
    /* Whole bytes (char, 0..255, -128..127) and whole words stay unpacked. */
    return (bits < 8 || (bits > 8 && bits < 16)) ? bits : 0;
}

/* The bit fields laid out before field `nfields` stop at `bitpos`, short of
 * a byte boundary, and what follows starts a new byte (or the variant arm
 * ends). Established from Apple's code: a bit field left alone in its byte
 * is that whole byte. HWINT's `KeyEvent.key` (0..127, followed by a Char)
 * is read by Apple's shell with `CMPI.B #6,(kev)`. Several fields that
 * leave part of a byte or word unused stay at its high end: no Apple code
 * was found to settle that (the kernel's two such records, scavenger's
 * FileMods and DirDesc, are private to it). */
static void apple_justify_bits(type_desc_t *t, int nfields, int bitpos) {
    int ref = nfields - 1;
    if (bitpos % 8 == 0 || ref < 0 || t->fields[ref].bit_width == 0) return;
    int w = t->fields[ref].bit_width, lsb = t->fields[ref].bit_offset;
    /* Only the field that stops there, and only if it started its byte. */
    if (lsb + w != 8 || t->fields[ref].offset * 8 + 8 - lsb != bitpos) return;
    t->fields[ref].bit_offset = 0;
    t->fields[ref].bit_width = 0;
}

/* Lay a record out the way Apple's Lisa Pascal compiler does (verified
 * against the field offsets in Apple's compiled ProFile driver): one-byte
 * fields are not padded or aligned, everything larger starts on an even
 * offset, strings occupy an even number of bytes, variant arms overlap,
 * and in PACKED records sub-byte fields share a byte, first field in the
 * high bits; a bit field alone in its byte is the whole byte
 * (apple_justify_bits). */
static void apple_layout_record(codegen_t *cg, type_desc_t *t, int line) {
    int bitpos = 0;
    /* The open variant parts, outermost first: the arm being laid out,
     * where the arms start and the furthest any arm reached. */
    struct { int arm, start, end; } open[CODEGEN_MAX_VARIANT_DEPTH];
    int depth = 0;
    for (int fi = 0; fi <= t->num_fields; fi++) {
        static const unsigned char no_path[CODEGEN_MAX_VARIANT_DEPTH];
        const unsigned char *path = fi < t->num_fields ? t->fields[fi].vpath : no_path;
        int plen = 0;
        while (plen < CODEGEN_MAX_VARIANT_DEPTH && path[plen]) plen++;
        int common = 0;
        while (common < depth && common < plen && open[common].arm == path[common]) common++;
        /* Leave the arms this field is not in; a variant part ends where
         * its longest arm does. */
        while (depth > common) {
            depth--;
            apple_justify_bits(t, fi, bitpos);
            if (bitpos > open[depth].end) open[depth].end = bitpos;
            if (depth == common && plen > common) {
                /* A sibling arm of the same CASE starts over. */
                open[depth].arm = path[depth];
                bitpos = open[depth].start;
                depth++;
                common++;
                break;
            }
            bitpos = open[depth].end;
        }
        /* Enter the CASEs this field is nested in: the arms start right
         * after the tag (Apple's FIB has FIsBlkd at 11, after the one-byte
         * tag FIsOpen at 10). */
        while (depth < plen) {
            open[depth].arm = path[depth];
            open[depth].start = open[depth].end = bitpos;
            depth++;
        }
        if (fi == t->num_fields) break;

        if (t->is_packed) t->fields[fi].type = apple_packed_elem(cg, t->fields[fi].type);
        type_desc_t *ft = t->fields[fi].type;
        /* A field-less record (`record end`) is a legal zero-size type. */
        bool empty_record = ft && ft->kind == TK_RECORD && ft->num_fields == 0 && ft->size == 0;
        if (!ft || (ft->size <= 0 && !empty_record)) {
            cg_error(cg, line, "record field '%s' has an unresolved type", t->fields[fi].name);
            return;
        }
        int bits = t->is_packed ? apple_packed_bits(ft) : 0;
        if (bits > 0) {
            /* Bit fields fill a 16-bit word from its high end and never
             * cross into the next word (blkiointr's DirEntry keeps STATUS,
             * FILLER1 and DFKIND, 1 + 11 + 4 bits, in the word at 4: Apple
             * sets DFKIND with ANDI.W #$FFF0 / ORI.W #3). */
            if (bitpos % 16 + bits > 16) {
                apple_justify_bits(t, fi, bitpos);
                bitpos = (bitpos + 15) & ~15;
            }
            if (bitpos % 8 + bits <= 8) {
                t->fields[fi].offset = bitpos / 8;
                t->fields[fi].bit_offset = (unsigned char)(8 - bitpos % 8 - bits);
            } else {
                /* Spans both bytes: addressed as a word, LSB position 0..15. */
                t->fields[fi].offset = (bitpos / 16) * 2;
                t->fields[fi].bit_offset = (unsigned char)(16 - bitpos % 16 - bits);
            }
            t->fields[fi].bit_width = (unsigned char)bits;
            bitpos += bits;
            continue;
        }
        int fs = ft->size;
        if (ft->kind == TK_STRING && (fs & 1)) fs++;
        apple_justify_bits(t, fi, bitpos);
        bitpos = (bitpos + 7) & ~7;
        /* An empty record starts even too: OBJIO reads every kind of block
         * through `@bUnknown`, the empty arm of a CASE of records. */
        if (fs >= 2 || empty_record) bitpos = (bitpos + 15) & ~15;
        t->fields[fi].offset = bitpos / 8;
        t->fields[fi].bit_offset = 0;
        t->fields[fi].bit_width = 0;
        bitpos += fs * 8;
    }
    apple_justify_bits(t, t->num_fields, bitpos);
    int size = (bitpos + 7) / 8;
    if (size > 1 && (size & 1)) size++;
    t->size = size;
}

static cg_symbol_t *add_global_sym(codegen_t *cg, const char *name, type_desc_t *type);

static int type_size(type_desc_t *t) {
    if (!t) return 2; /* default word */
    return t->size;
}

/* Forward declarations for symbol lookup (used in resolve_type for CONST) */
static cg_symbol_t *find_global(codegen_t *cg, const char *name);
static cg_symbol_t *find_imported(codegen_t *cg, const char *name);
static cg_symbol_t *find_symbol_any(codegen_t *cg, const char *name);
static void register_proc_sig(codegen_t *cg, const char *name, ast_node_t *params[], int num_params, int nest_depth);
static cg_proc_sig_t *find_proc_sig(codegen_t *cg, const char *name);
static bool ident_eq8(const char *a, const char *b);

/* Non-primitive value param (record/string/array): P16 passes by reference
 * as a 4-byte pointer. Caller must push @arg via LEA, not the arg value.
 * P102: if the cached param_type pointer was recorded in a unit whose
 * local type table has since been overwritten, the recorded kind can
 * lie. Re-resolve by recorded type name against the current type tables
 * when possible. */
static type_desc_t *find_type(codegen_t *cg, const char *name);
static inline bool ARG_BY_REF(codegen_t *cg, cg_proc_sig_t *sig, int a) {
    if (!sig || a >= sig->num_params) return false;
    if (sig->param_is_var[a]) return false;
    /* P102: prefer the registration-time snapshot of the kind. Across
     * compilation units the cached pointer can be mutated by unrelated
     * code; the snapshot captured at register_proc_sig is authoritative. */
    int kind = sig->param_type_kind[a];
    if (kind == 0) {
        /* Fallback: re-resolve by name, then by cached pointer. */
        type_desc_t *t = NULL;
        if (cg && sig->param_type_name[a][0])
            t = find_type(cg, sig->param_type_name[a]);
        if (!t) t = sig->param_type[a];
        if (!t) return false;
        kind = (int)t->kind;
    }
    return kind == TK_RECORD || kind == TK_STRING || kind == TK_ARRAY;
}


/* Resolve a type from an AST type node */
static type_desc_t *resolve_type(codegen_t *cg, ast_node_t *node) {
    if (!node) return find_type(cg, "integer");

    switch (node->type) {
        case AST_TYPE_IDENT:
            return find_type(cg, node->name);

        case AST_TYPE_POINTER: {
            type_desc_t *t = add_type(cg, "", TK_POINTER, 4);
            t->base_type = find_type(cg, node->name);
            /* Store base type name for forward-reference resolution */
            strncpy(t->base_name, node->name, sizeof(t->base_name) - 1);
            t->base_name[63] = '\0';
            return t;
        }

        case AST_TYPE_STRING: {
            int str_len = (int)node->int_val;
            /* Resolve CONST identifier for string length: string[max_ename] */
            if (cg->apple_abi && str_len == 0 && node->name[0]) {
                ast_node_t id;
                memset(&id, 0, sizeof(id));
                id.type = AST_IDENT_EXPR;
                strncpy(id.name, node->name, sizeof(id.name) - 1);
                long cv;
                if (apple_const_eval(cg, &id, &cv) && cv > 0 && cv <= 255) str_len = (int)cv;
                else cg_error(cg, node->line, "string length '%s' is not a constant in 1..255", node->name);
            } else
            if (str_len == 0 && node->name[0]) {
                /* Look up the constant value by name */
                cg_symbol_t *csym = find_global(cg, node->name);
                if (!csym) csym = find_imported(cg, node->name);
                if (csym) str_len = csym->offset; /* CONST value stored in offset */
                if (str_len <= 0) apple_unsupported(cg, node->line, "string length constant", node->name);
                if (str_len <= 0) str_len = 255;  /* Fallback to max string */
            }
            /* Apple's compiler gives a string an even size: SYSTEM.CDD holds
             * TypeConnect = string[32] records of sizeof = 34 bytes, and the
             * loader copies into such variables with word moves. */
            int str_bytes = str_len + 1;
            if (cg->apple_abi && (str_bytes & 1)) str_bytes++;
            type_desc_t *t = add_type(cg, "", TK_STRING, str_bytes);
            t->max_length = str_len;
            return t;
        }

        case AST_TYPE_SUBRANGE: {
            type_desc_t *t = add_type(cg, "", TK_SUBRANGE, 2);
            if (node->num_children >= 2) {
                /* P72: same fix as P71 for subrange bounds — handle
                 * unary-minus (e.g. `-128..127`) and CONST identifier
                 * references (e.g. `min_ldsn..max_ldsn`). Without this,
                 * negative bounds collapse to 0 and arrays/subranges
                 * are sized smaller than Apple's source intends. */
                for (int bi = 0; bi < 2; bi++) {
                    ast_node_t *bound = node->children[bi];
                    int val = 0;
                    if (bound->type == AST_UNARY_OP &&
                        bound->num_children > 0 &&
                        bound->children[0]->type == AST_INT_LITERAL) {
                        int inner = (int)bound->children[0]->int_val;
                        val = (bound->op == TOK_MINUS) ? -inner : inner;
                    } else if (bound->type == AST_IDENT_EXPR && bound->name[0]) {
                        cg_symbol_t *cs = find_global(cg, bound->name);
                        if (!cs) cs = find_imported(cg, bound->name);
                        if (cs) val = cs->offset;
                    } else {
                        val = (int)bound->int_val;
                    }
                    if (cg->apple_abi) {
                        long cv;
                        if (apple_const_eval(cg, bound, &cv)) val = (int)cv;
                        else cg_error(cg, node->line, "subrange bound is not a compile-time constant");
                    }
                    if (bi == 0) t->range_low = val;
                    else t->range_high = val;
                }
                int range = t->range_high - t->range_low;
                /* P79f: byte-sized subranges (range<=255) get natural size=1.
                 * In unpacked record fields, the record resolver widens to 2.
                 * In arrays, elements stay at 1 byte (matching Apple's layout:
                 * sc_par_no: array[1..150] of int1 = 150 bytes, not 300).
                 * Previously only packed context gave size=1; unpacked always
                 * gave 2, making array elements double-sized. */
                if (cg->apple_abi) {
                    /* Apple: a byte only when both bounds fit a signed byte. */
                    if (t->range_low >= -128 && t->range_high <= 127) t->size = 1;
                    else if (t->range_low >= -32768 && t->range_high <= 32767) t->size = 2;
                    else t->size = 4;
                } else
                if (range <= 255) t->size = 1;
                else if (range <= 65535) t->size = 2;
                else t->size = 4;
            }
            return t;
        }

        case AST_TYPE_ARRAY: {
            if (cg->apple_abi) {
                type_desc_t *at = apple_resolve_array(cg, node);
                return at ? at : add_type(cg, "", TK_ARRAY, 0);
            }
            type_desc_t *t = add_type(cg, "", TK_ARRAY, 0);
            /* children: low, high, ..., element_type */
            if (node->num_children < 3) {
                /* Handle ARRAY[TypeName] OF ElemType (2 children: index type + element type) */
                if (node->num_children == 2) {
                    t->element_type = resolve_type(cg, node->children[1]);
                    /* Try to resolve bounds from the index type name */
                    if (node->children[0]->type == AST_IDENT_EXPR) {
                        type_desc_t *idx_type = find_type(cg, node->children[0]->name);
                        if (idx_type && idx_type->kind == TK_SUBRANGE) {
                            t->array_low = idx_type->range_low;
                            t->array_high = idx_type->range_high;
                        } else if (idx_type && idx_type->kind == TK_ENUM) {
                            t->array_low = 0;
                            t->array_high = idx_type->size > 0 ? idx_type->size - 1 : 0;
                        }
                    }
                    int count = t->array_high - t->array_low + 1;
                    if (count <= 0) count = 64;
                    int elem_sz = t->element_type ? t->element_type->size : 2;
                    t->size = count * elem_sz;
                    if (t->size < 2) t->size = 2;
                }
            } else
            if (node->num_children >= 3) {
                /* Resolve array bounds — may be CONST identifiers. Use
                 * find_symbol_any so that local CONSTs (declared inside
                 * the enclosing proc's CONST section) are consulted in
                 * addition to globals/imports. Without this, local
                 * CONST bounds like `maxdtable = 35` inside
                 * INIT_JTDRIVER fall back to 0, which collapses an
                 * `array[0..maxdtable] of record` to a 1-element array
                 * and makes sizeof(enclosing_record) = first-field-size
                 * instead of count*record-size. Downstream effect: the
                 * array-element stride in lvalue code is wrong AND the
                 * GETSPACE sizeof arg is wrong. */
                int lo = (int)node->children[0]->int_val;
                int hi = (int)node->children[1]->int_val;
                if (lo == 0 && node->children[0]->name[0]) {
                    cg_symbol_t *cs = find_symbol_any(cg, node->children[0]->name);
                    if (cs && cs->is_const) lo = cs->offset;
                }
                if (hi == 0 && node->children[1]->name[0]) {
                    cg_symbol_t *cs = find_symbol_any(cg, node->children[1]->name);
                    if (cs && cs->is_const) hi = cs->offset;
                }
                t->array_low = lo;
                t->array_high = hi;
                t->element_type = resolve_type(cg, node->children[node->num_children - 1]);
                int count = t->array_high - t->array_low + 1;
                if (count <= 0) {
                    apple_unsupported(cg, node->line, "array with unresolved bounds", t->name);
                    count = 64;  /* Default for unresolved CONST bounds */
                    static int unresolved_warn = 0;
                    if (unresolved_warn++ < 5)
                        fprintf(stderr, "  WARN: array bounds unresolved (lo=%d hi=%d), defaulting to %d elements\n", lo, hi, count);
                }
                int elem_sz = t->element_type ? t->element_type->size : 2;
                t->size = count * elem_sz;
                if (t->size < 2) t->size = 2;  /* Minimum 2 bytes */
            }
            return t;
        }

        case AST_TYPE_RECORD: {
            type_desc_t *t = add_type(cg, "", TK_RECORD, 0);
            if (cg->in_packed) t->is_packed = true;
            int offset = 0;
            int variant_start = -1;   /* offset where variants begin; -1 = not yet */
            int variant_max_end = 0;  /* max end offset across all variant arms */
            int current_arm = 0;      /* 0 = fixed part, 1..N = variant arm index */
            /* P87d: bit-level cursor for packed records. Tracks total bits
             * consumed from the start of the record (or current variant arm).
             * bit_cursor % 8 gives the free-bit position within the byte at
             * bit_cursor / 8. For whole-byte fields we byte-align this up
             * before advancing, which keeps the unpacked semantics intact.
             * For bit-packable fields (Tnibble 4 bits, boolean 1 bit) in
             * packed context we subdivide the byte. First-declared field
             * gets the HIGH bits, matching Apple's pmem comment layout. */
            int bit_cursor = 0;
            /* P87d: only enable boolean/Tnibble bit-packing when the record
             * actually contains a Tnibble-sized field. That narrows the
             * change to records (like pmem) whose layout is unreachable
             * without nibble splitting, while leaving boolean-only packed
             * records (e.g. segstates: nine booleans) at their existing
             * 1-byte-per-field layout — the asm pin tables and embedded-
             * record offset chains still expect those sizes. */
            bool record_has_nibble = false;
            /* P90: packed record with a variant part (case..of) must overlap
             * its arms cleanly. If an arm widens (e.g. boolean to 2 bytes),
             * its layout can extend past another arm's `longint` storage and
             * reading a field through one arm picks up stale bytes after the
             * other arm's assignment. c_ne in PMEM is the smoking gun:
             *   true:  (PutLastOp:boolean; lastsize:pmbyte; offset:integer)
             *   false: (l: longint)
             * Expected 4/4 bytes; default boolean=2 makes true=5, leaving
             * byte 4 unset after `l := NextEntry`. `offset` at byte 3 then
             * reads stale data and GetNxtConfig always takes the
             * errnum:=e_badnext path. Fix: in packed variant records, pack
             * booleans to 1 byte so arms align. */
            bool record_has_variant = false;
            if (cg->in_packed) {
                for (int pi = 0; pi < node->num_children; pi++) {
                    ast_node_t *pf = node->children[pi];
                    if (pf->type != AST_FIELD || pf->num_children == 0 || pf->int_val == 1) continue;
                    type_desc_t *pft = resolve_type(cg, pf->children[0]);
                    if (pft && pft->kind == TK_SUBRANGE &&
                        pft->range_low == 0 && pft->range_high == 15) {
                        record_has_nibble = true;
                    }
                }
                for (int pi = 0; pi < node->num_children; pi++) {
                    ast_node_t *pf = node->children[pi];
                    if (pf->type == AST_FIELD && pf->num_children == 0 &&
                        strcmp(pf->name, "__variant_begin__") == 0) {
                        record_has_variant = true;
                        break;
                    }
                }
            }
            for (int i = 0; i < node->num_children; i++) {
                ast_node_t *field = node->children[i];
                if (field->type != AST_FIELD) continue;
                /* The tag of a nested CASE: the legacy layout never had it. */
                if (field->int_val == 1 && !cg->apple_abi) continue;
                /* Variant-region sentinels inserted by the parser.
                 * NOTE: str_eq_nocase does 8-char significant-prefix matching,
                 * so "__variant_begin__", "__variant_arm__", "__variant_end__"
                 * all match each other via it. Use strcmp for exact match. */
                if (field->num_children == 0) {
                    if (strcmp(field->name, "__variant_begin__") == 0) {
                        if (offset % 2) offset++;
                        variant_start = offset;
                        variant_max_end = offset;
                        t->variant_start = offset;
                        current_arm = 1;  /* fields that follow belong to arm 1 */
                        bit_cursor = offset * 8;
                    } else if (strcmp(field->name, "__variant_arm__") == 0) {
                        /* Track the end of the previous arm, reset to variant start */
                        if (offset > variant_max_end) variant_max_end = offset;
                        offset = variant_start;
                        bit_cursor = offset * 8;
                        current_arm++;
                    } else if (strcmp(field->name, "__variant_end__") == 0) {
                        if (offset > variant_max_end) variant_max_end = offset;
                        offset = variant_max_end;
                        bit_cursor = offset * 8;
                        variant_start = -1;
                        current_arm = 0;
                    }
                    continue;
                }
                type_desc_t *ft = resolve_type(cg, field->children[0]);
                /* P80c: if resolve_type failed (field type not yet defined),
                 * try imported_types as fallback. Without this, record fields
                 * with types defined in later units get size 2 (default), and
                 * the record layout is wrong — e.g., hdr_freepool's firstfree
                 * (int4) gets size 2 instead of 4 when int4/longint isn't yet
                 * in the local type table. */
                if (!ft && field->children[0] && field->children[0]->name[0] &&
                    cg->imported_types) {
                    const char *tname = field->children[0]->name;
                    for (int it = 0; it < cg->imported_types_count; it++) {
                        if (str_eq_nocase(cg->imported_types[it].name, tname)) {
                            ft = &cg->imported_types[it];
                            break;
                        }
                    }
                }
                int fs = ft ? ft->size : 2;
                /* P87c: in packed records with nibble-packed fields (e.g.
                 * pmem), booleans collapse to 1 byte (and further to
                 * individual bits in the bit-packing path below). Other
                 * packed records (boolean-only like segstates) keep the
                 * unpacked default of 2 bytes so their layouts match
                 * hand-coded asm pin tables that have been validated over
                 * the existing boot sequence. */
                if (cg->in_packed && (record_has_nibble || record_has_variant) && ft &&
                    ft->kind == TK_BOOLEAN && fs == 2)
                    fs = 1;
                /* P87d: bit-packed field decision. Only in packed records
                 * that contain at least one Tnibble (range 0..15, 4 bits);
                 * such records can't be correctly laid out without bit
                 * splitting. For TK_BOOLEAN → 1 bit, for that Tnibble
                 * subrange → 4 bits. Gating on record_has_nibble leaves
                 * boolean-only packed records (segstates, flags bitfields
                 * elsewhere) at their existing byte-sized layout so the
                 * handwritten asm-pin tables stay consistent. */
                int packed_bits = 0;
                if (record_has_nibble && ft) {
                    if (ft->kind == TK_BOOLEAN) {
                        packed_bits = 1;
                    } else if (ft->kind == TK_SUBRANGE &&
                               ft->range_low == 0 && ft->range_high == 15) {
                        packed_bits = 4;
                    }
                }
                /* P79: In Lisa Pascal unpacked records, string fields are
                 * padded to even length. string[32] = 33 bytes → 34. */
                if (ft && ft->kind == TK_STRING && (fs % 2)) fs++;
                /* P79f: In Lisa Pascal unpacked records, byte-sized scalar
                 * fields (int1, char, byte) are widened to word size (2 bytes).
                 * Asm code reads these with MOVE.W (e.g., PRIORITY(A1) in PCB).
                 * Only widen scalars, not records/arrays/strings.
                 *
                 * P82c: only widen ISOLATED byte fields — pairs of consecutive
                 * byte fields stay tight so codesdb's lockcount(1)+sdbtype(1)
                 * end at offset 14 (= Apple's oset_freechain). Forward-peek
                 * by looking at the next AST child.
                 *
                 * P85c: byte-SUBRANGEs (e.g. `0..255` for priority/norm_pri)
                 * ALWAYS widen when at an even offset — Apple's ASM reads
                 * PCB.priority with MOVE.W PRIORITY(A1) expecting a word. At
                 * odd offsets they stay 1 byte (e.g. PCB.domain @17 packs
                 * tight with blk_state). TK_BYTE/TK_CHAR/TK_ENUM keep the
                 * pair-pack optimization so codesdb's lockcount(int1)+
                 * sdbtype(enum) pair remains tight at 12/13. */
                int widen_byte_subrange = 0;
                /* P85c: only INLINE subranges qualify for byte-subrange
                 * widening. Named type aliases that happen to resolve to a
                 * byte-sized subrange (e.g. `int1 = -128..127`,
                 * `domainRange = 0..maxDomain`) must not widen — Apple
                 * treats `int1` as an explicit 1-byte type. Inline subrange
                 * fields are AST_TYPE_SUBRANGE nodes; named references are
                 * AST_TYPE_IDENT.
                 *
                 * Further narrowed to PCB-only pending diagnosis of cascading
                 * failures in other records (hour/minute/second date fields,
                 * pm_* parallel-port fields etc.). PCB widening unblocks the
                 * QUEUE_PR RQSCAN spin; other records stay tight-packed so
                 * their asm/Pascal offsets match what they were with P82c. */
                int is_inline_subrange = (field->children[0] &&
                    field->children[0]->type == AST_TYPE_SUBRANGE) &&
                    (str_eq_nocase(t->name, "PCB") ||
                     str_eq_nocase(t->name, "pcb"));
                if (fs == 1 && ft && !cg->in_packed &&
                    (ft->kind == TK_BYTE || ft->kind == TK_CHAR ||
                     (ft->kind == TK_SUBRANGE && is_inline_subrange))) {
                    int should_widen = 1;
                    if (!is_inline_subrange) {
                        int next_is_byte = 0;
                        for (int j = i + 1; j < node->num_children; j++) {
                            ast_node_t *nxt = node->children[j];
                            if (nxt->type != AST_FIELD) continue;
                            if (nxt->num_children == 0 || nxt->int_val == 1) continue;  /* sentinel, nested tag */
                            type_desc_t *nft = resolve_type(cg, nxt->children[0]);
                            if (nft && nft->size == 1 &&
                                (nft->kind == TK_BYTE || nft->kind == TK_CHAR ||
                                 nft->kind == TK_SUBRANGE || nft->kind == TK_ENUM))
                                next_is_byte = 1;
                            break;
                        }
                        if (next_is_byte) should_widen = 0;
                    }
                    /* Only widen when current offset is even; at odd offsets
                     * widening would pad and break alignment (see domain@17). */
                    if (should_widen && (offset % 2) == 0) {
                        fs = 2;
                        if (is_inline_subrange) widen_byte_subrange = 1;
                    }
                }
                /* Word-align fields — skipped in packed records so byte
                 * fields don't force a padding hole between odd-offset
                 * neighbors. */
                if (fs >= 2 && (offset % 2) && !cg->in_packed) offset++;
                /* P87d: packed bit-field placement. If this field is
                 * bit-packable (boolean or Tnibble in packed context),
                 * place it at the current bit_cursor; otherwise byte-align
                 * bit_cursor and advance by fs bytes. We keep `offset`
                 * synced with bit_cursor / 8 so downstream consumers
                 * (variant bookkeeping, t->size) still see byte-aligned
                 * numbers. Apple's pmem layout requires MSB-first packing:
                 * first declared field gets the HIGH bits of the byte, so
                 * bit_offset (LSB position) = 8 - (cursor_in_byte + W). */
                int placed_byte_offset = offset;
                int placed_bit_offset = 0;
                int placed_bit_width = 0;
                if (packed_bits > 0) {
                    int byte_idx = bit_cursor / 8;
                    int bit_in_byte = bit_cursor % 8;
                    /* Need packed_bits free bits in the current byte. If
                     * bit_in_byte + packed_bits > 8, advance to next byte. */
                    if (bit_in_byte + packed_bits > 8) {
                        byte_idx++;
                        bit_in_byte = 0;
                        bit_cursor = byte_idx * 8;
                    }
                    placed_byte_offset = byte_idx;
                    /* MSB-first: LSB position = 8 - used - width */
                    placed_bit_offset = 8 - bit_in_byte - packed_bits;
                    placed_bit_width = packed_bits;
                    bit_cursor += packed_bits;
                    /* Keep `offset` as the byte just after the highest byte
                     * this field could touch, matching the pre-existing
                     * invariant that offset == end-of-last-placed-field. */
                    offset = byte_idx + 1;
                } else {
                    /* Whole-byte (or multi-byte) field: byte-align cursor. */
                    if (bit_cursor % 8) bit_cursor = (bit_cursor + 7) & ~7;
                    if (bit_cursor / 8 > offset) offset = bit_cursor / 8;
                    placed_byte_offset = offset;
                    bit_cursor = (offset + fs) * 8;
                    /* P90: in packed mode, advance `offset` past this field
                     * (matching the bit-packed branch above and the unpacked
                     * `offset += fs` at line 623). Otherwise variant_max_end
                     * and the final t->size capture only placed_byte_offset,
                     * missing the field's size. c_ne ended up with size=2
                     * instead of 4 because `offset` stuck at 2 (the start of
                     * the `offset: integer` field) instead of 4 (past it),
                     * making LINK A6,#-22 too tight and the 4-byte
                     * `cracked_ne.l := NextEntry` stomp the saved A6. */
                    if (cg->in_packed) offset += fs;
                }
                /* P105: the parser collapses `a, b, c : type` into ONE
                 * AST_FIELD with name="a,b,c". Split on commas so each
                 * sub-field gets its own offset and size. Without this,
                 * `UID = record a,b: longint end;` comes out as 4 bytes
                 * instead of 8, shifting MDDFdb.MDDFaddr from +130 to
                 * +126 and breaking real_mount's (MDDFaddr <> 0) check. */
                const char *nm = field->name;
                int ns = 0;
                int names_off[16];
                int names_len[16];
                int cur_start = 0;
                for (int ci = 0; ; ci++) {
                    char c = nm[ci];
                    if (c == ',' || c == '\0') {
                        if (ns < 16 && ci > cur_start) {
                            names_off[ns] = cur_start;
                            names_len[ns] = ci - cur_start;
                            ns++;
                        }
                        cur_start = ci + 1;
                        if (c == '\0') break;
                    }
                }
                if (ns == 0) ns = 1; /* safety: treat empty name as one unnamed field */

                for (int si = 0; si < ns; si++) {
                    /* Re-align for each sub-field except the first (the
                     * outer alignment already ran for the first). */
                    if (si > 0) {
                        if (packed_bits == 0) {
                            if (fs >= 2 && (offset % 2) && !cg->in_packed) offset++;
                            if (bit_cursor % 8) bit_cursor = (bit_cursor + 7) & ~7;
                            if (bit_cursor / 8 > offset) offset = bit_cursor / 8;
                            placed_byte_offset = offset;
                            bit_cursor = (offset + fs) * 8;
                        } else {
                            int byte_idx = bit_cursor / 8;
                            int bit_in_byte = bit_cursor % 8;
                            if (bit_in_byte + packed_bits > 8) {
                                byte_idx++;
                                bit_in_byte = 0;
                                bit_cursor = byte_idx * 8;
                            }
                            placed_byte_offset = byte_idx;
                            placed_bit_offset = 8 - bit_in_byte - packed_bits;
                            bit_cursor += packed_bits;
                            offset = byte_idx + 1;
                        }
                    }

                    if (cg->apple_abi && t->num_fields >= CODEGEN_MAX_FIELDS)
                        cg_error(cg, node->line, "record has more than %d fields", CODEGEN_MAX_FIELDS);
                    if (t->num_fields < (cg->apple_abi ? CODEGEN_MAX_FIELDS : CODEGEN_LEGACY_MAX_FIELDS)) {
                        int nlen = names_len[si];
                        if (nlen > 63) nlen = 63;
                        if (ns == 1 && nm[0]) {
                            /* preserve original behavior: no commas, just copy */
                            strncpy(t->fields[t->num_fields].name, nm, 63);
                        } else if (nlen > 0) {
                            memcpy(t->fields[t->num_fields].name, nm + names_off[si], nlen);
                            t->fields[t->num_fields].name[nlen] = '\0';
                        } else {
                            t->fields[t->num_fields].name[0] = '\0';
                        }
                        t->fields[t->num_fields].name[63] = '\0';
                        t->fields[t->num_fields].type_name[0] = '\0';
                        if (field->children[0] && field->children[0]->name[0])
                            strncpy(t->fields[t->num_fields].type_name,
                                    field->children[0]->name, 11);
                        t->fields[t->num_fields].type_name[11] = '\0';
                        t->fields[t->num_fields].offset = placed_byte_offset +
                            (widen_byte_subrange ? 1 : 0);
                        t->fields[t->num_fields].bit_offset = (unsigned char)placed_bit_offset;
                        t->fields[t->num_fields].bit_width = (unsigned char)placed_bit_width;
                        t->fields[t->num_fields].type = ft;
                        t->fields[t->num_fields].variant_arm = (signed char)current_arm;
                        if (cg->apple_abi) {
                            if (strlen(field->str_val) > CODEGEN_MAX_VARIANT_DEPTH)
                                cg_error(cg, node->line, "variant parts nested deeper than %d", CODEGEN_MAX_VARIANT_DEPTH);
                            else
                                memcpy(t->fields[t->num_fields].vpath, field->str_val, strlen(field->str_val));
                        }
                        if (str_eq_nocase(t->fields[t->num_fields].name, "firstfree"))
                            fprintf(stderr, "  [RECORD-LAYOUT] '%s' field '%s' offset=%d fs=%d\n",
                                    t->name[0] ? t->name : "(anon)",
                                    t->fields[t->num_fields].name, offset, fs);
                        t->num_fields++;
                    }
                    /* Advance offset for each sub-field */
                    if (packed_bits == 0 && !cg->in_packed) offset += fs;
                }
            }
            /* Close out any trailing bits in packed mode; t->size always
             * reports a byte count. Unpacked records keep their legacy
             * even-byte pad. */
            if (cg->in_packed) {
                if (bit_cursor % 8) bit_cursor = (bit_cursor + 7) & ~7;
                offset = bit_cursor / 8;
            } else if (offset % 2) offset++;
            t->size = offset;
            /* P80g: post-creation record repair. If the freshly resolved
             * record has all-zero offsets (field types resolved to NULL →
             * default size 2 → offsets 0,2,4... but NOT all zero — this
             * catches cases where all field types have size 0), try to
             * use imported version's offsets directly. Actually, the more
             * common issue: pointer base types reference this record and
             * the pointer type stores a pointer to THIS (local) record.
             * If this record's offsets later get corrupted (by dangling
             * pointer reads), all code using the pointer type gets wrong
             * offsets. Prevent this by COPYING offsets from the imported
             * version into the local record, so both are consistent. */
            if (t->num_fields > 1 && cg->imported_types &&
                t->fields[1].offset == 0) {
                /* Try to find matching imported record and copy its offsets.
                 *
                 * P89d: ONLY apply when local fields[1].offset == 0, which is
                 * the corruption signature this repair was designed for.
                 * Previously the repair fired for any local record with >1
                 * fields whose first field name matched some imported
                 * record's first field name, even when the local had valid
                 * offsets. That merged structurally-similar but semantically-
                 * distinct records: MMPRIM's `p_linkage` (2 × ptr_p_linkage,
                 * 8 bytes) collided with DRIVERDEFS's `linkage` (2 × relptr,
                 * 4 bytes) because both start with fwd_link/bkwd_link. The
                 * loose match copied `linkage`'s offsets (0,2) over the
                 * correct `p_linkage` layout (0,4), truncating sdb.memaddr
                 * from offset 8 to offset 4 in MMPRIM's compile — which
                 * propagated to MAP_SYSLOCAL reading c_sysl_sdb^.memaddr
                 * from the wrong byte and writing origin=0 into
                 * SMT[syslocmmu], zeroing the syslocal MMU mapping at boot
                 * (1-milestone regression blocking SYS_PROC_INIT).
                 *
                 * Records we walked successfully have fields[1].offset > 0
                 * (the first non-zero layout), so they don't need repair. */
                for (int it = 0; it < cg->imported_types_count; it++) {
                    type_desc_t *imp = &cg->imported_types[it];
                    if (imp->kind != TK_RECORD || imp->num_fields != t->num_fields) continue;
                    /* Match by first field name (local has no name at this
                     * point — AST_TYPE_DECL sets it after this returns). */
                    if (!str_eq_nocase(imp->fields[0].name, t->fields[0].name)) continue;
                    if (imp->num_fields > 1 && imp->fields[1].offset > 0) {
                        /* Copy offsets from imported to local */
                        for (int fi = 0; fi < t->num_fields && fi < imp->num_fields; fi++)
                            t->fields[fi].offset = imp->fields[fi].offset;
                        t->size = imp->size;
                        break;
                    }
                }
            }
            /* P80b/c: debug print for records with key field names */
            if (t->num_fields >= 2) {
                for (int fi = 0; fi < t->num_fields; fi++) {
                    if (str_eq_nocase(t->fields[fi].name, "firstfree")) {
                        fprintf(stderr, "  [TYPE] %s (hdr_freepool-like): size=%d fields=%d\n",
                                t->name[0] ? t->name : "(anon)", t->size, t->num_fields);
                        for (int fj = 0; fj < t->num_fields; fj++)
                            fprintf(stderr, "    @%d %s sz=%d kind=%d\n", t->fields[fj].offset,
                                    t->fields[fj].name, t->fields[fj].type ? t->fields[fj].type->size : -1,
                                    t->fields[fj].type ? t->fields[fj].type->kind : -1);
                        break;
                    }
                    if (str_eq_nocase(t->fields[fi].name, "sds_sem")) {
                        fprintf(stderr, "  [TYPE] mmrb-like: size=%d fields=%d\n", t->size, t->num_fields);
                        for (int fj = 0; fj < t->num_fields; fj++)
                            fprintf(stderr, "    @%d %s sz=%d\n", t->fields[fj].offset,
                                    t->fields[fj].name, t->fields[fj].type ? t->fields[fj].type->size : -1);
                        break;
                    }
                }
            }
            if (cg->apple_abi) apple_layout_record(cg, t, node->line);
            return t;
        }

        case AST_TYPE_SET: {
            /* P65: size sets based on their base type's cardinality so
             * record layouts match Apple's. blk_type = set of wait_types
             * (5 values) must be 1 byte, NOT 32. Otherwise PCB.domain
             * lands at offset 48 instead of 17 (per PASCALDEFS).
             *
             * Lisa Pascal rounds the set size up to the next byte
             * boundary; small sets (<= 8 elements) take 1 byte,
             * 9..16 take 2 bytes, etc. Default to 32 bytes (256-bit)
             * when the base type is unknown. */
            int sz = 32;
            if (node->num_children > 0) {
                type_desc_t *base = resolve_type(cg, node->children[0]);
                int card = 0;
                if (base) {
                    if (base->kind == TK_ENUM) {
                        card = base->range_high - base->range_low + 1;
                        if (card <= 0 && base->size > 0)
                            card = base->size * 256;  /* rough estimate */
                    } else if (base->kind == TK_SUBRANGE) {
                        card = base->range_high - base->range_low + 1;
                    } else if (base->kind == TK_BOOLEAN) {
                        card = 2;
                    } else if (base->kind == TK_CHAR) {
                        card = 256;
                    }
                }
                long slo, shi;
                if (cg->apple_abi) {
                    /* Apple: one byte up to 8 elements (PASCALDEFS puts the
                     * PCB's blk_state set at 16 and `domain` at 17), then
                     * whole words; element i is bit i of the value. */
                    if (!apple_ordinal_range(base, &slo, &shi) || slo < 0) {
                        cg_error(cg, node->line, "set base type is not an ordinal type starting at 0 or above");
                        shi = 0;
                    }
                    card = (int)shi + 1;
                    sz = card <= 8 ? 1 : ((card + 15) / 16) * 2;
                } else
                if (card > 0) {
                    int bytes = (card + 7) / 8;
                    /* Align small set sizes to 1/2/4/32 byte slots */
                    if (bytes <= 1) sz = 1;
                    else if (bytes <= 2) sz = 2;
                    else if (bytes <= 4) sz = 4;
                    else sz = 32;
                }
            }
            type_desc_t *t = add_type(cg, "", TK_SET, sz);
            return t;
        }

        case AST_TYPE_PACKED:
            if (node->num_children > 0) {
                cg->in_packed++;
                type_desc_t *pt = resolve_type(cg, node->children[0]);
                cg->in_packed--;
                return pt;
            }
            return find_type(cg, "integer");

        case AST_TYPE_ENUM: {
            /* P82c: enums fitting in a byte are 1 byte natively (matches
             * Apple's layout — Tsdbtype (7 values) is 1 byte so codesdb's
             * case tag fits between lockcount and freechain at offset 14.
             * Record resolver still widens isolated byte fields to 2 for
             * asm-compat MOVE.W reads. */
            int card = 0;
            for (int i = 0; i < node->num_children; i++)
                if (node->children[i]->type == AST_IDENT_EXPR &&
                    node->children[i]->name[0])
                    card++;
            int enum_sz = (card > 0 && card <= 256) ? 1 : 2;
            type_desc_t *t = add_type(cg, "", TK_ENUM, enum_sz);
            if (cg->apple_abi) t->range_high = card - 1;
            /* P79e: register each enum value as a CONST with its ordinal.
             * Without this, identifiers like dsmake_nf (=1) resolve to 0
             * at call sites, breaking enum parameter passing.
             * P80f: also check imported_globals — if a CONST with the same
             * name was already defined (e.g., dsmake_nf=1 in a CONST section),
             * don't overwrite it with the enum ordinal (which would be 4). */
            for (int i = 0; i < node->num_children; i++) {
                if (node->children[i]->type == AST_IDENT_EXPR && node->children[i]->name[0]) {
                    cg_symbol_t *cs = find_global(cg, node->children[i]->name);
                    if (!cs) cs = find_imported(cg, node->children[i]->name);
                    if (cs && cg->apple_abi && (!cs->is_const || cs->offset != i)) {
                        /* The enum constant hides a different meaning of the name
                         * from a USED unit (FSINIT's `flushbuffers` against an
                         * 8-character twin elsewhere); in one unit it is an error. */
                        if (find_global(cg, node->children[i]->name))
                            cg_error(cg, node->line, "enum constant '%s' is already declared in this unit",
                                     node->children[i]->name);
                        cs = NULL;
                    }
                    if (!cs) {
                        cs = add_global_sym(cg, node->children[i]->name, t);
                        if (cs) {
                            cs->is_const = true;
                            cs->offset = i;  /* ordinal value */
                        }
                    }
                }
            }
            return t;
        }

        case AST_TYPE_CLASS: {
            if (cg->apple_abi) {
                /* A class is declared by apple_declare_class, at unit level. */
                cg_error(cg, node->line, "a class can only be declared by a TYPE declaration of a unit");
                return NULL;
            }
            /* Clascal SUBCLASS OF — objects are pointer-sized (4 bytes).
             * Register as a pointer type so TYPE_NAME(expr) casts work. */
            type_desc_t *t = add_type(cg, "", TK_POINTER, 4);
            return t;
        }

        case AST_TYPE_FILE: {
            if (!cg->apple_abi) return find_type(cg, "integer");
            if (node->num_children > 0) {
                cg_error(cg, node->line, "FILE OF <type> has no known size under the Apple ABI");
                return NULL;
            }
            /* An untyped FILE variable is the file block without its
             * buffer: Apple's compiler gives blkiointr's `PInputfile : FILE`
             * $50 bytes (PInputfwindow at -$1E, PInputfile at -$6E). */
            return add_type(cg, "", TK_FILE, 80);
        }

        case AST_METHODS: {
            /* METHODS OF classname — method declarations, no type to create */
            return find_type(cg, "integer");
        }

        default:
            return find_type(cg, "integer");
    }
}

/* ========================================================================
 * Symbol management
 * ======================================================================== */

static cg_scope_t *current_scope(codegen_t *cg) {
    if (cg->scope_depth <= 0) return NULL;
    return &cg->scopes[cg->scope_depth - 1];
}

static void push_scope(codegen_t *cg) {
    if (cg->scope_depth < CODEGEN_MAX_SCOPE) {
        cg->scopes[cg->scope_depth].num_locals = 0;
        cg->scopes[cg->scope_depth].frame_size = 0;
        cg->scopes[cg->scope_depth].proc_name[0] = '\0';
        cg->scopes[cg->scope_depth].id = ++cg->next_scope_id;
        cg->scopes[cg->scope_depth].num_labels = 0;
        cg->scopes[cg->scope_depth].exit_nonlocal = false;
        cg->scopes[cg->scope_depth].nonlocal_target = false;
        cg->scope_depth++;
    }
}

static void pop_scope(codegen_t *cg) {
    if (cg->scope_depth > 0) cg->scope_depth--;
}

/* Find local variable and return its scope depth.
 * out_depth is set to the scope level where the variable was found
 * (0 = innermost/current, 1 = one level up, etc.) */
/* Apple ABI: Lisa Pascal identifiers are significant to 8 characters
 * (HDISK.TEXT declares left_sort_ptr and also writes left_sort_pointer). */
static bool apple_same_ident(codegen_t *cg, const char *a, const char *b) {
    return cg->apple_abi && strlen(a) >= 8 && strlen(b) >= 8 && ident_eq8(a, b);
}

/* The local `name` in scope `sc`: an exact match, else an 8-character one. */
static cg_symbol_t *find_in_scope(codegen_t *cg, cg_scope_t *sc, const char *name) {
    for (int i = 0; i < sc->num_locals; i++)
        if (str_eq_nocase(sc->locals[i].name, name)) return &sc->locals[i];
    for (int i = 0; i < sc->num_locals; i++)
        if (apple_same_ident(cg, sc->locals[i].name, name)) return &sc->locals[i];
    return NULL;
}

static cg_symbol_t *find_local(codegen_t *cg, const char *name) {
    for (int d = cg->scope_depth - 1; d >= 0; d--) {
        cg_symbol_t *s = find_in_scope(cg, &cg->scopes[d], name);
        if (s) return s;
    }
    return NULL;
}

static int find_local_depth(codegen_t *cg, const char *name) {
    for (int d = cg->scope_depth - 1; d >= 0; d--) {
        if (find_in_scope(cg, &cg->scopes[d], name))
            return (cg->scope_depth - 1) - d;  /* 0=current, 1=parent, etc. */
    }
    return -1;
}

/* Emit code to load the frame pointer for a variable at a given nesting depth.
 * depth=0: current scope → A6 is correct
 * depth=1: parent scope  → A0 = -4(A6) (static link)
 * depth=2: grandparent   → A0 = -4(A6); A0 = -4(A0)
 * Result in A6 (for depth 0) or A0 (for depth > 0).
 *
 * P81: walks the STATIC link chain via the -4(A6) slot that each nested
 * proc saves on entry, not the DYNAMIC link (saved A6 from LINK). The
 * dynamic link equals the static link only when the callee is called by
 * its direct static parent; for sibling-nested calls the dynamic link
 * points at the caller, which is a SIBLING of the static parent — not
 * the parent itself. Using (A6) for outer-scope access then corrupted
 * reads (e.g. SET_INMOTION_SEG reading MOVE_SEG's locals instead of
 * CLEAR_SPACE's, straddling frame-overhead bytes). */
/* P81 static-link ABI: emit the load of A2 with the correct static-parent
 * frame pointer for a call to `sig`. Must be called AFTER all argument
 * pushes and IMMEDIATELY before the JSR so that A2 isn't clobbered by
 * any nested calls inside arg evaluation. Safe to call with sig==NULL or
 * for callees that don't take a static link — in that case, no-op. */
static void emit_static_link_load(codegen_t *cg, cg_proc_sig_t *sig) {
    if (!sig || !sig->takes_static_link) return;
    /* walk_count = caller_depth - callee_depth + 1.
     * - 0: caller is direct static parent of callee → pass caller's A6.
     * - 1: caller is sibling of callee (same depth) → pass caller's static link.
     * - N: caller is N levels deeper → walk N times via static link chain. */
    int caller_depth = cg->scope_depth;
    int callee_depth = sig->nest_depth;
    int walk = caller_depth - callee_depth + 1;
    if (walk < 0) walk = 0;  /* shouldn't happen, but be safe */
    if (walk == 0) {
        emit16(cg, 0x244E);  /* MOVEA.L A6,A2 */
        return;
    }
    /* First hop from A6's static link slot */
    emit16(cg, 0x246E);  /* MOVEA.L d16(A6),A2 */
    emit16(cg, 0xFFFC);  /* disp = -4 */
    for (int i = 1; i < walk; i++) {
        emit16(cg, 0x246A);  /* MOVEA.L d16(A2),A2 */
        emit16(cg, 0xFFFC);  /* disp = -4 */
    }
}

static void emit_frame_access(codegen_t *cg, int depth) {
    if (depth <= 0) return;  /* Current scope, A6 is fine */
    if (cg->apple_abi) {
        /* Apple: the static link is the last argument, at 8(A6). */
        emit16(cg, 0x206E); emit16(cg, 8);      /* MOVEA.L 8(A6),A0 */
        for (int i = 1; i < depth; i++) {
            emit16(cg, 0x2068); emit16(cg, 8);  /* MOVEA.L 8(A0),A0 */
        }
        return;
    }
    /* First hop: load static link from caller's -4(A6) slot into A0. */
    emit16(cg, 0x206E);  /* MOVEA.L d16(A6),A0 */
    emit16(cg, 0xFFFC);  /* disp = -4 */
    /* Subsequent hops: follow A0's -4(A0) static link. */
    for (int i = 1; i < depth; i++) {
        emit16(cg, 0x2068);  /* MOVEA.L d16(A0),A0 */
        emit16(cg, 0xFFFC);  /* disp = -4 */
    }
}

/* Apple ABI: A0 := the data pointer of intrinsic unit `iu` (Apple's code:
 * `MOVEA.L $394(A5),A0` for unit 102). */
static void emit_iu_base(codegen_t *cg, int iu) {
    emit16(cg, 0x206D);                         /* MOVEA.L d16(A5),A0 */
    emit16(cg, (uint16_t)(0x200 + 4 * (iu - 1)));
}

static cg_symbol_t *find_global(codegen_t *cg, const char *name) {
    for (int i = 0; i < cg->num_globals; i++) {
        if (str_eq_nocase(cg->globals[i].name, name))
            return &cg->globals[i];
    }
    for (int i = 0; i < cg->num_globals; i++)
        if (apple_same_ident(cg, cg->globals[i].name, name)) return &cg->globals[i];
    return NULL;
}

static cg_symbol_t *find_imported(codegen_t *cg, const char *name) {
    if (!cg->imported_globals) return NULL;
    for (int i = 0; i < cg->imported_globals_count; i++) {
        if (!str_eq_nocase(cg->imported_globals[i].name, name)) continue;
        /* Apple ABI: another unit's IMPLEMENTATION variable is not visible. */
        if (cg->imported_globals[i].var_private && cg->imported_globals[i].var_unit != cg->apple_unit_id)
            continue;
        return &cg->imported_globals[i];
    }
    for (int i = 0; i < cg->imported_globals_count; i++) {
        cg_symbol_t *g = &cg->imported_globals[i];
        if (!apple_same_ident(cg, g->name, name)) continue;
        if (g->var_private && g->var_unit != cg->apple_unit_id) continue;
        return g;
    }
    return NULL;
}

static cg_symbol_t *find_symbol_any(codegen_t *cg, const char *name) {
    cg_symbol_t *s = find_local(cg, name);
    if (s) return s;
    s = find_global(cg, name);
    if (s) return s;
    return find_imported(cg, name);
}

static cg_symbol_t *add_local(codegen_t *cg, const char *name, type_desc_t *type, bool is_param, bool is_var) {
    cg_scope_t *sc = current_scope(cg);
    if (!sc || sc->num_locals >= CODEGEN_MAX_LOCALS) return NULL;
    cg_symbol_t *s = &sc->locals[sc->num_locals++];
    memset(s, 0, sizeof(cg_symbol_t));
    strncpy(s->name, name, sizeof(s->name) - 1);
    s->type = type;
    s->is_param = is_param;
    s->is_var_param = is_var;
    return s;
}

static cg_symbol_t *add_global_sym(codegen_t *cg, const char *name, type_desc_t *type) {
    /* Check for existing symbol with same name — avoid duplicates that
     * confuse the linker. Interface + external declarations for the same
     * proc would otherwise create two entries, the first (ENTRY, val=0)
     * blocking the real implementation via "first ENTRY wins". */
    for (int i = 0; i < cg->num_globals; i++) {
        if (str_eq_nocase(cg->globals[i].name, name)) {
            if (type) cg->globals[i].type = type;
            return &cg->globals[i];
        }
    }
    if (cg->num_globals >= CODEGEN_MAX_SYMBOLS) return NULL;
    cg_symbol_t *s = &cg->globals[cg->num_globals++];
    memset(s, 0, sizeof(cg_symbol_t));
    strncpy(s->name, name, sizeof(s->name) - 1);
    s->type = type;
    s->is_global = true;
    return s;
}

/* ========================================================================
 * Expression code generation
 *
 * All expressions leave their result on the stack (or in D0 for simple types).
 * This is a stack-based evaluation model matching Lisa Pascal conventions.
 * ======================================================================== */

static void gen_expression(codegen_t *cg, ast_node_t *node);
static void gen_statement(codegen_t *cg, ast_node_t *node);
static void gen_lvalue_addr(codegen_t *cg, ast_node_t *node);
static int expr_size(codegen_t *cg, ast_node_t *node);
static bool apple_index_keeps_a0(codegen_t *cg, uint32_t start);
static bool apple_expr_keeps_d2(codegen_t *cg, ast_node_t *n);
static type_desc_t *apple_bit_array(codegen_t *cg, ast_node_t *node);
static bool apple_is_set_expr(codegen_t *cg, ast_node_t *n);
static void apple_gen_set_binop(codegen_t *cg, ast_node_t *node);
static void apple_gen_set_value(codegen_t *cg, ast_node_t *n);
static void apple_gen_bit_read(codegen_t *cg, ast_node_t *node, type_desc_t *at);
static void apple_gen_method_call(codegen_t *cg, ast_node_t *node);
static bool apple_is_string_builtin(codegen_t *cg, ast_node_t *n);
static int apple_gen_string_temp(codegen_t *cg, ast_node_t *rhs);
static void apple_alloc_unit_var(codegen_t *cg, const char *name, type_desc_t *type, int sz, int line);

/* Apple ABI: the address register temporaries are reached through: A6 in
 * a procedure, A5 in the main program body, which has no frame. */
static int apple_temp_reg(codegen_t *cg) {
    return current_scope(cg) ? 6 : 5;
}

/* Apple ABI: allocate a temporary of `size` bytes for the code being
 * compiled and return its (negative, even) offset from apple_temp_reg(),
 * or 0 after an error. A procedure's go in its frame. The main program
 * body's go in the program's global area below A5, as Apple's compiler
 * does (its shell keeps a WITH address at -$1672(A5), the bottom of its
 * `LINK A5,#-$1672` area): each is a hidden program variable, so the
 * second compile pass finds the place the first one gave it. */
static int apple_alloc_temp(codegen_t *cg, int size, int line) {
    cg_scope_t *sc = current_scope(cg);
    if (sc) {
        if (sc->frame_size & 1) sc->frame_size++;
        sc->frame_size += size;
        return -sc->frame_size;
    }
    if (!cg->apple_main_program || cg->apple_in_iu) {
        cg_error(cg, line, "a temporary is needed outside a procedure, and this is not a main program");
        return 0;
    }
    char name[16];
    snprintf(name, sizeof(name), "%%T%d", ++cg->apple_main_temps);
    int errors = cg->num_errors;
    apple_alloc_unit_var(cg, name, find_type(cg, "longint"), (size + 1) & ~1, line);
    cg_symbol_t *t = find_global(cg, name);
    if (cg->num_errors != errors || !t) return 0;
    return t->offset;
}
static void apple_emit_nonlocal_arrival(codegen_t *cg, cg_scope_t *sc, int sp_temp);
static uint32_t apple_emit_nonlocal_jump(codegen_t *cg, int hops);
static void add_local_fixup(codegen_t *cg, int kind, int target, int label,
                            uint32_t patch, uint32_t lea_patch, int line);
static void resolve_local_fixups(codegen_t *cg, int kind, int target, int label,
                                 uint32_t offset, int sp_temp);
static void patch_pc16(codegen_t *cg, uint32_t patch, uint32_t target, int line);

/* Generate an expression whose result will be used as a pointer (32-bit).
 * Calls gen_expression then retroactively patches any 16-bit MOVE to D0
 * into a 32-bit MOVE to D0, so that the subsequent MOVEA.L D0,A0 gets
 * the full 32-bit value instead of a sign-extended 16-bit value. */
static type_desc_t *apple_expr_type(codegen_t *cg, ast_node_t *node);

/* A one-character literal is a CHAR. Apple ABI: always, unless the place it
 * is used asks for a string (apple_literal_as_string); legacy: only where
 * the caller flagged a char context. */
static bool apple_literal_is_char(codegen_t *cg, ast_node_t *node) {
    if (node->type != AST_STRING_LITERAL || strlen(node->str_val) != 1) return false;
    return cg->apple_abi ? !cg->apple_literal_as_string : cg->char_literal_context;
}

/* Address of a literal used as a string, into D0. */
static void gen_string_literal_addr(codegen_t *cg, ast_node_t *lit) {
    bool saved = cg->apple_literal_as_string;
    cg->apple_literal_as_string = true;
    gen_expression(cg, lit);
    cg->apple_literal_as_string = saved;
}

/* Apple ABI: does this operand have a string type? */
static bool apple_is_string_operand(codegen_t *cg, ast_node_t *n) {
    if (n->type == AST_STRING_LITERAL) return strlen(n->str_val) != 1;
    if (n->type == AST_IDENT_EXPR) {
        cg_symbol_t *sym = find_symbol_any(cg, n->name);
        if (sym && sym->is_const) return sym->is_str_const;
    }
    type_desc_t *t = apple_expr_type(cg, n);
    return t && t->kind == TK_STRING;
}

/* Apple ABI: a string, array or record operand (never a scalar). */
static bool apple_is_aggregate_operand(codegen_t *cg, ast_node_t *n) {
    if (apple_is_string_operand(cg, n)) return true;
    if (n->type != AST_IDENT_EXPR && n->type != AST_FIELD_ACCESS && n->type != AST_ARRAY_ACCESS &&
        n->type != AST_DEREF)
        return false;
    type_desc_t *t = apple_expr_type(cg, n);
    return t && (t->kind == TK_ARRAY || t->kind == TK_RECORD) && !t->bit_packed;
}

static void gen_ptr_expression(codegen_t *cg, ast_node_t *node) {
    if (cg->apple_abi) {
        gen_expression(cg, node);
        if (expr_size(cg, node) <= 2) emit_ext_l_d0(cg);  /* EXT.L D0 */
        return;
    }
    uint32_t before = cg->code_size;
    gen_expression(cg, node);
    uint32_t after = cg->code_size;
    /* Check if the emitted code ends with a 16-bit MOVE to D0 that we
     * can safely widen to 32-bit. Pattern: 0x30xx xxxx (4 bytes) where
     * the high byte 0x30 means MOVE.W <ea>,D0.
     * 0x302E = MOVE.W disp(A6),D0 → 0x202E = MOVE.L disp(A6),D0
     * 0x3028 = MOVE.W disp(A0),D0 → 0x2028 = MOVE.L disp(A0),D0
     * 0x302D = MOVE.W disp(A5),D0 → 0x202D = MOVE.L disp(A5),D0
     * 0x303C = MOVE.W #imm,D0     — need to widen to MOVE.L #imm,D0
     *   but this changes instruction size, so skip and use EXT.L instead.
     */
    if (after - before >= 4) {
        uint16_t opword = (cg->code[after - 4] << 8) | cg->code[after - 3];
        if (opword == 0x302E || opword == 0x3028 || opword == 0x302D) {
            /* Patch 0x30xx to 0x20xx (MOVE.W → MOVE.L) */
            cg->code[after - 4] = 0x20;
        }
    }
    /* Also patch MOVE.W (A0),D0 → MOVE.L (A0),D0 (P3 pattern:
     * dereferencing a pointer whose type was unresolved, resulting
     * in a 16-bit read of what should be a 32-bit pointer value). */
    if (after - before >= 2) {
        uint16_t opword = (cg->code[after - 2] << 8) | cg->code[after - 1];
        if (opword == 0x3010) {  /* MOVE.W (A0),D0 */
            cg->code[after - 2] = 0x20;  /* → MOVE.L (A0),D0 = 0x2010 */
        }
    }
    /* If we couldn't patch (e.g. result came from MOVEQ, register op,
     * MOVE.W #imm, or a complex expression), the value in D0 may be
     * 16-bit. Sign-extend is wrong for pointers; we need the full value.
     * But if the emitted code already produced a MOVE.L or MOVEQ, this
     * is harmless — SWAP+CLR+SWAP on a full-width value would corrupt it.
     * So only emit an extend if we KNOW we have a 16-bit result. */
    /* For now, the opword patch handles the dominant case (frame/global
     * MOVE.W → MOVE.L). The type_load_size fix handles TK_POINTER types
     * at source. Together they should cover nearly all pointer loads. */
}

/* Evaluate a pointer expression and leave it in A0 (D0 is clobbered).
 * Apple ABI: when the pointer was just loaded by a MOVE.L <ea>,D0, load it
 * straight into A0 instead (MOVEA.L <ea>,A0). */
static void gen_pointer_into_a0(codegen_t *cg, ast_node_t *node) {
    uint32_t start = cg->code_size;
    gen_ptr_expression(cg, node);
    if (cg->apple_abi && cg->peep_read_end != 0 && cg->peep_read_end == cg->code_size &&
        cg->code_size >= start + (uint32_t)cg->peep_read_len) {
        uint8_t *op = &cg->code[cg->code_size - (uint32_t)cg->peep_read_len];
        if (op[0] == 0x20 && ((cg->peep_read_len == 2 && op[1] == 0x10) ||
                              (cg->peep_read_len == 4 && (op[1] == 0x28 || op[1] == 0x2E)))) {
            op[1] |= 0x40;
            cg->peep_read_end = 0;
            return;
        }
    }
    emit16(cg, 0x2040);  /* MOVEA.L D0,A0 */
}

/* Forward decls */
static type_desc_t *repair_corrupt_record(codegen_t *cg, type_desc_t *rt);
static int with_lookup_field(codegen_t *cg, const char *name,
                             type_desc_t **out_type, int *out_with_idx);
static type_desc_t *lvalue_record_type(codegen_t *cg, ast_node_t *node);

/* Apple ABI, Clascal: the method `name` of class `cls`, or NULL. */
static cg_proc_sig_t *apple_find_method(codegen_t *cg, const char *cls, const char *name) {
    for (int i = 0; i < cg->num_proc_sigs; i++) {
        cg_proc_sig_t *m = &cg->proc_sigs[i];
        if (m->method_class[0] && str_eq_nocase(m->method_class, cls) && str_eq_nocase(m->name, name)) return m;
    }
    for (int i = 0; i < cg->imported_proc_sigs_count; i++) {
        cg_proc_sig_t *m = &cg->imported_proc_sigs[i];
        if (m->method_class[0] && str_eq_nocase(m->method_class, cls) && str_eq_nocase(m->name, name)) return m;
    }
    return NULL;
}

/* Apple ABI, Clascal: is `node` written as a method call? `obj.Name(args)`
 * and the statement `obj.Name` arrive from the parser marked METHOD with
 * the receiver as child 0; `obj.Name` inside an expression is a field
 * access whose base is an object. Sets the receiver and the arguments. */
static bool apple_method_call_parts(codegen_t *cg, ast_node_t *node, ast_node_t **obj,
                                    ast_node_t ***args, int *nargs) {
    if (!cg->apple_abi || !node) return false;
    if ((node->type == AST_CALL || node->type == AST_FUNC_CALL) && strcmp(node->str_val, "METHOD") == 0 &&
        node->num_children >= 1) {
        *obj = node->children[0];
        *args = node->children + 1;
        *nargs = node->num_children - 1;
        return true;
    }
    if (node->type == AST_FIELD_ACCESS && node->num_children == 1) {
        type_desc_t *bt = apple_expr_type(cg, node->children[0]);
        if (!bt || bt->kind != TK_CLASS) return false;
        *obj = node->children[0];
        *args = NULL;
        *nargs = 0;
        return true;
    }
    return false;
}

/* The signature a method-call node resolves to; NULL (with an error when
 * `report`) if its receiver is no object or its class has no such method. */
static cg_proc_sig_t *apple_method_call_sig(codegen_t *cg, ast_node_t *node, bool report) {
    ast_node_t *obj, **args;
    int nargs;
    if (!apple_method_call_parts(cg, node, &obj, &args, &nargs)) return NULL;
    type_desc_t *ct = apple_expr_type(cg, obj);
    if (!ct || ct->kind != TK_CLASS) {
        if (report) cg_error(cg, node->line, "'.%s' is used as a method, but what it is applied to is not an object", node->name);
        return NULL;
    }
    cg_proc_sig_t *sig = apple_find_method(cg, ct->name, node->name);
    if (!sig && report) cg_error(cg, node->line, "class '%s' has no method '%s'", ct->name, node->name);
    return sig;
}

/* Apple ABI: static type of a variable-like expression (identifier, p^,
 * r.f, a[i], cast, function call), or NULL when it has none we can name.
 * Follows Pascal's rules exactly; nothing is guessed. */
static type_desc_t *apple_expr_type(codegen_t *cg, ast_node_t *node) {
    if (!node) return NULL;
    if ((node->type == AST_FUNC_CALL || node->type == AST_CALL) && strcmp(node->str_val, "METHOD") == 0) {
        cg_proc_sig_t *msig = apple_method_call_sig(cg, node, false);
        return (msig && msig->is_function && msig->result_type_name[0]) ? find_type(cg, msig->result_type_name) : NULL;
    }
    switch (node->type) {
        case AST_IDENT_EXPR: {
            if (cg->with_depth > 0) {
                type_desc_t *wrt = NULL;
                int fld = with_lookup_field(cg, node->name, &wrt, NULL);
                if (fld >= 0 && wrt) return wrt->fields[fld].type;
            }
            cg_symbol_t *sym = find_local(cg, node->name);
            if (sym) return sym->type;
            cg_proc_sig_t *sig = find_proc_sig(cg, node->name);
            if (sig && sig->is_function)  /* parameterless function call */
                return sig->result_type_name[0] ? find_type(cg, sig->result_type_name) : NULL;
            sym = find_global(cg, node->name);
            if (!sym) sym = find_imported(cg, node->name);
            return sym ? sym->type : NULL;
        }
        case AST_DEREF: {
            type_desc_t *pt = apple_expr_type(cg, node->children[0]);
            if (!pt || pt->kind != TK_POINTER) return NULL;
            if (!pt->base_type && pt->base_name[0]) pt->base_type = find_type(cg, pt->base_name);
            return pt->base_type;
        }
        case AST_FIELD_ACCESS: {
            type_desc_t *rt = apple_expr_type(cg, node->children[0]);
            if (rt && rt->kind == TK_CLASS) {
                /* obj.Method with no arguments: a function call. */
                cg_proc_sig_t *msig = apple_find_method(cg, rt->name, node->name);
                return (msig && msig->is_function && msig->result_type_name[0])
                       ? find_type(cg, msig->result_type_name) : NULL;
            }
            if (!rt || rt->kind != TK_RECORD) return NULL;
            for (int fi = 0; fi < rt->num_fields; fi++)
                if (str_eq_nocase(rt->fields[fi].name, node->name)) return rt->fields[fi].type;
            return NULL;
        }
        case AST_ARRAY_ACCESS: {
            type_desc_t *at = apple_expr_type(cg, node->children[0]);
            for (int i = 1; at && i < node->num_children; i++) {
                if (at->kind == TK_ARRAY) at = at->element_type;
                else if (at->kind == TK_STRING) at = find_type(cg, APPLE_PACKED_CHAR);
                else return NULL;
            }
            return at;
        }
        case AST_FUNC_CALL: {
            if (apple_is_string_builtin(cg, node)) return find_type(cg, APPLE_STRING_255);
            if (find_local(cg, node->name)) return NULL;
            cg_proc_sig_t *sig = find_proc_sig(cg, node->name);
            if (sig && sig->is_function)
                return sig->result_type_name[0] ? find_type(cg, sig->result_type_name) : NULL;
            if (!sig && node->num_children == 1) return find_type(cg, node->name);  /* type cast */
            return NULL;
        }
        default:
            return NULL;
    }
}

/* P82: resolve the record/pointer type of an lvalue expression.
 * Returns the TK_RECORD type that `node` evaluates to (i.e., the type one
 * would dereference to access fields). Handles IDENT_EXPR, DEREF (p^),
 * and nested AST_FIELD_ACCESS chains like `rec.sub.subsub`.
 *
 * Without this, the AST_FIELD_ACCESS handler in gen_lvalue_addr only knew
 * how to resolve a field on a plain var or a single dereference — so chains
 * like `c_mmrb^.head_sdb.freechain.fwd_link` lost the middle offsets,
 * emitting `ADDA.W #42` (head_sdb offset) but NOT the +14 for freechain,
 * and reading as MOVE.W (2 bytes) instead of MOVE.L (4 bytes). */
static type_desc_t *lvalue_record_type(codegen_t *cg, ast_node_t *node) {
    if (!node) return NULL;
    if (cg->apple_abi) {
        type_desc_t *t = apple_expr_type(cg, node);
        return (t && t->kind == TK_RECORD) ? t : NULL;
    }
    if (node->type == AST_IDENT_EXPR) {
        cg_symbol_t *sym = find_symbol_any(cg, node->name);
        if (sym && sym->type) {
            type_desc_t *t = sym->type;
            if (t->kind == TK_POINTER && t->base_type) t = t->base_type;
            return (t && t->kind == TK_RECORD) ? t : NULL;
        }
        if (cg->with_depth > 0) {
            type_desc_t *wrt = NULL;
            int wfld = with_lookup_field(cg, node->name, &wrt, NULL);
            if (wfld >= 0 && wrt) {
                type_desc_t *ft = wrt->fields[wfld].type;
                if (ft && ft->kind == TK_POINTER && ft->base_type) ft = ft->base_type;
                return (ft && ft->kind == TK_RECORD) ? ft : NULL;
            }
        }
        return NULL;
    }
    if (node->type == AST_DEREF) {
        /* p^ — get pointer's base-type record */
        ast_node_t *child = node->children[0];
        if (!child) return NULL;
        if (child->type == AST_IDENT_EXPR) {
            cg_symbol_t *psym = find_symbol_any(cg, child->name);
            if (psym && psym->type && psym->type->kind == TK_POINTER &&
                psym->type->base_type)
                return psym->type->base_type->kind == TK_RECORD
                           ? psym->type->base_type : NULL;
            if (!psym && cg->with_depth > 0) {
                type_desc_t *wrt = NULL;
                int wfld = with_lookup_field(cg, child->name, &wrt, NULL);
                if (wfld >= 0 && wrt) {
                    type_desc_t *ft = wrt->fields[wfld].type;
                    if (ft && ft->kind == TK_POINTER && ft->base_type &&
                        ft->base_type->kind == TK_RECORD)
                        return ft->base_type;
                }
            }
            return NULL;
        }
        if (child->type == AST_FIELD_ACCESS) {
            /* (rec.field)^ — resolve rec.field's type, which must be a pointer. */
            type_desc_t *parent = lvalue_record_type(cg, child->children[0]);
            if (parent) parent = repair_corrupt_record(cg, parent);
            if (parent && parent->kind == TK_RECORD) {
                for (int fi = 0; fi < parent->num_fields; fi++) {
                    if (str_eq_nocase(parent->fields[fi].name, child->name)) {
                        type_desc_t *ft = parent->fields[fi].type;
                        if (ft && ft->kind == TK_POINTER && ft->base_type &&
                            ft->base_type->kind == TK_RECORD)
                            return ft->base_type;
                        break;
                    }
                }
            }
            return NULL;
        }
        if (child->type == AST_ARRAY_ACCESS) {
            /* P100: arr[i]^ — element type is a pointer, deref gives its
             * record base. Same pattern as P97 in AST_WITH, surfaces here
             * for `configinfo[i]^.devname` in FIND_EMPTYSLOT — without this,
             * the field offset for devname resolves to 0, so the byte compare
             * reads devrec's entry_pt bytes instead of devname, every slot
             * compares unequal to 'BITBKT', and FIND_EMPTYSLOT returns
             * config_index=0 unconditionally. Every INIT_BOOT_CDS iteration
             * then reuses slot 0, producing the self-referential required_drvr
             * that needs the P97 scaffold. */
            ast_node_t *arr = child->children[0];
            type_desc_t *at = NULL;
            if (arr && arr->type == AST_IDENT_EXPR) {
                cg_symbol_t *sym = find_symbol_any(cg, arr->name);
                if (sym && sym->type) at = sym->type;
                else if (cg->with_depth > 0) {
                    type_desc_t *wrt = NULL;
                    int wfld = with_lookup_field(cg, arr->name, &wrt, NULL);
                    if (wfld >= 0 && wrt) at = wrt->fields[wfld].type;
                }
            }
            if (at && at->kind == TK_POINTER && at->base_type) at = at->base_type;
            if (at && at->kind == TK_ARRAY && at->element_type) {
                type_desc_t *et = at->element_type;
                if (et && et->kind == TK_POINTER && et->base_type) et = et->base_type;
                return (et && et->kind == TK_RECORD) ? et : NULL;
            }
            return NULL;
        }
        return NULL;
    }
    if (node->type == AST_FIELD_ACCESS) {
        type_desc_t *parent = lvalue_record_type(cg, node->children[0]);
        if (parent) parent = repair_corrupt_record(cg, parent);
        if (parent && parent->kind == TK_RECORD) {
            for (int fi = 0; fi < parent->num_fields; fi++) {
                if (str_eq_nocase(parent->fields[fi].name, node->name)) {
                    type_desc_t *ft = parent->fields[fi].type;
                    if (ft && ft->kind == TK_POINTER && ft->base_type)
                        ft = ft->base_type;
                    return (ft && ft->kind == TK_RECORD) ? ft : NULL;
                }
            }
        }
        return NULL;
    }
    /* P92: array element lookup. `arr[i]` for `arr: array[..] of record {..}`
     * must resolve to the element RECORD type so `arr[i].field` can find
     * `field` and its size. Without this, `jt[i].routine := @CANCEL_REQ`
     * in INIT_JTDRIVER's `with jtpointer^^ do` WITH block took expr_size's
     * default of 2 for the 4-byte `routine: ^integer` field — compiling
     * the store as MOVE.W instead of MOVE.L, truncating each driver-jump-
     * table routine pointer to its low 16 bits. When the OS later
     * dispatched through jt[0], it jumped to $00007EA2 (low word of
     * $00037EA2 = @CANCEL_REQ) and faulted with SYSTEM_ERROR code=204. */
    if (node->type == AST_ARRAY_ACCESS) {
        ast_node_t *arr = node->children[0];
        if (!arr) return NULL;
        type_desc_t *at = NULL;
        if (arr->type == AST_IDENT_EXPR) {
            cg_symbol_t *sym = find_symbol_any(cg, arr->name);
            if (sym && sym->type) at = sym->type;
            else if (cg->with_depth > 0) {
                type_desc_t *wrt = NULL;
                int wfld = with_lookup_field(cg, arr->name, &wrt, NULL);
                if (wfld >= 0 && wrt) at = wrt->fields[wfld].type;
            }
        } else if (arr->type == AST_DEREF && arr->children[0] &&
                   arr->children[0]->type == AST_IDENT_EXPR) {
            /* P127g: ptr^[i].field case — e.g. c_mrbt^[stackmmu].sdbRP.
             * The base is `ptr^`, an array. Resolve ptr's type chain:
             * ptr → ^array → array (element_type). Previously this fell
             * through to NULL, so field_off defaulted to 0 and array
             * element reads picked up the WRONG field (sdbRP → access). */
            cg_symbol_t *psym = find_symbol_any(cg, arr->children[0]->name);
            if (psym && psym->type && psym->type->kind == TK_POINTER &&
                psym->type->base_type) {
                at = psym->type->base_type;  /* ptr to array → array */
            } else if (!psym && cg->with_depth > 0) {
                type_desc_t *wrt = NULL;
                int wfld = with_lookup_field(cg, arr->children[0]->name, &wrt, NULL);
                if (wfld >= 0 && wrt) {
                    type_desc_t *ft = wrt->fields[wfld].type;
                    if (ft && ft->kind == TK_POINTER && ft->base_type)
                        at = ft->base_type;
                }
            }
        }
        if (at && at->kind == TK_POINTER && at->base_type) at = at->base_type;
        if (at && at->kind == TK_ARRAY && at->element_type) {
            type_desc_t *et = at->element_type;
            if (et->kind == TK_POINTER && et->base_type) et = et->base_type;
            return (et && et->kind == TK_RECORD) ? et : NULL;
        }
        return NULL;
    }
    return NULL;
}

/* P82: resolve field metadata (offset + type) on an lvalue expression
 * `parent.field`. Returns true on success.
 *
 * P87d: also returns bit_offset / bit_width when non-null. bit_width == 0
 * means "whole-byte field". Callers that don't care can pass NULL for
 * the bit pointers. */
static bool lvalue_field_info_full(codegen_t *cg, ast_node_t *parent_node,
                                   const char *field_name, int *out_offset,
                                   type_desc_t **out_type,
                                   int *out_bit_offset, int *out_bit_width) {
    type_desc_t *parent = lvalue_record_type(cg, parent_node);
    if (!parent) return false;
    parent = repair_corrupt_record(cg, parent);
    for (int fi = 0; fi < parent->num_fields; fi++) {
        if (str_eq_nocase(parent->fields[fi].name, field_name)) {
            if (out_offset) *out_offset = parent->fields[fi].offset;
            if (out_type) *out_type = parent->fields[fi].type;
            if (out_bit_offset) *out_bit_offset = parent->fields[fi].bit_offset;
            if (out_bit_width) *out_bit_width = parent->fields[fi].bit_width;
            return true;
        }
    }
    return false;
}

static bool lvalue_field_info(codegen_t *cg, ast_node_t *parent_node,
                              const char *field_name, int *out_offset,
                              type_desc_t **out_type) {
    return lvalue_field_info_full(cg, parent_node, field_name,
                                  out_offset, out_type, NULL, NULL);
}

/* P80f: repair a corrupt record type by finding the imported version.
 * Returns the repaired type, or the original if no repair is needed/possible. */
static type_desc_t *repair_corrupt_record(codegen_t *cg, type_desc_t *rt) {
    /* Apple-ABI layouts are final; several fields at offset 0 (a variant,
     * bits of one packed byte) are not corruption. */
    if (cg->apple_abi) return rt;
    if (!rt || rt->kind != TK_RECORD || rt->num_fields <= 1) return rt;
    /* Check for all-zero offsets (corruption signature) */
    int all_zero = 1;
    for (int fj = 1; fj < rt->num_fields; fj++)
        if (rt->fields[fj].offset != 0) { all_zero = 0; break; }
    if (!all_zero) return rt;  /* Offsets look valid */
    if (!cg->imported_types) return rt;
    /* Search imported types for a matching record with valid offsets.
     * Match by name if available, or by field count + first field name
     * for anonymous records. */
    for (int it = 0; it < cg->imported_types_count; it++) {
        type_desc_t *imp = &cg->imported_types[it];
        if (imp->kind != TK_RECORD || imp->num_fields != rt->num_fields) continue;
        /* Named match */
        if (rt->name[0] && imp->name[0] && !str_eq_nocase(imp->name, rt->name)) continue;
        /* Anonymous match: compare first field name */
        if (!rt->name[0] && rt->num_fields > 0 &&
            !str_eq_nocase(imp->fields[0].name, rt->fields[0].name)) continue;
        if (imp->num_fields > 1 && imp->fields[1].offset > 0) {
            static int fix_count = 0;
            if (fix_count++ < 20)
                fprintf(stderr, "  [P80f-REPAIR] '%s' (%d fields) → imported with field[1]@%d\n",
                        rt->name, rt->num_fields, imp->fields[1].offset);
            return imp;
        }
    }
    return rt;
}

/* Check if an identifier is a field of an active WITH record.
 * Returns the field index and sets *out_type to the record type,
 * or returns -1 if not found. Searches from innermost WITH outward. */
static int with_lookup_field(codegen_t *cg, const char *name,
                             type_desc_t **out_type, int *out_with_idx) {
    for (int w = cg->with_depth - 1; w >= 0; w--) {
        type_desc_t *rt = cg->with_stack[w].record_type;
        if (!rt || rt->kind != TK_RECORD) continue;
        /* P80f: auto-repair corrupt records on first access */
        type_desc_t *repaired = repair_corrupt_record(cg, rt);
        if (repaired != rt) {
            rt = repaired;
            cg->with_stack[w].record_type = rt;
        }
        for (int fi = 0; fi < rt->num_fields; fi++) {
            if (str_eq_nocase(rt->fields[fi].name, name)) {
                if (out_type) *out_type = rt;
                if (out_with_idx) *out_with_idx = w;
                return fi;
            }
        }
    }
    return -1;
}

/* Generate code to load WITH record base address into A0.
 * This evaluates the record expression from the WITH context. */
static void gen_with_base(codegen_t *cg, int with_idx) {
    ast_node_t *expr = cg->with_stack[with_idx].record_expr;
    if (!expr) return;
    if (cg->apple_abi && cg->with_stack[with_idx].temp_off) {
        emit16(cg, (uint16_t)(0x2068 | apple_temp_reg(cg)));  /* MOVEA.L temp(A6),A0 */
        emit16(cg, (uint16_t)(int16_t)cg->with_stack[with_idx].temp_off);
        return;
    }
    if (cg->apple_abi) {
        /* Names in the record expression bind as they did at the WITH,
         * not to fields of the records opened after it. */
        int depth = cg->with_depth;
        cg->with_depth = with_idx;
        gen_lvalue_addr(cg, expr);
        cg->with_depth = depth;
        return;
    }
    /* The record expression is typically a variable or pointer deref.
     * For pointer deref (ptr^): evaluate pointer, load into A0.
     * For variable: get its address into A0. */
    if (expr->type == AST_DEREF) {
        /* WITH ptr^ DO ... → evaluate ptr, move to A0 */
        gen_pointer_into_a0(cg, expr->children[0]);
    } else {
        /* WITH var DO ... → LEA var,A0 */
        gen_lvalue_addr(cg, expr);
    }
}

/* Return the correct load size for a type descriptor.
 * Pointers are ALWAYS 4 bytes regardless of what type->size says —
 * some types get created with size=2 before being resolved to pointers. */
static int type_load_size(type_desc_t *t) {
    if (!t) return 2;
    if (t->kind == TK_POINTER) return 4;
    if (t->kind == TK_LONGINT) return 4;
    if (t->kind == TK_PROC || t->kind == TK_FUNC) return 4; /* procedure/function pointers */
    return t->size > 0 ? t->size : 2;
}

/* P77: Check whether an RHS expression has any sub-expression that produces
 * a 32-bit value (longint, pointer, address-of, func_call). When this is
 * true, the D0 register already contains a valid 32-bit result after
 * gen_expression, and emitting EXT.L would DESTROY the upper 16 bits.
 * This generalizes P54's FUNC_CALL-only check. */
static int expr_size(codegen_t *cg, ast_node_t *node);
static bool rhs_has_wide_operand(codegen_t *cg, ast_node_t *node) {
    if (!node) return false;
    /* Apple ABI: an expression is computed in exactly expr_size() bytes, so
     * that alone says whether D0 already holds a full 32-bit value. */
    if (cg->apple_abi) return expr_size(cg, node) >= 4;
    switch (node->type) {
        case AST_FUNC_CALL:
        case AST_ADDR_OF:
        case AST_STRING_LITERAL:
            return true;
        case AST_INT_LITERAL:
            return (node->int_val < -32768 || node->int_val > 32767);
        case AST_IDENT_EXPR: {
            cg_symbol_t *sym = find_symbol_any(cg, node->name);
            if (sym && sym->type &&
                (sym->type->kind == TK_POINTER || sym->type->kind == TK_LONGINT))
                return true;
            if (sym && sym->is_const) {
                int cv = sym->offset;
                return (cv < -32768 || cv > 32767);
            }
            if (cg->with_depth > 0) {
                type_desc_t *wrt = NULL;
                int fld = with_lookup_field(cg, node->name, &wrt, NULL);
                if (fld >= 0 && wrt && wrt->fields[fld].type &&
                    (wrt->fields[fld].type->kind == TK_POINTER ||
                     wrt->fields[fld].type->kind == TK_LONGINT))
                    return true;
            }
            return false;
        }
        case AST_BINARY_OP:
            return (node->num_children >= 2 &&
                    (rhs_has_wide_operand(cg, node->children[0]) ||
                     rhs_has_wide_operand(cg, node->children[1])));
        case AST_UNARY_OP:
            return (node->num_children >= 1 &&
                    rhs_has_wide_operand(cg, node->children[0]));
        case AST_FIELD_ACCESS:
        case AST_DEREF:
        case AST_ARRAY_ACCESS:
            return (expr_size(cg, node) >= 4);
        default:
            return false;
    }
}

/* Determine the byte size of an expression's result type.
 * Returns 1 (byte), 2 (word), or 4 (long). Used for size-aware MOVE,
 * arithmetic, and parameter passing throughout the codegen. */
static int expr_size(codegen_t *cg, ast_node_t *node) {
    if (!node) return 2;
    if (cg->apple_abi && (node->type == AST_FIELD_ACCESS || node->type == AST_FUNC_CALL || node->type == AST_CALL)) {
        ast_node_t *mobj, **margs;
        int mnargs;
        if (apple_method_call_parts(cg, node, &mobj, &margs, &mnargs)) {
            cg_proc_sig_t *msig = apple_method_call_sig(cg, node, true);
            if (msig && !msig->is_function)
                cg_error(cg, node->line, "method '%s' is a procedure: it has no value", node->name);
            return (msig && msig->is_function && msig->result_size > 0) ? msig->result_size : 2;
        }
    }
    if (cg->apple_abi && (node->type == AST_FIELD_ACCESS || node->type == AST_ARRAY_ACCESS ||
                          node->type == AST_DEREF)) {
        type_desc_t *t = apple_expr_type(cg, node);
        if (t && t->size > 0) return type_load_size(t);
        cg_error(cg, node->line, "cannot determine the type of this %s expression",
                 node->type == AST_FIELD_ACCESS ? "field" : node->type == AST_DEREF ? "pointer" : "array");
        return 2;
    }
    if (cg->apple_abi && (node->type == AST_SET_EXPR || node->type == AST_SET_RANGE)) return 4;
    switch (node->type) {
        case AST_INT_LITERAL:
            return (node->int_val < -32768 || node->int_val > 32767) ? 4 : 2;
        case AST_STRING_LITERAL:
            if (cg->apple_abi && apple_literal_is_char(cg, node)) return 2;
            return 4; /* pointer to string */
        case AST_ADDR_OF:
            return 4; /* pointer */
        case AST_IDENT_EXPR: {
            /* P93: same scope rule as gen_lvalue_addr — WITH-record fields
             * shadow same-named globals inside a WITH block. Check WITH
             * context BEFORE falling through to find_symbol_any, or
             * e_name/string field sizes get mis-resolved to a stray global's
             * size (e.g. LD_OPENINPUT's cheater.path got sized as 256 bytes
             * instead of e_name's 33, causing the aggregate-copy to DBRA
             * 256 times into adjacent stack bytes). */
            if (cg->with_depth > 0) {
                type_desc_t *wrt = NULL;
                int fld = with_lookup_field(cg, node->name, &wrt, NULL);
                if (fld >= 0 && wrt && wrt->fields[fld].type)
                    return type_load_size(wrt->fields[fld].type);
            }
            if (cg->apple_abi && !find_local(cg, node->name)) {
                cg_proc_sig_t *fsig = find_proc_sig(cg, node->name);
                if (fsig && fsig->is_function && fsig->result_size > 0) return fsig->result_size;
            }
            cg_symbol_t *sym = find_symbol_any(cg, node->name);
            /* Constants: size is determined by VALUE, not declared type.
             * A const like maxmmusize=131072 is typed "integer" but needs
             * 4 bytes. Check is_const BEFORE type to avoid EXT.L corruption. */
            if (sym && sym->is_const) {
                int cv = sym->offset;
                return (cv < -32768 || cv > 32767) ? 4 : 2;
            }
            if (sym && sym->type) return type_load_size(sym->type);
            /* Check built-in identifiers */
            if (str_eq_nocase(node->name, "nil")) return 4;
            if (str_eq_nocase(node->name, "true") || str_eq_nocase(node->name, "false")) return 2;
            return 2;
        }
        case AST_FIELD_ACCESS: {
            /* P82: generic chain-aware size lookup — handles nested field
             * accesses like `rec.sub.field` where the child is another
             * AST_FIELD_ACCESS. Without this, expr_size defaulted to 2,
             * causing MOVE.W instead of MOVE.L on 4-byte pointer fields
             * in chains — see head_sdb.freechain.fwd_link in FIND_FREE. */
            {
                int _off = 0;
                type_desc_t *_ft = NULL;
                if (lvalue_field_info(cg, node->children[0], node->name,
                                      &_off, &_ft) && _ft)
                    return type_load_size(_ft);
            }
            /* Look up the field type in the record.
             * Must handle both rec.field (IDENT_EXPR) and ptr^.field (DEREF). */
            type_desc_t *rt = NULL;
            if (node->children[0] && node->children[0]->type == AST_IDENT_EXPR) {
                cg_symbol_t *rec = find_symbol_any(cg, node->children[0]->name);
                if (rec && rec->type) {
                    rt = rec->type;
                    if (rt->kind == TK_POINTER && rt->base_type) rt = rt->base_type;
                } else if (cg->with_depth > 0) {
                    /* `foo.bar` where foo is a field of an outer WITH record.
                     * Resolve foo via WITH stack so we can return bar's real
                     * type (and thus width — critical for 4-byte pointer
                     * stores that would otherwise truncate to MOVE.W). */
                    type_desc_t *wrt = NULL;
                    int fld = with_lookup_field(cg, node->children[0]->name, &wrt, NULL);
                    if (fld >= 0 && wrt) {
                        type_desc_t *ft = wrt->fields[fld].type;
                        if (ft && ft->kind == TK_POINTER && ft->base_type)
                            ft = ft->base_type;
                        rt = ft;
                    }
                }
            } else if (node->children[0] && node->children[0]->type == AST_DEREF) {
                ast_node_t *ptr_node = node->children[0]->children[0];
                if (ptr_node && ptr_node->type == AST_IDENT_EXPR) {
                    cg_symbol_t *ptr_sym = find_symbol_any(cg, ptr_node->name);
                    if (ptr_sym && ptr_sym->type && ptr_sym->type->kind == TK_POINTER &&
                        ptr_sym->type->base_type) {
                        rt = ptr_sym->type->base_type;
                        if (rt->kind == TK_POINTER && rt->base_type) rt = rt->base_type;
                    } else if (!ptr_sym && cg->with_depth > 0) {
                        /* WITH field whose value is a pointer: p^.f */
                        type_desc_t *wrt = NULL;
                        int fld = with_lookup_field(cg, ptr_node->name, &wrt, NULL);
                        if (fld >= 0 && wrt) {
                            type_desc_t *ft = wrt->fields[fld].type;
                            if (ft && ft->kind == TK_POINTER && ft->base_type)
                                rt = ft->base_type;
                        }
                    }
                } else if (ptr_node && ptr_node->type == AST_FIELD_ACCESS) {
                    /* `rec.field^.subfield` — resolve rec.field's type.
                     * rec.field has pointer type ptr_p; dereferenced yields p;
                     * .subfield lookup needs p. */
                    ast_node_t *fa = ptr_node;
                    type_desc_t *base = NULL;
                    if (fa->children[0] && fa->children[0]->type == AST_IDENT_EXPR) {
                        cg_symbol_t *bs = find_symbol_any(cg, fa->children[0]->name);
                        if (bs && bs->type) {
                            base = bs->type;
                            if (base->kind == TK_POINTER && base->base_type)
                                base = base->base_type;
                        } else if (!bs && cg->with_depth > 0) {
                            type_desc_t *wrt = NULL;
                            int wfld = with_lookup_field(cg, fa->children[0]->name, &wrt, NULL);
                            if (wfld >= 0 && wrt) {
                                base = wrt->fields[wfld].type;
                                if (base && base->kind == TK_POINTER && base->base_type)
                                    base = base->base_type;
                            }
                        }
                    }
                    if (base && base->kind == TK_RECORD) {
                        for (int i = 0; i < base->num_fields; i++) {
                            if (str_eq_nocase(base->fields[i].name, fa->name)) {
                                type_desc_t *ft = base->fields[i].type;
                                if (ft && ft->kind == TK_POINTER && ft->base_type)
                                    rt = ft->base_type;
                                break;
                            }
                        }
                    }
                }
            }
            /* P80f: repair corrupt record before field lookup */
            if (rt) rt = repair_corrupt_record(cg, rt);
            if (rt && rt->kind == TK_RECORD) {
                for (int i = 0; i < rt->num_fields; i++) {
                    if (str_eq_nocase(rt->fields[i].name, node->name)) {
                        if (rt->fields[i].type)
                            return type_load_size(rt->fields[i].type);
                        break;
                    }
                }
            }
            return 2;
        }
        case AST_ARRAY_ACCESS: {
            if (node->children[0] && node->children[0]->type == AST_IDENT_EXPR) {
                cg_symbol_t *arr = find_symbol_any(cg, node->children[0]->name);
                type_desc_t *at = (arr && arr->type) ? arr->type : NULL;
                /* WITH-field array lookup: arr is a field of an enclosing
                 * WITH record (e.g. `devconfig[i] := empty` inside
                 * `With PMRec^ do`), so find_symbol_any misses it. Without
                 * this fallback, expr_size defaults to 2 and a byte-array
                 * store emits MOVE.W, stomping past the intended element.
                 * Scoped to byte elements only — returning a resolved 4 for
                 * pointer-of-arrays from the WITH path regressed FS_INIT
                 * with unrelated downstream side-effects. */
                if (!at && cg->with_depth > 0) {
                    type_desc_t *wrt = NULL;
                    int wfld = with_lookup_field(cg, node->children[0]->name, &wrt, NULL);
                    if (wfld >= 0 && wrt)
                        at = wrt->fields[wfld].type;
                }
                if (at) {
                    if (at->kind == TK_POINTER && at->base_type) at = at->base_type;
                    if (at->kind == TK_ARRAY && at->element_type) {
                        int es = type_load_size(at->element_type);
                        if (es == 1) return 1;
                        if (arr) return es;
                        /* P106: WITH-field array of non-pointer elements
                         * (longint/integer/subrange). `ar10: array[0..9] of
                         * longint` inside `with cparm do` — codegen was
                         * reading only the high word of each 4-byte element
                         * because expr_size fell through to 2 whenever arr
                         * was NULL (WITH field has no global symbol). That
                         * turned real_mount's `ar10[0] <> SPARES_INTACT(4)`
                         * test into (high-word=0) <> 4 = TRUE, firing
                         * E_SPARES_DAMAGED on a healthy spare-table reply.
                         * Scoped to non-pointer element types — the prior
                         * comment warns about pointer-of-arrays regressing
                         * FS_INIT when we returned 4 unconditionally. */
                        if (at->element_type->kind != TK_POINTER)
                            return es;
                    }
                    if (at->kind == TK_STRING)
                        return 1;  /* string subscript returns a char */
                }
            }
            return 2;
        }
        case AST_DEREF: {
            if (node->children[0] && node->children[0]->type == AST_IDENT_EXPR) {
                cg_symbol_t *ptr = find_symbol_any(cg, node->children[0]->name);
                if (ptr && ptr->type && ptr->type->kind == TK_POINTER && ptr->type->base_type)
                    return type_load_size(ptr->type->base_type);
            }
            return 2;
        }
        case AST_FUNC_CALL: {
            /* Check known intrinsics for correct return size */
            if (node->name[0]) {
                if (str_eq_nocase(node->name, "ORD4")) return 4;
                if (str_eq_nocase(node->name, "POINTER")) return 4;
                if (str_eq_nocase(node->name, "ORD")) {
                    /* ORD on a pointer/longint argument returns longint (4 bytes) */
                    if (node->num_children > 0) {
                        int arg_sz = expr_size(cg, node->children[0]);
                        if (arg_sz >= 4) return 4;
                    }
                    return 2; /* ORD on integer/boolean returns integer */
                }
                if (str_eq_nocase(node->name, "SIZEOF")) return 2;
                if (str_eq_nocase(node->name, "CHR")) return 2;
                if (str_eq_nocase(node->name, "ABS")) {
                    if (node->num_children > 0) return expr_size(cg, node->children[0]);
                    return 2;
                }
                if (cg->apple_abi) {
                    cg_proc_sig_t *fsig = find_proc_sig(cg, node->name);
                    if (fsig && fsig->is_function && fsig->result_size > 0)
                        return fsig->result_size;
                    /* A type cast has the size of its type: `TPOctets(stp)^`
                     * must not be taken for a 16-bit value and sign-extended. */
                    if (!fsig && node->num_children == 1 && !find_local(cg, node->name)) {
                        type_desc_t *cast = find_type(cg, node->name);
                        if (cast && cast->size > 0) return type_load_size(cast);
                    }
                }
                /* Look up function return type */
                cg_symbol_t *fsym = find_symbol_any(cg, node->name);
                if (fsym && fsym->type) return type_load_size(fsym->type);
            }
            return 2; /* Default to word */
        }
        case AST_BINARY_OP:
        case AST_UNARY_OP: {
            /* Propagate from operands */
            int s = 2;
            for (int i = 0; i < node->num_children; i++) {
                int cs = expr_size(cg, node->children[i]);
                if (cs > s) s = cs;
            }
            return s;
        }
        default:
            return 2;
    }
}

/* Emit size-appropriate MOVE (A0),D0 — reads value from address in A0.
 * P80h2: byte loads zero-extend via MOVEQ #0,D0 first. Pascal subrange
 * 0..255 (e.g. PCB.priority) is a 1-byte field; plain MOVE.B leaves the
 * upper 24 bits of D0 with whatever was there (often a pointer value),
 * which poisons any subsequent MOVE.W D0,D2 sign/range test. The
 * Scheduler's `candidate^.priority > 0` check produced false negatives
 * whenever the candidate pointer's lower byte had bit 7 set. */
/* Apple ABI: if the last thing emitted was `ADDA.W #off,A0`, drop it and
 * return true with *off set, so the caller can use off(A0) instead. */
static bool peep_take_adda(codegen_t *cg, uint16_t *off) {
    if (!cg->apple_abi || cg->peep_adda_end == 0 || cg->peep_adda_end != cg->code_size) return false;
    *off = (uint16_t)(cg->code[cg->code_size - 2] << 8 | cg->code[cg->code_size - 1]);
    cg->code_size -= 4;
    cg->const_load_end = 0; cg->ext_l_end = 0;
    cg->peep_adda_end = 0;
    return true;
}

static void emit_read_a0_to_d0(codegen_t *cg, int sz) {
    uint16_t off;
    if (peep_take_adda(cg, &off)) {
        if (sz == 1) emit16(cg, 0x7000);                   /* MOVEQ #0,D0 */
        emit16(cg, sz == 4 ? 0x2028 : sz == 1 ? 0x1028 : 0x3028);  /* MOVE off(A0),D0 */
        emit16(cg, off);
        if (sz == 4) { cg->peep_read_end = cg->code_size; cg->peep_read_len = 4; }
        return;
    }
    if (sz == 4) {
        emit16(cg, 0x2010);  /* MOVE.L (A0),D0 */
        cg->peep_read_end = cg->code_size;
        cg->peep_read_len = 2;
    }
    else if (sz == 1) {
        emit16(cg, 0x7000);                /* MOVEQ #0,D0 — zero-extend byte */
        emit16(cg, 0x1010);                /* MOVE.B (A0),D0 */
    }
    else              emit16(cg, 0x3010);  /* MOVE.W (A0),D0 */
}

/* P90: sign-extend a signed byte-subrange type (e.g. pmbyte = -128..127).
 * Call right after any byte read that put D0 = $000000XX (zero-extended).
 * Converts to $FFFFFFXX for values >= $80, preserving 32-bit sign for
 * word/long compares. Without this, MAKE_INTERNAL's `if chan = empty (-1)`
 * fails: chan byte $FF reads as word $00FF, literal -1 reads as $FFFF,
 * and the match never fires — chan never becomes emptychan, FIND_PM_IDS
 * returns false, and boot takes the twiggy-fallback SYSTEM_ERROR(10738). */
static bool type_is_signed_byte(type_desc_t *t) {
    return (t && t->kind == TK_SUBRANGE && t->size == 1 && t->range_low < 0);
}
static void emit_sign_ext_byte(codegen_t *cg) {
    emit16(cg, 0x4880);  /* EXT.W D0 */
    emit_ext_l_d0(cg);  /* EXT.L D0 */
}

/* Emit size-appropriate MOVE D0,(A0) — stores value from D0 to address in A0 */
static void emit_write_d0_to_a0(codegen_t *cg, int sz) {
    uint16_t off;
    if (peep_take_adda(cg, &off)) {
        emit16(cg, sz == 4 ? 0x2140 : sz == 1 ? 0x1140 : 0x3140);  /* MOVE D0,off(A0) */
        emit16(cg, off);
        return;
    }
    if (sz == 4)      emit16(cg, 0x2080);  /* MOVE.L D0,(A0) */
    else if (sz == 1) emit16(cg, 0x1080);  /* MOVE.B D0,(A0) */
    else              emit16(cg, 0x3080);  /* MOVE.W D0,(A0) */
}

/* Emit size-appropriate MOVE D1,(A0) */
static void emit_write_d1_to_a0(codegen_t *cg, int sz) {
    if (sz == 4)      emit16(cg, 0x2081);  /* MOVE.L D1,(A0) */
    else if (sz == 1) emit16(cg, 0x1081);  /* MOVE.B D1,(A0) */
    else              emit16(cg, 0x3081);  /* MOVE.W D1,(A0) */
}

/* Scratch data register for CASE selectors and FOR limits. The legacy ABI
 * uses D3; Apple's ABI makes D3 callee-saved, so use D1 there. */
static int sel_reg(codegen_t *cg) { return cg->apple_abi ? 1 : 3; }
static void emit_sel_load(codegen_t *cg, bool is_long) {
    emit16(cg, (uint16_t)((is_long ? 0x202F : 0x302F) | (sel_reg(cg) << 9)));  /* MOVE 0(SP),Dn */
    emit16(cg, 0);
}
static void emit_sel_cmp(codegen_t *cg, bool is_long) {
    emit16(cg, (uint16_t)((is_long ? 0xB080 : 0xB040) | sel_reg(cg)));  /* CMP Dn,D0 */
}

/* Apple ABI store peephole. code[push_at] is a 2-byte `MOVE D0,-(SP)` that
 * saved a value while the code after it computed the target address. If
 * that code only loads/adjusts A0 (so D0 is still intact), remove the save
 * and return true: the caller then skips the matching pop. The instructions
 * recognized carry no relocations and no branch targets, so sliding them
 * down two bytes is safe. */
static bool peep_drop_saved_d0(codegen_t *cg, uint32_t push_at) {
    if (!cg->apple_abi) return false;
    uint32_t i = push_at + 2;
    while (i < cg->code_size) {
        if (i + 2 > cg->code_size) return false;
        uint16_t op = (uint16_t)(cg->code[i] << 8 | cg->code[i + 1]);
        if (op == 0x2050) i += 2;                           /* MOVEA.L (A0),A0 */
        else if (op == 0x206E || op == 0x206D || op == 0x2068 ||  /* MOVEA.L d16(A6|A5|A0),A0 */
                 op == 0x41EE || op == 0x41ED || op == 0x41E8 ||  /* LEA d16(A6|A5|A0),A0 */
                 op == 0xD0FC) i += 4;                      /* ADDA.W #imm,A0 */
        else return false;
    }
    if (i != cg->code_size) return false;
    memmove(&cg->code[push_at], &cg->code[push_at + 2], cg->code_size - (push_at + 2));
    cg->code_size -= 2;
    cg->const_load_end = 0; cg->ext_l_end = 0;
    if (cg->peep_adda_end > push_at) cg->peep_adda_end -= 2;
    cg->peep_read_end = 0;
    cg->peep_scc_end = 0;
    return true;
}

/* Branch (word form) when the condition just evaluated into D0 is false;
 * the caller emits the displacement. Apple ABI: when that condition was a
 * comparison, drop its Scc/NEG/EXT tail and branch on the CMP's flags. */
static void emit_branch_if_false(codegen_t *cg) {
    if (cg->apple_abi && cg->peep_scc_end != 0 && cg->peep_scc_end == cg->code_size) {
        int cc = (cg->peep_scc_opcode >> 8) & 0xF;
        cg->code_size -= 8;
        cg->const_load_end = 0; cg->ext_l_end = 0;
        cg->peep_scc_end = 0;
        emit16(cg, (uint16_t)(0x6000 | ((cc ^ 1) << 8)));  /* B<not cc>.W */
        return;
    }
    if (cg->apple_abi && cg->peep_bytepop_end != 0 && cg->peep_bytepop_end == cg->code_size) {
        /* A boolean function result: Apple branches on the flags of the
         * pop itself (`MOVE.B (SP)+,D0; BEQ`). */
        cg->code_size -= 4;
        cg->const_load_end = 0; cg->ext_l_end = 0;
        cg->peep_bytepop_end = 0;
        emit16(cg, 0x101F);  /* MOVE.B (SP)+,D0 */
        emit16(cg, 0x6700);  /* BEQ.W */
        return;
    }
    emit16(cg, 0x4A40);  /* TST.W D0 */
    emit16(cg, 0x6700);  /* BEQ.W */
}

/* Callee symbol for a call relocation. P128k: `Recover` is nested in many
 * parents, so it is linked under "Parent.Recover". */
static void call_symbol_name(cg_proc_sig_t *sig, const char *name, char *out, size_t out_size) {
    if (sig && sig->parent_proc[0] && strcasecmp(name, "Recover") == 0)
        snprintf(out, out_size, "%s.%s", sig->parent_proc, name);
    else
        snprintf(out, out_size, "%s", name);
}

/* Apple ABI: set a 16-bit PC-relative field at `patch` to reach `target`. */
static void patch_pc16(codegen_t *cg, uint32_t patch, uint32_t target, int line) {
    int32_t disp = (int32_t)target - (int32_t)patch;
    if (disp < -32768 || disp > 32767) {
        cg_error(cg, line, "PC-relative reference spans %d bytes, out of 16-bit range", disp);
        return;
    }
    patch16(cg, patch, (uint16_t)disp);
}

static void add_local_fixup(codegen_t *cg, int kind, int target, int label,
                            uint32_t patch, uint32_t lea_patch, int line) {
    if (cg->num_local_fixups >= CODEGEN_MAX_LOCAL_FIXUPS) {
        cg_error(cg, line, "too many pending local references");
        return;
    }
    cg->local_fixups[cg->num_local_fixups].kind = kind;
    cg->local_fixups[cg->num_local_fixups].target = target;
    cg->local_fixups[cg->num_local_fixups].label = label;
    cg->local_fixups[cg->num_local_fixups].patch = patch;
    cg->local_fixups[cg->num_local_fixups].lea_patch = lea_patch;
    cg->local_fixups[cg->num_local_fixups].sp_temp = cg->apple_sp_temp;
    cg->local_fixups[cg->num_local_fixups].line = line;
    cg->num_local_fixups++;
}

/* Resolve the pending fixups of one kind/target/label now that it sits at
 * `offset` with `sp_temp` bytes of stack temporaries live. */
static void resolve_local_fixups(codegen_t *cg, int kind, int target, int label,
                                 uint32_t offset, int sp_temp) {
    for (int i = 0; i < cg->num_local_fixups; i++) {
        if ((int)cg->local_fixups[i].kind != kind || cg->local_fixups[i].target != target ||
            (kind == CG_FIX_LABEL && cg->local_fixups[i].label != label))
            continue;
        patch_pc16(cg, cg->local_fixups[i].patch, offset, cg->local_fixups[i].line);
        if (kind == CG_FIX_LABEL && cg->local_fixups[i].lea_patch) {
            int drop = cg->local_fixups[i].sp_temp - sp_temp;
            if (drop < 0)
                cg_error(cg, cg->local_fixups[i].line, "GOTO %d jumps into a FOR or CASE statement", label);
            else
                patch16(cg, cg->local_fixups[i].lea_patch, (uint16_t)drop);
        } else if (kind == CG_FIX_LABEL && cg->local_fixups[i].sp_temp != sp_temp &&
                   cg->local_fixups[i].sp_temp >= 0) {
            cg_error(cg, cg->local_fixups[i].line, "GOTO %d jumps into a FOR or CASE statement", label);
        }
        cg->local_fixups[i] = cg->local_fixups[--cg->num_local_fixups];
        i--;
    }
}

/* Apple ABI: push the static link for a call to nested procedure `sig`,
 * as its last argument. The link is the frame of the procedure that
 * declares the callee: A6 itself when that is the caller, else `hops`
 * steps up the caller's own chain (each frame keeps its link at 8(A6)). */
static void apple_push_static_link(codegen_t *cg, cg_proc_sig_t *sig, int line) {
    if (!sig || !sig->owner_scope) return;
    int owner = -1;
    for (int d = cg->scope_depth - 1; d >= 0; d--)
        if (cg->scopes[d].id == sig->owner_scope) { owner = d; break; }
    if (owner < 0) {
        cg_error(cg, line, "nested procedure '%s' called from outside its enclosing procedure", sig->name);
        return;
    }
    int hops = (cg->scope_depth - 1) - owner;
    if (hops == 0) {
        emit16(cg, 0x2F0E);                     /* MOVE.L A6,-(SP) */
    } else if (hops == 1) {
        emit16(cg, 0x2F2E); emit16(cg, 8);      /* MOVE.L 8(A6),-(SP) */
    } else {
        emit16(cg, 0x206E); emit16(cg, 8);      /* MOVEA.L 8(A6),A0 */
        for (int i = 2; i < hops; i++) {
            emit16(cg, 0x2068); emit16(cg, 8);  /* MOVEA.L 8(A0),A0 */
        }
        emit16(cg, 0x2F28); emit16(cg, 8);      /* MOVE.L 8(A0),-(SP) */
    }
}

/* Apple ABI: A0 := address of procedural parameter `sig`'s 8-byte slot
 * (static link, then routine address) in its owner's frame. */
static bool apple_proc_param_slot(codegen_t *cg, cg_proc_sig_t *sig) {
    int owner = -1;
    for (int d = cg->scope_depth - 1; d >= 0; d--)
        if (cg->scopes[d].id == sig->owner_scope) { owner = d; break; }
    if (owner < 0) {
        cg_error(cg, 0, "procedural parameter '%s' used outside its procedure", sig->name);
        return false;
    }
    int hops = (cg->scope_depth - 1) - owner;
    if (hops == 0) {
        emit16(cg, 0x41EE);                     /* LEA slot(A6),A0 */
    } else {
        emit_frame_access(cg, hops);
        emit16(cg, 0x41E8);                     /* LEA slot(A0),A0 */
    }
    emit16(cg, (uint16_t)(int16_t)sig->param_frame_off);
    return true;
}

/* Apple ABI: push a routine as a procedural argument, the way Apple's
 * compiler passes SizeofRec to Solomon: its address, then its static link
 * (nil for a routine that is not nested). */
static void apple_push_proc_arg(codegen_t *cg, ast_node_t *arg) {
    cg_proc_sig_t *sig = (arg && arg->type == AST_IDENT_EXPR) ? find_proc_sig(cg, arg->name) : NULL;
    if (!sig) {
        cg_error(cg, arg ? arg->line : 0, "procedural argument must name a procedure or function");
        return;
    }
    if (sig->is_proc_param) {
        if (!apple_proc_param_slot(cg, sig)) return;
        emit16(cg, 0x2F28); emit16(cg, 4);      /* MOVE.L 4(A0),-(SP) — address */
        emit16(cg, 0x2F10);                     /* MOVE.L (A0),-(SP) — static link */
    } else if (sig->owner_scope) {
        emit16(cg, 0x487A);                     /* PEA d16(PC) */
        emit16(cg, 0);
        if (sig->local_entry >= 0)
            patch_pc16(cg, cg->code_size - 2, (uint32_t)sig->local_entry, arg->line);
        else
            add_local_fixup(cg, CG_FIX_CALL, (int)(sig - cg->proc_sigs), 0, cg->code_size - 2, 0, arg->line);
        apple_push_static_link(cg, sig, arg->line);
    } else {
        if (cg->num_relocs >= CODEGEN_MAX_RELOCS) {
            cg_error(cg, arg->line, "too many relocations");
            return;
        }
        cg_reloc_t *r = &cg->relocs[cg->num_relocs++];
        memset(r, 0, sizeof(*r));
        call_symbol_name(sig, arg->name, r->symbol, sizeof(r->symbol));
        emit16(cg, 0x487A);                     /* PEA d16(PC) */
        emit16(cg, 0);
        r->offset = cg->code_size - 2;
        r->size = 2;
        r->pc_relative = true;
        emit16(cg, 0x42A7);                     /* CLR.L -(SP) — no static link */
    }
}

/* JSR to a named routine: absolute (legacy) or d16(PC) (Apple ABI). */
static void emit_jsr_symbol(codegen_t *cg, cg_proc_sig_t *sig, const char *name) {
    if (cg->apple_abi && sig && sig->is_proc_param) {
        /* Apple's call through a procedural parameter (Solomon calling
         * SizeofRec): push the static link unless it is nil, then JSR. */
        if (!apple_proc_param_slot(cg, sig)) return;
        emit16(cg, 0x2018);                     /* MOVE.L (A0)+,D0 */
        emit16(cg, 0x6702);                     /* BEQ.S over the push */
        emit16(cg, 0x2F00);                     /* MOVE.L D0,-(SP) */
        emit16(cg, 0x2050);                     /* MOVEA.L (A0),A0 */
        emit16(cg, 0x4E90);                     /* JSR (A0) */
        return;
    }
    if (cg->apple_abi && sig && sig->owner_scope) {
        apple_push_static_link(cg, sig, 0);
        emit16(cg, 0x4EBA);  /* JSR d16(PC) */
        emit16(cg, 0);
        if (sig->local_entry >= 0)
            patch_pc16(cg, cg->code_size - 2, (uint32_t)sig->local_entry, 0);
        else
            add_local_fixup(cg, CG_FIX_CALL, (int)(sig - cg->proc_sigs), 0, cg->code_size - 2, 0, 0);
        return;
    }
    if (cg->num_relocs >= CODEGEN_MAX_RELOCS) {
        cg_error(cg, 0, "too many relocations");
        return;
    }
    cg_reloc_t *r = &cg->relocs[cg->num_relocs++];
    memset(r, 0, sizeof(*r));
    call_symbol_name(sig, name, r->symbol, sizeof(r->symbol));
    if (cg->apple_abi) {
        emit16(cg, 0x4EBA);  /* JSR d16(PC) */
        emit16(cg, 0);
        r->offset = cg->code_size - 2;
        r->size = 2;
        r->pc_relative = true;
    } else {
        emit16(cg, 0x4EB9);  /* JSR abs.L */
        emit32(cg, 0);
        r->offset = cg->code_size - 4;
        r->size = 4;
        r->pc_relative = false;
    }
}

/* Load a routine's address into D0. */
static void emit_proc_address(codegen_t *cg, const char *name) {
    if (cg->num_relocs >= CODEGEN_MAX_RELOCS) {
        cg_error(cg, 0, "too many relocations");
        return;
    }
    cg_reloc_t *r = &cg->relocs[cg->num_relocs++];
    memset(r, 0, sizeof(*r));
    strncpy(r->symbol, name, sizeof(r->symbol) - 1);
    if (cg->apple_abi) {
        cg_proc_sig_t *psig = find_proc_sig(cg, name);
        if (psig && psig->owner_scope)
            cg_error(cg, 0, "address of nested procedure '%s' is not supported under the Apple ABI", name);
        emit16(cg, 0x41FA);  /* LEA d16(PC),A0 */
        emit16(cg, 0);
        r->offset = cg->code_size - 2;
        r->size = 2;
        r->pc_relative = true;
        emit16(cg, 0x2008);  /* MOVE.L A0,D0 */
    } else {
        emit16(cg, 0x203C);  /* MOVE.L #imm,D0 */
        emit32(cg, 0);
        r->offset = cg->code_size - 4;
        r->size = 4;
        r->pc_relative = false;
    }
}

/* Apple ABI: the caller reserves the function result slot before pushing
 * arguments. A one-byte result still takes a word; the value is in its
 * high byte. */
static void apple_reserve_result(codegen_t *cg, cg_proc_sig_t *sig, const char *name) {
    if (!sig) {
        cg_error(cg, 0, "call to '%s' with no known signature", name);
        return;
    }
    if (!sig->is_function) return;
    if (sig->result_size != 1 && sig->result_size != 2 && sig->result_size != 4) {
        cg_error(cg, 0, "function '%s' has an unsupported result size %d", name, sig->result_size);
        return;
    }
    emit16(cg, sig->result_size == 4 ? 0x42A7 : 0x4267);  /* CLR.L / CLR.W -(SP) */
}

/* Apple ABI: pop the function result into D0 (zero-extended for a byte). */
static void apple_pop_result(codegen_t *cg, cg_proc_sig_t *sig) {
    if (!sig || !sig->is_function) return;
    if (sig->result_size == 4) {
        emit16(cg, 0x201F);              /* MOVE.L (SP)+,D0 */
    } else if (sig->result_size == 2) {
        emit16(cg, 0x301F);              /* MOVE.W (SP)+,D0 */
    } else if (sig->result_type_name[0] && type_is_signed_byte(find_type(cg, sig->result_type_name))) {
        emit16(cg, 0x101F);              /* MOVE.B (SP)+,D0 — pops the word slot */
        emit_sign_ext_byte(cg);
    } else {
        emit16(cg, 0x7000);              /* MOVEQ #0,D0 */
        emit16(cg, 0x101F);              /* MOVE.B (SP)+,D0 — pops the word slot */
        cg->peep_bytepop_end = cg->code_size;
    }
}

/* Apple ABI epilogue: unlink, pop the arguments, return. The function
 * result (if any) is already in the caller's slot above the arguments. */
static void apple_emit_return(codegen_t *cg) {
    int n = cg->apple_arg_bytes;
    emit16(cg, 0x4E5E);                  /* UNLK A6 */
    if (n == 0) {
        emit16(cg, 0x4E75);              /* RTS */
    } else if (n == 4) {
        emit16(cg, 0x2E9F);              /* MOVE.L (SP)+,(SP) */
        emit16(cg, 0x4E75);              /* RTS */
    } else {
        emit16(cg, 0x205F);              /* MOVEA.L (SP)+,A0 */
        if (n <= 8) {
            emit16(cg, 0x504F | ((n & 7) << 9));  /* ADDQ.W #n,SP */
        } else {
            emit16(cg, 0xDEFC);          /* ADDA.W #n,SP */
            emit16(cg, (uint16_t)n);
        }
        emit16(cg, 0x4ED0);              /* JMP (A0) */
    }
}

static type_desc_t *resolve_type(codegen_t *cg, ast_node_t *node);

/* Apple ABI: remember a function's declared result type by name. */
static void set_sig_result_type(cg_proc_sig_t *sig, ast_node_t *decl) {
    if (!sig) return;
    for (int j = 0; j < decl->num_children; j++)
        if (decl->children[j]->type == AST_TYPE_IDENT) {
            snprintf(sig->result_type_name, sizeof(sig->result_type_name), "%s", decl->children[j]->name);
            return;
        }
}

/* Declared result type of a FUNCTION declaration node, or NULL. */
static type_desc_t *func_decl_result_type(codegen_t *cg, ast_node_t *decl) {
    for (int j = 0; j < decl->num_children; j++) {
        ast_node_t *c = decl->children[j];
        if (c->type == AST_TYPE_IDENT || c->type == AST_TYPE_SUBRANGE ||
            c->type == AST_TYPE_POINTER || c->type == AST_TYPE_ENUM ||
            c->type == AST_TYPE_PACKED)
            return resolve_type(cg, c);
    }
    return NULL;
}

/* P87d: bit-field read. A0 holds the address of the byte containing the
 * field. bit_offset = LSB position (0..7), bit_width = field width (1..7).
 * On exit D0 holds the zero-extended field value. Uses only D0. */
/* Shift D0.W by `count` (0..15) bits; immediate shifts reach 8 at a time. */
static void emit_shift_word_d0(codegen_t *cg, bool left, int count) {
    while (count > 0) {
        int n = count > 8 ? 8 : count;
        emit16(cg, (uint16_t)((left ? 0xE148 : 0xE048) | ((n & 7) << 9)));  /* LSL.W / LSR.W #n,D0 */
        count -= n;
    }
}

static void emit_read_a0_to_d0_bit(codegen_t *cg, int bit_offset, int bit_width) {
    if (bit_offset + bit_width > 8) {
        /* A field spanning both bytes of its word (Apple ABI layout). */
        emit16(cg, 0x7000);            /* MOVEQ #0,D0 */
        emit16(cg, 0x3010);            /* MOVE.W (A0),D0 */
        emit_shift_word_d0(cg, false, bit_offset);
        emit16(cg, 0x0240);            /* ANDI.W #mask,D0 */
        emit16(cg, (uint16_t)((1 << bit_width) - 1));
        return;
    }
    emit16(cg, 0x7000);                /* MOVEQ #0,D0 */
    emit16(cg, 0x1010);                /* MOVE.B (A0),D0 */
    if (bit_offset > 0) {
        /* LSR.B #bit_offset,D0 — 68k shift immediate uses ROR/LSR with
         * count field in bits 9-11; encoding `1110 ccc0 ss 001 reg` where
         * cc=count (0=8,1..7=that count), ss=size (00=byte), dr=0 (right),
         * ir=0 (immediate), type=01 (LSR). */
        uint16_t cc = (bit_offset & 7);
        emit16(cg, 0xE008 | (cc << 9));  /* LSR.B #cc,D0 */
    }
    int mask = (1 << bit_width) - 1;
    emit16(cg, 0x0200);                /* ANDI.B #imm8,D0 */
    emit16(cg, (uint16_t)mask);        /* immediate byte (pads to word) */
}

/* P87d: bit-field write. Caller has already pushed the value as a word
 * via `MOVE.W D0,-(SP)` and put the byte address in A0. On exit, that
 * byte has its [bit_offset .. bit_offset + bit_width - 1] bits replaced
 * with the low `bit_width` bits of the saved value. The remaining bits
 * of the byte are preserved. Clobbers D0, D1. */
/* Apple ABI: a bit field of a signed subrange (the scavenger's 5-bit
 * `cellSize : -16..15`) reads back sign-extended. */
static void apple_sign_ext_bits(codegen_t *cg, type_desc_t *t, int bit_width) {
    if (!cg->apple_abi || !t || t->kind != TK_SUBRANGE || t->range_low >= 0) return;
    if (bit_width > 8) {
        emit_shift_word_d0(cg, true, 16 - bit_width);
        for (int left = 16 - bit_width; left > 0; left -= 8)
            emit16(cg, (uint16_t)(0xE040 | (((left > 8 ? 8 : left) & 7) << 9)));  /* ASR.W #n,D0 */
        emit_ext_l_d0(cg);
        return;
    }
    if (bit_width >= 8) return;
    uint16_t count = (uint16_t)((8 - bit_width) << 9);
    emit16(cg, 0xE108 | count);        /* LSL.B #(8-width),D0 */
    emit16(cg, 0xE000 | count);        /* ASR.B #(8-width),D0 */
    emit16(cg, 0x4880);                /* EXT.W D0 */
    emit_ext_l_d0(cg);                /* EXT.L D0 */
}

static void emit_write_d0_to_a0_bit(codegen_t *cg, int bit_offset, int bit_width) {
    int mask = (1 << bit_width) - 1;
    int shifted_mask = mask << bit_offset;
    if (bit_offset + bit_width > 8) {
        /* A field spanning both bytes of its word (Apple ABI layout). */
        emit16(cg, 0x301F);            /* MOVE.W (SP)+,D0 */
        emit16(cg, 0x0240);            /* ANDI.W #mask,D0 */
        emit16(cg, (uint16_t)mask);
        emit_shift_word_d0(cg, true, bit_offset);
        emit16(cg, 0x0250);            /* ANDI.W #~field,(A0) */
        emit16(cg, (uint16_t)~shifted_mask);
        emit16(cg, 0x8150);            /* OR.W D0,(A0) */
        return;
    }
    emit16(cg, 0x1210);                /* MOVE.B (A0),D1 */
    emit16(cg, 0x301F);                /* MOVE.W (SP)+,D0 */
    emit16(cg, 0x0200);                /* ANDI.B #mask,D0 */
    emit16(cg, (uint16_t)mask);
    if (bit_offset > 0) {
        uint16_t cc = (bit_offset & 7);
        emit16(cg, 0xE108 | (cc << 9));  /* LSL.B #cc,D0 */
    }
    emit16(cg, 0x0201);                /* ANDI.B #~shifted_mask,D1 */
    emit16(cg, (uint16_t)(0xFF & ~shifted_mask));
    emit16(cg, 0x8200);                /* OR.B D0,D1 (D1 is dest) */
    emit16(cg, 0x1081);                /* MOVE.B D1,(A0) */
}

/* Load a variable's address into A0 */
static void gen_lvalue_addr(codegen_t *cg, ast_node_t *node) {
    if (node->type == AST_IDENT_EXPR) {
        /* P93: inside a WITH block, a bare identifier that matches a
         * field of the active WITH record must resolve to that field,
         * not to a same-named global. Lisa Pascal's scope rules put
         * the with-record fields ABOVE globals. Without this, LD_OPENINPUT's
         * `path := inputfile` (inside `with cheater do`) resolved `path` to
         * some unrelated global symbol and aggregate-copied the filename
         * there instead of into cheater.path — so the subsequent
         * LDR_CALL(cheater) shipped an empty e_name to the loader. */
        if (cg->with_depth > 0) {
            type_desc_t *wrt = NULL;
            int widx = -1;
            int fld = with_lookup_field(cg, node->name, &wrt, &widx);
            if (fld >= 0 && wrt) {
                gen_with_base(cg, widx);
                int foff = wrt->fields[fld].offset;
                if (foff != 0) {
                    emit16(cg, 0xD0FC);  /* ADDA.W #offset,A0 */
                    emit16(cg, (uint16_t)(int16_t)foff);
                    cg->peep_adda_end = cg->code_size;
                }
                return;
            }
        }
        cg_symbol_t *sym = find_symbol_any(cg, node->name);
        if (cg->apple_abi && sym && sym->is_const) {
            if (!sym->is_str_const) {
                cg_error(cg, node->line, "constant '%s' has no address", node->name);
                return;
            }
            ast_node_t lit;
            memset(&lit, 0, sizeof(lit));
            lit.type = AST_STRING_LITERAL;
            lit.line = node->line;
            snprintf(lit.str_val, sizeof(lit.str_val), "%s", sym->str_const);
            gen_string_literal_addr(cg, &lit);
            emit16(cg, 0x2040);  /* MOVEA.L D0,A0 */
            return;
        }
        if (sym) {
            /* P127: by-ref param detection. Our calling convention passes
             * records/arrays/strings (size > 4) as 4-byte pointers even
             * when declared without `var`. The frame slot holds a pointer
             * to the data, not the data itself — so field/element access
             * must deref, same as explicit VAR params. Without this, a
             * nested proc reading (say) `stk_info.stk_delta` would compute
             * (slot_addr + field_offset) and read garbage from the frame
             * past the slot, when what's needed is (*slot + field_offset). */
            bool is_byref_val = (sym->is_param && !sym->is_var_param &&
                                 sym->type && sym->type->size > 4);
            if ((sym->is_param && sym->is_var_param) || is_byref_val) {
                /* VAR param OR by-ref-value record/array/string:
                 * frame slot contains a pointer to the data */
                int depth = find_local_depth(cg, node->name);
                if (depth > 0) {
                    emit_frame_access(cg, depth);  /* parent FP → A0 */
                    emit16(cg, 0x2068);  /* MOVEA.L offset(A0),A0 */
                } else {
                    emit16(cg, 0x206E);  /* MOVEA.L offset(A6),A0 */
                }
                emit16(cg, (uint16_t)(int16_t)sym->offset);
            } else if (sym->is_param || !sym->is_global) {
                /* Local/param: LEA offset(A6),A0 or offset(A0) for outer scope */
                int depth = find_local_depth(cg, node->name);
                if (depth > 0) {
                    emit_frame_access(cg, depth);
                    emit16(cg, 0x41E8);  /* LEA offset(A0),A0 */
                } else {
                    emit16(cg, 0x41EE);  /* LEA offset(A6),A0 */
                }
                emit16(cg, (uint16_t)(int16_t)sym->offset);
            } else if (sym->iu_number) {
                emit_iu_base(cg, sym->iu_number);
                emit16(cg, 0xD0FC);  /* ADDA.W #offset,A0 */
                emit16(cg, (uint16_t)(int16_t)sym->offset);
                cg->peep_adda_end = cg->code_size;
            } else {
                /* Global: LEA offset(A5),A0 */
                emit16(cg, 0x41ED);
                emit16(cg, (uint16_t)(int16_t)sym->offset);
            }
        } else if (cg->with_depth > 0) {
            /* Check WITH context for field name */
            type_desc_t *wrt = NULL;
            int widx = -1;
            int fld = with_lookup_field(cg, node->name, &wrt, &widx);
            if (fld >= 0 && wrt) {
                gen_with_base(cg, widx);
                int foff = wrt->fields[fld].offset;
                if (foff != 0) {
                    emit16(cg, 0xD0FC);  /* ADDA.W #offset,A0 */
                    emit16(cg, (uint16_t)(int16_t)foff);
                    cg->peep_adda_end = cg->code_size;
                }
            } else {
                emit16(cg, 0x41F9);  /* LEA abs.L,A0 */
                emit32(cg, 0);
            }
        } else {
            apple_unsupported(cg, node->line, "unknown identifier", node->name);
            /* Unknown symbol — emit placeholder with relocation */
            emit16(cg, 0x41F9);  /* LEA abs.L,A0 */
            emit32(cg, 0);       /* Will be relocated */
        }
    } else if (node->type == AST_ARRAY_ACCESS && cg->apple_abi) {
        type_desc_t *at = apple_expr_type(cg, node->children[0]);
        gen_lvalue_addr(cg, node->children[0]); /* base in A0 */
        for (int i = 1; i < node->num_children; i++) {
            int elem_size = 0, array_low = 0;
            if (at && at->kind == TK_ARRAY && at->bit_packed) {
                cg_error(cg, node->line, "an element of a PACKED ARRAY OF BOOLEAN has no address");
                return;
            }
            if (at && at->kind == TK_ARRAY && at->element_type) {
                elem_size = at->element_type->size;
                array_low = at->array_low;
                at = at->element_type;
            } else if (at && at->kind == TK_STRING) {
                elem_size = 1;  /* s[i] is at base+i: the length byte is s[0] */
                at = NULL;
            }
            if (elem_size <= 0 || elem_size > 32767) {
                cg_error(cg, node->line, "cannot index this expression: not an array or string of known element size");
                return;
            }
            emit16(cg, 0x2F08);  /* MOVE.L A0,-(SP) */
            uint32_t index_at = cg->code_size;
            gen_expression(cg, node->children[i]);
            if (!apple_index_keeps_a0(cg, index_at))
                emit16(cg, 0x205F);  /* MOVEA.L (SP)+,A0 */
            /* The index is signed (FSDIR indexes `ptrInvar^[-index]`). */
            bool idx_long = expr_size(cg, node->children[i]) == 4;
            if (array_low != 0) {
                if (idx_long) {
                    emit16(cg, 0x0480);  /* SUBI.L #low,D0 */
                    emit32(cg, (uint32_t)(int32_t)array_low);
                } else {
                    emit16(cg, 0x0440);  /* SUBI.W #low,D0 */
                    emit16(cg, (uint16_t)(int16_t)array_low);
                }
            }
            int shift = 0;
            while (shift < 9 && (1 << shift) != elem_size) shift++;
            if (elem_size == 1) {
                emit16(cg, idx_long ? 0xD1C0 : 0xD0C0);  /* ADDA.L/ADDA.W D0,A0 */
            } else if (shift <= 8) {
                if (!idx_long) emit_ext_l_d0(cg);       /* EXT.L D0 */
                if (shift == 1) emit16(cg, 0xD080);      /* ADD.L D0,D0 */
                else emit16(cg, (uint16_t)(0xE180 | ((shift & 7) << 9)));  /* ASL.L #shift,D0 */
                emit16(cg, 0xD1C0);  /* ADDA.L D0,A0 */
            } else {
                /* Apple multiplies the low word even of a longint index
                 * (loader FINDMAINENTRY: `MOVE.L 12(A6),D0; ADDQ.L #1,D0;
                 * MULS #12,D0`). */
                emit16(cg, 0xC1FC);  /* MULS #elem,D0 */
                emit16(cg, (uint16_t)elem_size);
                emit16(cg, 0xD1C0);  /* ADDA.L D0,A0 */
            }
        }
    } else if (node->type == AST_ARRAY_ACCESS) {
        /* array[index]: compute base + (index - low) * element_size */
        gen_lvalue_addr(cg, node->children[0]); /* base in A0 */
        if (node->num_children > 1) {
            /* P90: protect A0 (the base addr) across the index expression.
             * If the index involves a WITH-field lookup or any address-of,
             * `gen_expression` clobbers A0 by loading a new base into it
             * (gen_with_base, AST_DEREF, etc.). In GetNxtConfig, the
             * `PMRec[offset]` access where `offset` is a WITH-field of
             * cracked_ne silently dropped the PMRec base, and CRAK_PM got
             * called with a pointer into the caller's stack frame instead
             * of into mypmem — producing entirely bogus pos decoding. */
            emit16(cg, 0x2F08);  /* MOVE.L A0,-(SP) */
            gen_expression(cg, node->children[1]); /* index in D0 */
            emit16(cg, 0x205F);  /* MOVEA.L (SP)+,A0 */
            /* Resolve element size from the array type */
            int elem_size = 2;  /* default word */
            int array_low = 0;
            if (node->children[0]->type == AST_FIELD_ACCESS &&
                node->children[0]->num_children > 0) {
                /* P79f: array access on a record field (e.g. sctab.sc_par_no[i]).
                 * Resolve the record's field type to get the array element size.
                 * Without this, elem_size defaults to 2, making byte-array
                 * strides double (sc_par_no overflows into b_syslocal_ptr). */
                ast_node_t *base_node = node->children[0]->children[0];
                cg_symbol_t *rec_sym = NULL;
                if (base_node && base_node->type == AST_IDENT_EXPR)
                    rec_sym = find_symbol_any(cg, base_node->name);
                type_desc_t *rec_type = (rec_sym && rec_sym->type) ? rec_sym->type : NULL;
                if (rec_type && rec_type->kind == TK_POINTER && rec_type->base_type)
                    rec_type = rec_type->base_type;
                if (rec_type && rec_type->kind == TK_RECORD && node->children[0]->name[0]) {
                    for (int f = 0; f < rec_type->num_fields; f++) {
                        if (str_eq_nocase(rec_type->fields[f].name, node->children[0]->name)) {
                            type_desc_t *ft = rec_type->fields[f].type;
                            if (ft && ft->kind == TK_ARRAY) {
                                array_low = ft->array_low;
                                if (ft->element_type)
                                    elem_size = type_size(ft->element_type);
                            }
                            break;
                        }
                    }
                }
            } else if (node->children[0]->type == AST_DEREF &&
                       node->children[0]->children[0] &&
                       node->children[0]->children[0]->type == AST_IDENT_EXPR) {
                /* ptr^[i]: resolve element size through the pointer.
                 * Without this, elem_size defaults to 2, so for smtent (4 B)
                 * in `ptr_smt^[128*domain+index]` the stride is halved and
                 * the store addresses collide — which is why SETMMU's SMT
                 * writes land on random bytes (or get silently dropped when
                 * paired with the WITH field-lookup miss). */
                const char *ptr_name = node->children[0]->children[0]->name;
                cg_symbol_t *ptr_sym = find_symbol_any(cg, ptr_name);
                type_desc_t *pt = (ptr_sym && ptr_sym->type) ? ptr_sym->type : NULL;
                if (!pt && cg->with_depth > 0) {
                    /* P126: WITH-field fallback. Many record fields like
                     * File_Dir / sSeg_Dir / iUnit_Dir / pSeg_list (LCB) or
                     * ptrStr (WITH-accessed ptrs) are accessed as `fld^[i]`
                     * inside a WITH on the containing record. find_symbol_any
                     * misses them; with_lookup_field resolves them. Without
                     * this, array_low/elem_size default to 0/2 and strides
                     * silently corrupt. Mirrors the arr[i] branch below. */
                    type_desc_t *wrt = NULL;
                    int wfld = with_lookup_field(cg, ptr_name, &wrt, NULL);
                    if (wfld >= 0 && wrt)
                        pt = wrt->fields[wfld].type;
                }
                if (pt && pt->kind == TK_POINTER && pt->base_type &&
                    pt->base_type->kind == TK_ARRAY) {
                    type_desc_t *at = pt->base_type;
                    array_low = at->array_low;
                    if (at->element_type)
                        elem_size = type_size(at->element_type);
                } else if (pt && pt->kind == TK_POINTER && pt->base_type &&
                           pt->base_type->kind == TK_STRING) {
                    /* P126: ptr^[i] on a pointer-to-string (e.g. UPSHIFT's
                     * `ptrStr : pathnm_ptr` where pathnm_ptr = ^pathname
                     * and pathname = string). Each element is a char (1 B).
                     * Pascal string[1..N]: string byte 0 holds length, so
                     * logical index 1 maps to offset 1 — array_low=0 here
                     * is intentional (string[i] compiles to base+i directly). */
                    elem_size = 1;
                } else {
                    apple_unsupported(cg, node->line, "indexing through pointer", ptr_name);
                    static int deref_warn = 0;
                    if (deref_warn++ < 40)
                        fprintf(stderr,
                            "  ARRAY_ACCESS(ptr^[i]): '%s' sym=%p pt=%p kind=%d base=%p bkind=%d (elem_size defaults to 2, array_low=0) in %s\n",
                            ptr_name, (void*)ptr_sym, (void*)pt,
                            pt ? pt->kind : -1,
                            pt ? (void*)pt->base_type : NULL,
                            pt && pt->base_type ? pt->base_type->kind : -1,
                            cg->current_file);
                }
            } else if (node->children[0]->type == AST_IDENT_EXPR) {
                cg_symbol_t *arr_sym = find_symbol_any(cg, node->children[0]->name);
                type_desc_t *at = (arr_sym && arr_sym->type) ? arr_sym->type : NULL;
                if (!at && cg->with_depth > 0) {
                    /* WITH-field array access: the base name is a field of
                     * an outer WITH record (e.g. `jt[i]` inside
                     * `WITH jtpointer^^ do`). Resolve the field's type from
                     * the WITH stack. Without this the element size falls
                     * back to 2 bytes, which for record-of-record-array
                     * collapses the stride to first-field-size and
                     * silently scrambles every store target. */
                    type_desc_t *wrt = NULL;
                    int wfld = with_lookup_field(cg, node->children[0]->name, &wrt, NULL);
                    if (wfld >= 0 && wrt)
                        at = wrt->fields[wfld].type;
                }
                if (at) {
                    /* Follow pointer to get the array type */
                    if (at->kind == TK_POINTER && at->base_type)
                        at = at->base_type;
                    if (at->kind == TK_ARRAY) {
                        array_low = at->array_low;
                        if (at->element_type)
                            elem_size = type_size(at->element_type);
                        else {
                            apple_unsupported(cg, node->line, "array with unknown element type", node->children[0]->name);
                            static int arr_warn = 0;
                            if (arr_warn++ < 20)
                                fprintf(stderr, "  ARRAY_ACCESS: '%s' kind=TK_ARRAY but element_type=NULL (elem_size defaults to 2) in %s\n",
                                        node->children[0]->name, cg->current_file);
                        }
                    } else if (at->kind == TK_STRING) {
                        /* String subscript: s[i] accesses a character (1 byte) */
                        elem_size = 1;
                    } else {
                        apple_unsupported(cg, node->line, "indexing a non-array", node->children[0]->name);
                        static int arr_warn2 = 0;
                        if (arr_warn2++ < 20)
                            fprintf(stderr, "  ARRAY_ACCESS: '%s' type->kind=%d (not TK_ARRAY=%d) (elem_size defaults to 2) in %s\n",
                                    node->children[0]->name, at->kind, TK_ARRAY, cg->current_file);
                    }
                } else {
                    apple_unsupported(cg, node->line, "indexing an untyped expression", node->children[0]->name);
                    static int arr_warn3 = 0;
                    if (arr_warn3++ < 20)
                        fprintf(stderr, "  ARRAY_ACCESS: '%s' sym=%p type=%p (elem_size defaults to 2) in %s\n",
                                node->children[0]->name, (void*)arr_sym, arr_sym ? (void*)arr_sym->type : NULL, cg->current_file);
                }
            }
            /* SUB.W #low,D0 (adjust for array base) */
            if (array_low != 0) {
                emit16(cg, 0x0440);  /* SUBI.W #imm,D0 */
                emit16(cg, (uint16_t)(int16_t)array_low);
            }
            /* MOVE.W D0,D1; MULU #elemsize,D1; ADDA.L D1,A0 */
            emit16(cg, 0x3200);  /* MOVE.W D0,D1 */
            emit16(cg, 0xC2FC);  /* MULU #imm,D1 */
            emit16(cg, (uint16_t)elem_size);
            emit16(cg, 0xD1C1);  /* ADDA.L D1,A0 */
        }
    } else if (node->type == AST_FIELD_ACCESS) {
        gen_lvalue_addr(cg, node->children[0]); /* record addr in A0 */
        /* Look up the field offset from the record type */
        int field_off = 0;
        /* P82: generic chain-aware lookup — handles nested field accesses
         * like c_mmrb^.head_sdb.freechain.fwd_link where the child is
         * itself AST_FIELD_ACCESS. Falls through to the legacy case-by-case
         * code below only if the generic resolver can't find the field. */
        {
            int off = 0;
            type_desc_t *ft = NULL;
            if (lvalue_field_info(cg, node->children[0], node->name, &off, &ft)) {
                field_off = off;
                goto emit_field_offset;
            }
            if (cg->apple_abi) {
                cg_error(cg, node->line, "'.%s': not a field of a record-typed expression", node->name);
                return;
            }
        }
        if (node->children[0]->type == AST_IDENT_EXPR) {
            cg_symbol_t *rec_sym = find_symbol_any(cg, node->children[0]->name);
            if (rec_sym && rec_sym->type && rec_sym->type->kind == TK_RECORD) {
                type_desc_t *rec_rt = repair_corrupt_record(cg, rec_sym->type);
                for (int fi = 0; fi < rec_rt->num_fields; fi++) {
                    if (str_eq_nocase(rec_rt->fields[fi].name, node->name)) {
                        field_off = rec_rt->fields[fi].offset;
                        break;
                    }
                }
            } else if (rec_sym && rec_sym->type && rec_sym->type->kind == TK_POINTER &&
                       rec_sym->type->base_type && rec_sym->type->base_type->kind == TK_RECORD) {
                type_desc_t *rt = repair_corrupt_record(cg, rec_sym->type->base_type);
                for (int fi = 0; fi < rt->num_fields; fi++) {
                    if (str_eq_nocase(rt->fields[fi].name, node->name)) {
                        field_off = rt->fields[fi].offset;
                        break;
                    }
                }
            } else if (!rec_sym && cg->with_depth > 0) {
                /* WITH-field base: `foo.bar` where `foo` is a field of an outer
                 * WITH record, not a standalone symbol. Find foo's record type
                 * via the WITH stack and look up bar within it. Without this
                 * the field offset stays 0, which silently corrupts the store
                 * target (and, paired with the size miscalculation, causes the
                 * sentinel writes in MM_INIT's head_sdb init to drop bytes). */
                type_desc_t *wrt = NULL;
                int wfld = with_lookup_field(cg, node->children[0]->name, &wrt, NULL);
                if (wfld >= 0 && wrt) {
                    type_desc_t *ft = wrt->fields[wfld].type;
                    if (ft && ft->kind == TK_POINTER && ft->base_type)
                        ft = ft->base_type;
                    if (ft) ft = repair_corrupt_record(cg, ft);
                    if (ft && ft->kind == TK_RECORD) {
                        for (int fi = 0; fi < ft->num_fields; fi++) {
                            if (str_eq_nocase(ft->fields[fi].name, node->name)) {
                                field_off = ft->fields[fi].offset;
                                break;
                            }
                        }
                    }
                }
            }
        } else if (node->children[0]->type == AST_DEREF) {
            /* p^.field — the deref child has the pointer variable */
            ast_node_t *ptr_node = node->children[0]->children[0];
            type_desc_t *rec_type = NULL;
            if (ptr_node && ptr_node->type == AST_IDENT_EXPR) {
                cg_symbol_t *ptr_sym = find_symbol_any(cg, ptr_node->name);
                if (ptr_sym && ptr_sym->type && ptr_sym->type->kind == TK_POINTER &&
                    ptr_sym->type->base_type && ptr_sym->type->base_type->kind == TK_RECORD) {
                    rec_type = repair_corrupt_record(cg, ptr_sym->type->base_type);
                } else if (!ptr_sym && cg->with_depth > 0) {
                    /* WITH field whose type is a pointer to a record */
                    type_desc_t *wrt = NULL;
                    int wfld = with_lookup_field(cg, ptr_node->name, &wrt, NULL);
                    if (wfld >= 0 && wrt) {
                        type_desc_t *ft = wrt->fields[wfld].type;
                        if (ft && ft->kind == TK_POINTER && ft->base_type &&
                            ft->base_type->kind == TK_RECORD)
                            rec_type = ft->base_type;
                    }
                }
            } else if (ptr_node && ptr_node->type == AST_FIELD_ACCESS) {
                /* rec.field^.subfield — resolve rec.field's pointer type. */
                ast_node_t *fa = ptr_node;
                type_desc_t *base = NULL;
                if (fa->children[0] && fa->children[0]->type == AST_IDENT_EXPR) {
                    cg_symbol_t *bs = find_symbol_any(cg, fa->children[0]->name);
                    if (bs && bs->type) {
                        base = bs->type;
                        if (base->kind == TK_POINTER && base->base_type)
                            base = base->base_type;
                    } else if (!bs && cg->with_depth > 0) {
                        type_desc_t *wrt = NULL;
                        int wfld = with_lookup_field(cg, fa->children[0]->name, &wrt, NULL);
                        if (wfld >= 0 && wrt) {
                            base = wrt->fields[wfld].type;
                            if (base && base->kind == TK_POINTER && base->base_type)
                                base = base->base_type;
                        }
                    }
                }
                if (base && base->kind == TK_RECORD) {
                    for (int i = 0; i < base->num_fields; i++) {
                        if (str_eq_nocase(base->fields[i].name, fa->name)) {
                            type_desc_t *ft = base->fields[i].type;
                            if (ft && ft->kind == TK_POINTER && ft->base_type &&
                                ft->base_type->kind == TK_RECORD)
                                rec_type = ft->base_type;
                            break;
                        }
                    }
                }
            }
            if (rec_type) {
                for (int fi = 0; fi < rec_type->num_fields; fi++) {
                    if (str_eq_nocase(rec_type->fields[fi].name, node->name)) {
                        field_off = rec_type->fields[fi].offset;
                        break;
                    }
                }
            }
        }
    emit_field_offset:
        /* ADDA.W #offset,A0 */
        if (field_off != 0) {
            emit16(cg, 0xD0FC);  /* ADDA.W #imm,A0 */
            emit16(cg, (uint16_t)(int16_t)field_off);
            cg->peep_adda_end = cg->code_size;
        }
        /* If offset is 0, no ADDA needed */
    } else if (node->type == AST_DEREF) {
        gen_pointer_into_a0(cg, node->children[0]);
    } else if (cg->apple_abi && node->type == AST_STRING_LITERAL) {
        /* A literal passed where a string's address is wanted. */
        gen_string_literal_addr(cg, node);
        emit16(cg, 0x2040);  /* MOVEA.L D0,A0 */
    } else if (apple_is_string_builtin(cg, node)) {
        /* A CONCAT/COPY result used as a string argument (UCLASCAL's
         * `CLABreak(CONCAT('Too many ', whutzits), n)`). */
        int temp = apple_gen_string_temp(cg, node);
        if (temp) { emit16(cg, (uint16_t)(0x41E8 | apple_temp_reg(cg))); emit16(cg, (uint16_t)(int16_t)temp); }  /* LEA temp(A6),A0 */
    } else if (cg->apple_abi && node->type == AST_FUNC_CALL && node->num_children == 1 &&
               strcmp(node->str_val, "METHOD") != 0 && !find_proc_sig(cg, node->name) &&
               !find_local(cg, node->name) && find_type(cg, node->name)) {
        /* A type cast of a variable is that variable seen as another type
         * of the same size (UCLASCAL passes `LONGINT(pAuthors)` to a VAR
         * parameter). */
        ast_node_t *v = node->children[0];
        type_desc_t *to = find_type(cg, node->name), *from = apple_expr_type(cg, v);
        if ((v->type != AST_IDENT_EXPR && v->type != AST_DEREF && v->type != AST_FIELD_ACCESS &&
             v->type != AST_ARRAY_ACCESS) || !from || from->size != to->size || to->size <= 0)
            cg_error(cg, node->line, "type cast %s(...) used as a variable: its operand must be a variable of the same size",
                     node->name);
        else
            gen_lvalue_addr(cg, v);
    } else if (cg->apple_abi) {
        cg_error(cg, node->line, "this %s expression has no address", ast_type_name(node->type));
    }
}

/* Generate code that leaves expression result in D0 */
static void emit_jsr_symbol(codegen_t *cg, cg_proc_sig_t *sig, const char *name);
static bool apple_operand_is_boolean(codegen_t *cg, ast_node_t *n);

/* Apple ABI: 32-bit multiply, divide and remainder are calls to PASMATH
 * (%I_MUL4, %I_DIV4, %I_MOD4), as in Apple's compiled code: both longs
 * on the stack, left operand first, result left in their place. The
 * routines are signed and save every register. Operands: D0 op D1. */
static void apple_long_math(codegen_t *cg, const char *routine) {
    emit16(cg, 0x2F00);                 /* MOVE.L D0,-(SP) */
    emit16(cg, 0x2F01);                 /* MOVE.L D1,-(SP) */
    emit_jsr_symbol(cg, NULL, routine);
    emit16(cg, 0x201F);                 /* MOVE.L (SP)+,D0 */
}

static bool apple_op_is_compare(int op) {
    return op == TOK_EQ || op == TOK_NE || op == TOK_LT || op == TOK_LE || op == TOK_GT || op == TOK_GE;
}

/* Apple ABI size: `D0 op constant` without loading the constant into a
 * register. The left operand is already in D0. Returns false when the
 * general path must be used; *cmp_done reports that only the flags of a
 * comparison were produced (the caller still materializes the boolean). */
static bool apple_binop_direct(codegen_t *cg, ast_node_t *node, bool use_long, bool *cmp_done) {
    int op = node->op;
    bool cmp = apple_op_is_compare(op);
    if (!cmp && op != TOK_PLUS && op != TOK_MINUS) return false;
    long c;
    if (!apple_const_eval(cg, node->children[1], &c)) return false;
    if (c < -32768 || c > 32767) return false;
    if (op == TOK_MINUS) { c = -c; op = TOK_PLUS; }
    if (cmp) {
        if (c == 0) {
            emit16(cg, use_long ? 0x4A80 : 0x4A40);             /* TST.L/W D0 */
        } else if (!use_long) {
            emit16(cg, 0x0C40); emit16(cg, (uint16_t)c);        /* CMPI.W #c,D0 */
        } else if (c >= -128 && c <= 127) {
            emit16(cg, (uint16_t)(0x7200 | (c & 0xFF)));        /* MOVEQ #c,D1 */
            emit16(cg, 0xB081);                                 /* CMP.L D1,D0 */
        } else {
            emit16(cg, 0x0C80); emit32(cg, (uint32_t)c);        /* CMPI.L #c,D0 */
        }
        *cmp_done = true;
        return true;
    }
    if (c == 0) return true;
    if (c >= 1 && c <= 8) {
        emit16(cg, (uint16_t)((use_long ? 0x5080 : 0x5040) | ((c & 7) << 9)));   /* ADDQ #c,D0 */
    } else if (c >= -8 && c <= -1) {
        emit16(cg, (uint16_t)((use_long ? 0x5180 : 0x5140) | ((-c & 7) << 9)));  /* SUBQ #-c,D0 */
    } else if (!use_long) {
        emit16(cg, 0x0640); emit16(cg, (uint16_t)c);            /* ADDI.W #c,D0 */
    } else if (c >= -128 && c <= 127) {
        emit16(cg, (uint16_t)(0x7200 | (c & 0xFF)));            /* MOVEQ #c,D1 */
        emit16(cg, 0xD081);                                     /* ADD.L D1,D0 */
    } else {
        emit16(cg, 0x0680); emit32(cg, (uint32_t)c);            /* ADDI.L #c,D0 */
    }
    return true;
}

/* Apple ABI size: the right operand was just loaded by one
 * `MOVE.x d16(A6|A5),D0` of the operation's own width. Take back that
 * load and the `MOVE D0,D2` before it and operate on memory instead. */
static bool apple_binop_from_memory(codegen_t *cg, int op, bool use_long,
                                    uint32_t save_at, uint32_t rhs_at, bool *cmp_done) {
    uint16_t base;
    bool cmp = apple_op_is_compare(op);
    if (cmp) base = 0xB040;
    else if (op == TOK_PLUS) base = 0xD040;
    else if (op == TOK_MINUS) base = 0x9040;
    else if (op == TOK_AND) base = 0xC040;
    else if (op == TOK_OR) base = 0x8040;
    else return false;
    if (rhs_at != save_at + 2) return false;
    /* A word load may come with an EXT.L, which a word operation ignores. */
    bool with_ext = !use_long && cg->code_size == rhs_at + 6 &&
                    cg->code[rhs_at + 4] == 0x48 && cg->code[rhs_at + 5] == 0xC0;
    if (cg->code_size != rhs_at + 4 && !with_ext) return false;
    uint16_t load = (uint16_t)((cg->code[rhs_at] << 8) | cg->code[rhs_at + 1]);
    uint16_t want = use_long ? 0x2028 : 0x3028;                 /* MOVE.L/W d16(An),D0 */
    if (load != (want | 6) && load != (want | 5)) return false;
    uint16_t disp = (uint16_t)((cg->code[rhs_at + 2] << 8) | cg->code[rhs_at + 3]);
    cg->code_size = save_at;
    cg->const_load_end = 0; cg->ext_l_end = 0;
    cg->peep_read_end = 0;
    cg->peep_adda_end = 0;
    cg->peep_scc_end = 0;
    emit16(cg, (uint16_t)((base + (use_long ? 0x0040 : 0)) | (load & 0x3F)));  /* op.W/L d16(An),D0 */
    emit16(cg, disp);
    if (cmp) *cmp_done = true;
    return true;
}

/* EXT.L D0, unless (Apple ABI) D0 was just loaded with a constant, which
 * is always a full long. */
static void emit_ext_l_d0(codegen_t *cg) {
    if (cg->apple_abi && cg->const_load_end != 0 && cg->const_load_end == cg->code_size) return;
    /* Nor twice in a row. */
    if (cg->apple_abi && cg->ext_l_end != 0 && cg->ext_l_end == cg->code_size) return;
    emit16(cg, 0x48C0);
    cg->ext_l_end = cg->code_size;
}

static uint16_t code_word(const codegen_t *cg, uint32_t at);

/* Apple ABI size: the value about to be stored was just loaded as the
 * literal 0 (`MOVEQ #0,D0`). Take the load back; the caller emits CLR. */
static bool apple_take_zero_load(codegen_t *cg) {
    if (!cg->apple_abi || cg->const_load_end == 0 || cg->const_load_end != cg->code_size ||
        cg->const_load_at + 2 != cg->code_size || code_word(cg, cg->const_load_at) != 0x7000)
        return false;
    cg->code_size -= 2;
    cg->const_load_end = 0; cg->ext_l_end = 0;
    cg->peep_read_end = 0;
    cg->peep_adda_end = 0;
    cg->peep_scc_end = 0;
    return true;
}

static uint16_t code_word(const codegen_t *cg, uint32_t at) {
    return (uint16_t)((cg->code[at] << 8) | cg->code[at + 1]);
}

static void set_code_word(codegen_t *cg, uint32_t at, uint16_t w) {
    cg->code[at] = (uint8_t)(w >> 8);
    cg->code[at + 1] = (uint8_t)w;
}

/* Push the argument just evaluated into D0 by the code from `start` on;
 * `push` is MOVE.B/W/L D0,-(SP). Apple ABI size: when that code is one
 * plain load, push straight from memory (or CLR for a zero) instead. */
static void emit_push_d0(codegen_t *cg, uint32_t start, uint16_t push) {
    uint32_t len = cg->code_size - start;
    if (!cg->apple_abi || len < 2 || len > 8) { emit16(cg, push); return; }
    uint16_t w0 = code_word(cg, start);
    uint16_t load = (uint16_t)(push == 0x2F00 ? 0x2000 : push == 0x3F00 ? 0x3000 : 0x1000);
    uint16_t clr = (uint16_t)(push == 0x2F00 ? 0x42A7 : push == 0x3F00 ? 0x4267 : 0x4227);
    bool done = false;
    if (len == 2 && w0 == 0x7000) {                             /* MOVEQ #0,D0 */
        set_code_word(cg, start, clr);
        done = true;
    } else if (len == 2 && w0 == (load | 0x10)) {               /* MOVE (A0),D0 */
        set_code_word(cg, start, (uint16_t)(push | 0x10));
        done = true;
    } else if (len == 4 && (w0 & 0xFFF8) == (load | 0x28) && (w0 & 7) != 7) {  /* MOVE d16(An),D0 */
        set_code_word(cg, start, (uint16_t)(push | 0x28 | (w0 & 7)));
        done = true;
    } else if (len == 8 && w0 == 0x206D && code_word(cg, start + 4) == (load | 0x28)) {
        /* An intrinsic unit's variable: MOVEA.L unit(A5),A0; MOVE d16(A0),D0. */
        set_code_word(cg, start + 4, (uint16_t)(push | 0x28));
        done = true;
    } else if (push == 0x1F00 && w0 == 0x7000 && len >= 4) {
        /* A byte load is preceded by MOVEQ #0,D0, which a byte push ignores. */
        uint16_t w1 = code_word(cg, start + 2);
        if (len == 4 && w1 == 0x1010) {
            set_code_word(cg, start, 0x1F10);
            cg->code_size = start + 2;
            cg->const_load_end = 0; cg->ext_l_end = 0;
            done = true;
        } else if (len == 6 && (w1 & 0xFFF8) == 0x1028 && (w1 & 7) != 7) {
            set_code_word(cg, start, (uint16_t)(0x1F28 | (w1 & 7)));
            set_code_word(cg, start + 2, code_word(cg, start + 4));
            cg->code_size = start + 4;
            cg->const_load_end = 0; cg->ext_l_end = 0;
            done = true;
        }
    }
    if (!done) { emit16(cg, push); return; }
    cg->const_load_end = 0; cg->ext_l_end = 0;
    cg->peep_read_end = 0;
    cg->peep_adda_end = 0;
    cg->peep_scc_end = 0;
}

/* Push the address just computed into A0 by the code from `start` on.
 * Apple ABI size: PEA for a frame/global address or a field offset, and a
 * straight MOVE for a pointer read from memory. */
static void emit_push_a0(codegen_t *cg, uint32_t start) {
    uint32_t len = cg->code_size - start;
    if (!cg->apple_abi) { emit16(cg, 0x2F08); return; }
    uint16_t w0 = len >= 2 ? code_word(cg, start) : 0;
    if (len == 4 && (w0 & 0xFFF8) == 0x41E8 && (w0 & 7) != 7) {         /* LEA d16(An),A0 */
        set_code_word(cg, start, (uint16_t)(0x4868 | (w0 & 7)));         /* PEA d16(An) */
    } else if (len == 4 && (w0 & 0xFFF8) == 0x2068 && (w0 & 7) != 7) {  /* MOVEA.L d16(An),A0 */
        set_code_word(cg, start, (uint16_t)(0x2F28 | (w0 & 7)));         /* MOVE.L d16(An),-(SP) */
    } else if (cg->peep_adda_end != 0 && cg->peep_adda_end == cg->code_size && len >= 4) {
        set_code_word(cg, cg->code_size - 4, 0x4868);                    /* ADDA.W #off,A0 -> PEA off(A0) */
    } else {
        emit16(cg, 0x2F08);                                              /* MOVE.L A0,-(SP) */
        return;
    }
    cg->const_load_end = 0; cg->ext_l_end = 0;
    cg->peep_read_end = 0;
    cg->peep_adda_end = 0;
    cg->peep_scc_end = 0;
}

/* Apple ABI size: the index expression evaluated by the code from `start`
 * on, right after `MOVE.L A0,-(SP)`, is one load that leaves A0 alone.
 * Take the save back; the caller then skips the restore. */
static bool apple_index_keeps_a0(codegen_t *cg, uint32_t start) {
    uint32_t len = cg->code_size - start;
    if (!cg->apple_abi || start < 2 || code_word(cg, start - 2) != 0x2F08) return false;
    uint32_t at = start;
    if (len >= 2 && (code_word(cg, at) & 0xFF00) == 0x7000) at += 2;        /* MOVEQ #n,D0 */
    if (cg->code_size >= at + 4) {
        uint16_t w = code_word(cg, at);                                      /* MOVE.B/W/L d16(A5|A6),D0 */
        if (w == 0x102D || w == 0x102E || w == 0x302D || w == 0x302E || w == 0x202D || w == 0x202E) at += 4;
    }
    while (cg->code_size >= at + 2 && (code_word(cg, at) == 0x4880 || code_word(cg, at) == 0x48C0)) at += 2;
    if (at != cg->code_size || len == 0) return false;
    memmove(&cg->code[start - 2], &cg->code[start], len);
    cg->code_size -= 2;
    cg->const_load_end = 0; cg->ext_l_end = 0;
    cg->peep_read_end = 0;
    cg->peep_adda_end = 0;
    cg->peep_scc_end = 0;
    return true;
}

/* Apple ABI: a record or array of at most 4 bytes passed by value travels
 * on the stack itself, not behind a pointer (Apple's CHAIN_FORWARD reads
 * `current.fwd_link` of its 4-byte `linkage` parameter at 8(A6) and pops 4
 * bytes). Larger ones are passed by address. Returns false if `arg` is not
 * such a parameter. */
static bool apple_push_small_aggregate(codegen_t *cg, cg_proc_sig_t *sig, int i, ast_node_t *arg) {
    if (!cg->apple_abi || !sig || i >= sig->num_params || sig->param_is_var[i]) return false;
    /* The kind recorded when the signature was registered is the reliable
     * one; the type itself is looked up again by name for its size. */
    int kind = sig->param_type_kind[i];
    if (kind != TK_RECORD && kind != TK_ARRAY) return false;
    type_desc_t *pt = sig->param_type_name[i][0] ? find_type(cg, sig->param_type_name[i]) : sig->param_type[i];
    if (!pt || (int)pt->kind != kind || pt->size > 4 || pt->size < 1) return false;
    gen_lvalue_addr(cg, arg);
    if (pt->size == 1) emit16(cg, 0x1F10);          /* MOVE.B (A0),-(SP) */
    else if (pt->size == 2) emit16(cg, 0x3F10);     /* MOVE.W (A0),-(SP) */
    else emit16(cg, 0x2F10);                        /* MOVE.L (A0),-(SP) */
    return true;
}

static void apple_emit_scc(codegen_t *cg, uint16_t scc);

/* Apple ABI: `=`/`<>` between arrays or records (a PACKED ARRAY OF CHAR has
 * no length byte: OBJIO's ObjName), or such an array against a literal of
 * its length. Compares the type's bytes. False if `node` is not that. */
static bool apple_gen_block_compare(codegen_t *cg, ast_node_t *node) {
    ast_node_t *l = node->children[0], *r = node->children[1];
    type_desc_t *lt = l->type == AST_STRING_LITERAL ? NULL : apple_expr_type(cg, l);
    type_desc_t *rt = r->type == AST_STRING_LITERAL ? NULL : apple_expr_type(cg, r);
    bool lb = lt && (lt->kind == TK_ARRAY || lt->kind == TK_RECORD) && !lt->bit_packed;
    bool rb = rt && (rt->kind == TK_ARRAY || rt->kind == TK_RECORD) && !rt->bit_packed;
    if (!lb && !rb) return false;
    int n = lb ? lt->size : rt->size;
    ast_node_t *sides[2] = { l, r };
    bool block[2] = { lb, rb };
    type_desc_t *types[2] = { lt, rt };
    for (int i = 0; i < 2; i++) {
        if (block[i]) {
            if (types[i]->size != n) {
                cg_error(cg, node->line, "comparison of aggregates of different sizes (%d and %d bytes)", n, types[i]->size);
                return true;
            }
            gen_lvalue_addr(cg, sides[i]);
        } else if (sides[i]->type == AST_STRING_LITERAL && (int)strlen(sides[i]->str_val) == n) {
            gen_string_literal_addr(cg, sides[i]);
            emit16(cg, 0x2040);                 /* MOVEA.L D0,A0 */
            emit16(cg, 0x5288);                 /* ADDQ.L #1,A0 — past the length byte */
        } else {
            cg_error(cg, node->line, "an array or record can only be compared with one of its own size");
            return true;
        }
        if (i == 0) emit16(cg, 0x2F08);         /* MOVE.L A0,-(SP) */
    }
    emit16(cg, 0x225F);                         /* MOVEA.L (SP)+,A1 */
    emit16(cg, 0x323C); emit16(cg, (uint16_t)(n - 1));  /* MOVE.W #n-1,D1 */
    emit16(cg, 0xB308);                         /* CMPM.B (A0)+,(A1)+ */
    emit16(cg, 0x56C9); emit16(cg, 0xFFFC);     /* DBNE D1,loop */
    apple_emit_scc(cg, node->op == TOK_EQ ? 0x57C0 : 0x56C0);
    return true;
}

static void gen_expression(codegen_t *cg, ast_node_t *node) {
    if (!node) return;

    switch (node->type) {
        case AST_INT_LITERAL:
            cg->const_load_at = cg->code_size;
            if (node->int_val >= -128 && node->int_val <= 127) {
                /* MOVEQ #imm,D0 — sets all 32 bits (sign-extended) */
                emit16(cg, 0x7000 | ((int8_t)node->int_val & 0xFF));
            } else {
                /* MOVE.L #imm,D0 — always use 32-bit load.
                 * MOVE.W only sets the low 16 bits of D0, leaving the upper
                 * word stale.  When the value participates in a 32-bit
                 * operation (ADD.L, CMP.L, etc.), the stale bits corrupt
                 * the result.  The 2-byte code-size cost is worth correct
                 * semantics everywhere. */
                emit16(cg, 0x203C);
                emit32(cg, (uint32_t)(int32_t)node->int_val);
            }
            cg->const_load_end = cg->code_size;
            break;

        case AST_STRING_LITERAL: {
            /* P128h — in CHAR context (case label, char-var assignment,
             * char comparison), a 1-char string literal is semantically
             * a CHAR value, not a string pointer. Emit MOVEQ so D0 holds
             * the char value (not the address of the length-prefixed
             * string data). See codegen_t.char_literal_context. */
            if (apple_literal_is_char(cg, node)) {
                emit16(cg,
                    0x7000 | (uint8_t)node->str_val[0]);  /* MOVEQ #ch,D0 */
                break;
            }
            /* Store string in code, load address to A0 */
            /* LEA string_data(PC),A0 */
            emit16(cg, 0x41FA);       /* LEA d(PC),A0 */
            uint32_t disp_pos = cg->code_size;
            emit16(cg, 0);            /* displacement - patch later */
            uint32_t after = cg->code_size;
            /* BRA past string data */
            emit16(cg, 0x6000);
            uint32_t bra_pos = cg->code_size;
            emit16(cg, 0);
            /* String data: length byte + chars */
            uint32_t str_start = cg->code_size;
            int len = (int)strlen(node->str_val);
            emit8(cg, (uint8_t)len);
            for (int i = 0; i < len; i++) emit8(cg, node->str_val[i]);
            if (cg->code_size % 2) emit8(cg, 0); /* pad to word */
            /* Patch displacement and branch */
            patch16(cg, disp_pos, (uint16_t)(str_start - after + 2));
            patch16(cg, bra_pos, (uint16_t)(cg->code_size - after - 2));
            /* Move address to D0 for consistency */
            emit16(cg, 0x2008);  /* MOVE.L A0,D0 */
            break;
        }

        case AST_NIL_EXPR:
            emit16(cg, 0x7000);  /* MOVEQ #0,D0 */
            break;

        case AST_IDENT_EXPR: {
            /* Check if this identifier is a callable proc/func */
            cg_proc_sig_t *ident_sig = find_proc_sig(cg, node->name);
            /* Apple ABI: a local of the same name hides the routine. */
            if (cg->apple_abi && ident_sig && !ident_sig->owner_scope && find_local(cg, node->name))
                ident_sig = NULL;
            if (ident_sig && ident_sig->num_params == 0) {
                if (!ident_sig->is_function) {
                    /* Procedure name in expression context → push its ADDRESS.
                     * In Lisa Pascal, INITSYS(PASCALINIT) passes PASCALINIT's
                     * address as a ptr, not calling it. Procedures don't return
                     * values, so using one in an expression means "its address". */
                    emit_proc_address(cg, node->name);
                    break;
                }
                /* Zero-arg function call.
                 * For external (assembly) functions: push space for return value
                 * on stack before JSR. Assembly function puts result there.
                 * For Pascal functions: result comes back in D0. */
                if (cg->apple_abi) {
                    apple_reserve_result(cg, ident_sig, node->name);
                    emit_jsr_symbol(cg, ident_sig, node->name);
                    apple_pop_result(cg, ident_sig);
                    break;
                }
                if (ident_sig->is_external) {
                    emit16(cg, 0x2F00);  /* MOVE.L D0,-(SP) — reserve space for result */
                }
                emit_static_link_load(cg, ident_sig);
                emit_jsr_symbol(cg, ident_sig, node->name);
                if (ident_sig->is_external) {
                    emit16(cg, 0x201F);  /* MOVE.L (SP)+,D0 — pop result */
                }
                break;
            }
            /* P105: inside a WITH block, a bare identifier that matches
             * a field of the active WITH record must resolve to that
             * field, not to a same-named global — even if the global is
             * a CONST (e.g. an enum ordinal). Mirrors P93's fix in
             * gen_lvalue_addr and expr_size. Without this, sfileio2's
             * `with MDDFdata^ do ... fsversion <> REL1_VERSION` resolves
             * `fsversion` to the LDUTIL enum-ordinal CONST (=0, since
             * `terror = (fsversion, fserror, ...)` in source-LDUTIL.TEXT)
             * instead of the MDDFdb field — boot fails with E_FS_VERSION
             * because the compare is `0 <> 14..17` = always true. */
            if (cg->with_depth > 0) {
                type_desc_t *wrt = NULL;
                int widx = -1;
                int fld = with_lookup_field(cg, node->name, &wrt, &widx);
                if (fld >= 0 && wrt) {
                    gen_with_base(cg, widx);
                    int foff = wrt->fields[fld].offset;
                    if (foff != 0) {
                        emit16(cg, 0xD0FC);  /* ADDA.W #offset,A0 */
                        emit16(cg, (uint16_t)(int16_t)foff);
                        cg->peep_adda_end = cg->code_size;
                    }
                    int fbw = wrt->fields[fld].bit_width;
                    if (fbw > 0) {
                        emit_read_a0_to_d0_bit(cg, wrt->fields[fld].bit_offset, fbw);
                        apple_sign_ext_bits(cg, wrt->fields[fld].type, fbw);
                    } else {
                        int fsz = type_load_size(wrt->fields[fld].type);
                        emit_read_a0_to_d0(cg, fsz);
                        if (fsz == 1 && type_is_signed_byte(wrt->fields[fld].type))
                            emit_sign_ext_byte(cg);
                    }
                    break;
                }
            }
            cg_symbol_t *sym = find_symbol_any(cg, node->name);
            if (cg->apple_abi && sym && sym->is_const && sym->is_str_const) {
                gen_lvalue_addr(cg, node);
                emit16(cg, 0x2008);  /* MOVE.L A0,D0 */
                break;
            }
            if (sym) {
                if (sym->is_const) {
                    /* CONST: emit immediate value */
                    int val = sym->offset;
                    cg->const_load_at = cg->code_size;
                    if (val >= -128 && val <= 127) {
                        emit16(cg, 0x7000 | (val & 0xFF));  /* MOVEQ #val,D0 */
                    } else {
                        emit16(cg, 0x203C);  /* MOVE.L #imm,D0 */
                        emit32(cg, (uint32_t)val);
                    }
                    cg->const_load_end = cg->code_size;
                } else if (sym->is_param && sym->is_var_param) {
                    /* VAR param: dereference pointer at frame + offset */
                    int depth = find_local_depth(cg, node->name);
                    if (depth > 0) {
                        emit_frame_access(cg, depth);  /* parent FP → A0 */
                        emit16(cg, 0x2068);  /* MOVEA.L offset(A0),A0 */
                    } else {
                        emit16(cg, 0x206E);  /* MOVEA.L offset(A6),A0 */
                    }
                    emit16(cg, (uint16_t)(int16_t)sym->offset);
                    /* Size-aware dereference of VAR parameter */
                    emit_read_a0_to_d0(cg, type_load_size(sym->type));
                    if (type_is_signed_byte(sym->type)) emit_sign_ext_byte(cg);
                } else if (sym->is_param || !sym->is_global) {
                    /* Local/param: size-aware load from stack frame.
                     * For outer-scope variables, follow frame chain first. */
                    int depth = find_local_depth(cg, node->name);
                    int sz = type_load_size(sym->type);
                    int byte_offset_adj = 0;
                    /* P84: 1-byte parameters are pushed as word (2 bytes) for
                     * alignment. On 68k big-endian, the byte value lives in
                     * the LOW byte (offset+1), not offset+0. Reading MOVE.B
                     * at offset+0 pulls the zero padding byte, so `kind`
                     * params (Tsdbtype, ord 0..6) silently read as 0. Offset
                     * +1 for byte reads of params; locals (allocated by us
                     * via LINK) start at negative offsets with no padding. */
                    if (sym->is_param && sz == 1 && sym->offset > 0 && !cg->apple_abi)
                        byte_offset_adj = 1;
                    /* P85a: for byte-sized loads, zero-extend D0 first via
                     * MOVEQ #0,D0 so subsequent MOVE.W D0,Dn doesn't pick
                     * up garbage in the high byte. Same bug class P80h2
                     * fixed for (A0) indirect — repeat it here for the
                     * direct (A6)/(A0) param/local load path. MAP_SEGMENT
                     * was reading `domain` (domainRange 0..3 byte-param)
                     * and pushing it as a word to PROG_MMU with the high
                     * byte leaking stale data, making tar_domain=$B600. */
                    if (sz == 1) emit16(cg, 0x7000);  /* MOVEQ #0,D0 */
                    if (depth > 0) {
                        /* Outer scope: follow static link chain into A0, then use A0 */
                        emit_frame_access(cg, depth);
                        if (sz == 4)      emit16(cg, 0x2028);  /* MOVE.L offset(A0),D0 */
                        else if (sz == 1) emit16(cg, 0x1028);  /* MOVE.B offset(A0),D0 */
                        else              emit16(cg, 0x3028);  /* MOVE.W offset(A0),D0 */
                    } else {
                        if (sz == 4)      emit16(cg, 0x202E);  /* MOVE.L offset(A6),D0 */
                        else if (sz == 1) emit16(cg, 0x102E);  /* MOVE.B offset(A6),D0 */
                        else              emit16(cg, 0x302E);  /* MOVE.W offset(A6),D0 */
                    }
                    emit16(cg, (uint16_t)(int16_t)(sym->offset + byte_offset_adj));
                    if (sz == 4 && depth == 0) { cg->peep_read_end = cg->code_size; cg->peep_read_len = 4; }
                    if (sz == 1 && type_is_signed_byte(sym->type)) emit_sign_ext_byte(cg);
                    /* P91: for integer params (TK_INTEGER size=2) at POSITIVE
                     * frame offset (= arg slot), emit EXT.L D0 to sign-extend.
                     * The caller pushes these as MOVE.W (2-byte slot); the
                     * callee's MOVE.W read gets the right 16 bits, but any
                     * subsequent use as a 32-bit value (longint store, pointer
                     * arithmetic) needs sign-extension — OR the post-hoc
                     * widening patches will turn MOVE.W into MOVE.L and read
                     * 2 bytes of stack garbage above the slot. See LD_READSEQ
                     * `count := pages` in SOURCE-CD.TEXT — the original bug
                     * gave count=$0001_00CB (pages=1 in high half + stack
                     * junk in low half) instead of count=1. */
                    if (sym->is_param && sz == 2 && sym->offset > 0 &&
                        sym->type && sym->type->kind == TK_INTEGER) {
                        emit_ext_l_d0(cg); /* EXT.L D0 */
                    }
                } else {
                    /* Global: size-aware load from A5 */
                    int sz = type_load_size(sym->type);
                    /* P85a: zero-extend for byte loads — see comment above. */
                    if (sz == 1) emit16(cg, 0x7000);  /* MOVEQ #0,D0 */
                    if (sym->iu_number) {
                        emit_iu_base(cg, sym->iu_number);
                        emit16(cg, sz == 4 ? 0x2028 : sz == 1 ? 0x1028 : 0x3028);  /* MOVE offset(A0),D0 */
                    } else
                    if (sz == 4) {
                        emit16(cg, 0x202D);
                    } else if (sz == 1) {
                        emit16(cg, 0x102D);
                    } else {
                        emit16(cg, 0x302D);  /* MOVE.W offset(A5),D0 */
                    }
                    emit16(cg, (uint16_t)(int16_t)sym->offset);
                    if (sz == 1 && type_is_signed_byte(sym->type)) emit_sign_ext_byte(cg);
                }
            } else if (cg->with_depth > 0) {
                /* Check WITH context: is this identifier a field of an active WITH record? */
                type_desc_t *wrt = NULL;
                int widx = -1;
                int fld = with_lookup_field(cg, node->name, &wrt, &widx);
                if (fld >= 0 && wrt) {
                    /* Generate: load WITH record base into A0, add field offset, read */
                    gen_with_base(cg, widx);
                    int foff = wrt->fields[fld].offset;
                    if (foff != 0) {
                        emit16(cg, 0xD0FC);  /* ADDA.W #offset,A0 */
                        emit16(cg, (uint16_t)(int16_t)foff);
                        cg->peep_adda_end = cg->code_size;
                    }
                    /* P87d: bit-packed WITH fields (e.g. MouseOn inside
                     * `With PMRec^ do`) need a bit-read, not a byte-read. */
                    int fbw = wrt->fields[fld].bit_width;
                    if (fbw > 0) {
                        emit_read_a0_to_d0_bit(cg, wrt->fields[fld].bit_offset, fbw);
                        apple_sign_ext_bits(cg, wrt->fields[fld].type, fbw);
                    } else {
                        int fsz = type_load_size(wrt->fields[fld].type);
                        emit_read_a0_to_d0(cg, fsz);
                        if (fsz == 1 && type_is_signed_byte(wrt->fields[fld].type))
                            emit_sign_ext_byte(cg);
                    }
                } else {
                    /* Not a WITH field — check for built-in constants
                     * before falling through to placeholder */
                    if (str_eq_nocase(node->name, "true")) {
                        emit16(cg, 0x7001);  /* MOVEQ #1,D0 */
                    } else if (str_eq_nocase(node->name, "false")) {
                        emit16(cg, 0x7000);  /* MOVEQ #0,D0 */
                    } else if (str_eq_nocase(node->name, "nil")) {
                        emit16(cg, 0x7000);  /* MOVEQ #0,D0 (nil = 0) */
                    } else {
                        apple_unsupported(cg, node->line, "unknown identifier", node->name);
                        emit16(cg, 0x303C);  /* MOVE.W #0,D0 placeholder */
                        emit16(cg, 0);
                    }
                }
            } else {
                /* Check for built-in constants */
                if (str_eq_nocase(node->name, "true") || str_eq_nocase(node->name, "TRUE")) {
                    emit16(cg, 0x7001);  /* MOVEQ #1,D0 */
                } else if (str_eq_nocase(node->name, "false") || str_eq_nocase(node->name, "FALSE")) {
                    emit16(cg, 0x7000);  /* MOVEQ #0,D0 */
                } else if (str_eq_nocase(node->name, "nil") || str_eq_nocase(node->name, "NIL")) {
                    emit16(cg, 0x7000);  /* MOVEQ #0,D0 (nil = 0) */
                } else if (str_eq_nocase(node->name, "maxint") || str_eq_nocase(node->name, "MAXINT")) {
                    emit16(cg, 0x303C);  /* MOVE.W #32767,D0 */
                    emit16(cg, 0x7FFF);
                } else {
                    apple_unsupported(cg, node->line, "unknown identifier", node->name);
                    /* Unknown — treat as external, emit 0 */
                    emit16(cg, 0x303C);  /* MOVE.W #0,D0 placeholder */
                    emit16(cg, 0);
                }
            }
            break;
        }

        case AST_UNARY_OP:
            gen_expression(cg, node->children[0]);
            if (node->op == TOK_MINUS) {
                int sz = expr_size(cg, node->children[0]);
                emit16(cg, (sz == 4) ? 0x4480 : 0x4440);  /* NEG.L/W D0 */
            } else if (node->op == TOK_NOT) {
                int sz = expr_size(cg, node->children[0]);
                /* Check if operand is boolean (comparison result, function returning
                 * boolean, or boolean variable). Boolean NOT needs logical negation
                 * (1→0, 0→1), not bitwise NOT (1→$FFFE, 0→$FFFF).
                 * Use: TST.W D0; SEQ D0; ANDI.W #1,D0 for boolean operands.
                 * Bitwise NOT for integer/longint operands (Pascal BIT operations). */
                bool is_boolean = false;
                ast_node_t *child = node->children[0];
                /* Apple ABI: go by the operand's static type, so an array
                 * element (`not done[i]`) or a p^ is negated logically too. */
                if (cg->apple_abi && apple_operand_is_boolean(cg, child)) is_boolean = true;
                if (child->type == AST_FUNC_CALL || child->type == AST_BINARY_OP)
                    is_boolean = true;  /* function results and comparisons are boolean */
                if (child->type == AST_IDENT_EXPR) {
                    cg_symbol_t *sym = find_symbol_any(cg, child->name);
                    if (sym && sym->type && sym->type->kind == TK_BOOLEAN)
                        is_boolean = true;
                    /* P80e: parameterless function calls parsed as identifiers.
                     * If the identifier is a known function (via proc sig),
                     * treat as boolean — Pascal's NOT is boolean for functions.
                     * Fixes: `not SYS_CALLED` where SYS_CALLED is an external
                     * function whose return type was hidden by (* *) comments. */
                    if (!is_boolean && child->name[0]) {
                        cg_proc_sig_t *sig = find_proc_sig(cg, child->name);
                        if (sig) is_boolean = true;
                    }
                    /* P121: WITH-scope bare-ident booleans. `not blockstructured`
                     * inside `with devrec do` (UltraIO) compiled to bitwise NOT.W
                     * because the ident misses both find_symbol_any and
                     * find_proc_sig. Stored TRUE=$0001 from NEW_DEVICE's
                     * SEQ+NEG.B+ANDI.W#1, NOT.W turns it into $FFFE (still
                     * nonzero, still TRUE) — E_IO_MODE_BAD on every disk read.
                     * Narrowly scoped: only when both prior lookups missed
                     * AND the WITH context resolves the name to a TK_BOOLEAN
                     * field. */
                    if (!is_boolean && child->name[0] && cg->with_depth > 0) {
                        type_desc_t *wrt = NULL;
                        int fi = with_lookup_field(cg, child->name, &wrt, NULL);
                        if (fi >= 0 && wrt && fi < wrt->num_fields &&
                            wrt->fields[fi].type &&
                            wrt->fields[fi].type->kind == TK_BOOLEAN) {
                            is_boolean = true;
                        }
                    }
                }
                /* P84: field-access of boolean. Without this, `not sdbstate.memoryF`
                 * emits bitwise `NOT.W D0` which only turns true(=1)→$FFFE (nonzero).
                 * MAKE_MRDATA's `while not sdbstate.memoryF do CHECK_DS(c_sdb)` loop
                 * then never exits even after INIT_SWAPIN sets memoryF:=true, because
                 * the compiled test reads the word, bitwise-inverts, and exits only
                 * on $0000 (i.e. pre-NOT value must be $FFFF). Treat AST_FIELD_ACCESS
                 * as boolean if the resolved field type is TK_BOOLEAN. */
                if (!is_boolean && child->type == AST_FIELD_ACCESS &&
                    child->num_children > 0 && child->name[0]) {
                    type_desc_t *ft = NULL;
                    if (lvalue_field_info(cg, child->children[0], child->name, NULL, &ft)) {
                        if (ft && ft->kind == TK_BOOLEAN) is_boolean = true;
                    }
                }
                if (is_boolean) {
                    emit16(cg, 0x4A40);  /* TST.W D0 */
                    emit16(cg, 0x57C0);  /* SEQ D0 — set if zero (NOT logic) */
                    emit16(cg, 0x0240);  /* ANDI.W #1,D0 */
                    emit16(cg, 0x0001);
                } else {
                    emit16(cg, (sz == 4) ? 0x4680 : 0x4640);  /* NOT.L/W D0 */
                }
            }
            break;

        case AST_BINARY_OP: {
            if (cg->apple_abi && node->num_children == 2 &&
                (node->op == TOK_IN || apple_is_set_expr(cg, node->children[0]) ||
                 apple_is_set_expr(cg, node->children[1]))) {
                apple_gen_set_binop(cg, node);
                break;
            }
            /* Determine if 32-bit operation needed */
            int opsz = expr_size(cg, node);
            bool use_long = (opsz == 4);

            /* Pascal string equality: `s = 'literal'` or `s1 = s2` where
             * at least one side is a string literal (or a known TK_STRING
             * operand > 4 bytes). Without this the codegen below treats
             * string fields as 2-byte scalars and emits CMP.L vs a pointer
             * to the literal — never equal, so tests like
             * `configinfo[i]^.devname = 'BITBKT'` always return false. */
            if (cg->apple_abi && node->num_children == 2 &&
                (node->op == TOK_LT || node->op == TOK_GT || node->op == TOK_LE || node->op == TOK_GE ||
                 node->op == TOK_PLUS) &&
                (apple_is_aggregate_operand(cg, node->children[0]) || apple_is_aggregate_operand(cg, node->children[1]))) {
                cg_error(cg, node->line, "only = and <> are supported between strings, arrays or records");
                break;
            }
            if ((node->op == TOK_EQ || node->op == TOK_NE)) {
                ast_node_t *lhs_n = node->children[0];
                ast_node_t *rhs_n = node->children[1];
                /* Either side being a STRING_LITERAL is a strong signal:
                 * Pascal only allows `=`/`<>` against a string literal when
                 * the other side is also a string. expr_size's heuristic
                 * (size > 4) misses many cases where the field type didn't
                 * resolve (e.g. `configinfo[i]^.devname`'s AST path with
                 * array-access-inside-deref), so use "has a string literal"
                 * as the trigger. */
                bool l_is_str = (lhs_n->type == AST_STRING_LITERAL) ||
                                (expr_size(cg, lhs_n) > 4);
                bool r_is_str = (rhs_n->type == AST_STRING_LITERAL) ||
                                (expr_size(cg, rhs_n) > 4);
                if (cg->apple_abi) {
                    if (apple_gen_block_compare(cg, node)) break;
                    /* 'x' against a char is a char comparison. */
                    l_is_str = r_is_str = apple_is_string_operand(cg, lhs_n) || apple_is_string_operand(cg, rhs_n);
                }
                if (l_is_str || r_is_str) {
                    /* Load LHS address into A0; RHS address into A1.
                     * For STRING_LITERAL, gen_expression returns a pointer
                     * in D0. For an lvalue (field/var/array), use
                     * gen_lvalue_addr to get an address in A0. */
                    if (lhs_n->type == AST_STRING_LITERAL) {
                        gen_string_literal_addr(cg, lhs_n);
                        emit16(cg, 0x2040);  /* MOVEA.L D0,A0 */
                    } else {
                        gen_lvalue_addr(cg, lhs_n);
                    }
                    emit16(cg, 0x2F08);  /* MOVE.L A0,-(SP)  save LHS ptr */
                    if (rhs_n->type == AST_STRING_LITERAL) {
                        gen_string_literal_addr(cg, rhs_n);
                        emit16(cg, 0x2240);  /* MOVEA.L D0,A1 */
                    } else {
                        gen_lvalue_addr(cg, rhs_n);
                        emit16(cg, 0x2248);  /* MOVEA.L A0,A1 */
                    }
                    emit16(cg, 0x205F);  /* MOVEA.L (SP)+,A0  restore LHS */
                    /* Inline byte-compare:
                     *     MOVE.B (A0)+,D2       ; lhs length
                     *     MOVE.B (A1)+,D1       ; rhs length
                     *     CMP.B  D1,D2
                     *     BNE    .ne            ; lengths differ → not equal
                     *     TST.B  D2
                     *     BEQ    .eq            ; both empty
                     * .loop:
                     *     CMP.B  (A0)+,(A1)+
                     *     BNE    .ne
                     *     SUBQ.B #1,D2
                     *     BNE    .loop
                     * .eq: MOVEQ #1,D0 ; BRA .done
                     * .ne: MOVEQ #0,D0
                     * .done:
                     * For TOK_NE, EOR #1,D0 at the end. */
                    /* P98: the original branch displacements here were all
                     * off by 2, landing on the subsequent BRA.S instead of
                     * on MOVEQ #1 / #0. That made `string = 'literal'` return
                     * whatever stale value D0 held before the compare — and
                     * for FIND_EMPTYSLOT's `configinfo[i]^.devname = 'BITBKT'`
                     * that was almost always "truthy", so it returned TRUE
                     * on the first iteration and returned config_index=maxdev
                     * unconditionally, regardless of which slot was free.
                     * Layout (offsets relative to start of sequence):
                     *   0:  MOVE.B (A0)+,D2
                     *   2:  MOVE.B (A1)+,D1
                     *   4:  CMP.B  D1,D2
                     *   6:  BNE.S  .ne      ; disp = 20-(6+2) = $10
                     *   8:  TST.B  D2
                     *  10:  BEQ.S  .eq      ; disp = 16-(10+2) = $08
                     *  12:  CMPM.B (A0)+,(A1)+
                     *  14:  BNE.S  .ne      ; disp = 20-(14+2) = $08
                     *  16:  SUBQ.B #1,D2
                     *  18:  BNE.S  .loop    ; disp = 12-(18+2) = -$08 = $F8
                     *  20:  .eq: MOVEQ #1,D0
                     *  22:  BRA.S .done     ; disp = 26-(22+2) = $02
                     *  24:  .ne: MOVEQ #0,D0
                     *  26:  .done */
                    emit16(cg, 0x1418);  /* MOVE.B (A0)+,D2 */
                    emit16(cg, 0x1219);  /* MOVE.B (A1)+,D1 */
                    emit16(cg, 0xB401);  /* CMP.B D1,D2 */
                    emit16(cg, 0x6610);  /* BNE.S +$10 → .ne */
                    emit16(cg, 0x4A02);  /* TST.B D2 */
                    emit16(cg, 0x6708);  /* BEQ.S +$08 → .eq */
                    /* .loop: */
                    emit16(cg, 0xB308);  /* CMPM.B (A0)+,(A1)+ */
                    emit16(cg, 0x6608);  /* BNE.S +$08 → .ne */
                    emit16(cg, 0x5302);  /* SUBQ.B #1,D2 */
                    emit16(cg, 0x66F8);  /* BNE.S -$08 → .loop */
                    /* .eq: */
                    emit16(cg, 0x7001);  /* MOVEQ #1,D0 */
                    emit16(cg, 0x6002);  /* BRA.S +$02 → .done */
                    /* .ne: */
                    emit16(cg, 0x7000);  /* MOVEQ #0,D0 */
                    /* .done */
                    if (node->op == TOK_NE) {
                        emit16(cg, 0x0A40); emit16(cg, 0x0001);  /* EORI.W #1,D0 */
                    }
                    break;
                }
            }

            gen_expression(cg, node->children[0]);
            /* If using 32-bit ops but left operand is 16-bit, sign-extend.
             * MOVE.W ea,D0 only sets D0[15:0]; the stale upper word corrupts
             * any subsequent 32-bit operation (ADD.L, SUB.L, MULS, etc.).
             * BUT: skip EXT.L for function calls — they already return
             * properly-sized results in D0. EXT.L would zero the upper word
             * of a 32-bit return value like MMU_BASE → $CC0000 → $0000. */
            if (use_long && expr_size(cg, node->children[0]) <= 2 &&
                !rhs_has_wide_operand(cg, node->children[0]))
                emit_ext_l_d0(cg);  /* EXT.L D0 */
            /* Apple ABI: the comparison below already has its flags. */
            bool cmp_done = false;
            if (cg->apple_abi && apple_binop_direct(cg, node, use_long, &cmp_done)) {
                if (!cmp_done) break;
                goto apple_operands_done;
            }
            /* Save left result for later.
             * If the right operand is complex (binary op, function call,
             * unary op), it will use D2 internally and clobber our saved
             * value. In that case, save to the stack instead. */
            {
                ast_node_t *rhs = node->children[1];
                bool rhs_complex = (rhs->type == AST_BINARY_OP ||
                                    rhs->type == AST_UNARY_OP ||
                                    rhs->type == AST_FUNC_CALL);
                /* The left operand may wait in D2 only while the right
                 * one is computed without calls or nested operators. */
                if (cg->apple_abi) rhs_complex = !apple_expr_keeps_d2(cg, rhs);
                uint32_t save_at = cg->code_size;
                if (rhs_complex) {
                    emit16(cg, 0x2F00);  /* MOVE.L D0,-(SP) — save left on stack */
                } else {
                    emit16(cg, use_long ? 0x2400 : 0x3400);  /* MOVE.L/W D0,D2 */
                }
                uint32_t rhs_at = cg->code_size;
                gen_expression(cg, rhs);
                /* Same for right operand */
                if (use_long && expr_size(cg, rhs) <= 2 &&
                    !rhs_has_wide_operand(cg, rhs))
                    emit_ext_l_d0(cg);  /* EXT.L D0 */
                if (cg->apple_abi && !rhs_complex &&
                    apple_binop_from_memory(cg, node->op, use_long, save_at, rhs_at, &cmp_done)) {
                    if (!cmp_done) break;
                    goto apple_operands_done;
                }
                if (cg->apple_abi && use_long &&
                    (node->op == TOK_STAR || node->op == TOK_DIV || node->op == TOK_SLASH || node->op == TOK_MOD)) {
                    /* Left is in D2 or already on the stack: push straight
                     * into PASMATH's argument slots, left first. */
                    if (!rhs_complex) emit16(cg, 0x2F02);    /* MOVE.L D2,-(SP) */
                    emit16(cg, 0x2F00);                      /* MOVE.L D0,-(SP) */
                    emit_jsr_symbol(cg, NULL, node->op == TOK_STAR ? "%I_MUL4" :
                                              node->op == TOK_MOD ? "%I_MOD4" : "%I_DIV4");
                    emit16(cg, 0x201F);                      /* MOVE.L (SP)+,D0 */
                    break;
                }
                /* D0 = right, restore left from D2 or stack */
                emit16(cg, use_long ? 0x2200 : 0x3200);  /* MOVE.L/W D0,D1 (right → D1) */
                if (rhs_complex) {
                    emit16(cg, 0x201F);  /* MOVE.L (SP)+,D0 — restore left from stack */
                } else {
                    emit16(cg, use_long ? 0x2002 : 0x3002);  /* MOVE.L/W D2,D0 */
                }
            }

        apple_operands_done:
            switch (node->op) {
                case TOK_PLUS:
                    emit16(cg, use_long ? 0xD081 : 0xD041);  /* ADD.L/W D1,D0 */
                    break;
                case TOK_MINUS:
                    emit16(cg, use_long ? 0x9081 : 0x9041);  /* SUB.L/W D1,D0 */
                    break;
                case TOK_STAR:
                    if (use_long && cg->apple_abi) {
                        apple_long_math(cg, "%I_MUL4");
                    } else if (use_long) {
                        /* 32-bit multiply: D0.L * D1.L → D0.L
                         * M68000 only has 16×16→32 MULU/MULS.
                         * Algorithm: result = A_lo*B_lo + (A_hi*B_lo + A_lo*B_hi)<<16
                         * (A_hi*B_hi<<32 overflows and is discarded) */
                        emit16(cg, 0x2400);  /* MOVE.L D0,D2     ; D2 = A */
                        emit16(cg, 0x2F01);  /* MOVE.L D1,-(SP)  ; save B */
                        emit16(cg, 0x4840);  /* SWAP D0           ; D0.w = A_hi */
                        emit16(cg, 0xC0C1);  /* MULU.W D1,D0     ; D0 = A_hi * B_lo */
                        emit16(cg, 0x4841);  /* SWAP D1           ; D1.w = B_hi */
                        emit16(cg, 0xC2C2);  /* MULU.W D2,D1     ; D1 = A_lo * B_hi */
                        emit16(cg, 0xD041);  /* ADD.W D1,D0      ; sum cross products */
                        emit16(cg, 0x4840);  /* SWAP D0           ; cross sum → high word */
                        emit16(cg, 0x4240);  /* CLR.W D0          ; clear low word */
                        emit16(cg, 0x221F);  /* MOVE.L (SP)+,D1  ; restore B */
                        emit16(cg, 0xC4C1);  /* MULU.W D1,D2     ; D2 = A_lo * B_lo */
                        emit16(cg, 0xD082);  /* ADD.L D2,D0      ; final result */
                    } else {
                        emit16(cg, 0xC1C1);  /* MULS.W D1,D0 */
                    }
                    break;
                case TOK_SLASH:
                case TOK_DIV:
                    if (use_long && cg->apple_abi) {
                        apple_long_math(cg, "%I_DIV4");
                    } else if (use_long) {
                        /* 32-bit unsigned division: D0.L / D1.L → D0.L
                         * Uses binary long division (shift-and-subtract).
                         * D0=dividend → quotient, D2=remainder, D3=counter */
                        if (cg->apple_abi) emit16(cg, 0x2F03);  /* MOVE.L D3,-(SP) — callee-saved */
                        emit16(cg, 0x4282);  /* CLR.L D2           ; remainder=0 */
                        emit16(cg, 0x761F);  /* MOVEQ #31,D3       ; 32 iterations */
                        /* loop: */
                        emit16(cg, 0xD080);  /* ADD.L D0,D0        ; dividend <<= 1 */
                        emit16(cg, 0xD582);  /* ADDX.L D2,D2       ; remainder <<= 1 + carry */
                        emit16(cg, 0xB481);  /* CMP.L D1,D2        ; remainder >= divisor? */
                        emit16(cg, 0x6504);  /* BCS.S +4           ; skip if remainder < divisor */
                        emit16(cg, 0x9481);  /* SUB.L D1,D2        ; remainder -= divisor */
                        emit16(cg, 0x5280);  /* ADDQ.L #1,D0       ; set quotient bit */
                        /* .skip: */
                        emit16(cg, 0x51CB);  /* DBRA D3,offset     */
                        emit16(cg, 0xFFF2);  /* displacement = -14  (back to ADD.L D0,D0) */
                        if (cg->apple_abi) emit16(cg, 0x261F);  /* MOVE.L (SP)+,D3 */
                    } else {
                        emit_ext_l_d0(cg);  /* EXT.L D0 */
                        emit16(cg, 0x81C1);  /* DIVS D1,D0 */
                    }
                    break;
                case TOK_MOD:
                    if (use_long && cg->apple_abi) {
                        apple_long_math(cg, "%I_MOD4");
                    } else if (use_long) {
                        /* 32-bit unsigned modulo: D0.L mod D1.L → D0.L
                         * Same algorithm as division, result is remainder in D2 */
                        if (cg->apple_abi) emit16(cg, 0x2F03);  /* MOVE.L D3,-(SP) — callee-saved */
                        emit16(cg, 0x4282);  /* CLR.L D2           ; remainder=0 */
                        emit16(cg, 0x761F);  /* MOVEQ #31,D3       ; 32 iterations */
                        emit16(cg, 0xD080);  /* ADD.L D0,D0        ; dividend <<= 1 */
                        emit16(cg, 0xD582);  /* ADDX.L D2,D2       ; remainder <<= 1 + carry */
                        emit16(cg, 0xB481);  /* CMP.L D1,D2        ; remainder >= divisor? */
                        emit16(cg, 0x6504);  /* BCS.S +4           ; skip if remainder < divisor */
                        emit16(cg, 0x9481);  /* SUB.L D1,D2        ; remainder -= divisor */
                        emit16(cg, 0x5280);  /* ADDQ.L #1,D0       ; set quotient bit */
                        emit16(cg, 0x51CB);  /* DBRA D3,offset     */
                        emit16(cg, 0xFFF2);  /* displacement = -14  */
                        if (cg->apple_abi) emit16(cg, 0x261F);  /* MOVE.L (SP)+,D3 */
                        emit16(cg, 0x2002);  /* MOVE.L D2,D0       ; result = remainder */
                    } else {
                        emit_ext_l_d0(cg);  /* EXT.L D0 */
                        emit16(cg, 0x81C1);  /* DIVS D1,D0 */
                        emit16(cg, 0x4840);  /* SWAP D0 (remainder in low word) */
                    }
                    break;
                case TOK_AND:
                    emit16(cg, use_long ? 0xC081 : 0xC041);
                    break;
                case TOK_OR:
                    emit16(cg, use_long ? 0x8081 : 0x8041);
                    break;
                case TOK_XOR:
                    emit16(cg, use_long ? 0xB380 : 0xB340);  /* EOR.L/W D1,D0 */
                    break;
                case TOK_SHL:
                    emit16(cg, use_long ? 0xE3A0 : 0xE360);  /* ASL.L/W D1,D0 */
                    break;
                case TOK_SHR:
                    emit16(cg, use_long ? 0xE2A8 : 0xE268);  /* LSR.L/W D1,D0 */
                    break;
                case TOK_IN:
                    /* Set membership: D0 IN D1 (simplified — just emit BTST) */
                    emit16(cg, 0x0100);  /* BTST D0,D1 */
                    emit16(cg, 0x56C0);  /* SNE D0 */
                    emit16(cg, 0x4400);  /* NEG.B D0 */
                    emit16(cg, 0x0240); emit16(cg, 0x0001); /* ANDI.W #1,D0 */
                    break;

                /* Comparisons: CMP.W/L and set condition */
                /* Apple ABI: leave a full 32-bit 0/1 so a comparison of
                 * longints can be widened (ord(a <> b) into a longint)
                 * without the left operand's high word leaking through. */
                #define EMIT_CMP_SCC(scc) \
                    if (!cmp_done) emit16(cg, use_long ? 0xB081 : 0xB041); \
                    emit16(cg, scc); \
                    emit16(cg, 0x4400); \
                    if (cg->apple_abi) { \
                        emit16(cg, 0x4880); emit_ext_l_d0(cg); \
                        cg->peep_scc_end = cg->code_size; cg->peep_scc_opcode = scc; \
                    } else { emit16(cg, 0x0240); emit16(cg, 0x0001); }

                case TOK_EQ: EMIT_CMP_SCC(0x57C0); break;  /* SEQ */
                case TOK_NE: EMIT_CMP_SCC(0x56C0); break;  /* SNE */
                case TOK_LT: EMIT_CMP_SCC(0x5DC0); break;  /* SLT */
                case TOK_LE: EMIT_CMP_SCC(0x5FC0); break;  /* SLE */
                case TOK_GT: EMIT_CMP_SCC(0x5EC0); break;  /* SGT */
                case TOK_GE: EMIT_CMP_SCC(0x5CC0); break;  /* SGE */

                #undef EMIT_CMP_SCC

                default:
                    cg_error(cg, node->line, "unsupported operator in expression");
                    break;
            }
            break;
        }

        case AST_FUNC_CALL: {
            /* Check for Pascal intrinsics — inline instead of JSR */
            const char *fn = node->name;
            if (cg->apple_abi && strcmp(node->str_val, "METHOD") == 0) {
                apple_gen_method_call(cg, node);
                break;
            }
            if (cg->apple_abi && apple_gen_builtin_call(cg, node)) break;
            /* A procedure the program declares hides a built-in of the same
             * name (fsdir's Insert is not the string INSERT). */
            if (cg->apple_abi && find_proc_sig(cg, fn) && !find_local(cg, fn)) goto generic_call;

            /* ORD(x): convert to integer — identity operation.
             * ORD4(x): convert int2 → longint — sign-extend if arg is 16-bit.
             * Without EXT.L, MOVE.W from a local/field leaves D0[31:16] stale,
             * and any subsequent 32-bit operation (multiply, add) is corrupted. */
            if (str_eq_nocase(fn, "ORD") || str_eq_nocase(fn, "ORD4")) {
                if (node->num_children > 0) {
                    gen_expression(cg, node->children[0]);
                    if (str_eq_nocase(fn, "ORD4")) {
                        int arg_sz = expr_size(cg, node->children[0]);
                        if (arg_sz <= 2)
                            emit_ext_l_d0(cg);  /* EXT.L D0 */
                    }
                }
                break;
            }

            /* POINTER(x): cast integer to pointer — ensure 32-bit value.
             * The argument might have been loaded as 16-bit (MOVE.W) if its
             * type was unresolvable. Since the result is a pointer (32-bit),
             * use gen_ptr_expression to retroactively patch 16→32-bit loads. */
            if (str_eq_nocase(fn, "POINTER")) {
                if (node->num_children > 0) gen_ptr_expression(cg, node->children[0]);
                break;
            }

            /* CHR(x): integer to char — mask to byte */
            if (str_eq_nocase(fn, "CHR")) {
                if (node->num_children > 0) gen_expression(cg, node->children[0]);
                emit16(cg, 0x0240);  /* ANDI.W #$FF,D0 */
                emit16(cg, 0x00FF);
                break;
            }

            /* ABS(x): absolute value */
            if (str_eq_nocase(fn, "ABS")) {
                if (node->num_children > 0) gen_expression(cg, node->children[0]);
                if (node->num_children > 0 && expr_size(cg, node->children[0]) == 4) {
                    emit16(cg, 0x4A80);  /* TST.L D0 */
                    emit16(cg, 0x6A02);  /* BPL.S +2 (skip NEG) */
                    emit16(cg, 0x4480);  /* NEG.L D0 */
                } else {
                    emit16(cg, 0x4A40);  /* TST.W D0 */
                    emit16(cg, 0x6A02);  /* BPL.S +2 (skip NEG) */
                    emit16(cg, 0x4440);  /* NEG.W D0 */
                }
                break;
            }

            /* ODD(x): true if odd */
            if (str_eq_nocase(fn, "ODD")) {
                if (node->num_children > 0) gen_expression(cg, node->children[0]);
                emit16(cg, 0x0240);  /* ANDI.W #1,D0 */
                emit16(cg, 0x0001);
                break;
            }

            /* SIZEOF(type): emit type size as immediate */
            if (str_eq_nocase(fn, "SIZEOF")) {
                int sz = 2; /* default */
                if (node->num_children > 0) {
                    /* Try to resolve the type name */
                    ast_node_t *arg = node->children[0];
                    if (arg->type == AST_IDENT_EXPR) {
                        type_desc_t *t = find_type(cg, arg->name);
                        if (t && t->size > 0) sz = t->size;
                        else {
                            /* Check if it's a variable and get its type size */
                            cg_symbol_t *s = find_symbol_any(cg, arg->name);
                            if (s && s->type && s->type->size > 0) sz = s->type->size;
                            /* P127-NEXT: also check WITH-scoped fields.
                             * `Sizeof(initSegMap)` inside `with c_syslocal_ptr^ do`
                             * references a record field — not a type and not a
                             * standalone symbol. Without this, sz defaulted to 2,
                             * causing MM_Setup's initSegMap-clearing loop
                             * (`long_ptr := @initSegMap + Sizeof(initSegMap)`,
                             * decrement by 4, until == @initSegMap) to start at
                             * +2 instead of +16 and never hit the target, spinning
                             * forever inside SYS_PROC_INIT's Build_Syslocal. */
                            else if (cg->with_depth > 0) {
                                type_desc_t *wrt = NULL;
                                int fld = with_lookup_field(cg, arg->name, &wrt, NULL);
                                if (fld >= 0 && wrt && wrt->fields[fld].type &&
                                    wrt->fields[fld].type->size > 0) {
                                    sz = wrt->fields[fld].type->size;
                                }
                            }
                        }
                    }
                }
                /* Use MOVEQ for 0..127 (sets full 32-bit D0), MOVE.L otherwise.
                 * MOVE.W leaves the upper word of D0 stale — causes
                 * corruption when the result is stored to an int4 field. */
                if (sz >= 0 && sz <= 127) {
                    emit16(cg, 0x7000 | (sz & 0xFF));  /* MOVEQ #sz,D0 */
                } else {
                    emit16(cg, 0x203C);  /* MOVE.L #sz,D0 */
                    emit32(cg, (uint32_t)sz);
                }
                break;
            }

            /* SUCC(x): x + 1 */
            if (str_eq_nocase(fn, "SUCC")) {
                if (node->num_children > 0) gen_expression(cg, node->children[0]);
                if (node->num_children > 0 && expr_size(cg, node->children[0]) == 4) {
                    emit16(cg, 0x5280);  /* ADDQ.L #1,D0 */
                } else {
                    emit16(cg, 0x5240);  /* ADDQ.W #1,D0 */
                }
                break;
            }

            /* PRED(x): x - 1 */
            if (str_eq_nocase(fn, "PRED")) {
                if (node->num_children > 0) gen_expression(cg, node->children[0]);
                if (node->num_children > 0 && expr_size(cg, node->children[0]) == 4) {
                    emit16(cg, 0x5380);  /* SUBQ.L #1,D0 */
                } else {
                    emit16(cg, 0x5340);  /* SUBQ.W #1,D0 */
                }
                break;
            }

            /* LENGTH(s): first byte of string = length.
             * If `s` is a direct string variable/field (TK_STRING value,
             * size > 4), use its ADDRESS — gen_ptr_expression would
             * load the string's first 4 content bytes and deref them as
             * if they were a pointer, corrupting the length read. If
             * `s` is a pointer-to-string (4 bytes), load the pointer. */
            if (str_eq_nocase(fn, "LENGTH")) {
                if (node->num_children > 0) {
                    ast_node_t *arg = node->children[0];
                    int asz = expr_size(cg, arg);
                    bool need_addr = false;
                    /* Direct string: expr_size returns the string's byte
                     * size (>4). Also explicitly check the identifier's
                     * type so we catch edge cases where expr_size falls
                     * back to 2. */
                    if (asz > 4) need_addr = true;
                    if (!need_addr && arg->type == AST_IDENT_EXPR) {
                        type_desc_t *rt = NULL;
                        if (cg->with_depth > 0) {
                            (void)with_lookup_field(cg, arg->name, &rt, NULL);
                            if (rt && rt->kind == TK_STRING) need_addr = true;
                        }
                        if (!need_addr) {
                            cg_symbol_t *sym = find_symbol_any(cg, arg->name);
                            if (sym && sym->type && sym->type->kind == TK_STRING)
                                need_addr = true;
                        }
                    }
                    if (need_addr) {
                        gen_lvalue_addr(cg, arg);       /* A0 = &string */
                    } else {
                        gen_ptr_expression(cg, arg);    /* D0 = ptr */
                        emit16(cg, 0x2040);             /* MOVEA.L D0,A0 */
                    }
                }
                emit16(cg, 0x7000);  /* MOVEQ #0,D0 */
                emit16(cg, 0x1010);  /* MOVE.B (A0),D0 */
                break;
            }

            /* WRITE/WRITELN: no-op (no console output in emulator) */
            if (str_eq_nocase(fn, "WRITE") || str_eq_nocase(fn, "WRITELN") ||
                str_eq_nocase(fn, "READ") || str_eq_nocase(fn, "READLN")) {
                apple_unsupported(cg, node->line, "built-in", fn);
                /* Evaluate all args (for side effects) but discard */
                for (int i = 0; i < node->num_children; i++)
                    gen_expression(cg, node->children[i]);
                emit16(cg, 0x7000);  /* MOVEQ #0,D0 */
                break;
            }

            /* EXIT: return from named procedure.
             *
             * Targeted fix: Pascal's exit(P) means "unwind to P's frame
             * and return". Our old codegen walked scope_depth-1 hops
             * unconditionally — lexically wrong for exit(CurrentProc)
             * (would unwind the caller's frame too), but happened to
             * match what many exit(EnclosingProc) sites expect.
             *
             * Fix only the exit(CurrentProc) case: no walk, just UNLK+RTS.
             * For exit(Named) where the target doesn't match the current
             * proc, keep the old walk-to-outermost behavior — changing it
             * cascades regressions in callers that rely on walking past
             * intended targets (still not lexically correct, but works
             * in current boot paths).
             *
             * The exit(CurrentProc)-only fix unblocks INIT_BOOT_CDS's
             * EXIT(init_boot_cds) which was mis-unwinding its caller
             * BOOT_IO_INIT, skipping BOOT_IO_INIT's case-4 → FS_INIT. */
            if (str_eq_nocase(fn, "EXIT")) {
                const char *target = NULL;
                if (node->num_children > 0 &&
                    node->children[0]->type == AST_IDENT_EXPR &&
                    node->children[0]->name[0]) {
                    target = node->children[0]->name;
                }
                cg_scope_t *cur = current_scope(cg);
                bool target_is_current = (target && cur &&
                                          str_eq_nocase(cur->proc_name, target));
                if (cg->apple_abi) {
                    int owner = -1;
                    for (int d = cg->scope_depth - 1; d >= 0 && target && owner < 0; d--)
                        if (ident_eq8(cg->scopes[d].proc_name, target)) owner = d;
                    if (owner < 0) {
                        cg_error(cg, node->line, "EXIT(%s): not an enclosing procedure",
                                 target ? target : "?");
                    } else if (owner == cg->scope_depth - 1) {
                        apple_emit_return(cg);
                    } else {
                        cg->scopes[owner].exit_nonlocal = true;
                        cg->scopes[owner].nonlocal_target = true;
                        uint32_t patch = apple_emit_nonlocal_jump(cg, (cg->scope_depth - 1) - owner);
                        add_local_fixup(cg, CG_FIX_EXIT, cg->scopes[owner].id, 0, patch, 0, node->line);
                    }
                    break;
                }
                if (!target_is_current && cg->scope_depth > 1) {
                    for (int d = cg->scope_depth - 1; d >= 1; d--)
                        emit16(cg, 0x2C56);  /* MOVEA.L (A6),A6 */
                }
                emit16(cg, 0x4E5E);  /* UNLK A6 */
                emit16(cg, 0x4E75);  /* RTS */
                break;
            }

            /* HALT: infinite loop */
            if (str_eq_nocase(fn, "HALT")) {
                emit16(cg, 0x4E71);  /* NOP */
                emit16(cg, 0x60FC);  /* BRA.S self */
                break;
            }

            /* ROUND(x), TRUNC(x): identity for integer args */
            if (str_eq_nocase(fn, "ROUND") || str_eq_nocase(fn, "TRUNC")) {
                if (node->num_children > 0) gen_expression(cg, node->children[0]);
                break;
            }

            /* SQR(x): x * x */
            if (str_eq_nocase(fn, "SQR")) {
                if (node->num_children > 0) gen_expression(cg, node->children[0]);
                emit16(cg, 0xC1C0);  /* MULS D0,D0 */
                break;
            }

            /* MOVELEFT/MOVERIGHT/FILLCHAR: memory operations */
            if (str_eq_nocase(fn, "MOVELEFT") || str_eq_nocase(fn, "MOVERIGHT") ||
                str_eq_nocase(fn, "FILLCHAR") || str_eq_nocase(fn, "SCANEQ") ||
                str_eq_nocase(fn, "SCANNE")) {
                apple_unsupported(cg, node->line, "built-in", fn);
                /* These need proper implementation but for now evaluate args and no-op */
                for (int i = 0; i < node->num_children; i++)
                    gen_expression(cg, node->children[i]);
                emit16(cg, 0x7000);  /* MOVEQ #0,D0 */
                break;
            }

            /* COPY(s, start, len): substring — simplified to return original string */
            if (str_eq_nocase(fn, "COPY")) {
                apple_unsupported(cg, node->line, "built-in", fn);
                if (node->num_children > 0) gen_expression(cg, node->children[0]);
                break;
            }

            /* CONCAT: string concatenation — simplified to return first arg */
            if (str_eq_nocase(fn, "CONCAT")) {
                apple_unsupported(cg, node->line, "built-in", fn);
                if (node->num_children > 0) gen_expression(cg, node->children[0]);
                break;
            }

            /* POS: find substring — return 0 (not found) */
            if (str_eq_nocase(fn, "POS")) {
                apple_unsupported(cg, node->line, "built-in", fn);
                for (int i = 0; i < node->num_children; i++)
                    gen_expression(cg, node->children[i]);
                emit16(cg, 0x7000);  /* MOVEQ #0,D0 */
                break;
            }

            /* DELETE/INSERT: string operations — no-op */
            if (str_eq_nocase(fn, "DELETE") || str_eq_nocase(fn, "INSERT")) {
                apple_unsupported(cg, node->line, "built-in", fn);
                for (int i = 0; i < node->num_children; i++)
                    gen_expression(cg, node->children[i]);
                break;
            }

            /* LogCall: debug trace — always no-op */
            if (str_eq_nocase(fn, "LogCall") || str_eq_nocase(fn, "LOGCALL")) {
                apple_unsupported(cg, node->line, "built-in", fn);
                break;
            }

            /* WAnd/WOr/WXor: word-level bitwise ops (Lisa Pascal extensions) */
            if (str_eq_nocase(fn, "WAnd")) {
                if (node->num_children >= 2) {
                    gen_expression(cg, node->children[0]);
                    emit16(cg, 0x3F00);  /* MOVE.W D0,-(SP) save first arg */
                    gen_expression(cg, node->children[1]);
                    emit16(cg, 0x301F);  /* MOVE.W (SP)+,D0 restore → but need in D1 */
                    /* Actually: eval arg0→D0, push, eval arg1→D0, pop→D1, AND */
                    /* Let me redo: */
                }
                /* Simpler: eval both, AND them */
                if (node->num_children >= 2) {
                    gen_expression(cg, node->children[1]);
                    emit16(cg, 0x3F00);  /* MOVE.W D0,-(SP) */
                    gen_expression(cg, node->children[0]);
                    emit16(cg, 0x3200);  /* MOVE.W D0,D1 */
                    emit16(cg, 0x301F);  /* MOVE.W (SP)+,D0 */
                    emit16(cg, 0xC041);  /* AND.W D1,D0 */
                } else if (node->num_children == 1) {
                    gen_expression(cg, node->children[0]);
                }
                break;
            }
            if (str_eq_nocase(fn, "WOr")) {
                if (node->num_children >= 2) {
                    gen_expression(cg, node->children[1]);
                    emit16(cg, 0x3F00);
                    gen_expression(cg, node->children[0]);
                    emit16(cg, 0x3200);
                    emit16(cg, 0x301F);
                    emit16(cg, 0x8041);  /* OR.W D1,D0 */
                }
                break;
            }
            if (str_eq_nocase(fn, "WXor")) {
                if (node->num_children >= 2) {
                    gen_expression(cg, node->children[1]);
                    emit16(cg, 0x3F00);
                    gen_expression(cg, node->children[0]);
                    emit16(cg, 0x3200);
                    emit16(cg, 0x301F);
                    emit16(cg, 0xB141);  /* EOR.W D1,D0 */
                }
                break;
            }
            if (str_eq_nocase(fn, "WNot")) {
                if (node->num_children > 0) gen_expression(cg, node->children[0]);
                emit16(cg, 0x4640);  /* NOT.W D0 */
                break;
            }

            /* IORESULT: return 0 (no error) */
            if (str_eq_nocase(fn, "IORESULT")) {
                emit16(cg, 0x7000);  /* MOVEQ #0,D0 */
                break;
            }

            /* EOF/EOLN: standard Pascal file functions — return FALSE */
            if (str_eq_nocase(fn, "EOF") || str_eq_nocase(fn, "EOLN")) {
                apple_unsupported(cg, node->line, "built-in", fn);
                if (node->num_children > 0) gen_expression(cg, node->children[0]);
                emit16(cg, 0x7000);  /* MOVEQ #0,D0 (FALSE) */
                break;
            }

            /* BLOCKREAD/BLOCKWRITE/UNITREAD/UNITWRITE: I/O — no-op, return 0 */
            if (str_eq_nocase(fn, "BLOCKREAD") || str_eq_nocase(fn, "BLOCKWRITE") ||
                str_eq_nocase(fn, "UNITREAD") || str_eq_nocase(fn, "UNITWRITE") ||
                str_eq_nocase(fn, "UNITSTATUS") || str_eq_nocase(fn, "UNITCLEAR") ||
                str_eq_nocase(fn, "UNITBUSY")) {
                apple_unsupported(cg, node->line, "built-in", fn);
                for (int i = 0; i < node->num_children; i++)
                    gen_expression(cg, node->children[i]);
                emit16(cg, 0x7000);  /* MOVEQ #0,D0 */
                break;
            }

            /* InClass(obj, TFoo): Clascal class membership test.
             * Original compiler emits JSR %_InObCP or %_InObCN.
             * These runtime functions use % prefix which our lexer can't parse yet.
             * TODO: Add % identifier support to lexer, then this resolves to %_InObCN.
             * For now, falls through to generic call → linker stub. */

            /* Type cast: TYPE_NAME(expr) — identity operation in Lisa Pascal.
             * Also handle common built-in type names that may not be in our type table. */
            /* Type cast: TYPE_NAME(expr) — identity operation in Lisa Pascal.
             * Check type table first, then explicit built-in names. */
            if (find_type(cg, fn) != NULL ||
                str_eq_nocase(fn, "LONGINT") || str_eq_nocase(fn, "INTEGER") ||
                str_eq_nocase(fn, "BOOLEAN") || str_eq_nocase(fn, "CHAR") ||
                str_eq_nocase(fn, "BYTE") || str_eq_nocase(fn, "REAL") ||
                str_eq_nocase(fn, "Ptr") || str_eq_nocase(fn, "Handle") ||
                str_eq_nocase(fn, "WordPtr") || str_eq_nocase(fn, "WindowPtr") ||
                str_eq_nocase(fn, "PicHandle") || str_eq_nocase(fn, "FuncHandle") ||
                str_eq_nocase(fn, "TpInteger") || str_eq_nocase(fn, "TpLONGINT") ||
                str_eq_nocase(fn, "QDPtr") || str_eq_nocase(fn, "GrafPtr") ||
                str_eq_nocase(fn, "ThByte") || str_eq_nocase(fn, "TXLRect") ||
                str_eq_nocase(fn, "TOffsets") || str_eq_nocase(fn, "TPMouseEvent") ||
                str_eq_nocase(fn, "TGraphView") ||
                str_eq_nocase(fn, "TUTCollection") || str_eq_nocase(fn, "TUTArray") ||
                str_eq_nocase(fn, "TUTString") || str_eq_nocase(fn, "TUnivText") ||
                str_eq_nocase(fn, "TReadUnivText") || str_eq_nocase(fn, "TWriteUnivText")) {
                /* Type cast = evaluate the argument, result stays in D0 */
                if (node->num_children > 0)
                    gen_expression(cg, node->children[0]);
                if (cg->apple_abi && node->num_children == 1 && expr_size(cg, node) == 4 &&
                    expr_size(cg, node->children[0]) <= 2 && !rhs_has_wide_operand(cg, node->children[0]))
                    emit_ext_l_d0(cg);  /* a 16-bit value cast to a 32-bit type */
                break;
            }

            /* Check if calling a procedure/function parameter (indirect call) */
            {
                cg_symbol_t *psym = find_local(cg, fn);
                if (psym && psym->is_param && !cg->apple_abi) {
                    /* Push arguments */
                    for (int i = node->num_children - 1; i >= 0; i--) {
                        gen_expression(cg, node->children[i]);
                        emit16(cg, 0x2F00);  /* MOVE.L D0,-(SP) */
                    }
                    /* Load address from stack frame, call indirect */
                    emit16(cg, 0x206E);  /* MOVEA.L offset(A6),A0 */
                    emit16(cg, (uint16_t)(int16_t)psym->offset);
                    emit16(cg, 0x4E90);  /* JSR (A0) */
                    /* Caller cleans up */
                    int ab = node->num_children * 4;
                    if (ab > 0 && ab <= 8) emit16(cg, 0x508F | ((ab & 7) << 9));
                    else if (ab > 8) { emit16(cg, 0xDEFC); emit16(cg, (uint16_t)ab); }
                    break;
                }
            }

            /* Generic function call — not an intrinsic.
             * Pascal calling convention: parameters pushed left-to-right
             * (first param pushed first = deepest on stack).
             * Callee-clean (external/assembly) routines pop params themselves.
             * Caller-clean (Pascal) routines need caller to adjust SP after. */
            cg_proc_sig_t *sig;
            cg_symbol_t *callee_sym;
        generic_call:
            sig = find_proc_sig(cg, fn);
            callee_sym = find_global(cg, fn);
            if (!callee_sym) callee_sym = find_imported(cg, fn);
            /* P79: prefer the sig's is_external over the symbol's. The sig
             * was already resolved by find_proc_sig to prefer the non-external
             * body sig (P20 fix). But find_global may return the EXTERNAL
             * declaration symbol from an $I'd interface (e.g., BLD_SEG declared
             * external in MMPRIM but body defined in MM1). If the sig says
             * non-external, trust it — the push direction must match the body,
             * not the forward declaration. */
            bool is_callee_clean = sig ? sig->is_external :
                                   (callee_sym && callee_sym->is_external);
            if (cg->apple_abi) {
                is_callee_clean = true;
                apple_reserve_result(cg, sig, fn);
            }
            {

            /* Push order: left-to-right for callee-clean (assembly),
             * right-to-left for caller-clean (Pascal). */
            if (is_callee_clean) {
                for (int i = 0; i < node->num_children; i++) {
                    if (cg->apple_abi && sig && i < sig->num_params && sig->param_is_proc[i]) {
                        apple_push_proc_arg(cg, node->children[i]);
                        continue;
                    }
                    bool is_var_arg = (sig && i < sig->num_params && sig->param_is_var[i]);
                    bool by_ref = ARG_BY_REF(cg, sig, i);
                    int psize = (sig && i < sig->num_params) ? sig->param_size[i] : 4;
                    /* P128c: when the callee is asm (callee-clean) and the
                     * actual param is 1-byte (byte/char/enum/bool), push via
                     * MOVE.B D0,-(SP) so the value lands in the HIGH byte of
                     * the 2-byte slot. Apple's asm uses `MOVE.B (SP)+,Dn`
                     * which reads the HIGH byte. Our Pascal→Pascal convention
                     * puts the byte in the LOW byte (MOVE.W D0,-(SP)) which
                     * asm reads as $00. QUEUE_PR(Blocked) silently took the
                     * Ready path pre-P128c because of this mismatch. */
                    int pkind = (sig && i < sig->num_params) ? sig->param_type_kind[i] : 0;
                    bool is_byte_param = !is_var_arg && !by_ref &&
                        sig && i < sig->num_params && sig->param_type[i] &&
                        type_size(sig->param_type[i]) == 1 &&
                        (pkind == TK_CHAR || pkind == TK_BOOLEAN ||
                         pkind == TK_ENUM || pkind == TK_BYTE ||
                         pkind == TK_SUBRANGE);
                    if (apple_push_small_aggregate(cg, sig, i, node->children[i])) {
                        continue;
                    } else if (is_var_arg || by_ref) {
                        uint32_t ref_at = cg->code_size;
                        gen_lvalue_addr(cg, node->children[i]);
                        emit_push_a0(cg, ref_at);  /* MOVE.L A0,-(SP) */
                    } else if (is_byte_param) {
                        uint32_t arg_at = cg->code_size;
                        gen_expression(cg, node->children[i]);
                        emit_push_d0(cg, arg_at, 0x1F00);  /* MOVE.B D0,-(SP) — high byte of word slot */
                    } else if (psize <= 2) {
                        uint32_t arg_at = cg->code_size;
                        gen_expression(cg, node->children[i]);
                        emit_push_d0(cg, arg_at, 0x3F00);  /* MOVE.W D0,-(SP) */
                    } else {
                        uint32_t arg_at = cg->code_size;
                        gen_expression(cg, node->children[i]);
                        /* P108: widen narrow-typed expressions (e.g. a
                         * 2-byte integer field) before pushing as a 4-byte
                         * longint arg. Without EXT.L the high word of D0
                         * holds whatever was there before the MOVE.W load
                         * (often the base pointer used to reach the field),
                         * and the callee reads garbage. Skip for expressions
                         * that naturally produce a full 32-bit result. */
                        if (expr_size(cg, node->children[i]) <= 2 &&
                            !rhs_has_wide_operand(cg, node->children[i]))
                            emit_ext_l_d0(cg);  /* EXT.L D0 */
                        emit_push_d0(cg, arg_at, 0x2F00);  /* MOVE.L D0,-(SP) */
                    }
                }
            } else {
                for (int i = node->num_children - 1; i >= 0; i--) {
                    bool is_var_arg = (sig && i < sig->num_params && sig->param_is_var[i]);
                    bool by_ref = ARG_BY_REF(cg, sig, i);
                    int psize = (sig && i < sig->num_params) ? sig->param_size[i] : 4;
                    if (is_var_arg || by_ref) {
                        uint32_t ref_at = cg->code_size;
                        gen_lvalue_addr(cg, node->children[i]);
                        emit_push_a0(cg, ref_at);  /* MOVE.L A0,-(SP) */
                    } else if (psize <= 2) {
                        gen_expression(cg, node->children[i]);
                        emit16(cg, 0x3F00);  /* MOVE.W D0,-(SP) */
                    } else {
                        gen_expression(cg, node->children[i]);
                        /* P108: see callee-clean branch above. */
                        if (expr_size(cg, node->children[i]) <= 2 &&
                            !rhs_has_wide_operand(cg, node->children[i]))
                            emit_ext_l_d0(cg);  /* EXT.L D0 */
                        emit16(cg, 0x2F00);  /* MOVE.L D0,-(SP) */
                    }
                }
            }
            }
            if (!cg->apple_abi) emit_static_link_load(cg, sig);
            emit_jsr_symbol(cg, sig, node->name);
            if (cg->apple_abi) apple_pop_result(cg, sig);
            /* Clean up args — but NOT for EXTERNAL (assembly) routines,
             * which are callee-clean (they pop their own parameters). */
            if (!is_callee_clean) {
                int arg_bytes = 0;
                for (int i = 0; i < node->num_children; i++) {
                    bool is_var_arg = (sig && i < sig->num_params && sig->param_is_var[i]);
                    int psize = (sig && i < sig->num_params) ? sig->param_size[i] : 4;
                    arg_bytes += is_var_arg ? 4 : (psize <= 2 ? 2 : 4);
                }
                if (arg_bytes > 0 && arg_bytes <= 8) {
                    emit16(cg, 0x508F | ((arg_bytes & 7) << 9));  /* ADDQ.L #n,SP */
                } else if (arg_bytes > 8) {
                    emit16(cg, 0xDEFC);  /* ADDA.W #imm,SP */
                    emit16(cg, (uint16_t)arg_bytes);
                }
            }
            /* Result is in D0 */
            break;
        }

        case AST_ARRAY_ACCESS: {
            type_desc_t *bat = apple_bit_array(cg, node);
            if (bat) {
                apple_gen_bit_read(cg, node, bat);
                break;
            }
            gen_lvalue_addr(cg, node);
            emit_read_a0_to_d0(cg, expr_size(cg, node));
            if (cg->apple_abi && type_is_signed_byte(apple_expr_type(cg, node))) emit_sign_ext_byte(cg);
            break;
        }

        case AST_FIELD_ACCESS: {
            if (cg->apple_abi && node->num_children == 1) {
                type_desc_t *objt = apple_expr_type(cg, node->children[0]);
                if (objt && objt->kind == TK_CLASS) {
                    apple_gen_method_call(cg, node);
                    break;
                }
            }
            /* P87d: check for a bit-packed field. gen_lvalue_addr already
             * emits ADDA.W to reach the containing byte, but we need to
             * issue a bit-read rather than a byte-read afterwards. */
            int bit_off = 0, bit_w = 0;
            type_desc_t *fld_type = NULL;
            bool have_field = (node->num_children > 0 &&
                lvalue_field_info_full(cg, node->children[0], node->name,
                                       NULL, &fld_type, &bit_off, &bit_w));
            if (have_field && bit_w > 0) {
                gen_lvalue_addr(cg, node);
                emit_read_a0_to_d0_bit(cg, bit_off, bit_w);
                apple_sign_ext_bits(cg, fld_type, bit_w);
            } else {
                gen_lvalue_addr(cg, node);
                int fsz = expr_size(cg, node);
                emit_read_a0_to_d0(cg, fsz);
                if (fsz == 1 && have_field && type_is_signed_byte(fld_type))
                    emit_sign_ext_byte(cg);
            }
            break;
        }

        case AST_DEREF:
            gen_pointer_into_a0(cg, node->children[0]);
            emit_read_a0_to_d0(cg, expr_size(cg, node));
            /* `p^` of ^int1 is signed: MM3 tests `checkByte^ <> -123`. */
            if (cg->apple_abi && type_is_signed_byte(apple_expr_type(cg, node))) emit_sign_ext_byte(cg);
            break;

        case AST_ADDR_OF: {
            /* P80h2: @proc — procedure identifiers need the CODE address, not
             * an A5-relative global slot. Without this, ord(@MemMgr) resolves
             * via find_symbol_any to whatever stale global happens to share
             * the name and emits LEA offset(A5),A0 — yielding e.g. $CCB802
             * instead of the entry-point $043F56. Detect proc-sig first and
             * emit MOVE.L #procaddr,D0 with a linker relocation, mirroring
             * the bare-ident branch at AST_IDENT_EXPR above. */
            ast_node_t *child = node->children[0];
            if (child && child->type == AST_IDENT_EXPR && child->name[0]) {
                cg_proc_sig_t *psig = find_proc_sig(cg, child->name);
                if (cg->apple_abi && psig && psig->is_proc_param) {
                    /* The routine a procedural parameter stands for: its
                     * address is the upper long of the parameter's slot
                     * (UCLASCAL's `pFinishedProc := @FinishedProc`; Apple:
                     * MOVE.L 12(A6),-$44(A0)). */
                    if (!apple_proc_param_slot(cg, psig)) break;
                    emit16(cg, 0x2028); emit16(cg, 4);  /* MOVE.L 4(A0),D0 */
                    break;
                }
                if (psig) {
                    emit_proc_address(cg, child->name);
                    break;
                }
            }
            gen_lvalue_addr(cg, node->children[0]);
            emit16(cg, 0x2008);  /* MOVE.L A0,D0 */
            break;
        }

        case AST_SET_EXPR:
            if (cg->apple_abi) {
                apple_gen_set_value(cg, node);
                break;
            }
            apple_unsupported(cg, node->line, "expression", "set constructor");
            /* Simplified: just push 0 for now */
            emit16(cg, 0x7000);
            break;

        case AST_WRITE_ARG:
            /* Outside write/writeln the field width means nothing: the
             * legacy ABI still evaluates the value, as it always did. */
            if (cg->apple_abi)
                cg_error(cg, node->line, "a field width is only valid in write/writeln");
            else if (node->num_children > 0)
                gen_expression(cg, node->children[0]);
            break;

        default:
            apple_unsupported(cg, node->line, "expression kind", ast_type_name(node->type));
            /* Unknown expression type */
            emit16(cg, 0x7000);  /* MOVEQ #0,D0 */
            break;
    }
}

/* ========================================================================
 * Statement code generation
 * ======================================================================== */

/* ---- Apple ABI sets -------------------------------------------------------
 * A set of up to 32 elements is a 1-, 2- or 4-byte value with element i in
 * bit i, held in D0 as a zero-extended 32-bit mask. Apple's kernel does the
 * same inline (AND.B/CMP.B on the PCB's one-byte blk_state). Larger sets
 * exist only as constant constructors on the right of IN. */

static bool apple_is_set_expr(codegen_t *cg, ast_node_t *n) {
    if (!n) return false;
    if (n->type == AST_SET_EXPR) return true;
    if (n->type == AST_BINARY_OP && n->num_children == 2 &&
        (n->op == TOK_PLUS || n->op == TOK_MINUS || n->op == TOK_STAR))
        return apple_is_set_expr(cg, n->children[0]) || apple_is_set_expr(cg, n->children[1]);
    if (n->type == AST_IDENT_EXPR || n->type == AST_FIELD_ACCESS || n->type == AST_DEREF ||
        n->type == AST_ARRAY_ACCESS || n->type == AST_FUNC_CALL) {
        type_desc_t *t = apple_expr_type(cg, n);
        return t && t->kind == TK_SET;
    }
    return false;
}

/* D0 := the set's mask. */
static void apple_gen_set_value(codegen_t *cg, ast_node_t *n) {
    if (n->type == AST_SET_EXPR) {
        long mask = 0;
        int dynamic = 0;
        for (int i = 0; i < n->num_children; i++) {
            ast_node_t *e = n->children[i];
            long lo, hi;
            if (e->type == AST_SET_RANGE) {
                if (!apple_const_eval(cg, e->children[0], &lo) || !apple_const_eval(cg, e->children[1], &hi)) {
                    cg_error(cg, n->line, "set constructor range with non-constant bounds is not supported under the Apple ABI");
                    return;
                }
            } else if (apple_const_eval(cg, e, &lo)) {
                hi = lo;
            } else {
                dynamic++;
                continue;
            }
            if (lo < 0 || hi > 31) {
                cg_error(cg, n->line, "set element %ld outside 0..31 is not supported under the Apple ABI here", lo < 0 ? lo : hi);
                return;
            }
            for (long b = lo; b <= hi; b++) mask |= 1L << b;
        }
        if (mask >= -128 && mask <= 127) {
            emit16(cg, (uint16_t)(0x7000 | (mask & 0xFF)));     /* MOVEQ #mask,D0 */
        } else {
            emit16(cg, 0x203C);                                 /* MOVE.L #mask,D0 */
            emit32(cg, (uint32_t)mask);
        }
        for (int i = 0; dynamic && i < n->num_children; i++) {
            ast_node_t *e = n->children[i];
            long cv;
            if (e->type == AST_SET_RANGE || apple_const_eval(cg, e, &cv)) continue;
            emit16(cg, 0x2F00);                                 /* MOVE.L D0,-(SP) */
            gen_expression(cg, e);
            emit16(cg, 0x221F);                                 /* MOVE.L (SP)+,D1 */
            emit16(cg, 0x01C1);                                 /* BSET D0,D1 */
            emit16(cg, 0x2001);                                 /* MOVE.L D1,D0 */
        }
        return;
    }
    if (n->type == AST_BINARY_OP && apple_is_set_expr(cg, n)) {
        apple_gen_set_value(cg, n->children[0]);
        emit16(cg, 0x2F00);                                     /* MOVE.L D0,-(SP) */
        apple_gen_set_value(cg, n->children[1]);
        emit16(cg, 0x2200);                                     /* MOVE.L D0,D1 */
        emit16(cg, 0x201F);                                     /* MOVE.L (SP)+,D0 */
        if (n->op == TOK_PLUS) {
            emit16(cg, 0x8081);                                 /* OR.L D1,D0 */
        } else if (n->op == TOK_STAR) {
            emit16(cg, 0xC081);                                 /* AND.L D1,D0 */
        } else {
            emit16(cg, 0x4681);                                 /* NOT.L D1 */
            emit16(cg, 0xC081);                                 /* AND.L D1,D0 */
        }
        return;
    }
    type_desc_t *t = apple_expr_type(cg, n);
    if (!t || t->kind != TK_SET || (t->size != 1 && t->size != 2 && t->size != 4)) {
        cg_error(cg, n->line, "set operand larger than 32 elements (or not a set) is not supported under the Apple ABI");
        return;
    }
    gen_expression(cg, n);                                      /* a byte load is already zero-extended */
    if (t->size == 2) { emit16(cg, 0x0280); emit32(cg, 0x0000FFFF); }  /* ANDI.L #$FFFF,D0 */
}

/* Leave 0/1 in D0 from the condition codes, the way comparisons do. */
static void apple_emit_scc(codegen_t *cg, uint16_t scc) {
    emit16(cg, scc);
    emit16(cg, 0x4400);                                         /* NEG.B D0 */
    emit16(cg, 0x4880);                                         /* EXT.W D0 */
    emit_ext_l_d0(cg);                                         /* EXT.L D0 */
    cg->peep_scc_end = cg->code_size;
    cg->peep_scc_opcode = scc;
}

/* `x IN [constants]`: compare x against each element or range. Works for
 * any base type (IN ['a'..'z']) without materializing the set. */
static bool apple_gen_in_constant_set(codegen_t *cg, ast_node_t *elem, ast_node_t *set) {
    long lo, hi;
    for (int i = 0; i < set->num_children; i++) {
        ast_node_t *e = set->children[i];
        if (e->type == AST_SET_RANGE
                ? (!apple_const_eval(cg, e->children[0], &lo) || !apple_const_eval(cg, e->children[1], &hi))
                : !apple_const_eval(cg, e, &lo))
            return false;
    }
    bool is_long = expr_size(cg, elem) == 4;
    cg->char_literal_context = true;
    gen_expression(cg, elem);
    cg->char_literal_context = false;
    uint32_t yes[64];
    int nyes = 0;
    for (int i = 0; i < set->num_children; i++) {
        ast_node_t *e = set->children[i];
        if (e->type == AST_SET_RANGE) {
            apple_const_eval(cg, e->children[0], &lo);
            apple_const_eval(cg, e->children[1], &hi);
        } else {
            apple_const_eval(cg, e, &lo);
            hi = lo;
        }
        if (nyes >= 64) {
            cg_error(cg, set->line, "set constructor with more than 64 elements");
            return true;
        }
        emit16(cg, is_long ? 0x0C80 : 0x0C40);                  /* CMPI #lo,D0 */
        if (is_long) emit32(cg, (uint32_t)lo); else emit16(cg, (uint16_t)lo);
        if (hi == lo) {
            emit16(cg, 0x6700);                                 /* BEQ.W yes */
            emit16(cg, 0);
            yes[nyes++] = cg->code_size - 2;
        } else {
            emit16(cg, 0x6D00);                                 /* BLT.W next */
            emit16(cg, 0);
            uint32_t next = cg->code_size - 2;
            emit16(cg, is_long ? 0x0C80 : 0x0C40);              /* CMPI #hi,D0 */
            if (is_long) emit32(cg, (uint32_t)hi); else emit16(cg, (uint16_t)hi);
            emit16(cg, 0x6F00);                                 /* BLE.W yes */
            emit16(cg, 0);
            yes[nyes++] = cg->code_size - 2;
            patch_pc16(cg, next, cg->code_size, set->line);
        }
    }
    emit16(cg, 0x7000);                                         /* MOVEQ #0,D0 */
    emit16(cg, 0x6002);                                         /* BRA.S done */
    for (int i = 0; i < nyes; i++) patch_pc16(cg, yes[i], cg->code_size, set->line);
    emit16(cg, 0x7001);                                         /* MOVEQ #1,D0 */
    return true;
}

/* Binary operators whose operands are sets, and IN. */
static void apple_gen_set_binop(codegen_t *cg, ast_node_t *node) {
    ast_node_t *l = node->children[0], *r = node->children[1];
    if (node->op == TOK_IN) {
        if (r->type == AST_SET_EXPR && apple_gen_in_constant_set(cg, l, r)) return;
        type_desc_t *rt = r->type == AST_SET_EXPR ? NULL : apple_expr_type(cg, r);
        if (rt && rt->kind == TK_SET && rt->size > 4) {
            /* A set of more than 32 elements lives in memory, element e in
             * bit e mod 8 of the byte e div 8 back from its last one.
             * Apple's CiTranslate tests `ord(ch) IN charSubs` with
             * LEA end(A6),A0; MOVE.W D0,D1; LSR.W #3,D1; NEG.W D1;
             * BTST D0,-1(A0,D1.W), after checking 0 <= element <= 255. */
            bool is_long = expr_size(cg, l) == 4;
            cg->char_literal_context = true;
            gen_expression(cg, l);
            cg->char_literal_context = false;
            emit16(cg, is_long ? 0x2F00 : 0x3F00);              /* MOVE D0,-(SP) */
            gen_lvalue_addr(cg, r);
            emit16(cg, is_long ? 0x201F : 0x301F);              /* MOVE (SP)+,D0 */
            if (is_long) { emit16(cg, 0x0C80); emit32(cg, (uint32_t)(rt->size * 8 - 1)); }  /* CMPI.L #last,D0 */
            else { emit16(cg, 0x0C40); emit16(cg, (uint16_t)(rt->size * 8 - 1)); }          /* CMPI.W #last,D0 */
            emit16(cg, 0x620E);                                 /* BHI.S outside: not a member */
            emit16(cg, 0x3200);                                 /* MOVE.W D0,D1 */
            emit16(cg, 0xE649);                                 /* LSR.W #3,D1 */
            emit16(cg, 0x4441);                                 /* NEG.W D1 */
            emit16(cg, 0x0130);                                 /* BTST D0,last(A0,D1.W) */
            emit16(cg, (uint16_t)(0x1000 | ((rt->size - 1) & 0xFF)));
            emit16(cg, 0x56C0);                                 /* SNE D0 */
            emit16(cg, 0x6002);                                 /* BRA.S over */
            emit16(cg, 0x51C0);                                 /* outside: SF D0 */
            emit16(cg, 0x4400);                                 /* NEG.B D0 */
            emit16(cg, 0x4880);                                 /* EXT.W D0 */
            emit16(cg, 0x48C0);                                 /* EXT.L D0 */
            cg->ext_l_end = cg->code_size;
            return;
        }
        cg->char_literal_context = true;
        gen_expression(cg, l);
        cg->char_literal_context = false;
        emit16(cg, 0x3F00);                                     /* MOVE.W D0,-(SP) */
        apple_gen_set_value(cg, r);
        emit16(cg, 0x321F);                                     /* MOVE.W (SP)+,D1 */
        emit16(cg, 0x0300);                                     /* BTST D1,D0 */
        apple_emit_scc(cg, 0x56C0);                             /* SNE */
        return;
    }
    if (node->op == TOK_PLUS || node->op == TOK_MINUS || node->op == TOK_STAR) {
        apple_gen_set_value(cg, node);
        return;
    }
    apple_gen_set_value(cg, l);
    emit16(cg, 0x2F00);                                         /* MOVE.L D0,-(SP) */
    apple_gen_set_value(cg, r);
    emit16(cg, 0x2200);                                         /* MOVE.L D0,D1 */
    emit16(cg, 0x201F);                                         /* MOVE.L (SP)+,D0 */
    switch (node->op) {
        case TOK_EQ: emit16(cg, 0xB081); apple_emit_scc(cg, 0x57C0); break;   /* CMP.L D1,D0 ; SEQ */
        case TOK_NE: emit16(cg, 0xB081); apple_emit_scc(cg, 0x56C0); break;   /* SNE */
        case TOK_LE:                                            /* l <= r: l - r is empty */
            emit16(cg, 0x4681); emit16(cg, 0xC081);             /* NOT.L D1 ; AND.L D1,D0 */
            apple_emit_scc(cg, 0x57C0);
            break;
        case TOK_GE:                                            /* l >= r: r - l is empty */
            emit16(cg, 0x4680); emit16(cg, 0xC081);             /* NOT.L D0 ; AND.L D1,D0 */
            apple_emit_scc(cg, 0x57C0);
            break;
        default:
            cg_error(cg, node->line, "operator not defined on sets");
    }
}

/* ---- Apple ABI: built-ins that call the Pascal runtime ------------------
 * Argument formats are the ones documented in source-osintpaslib.text and
 * seen in Apple's compiled SYSTEM_ERROR (output file pointer at 12(A5),
 * input at 8(A5); integers written as longs with default width 8). */

static void apple_jsr_runtime(codegen_t *cg, const char *name) {
    emit_jsr_symbol(cg, NULL, name);
}

/* Push the address of a string-valued argument. */
static bool apple_push_string_addr(codegen_t *cg, ast_node_t *n) {
    if (n->type == AST_STRING_LITERAL) {
        gen_string_literal_addr(cg, n);
        emit16(cg, 0x2F00);                     /* MOVE.L D0,-(SP) */
        return true;
    }
    type_desc_t *t = apple_expr_type(cg, n);
    if (!t || t->kind != TK_STRING) {
        cg_error(cg, n->line, "this argument must be a string variable or literal");
        return false;
    }
    gen_lvalue_addr(cg, n);
    emit16(cg, 0x2F08);                         /* MOVE.L A0,-(SP) */
    return true;
}

/* Push the address of a variable passed to MOVELEFT/FILLCHAR. */
static bool apple_push_var_addr(codegen_t *cg, ast_node_t *n) {
    if (n->type != AST_IDENT_EXPR && n->type != AST_DEREF && n->type != AST_FIELD_ACCESS &&
        n->type != AST_ARRAY_ACCESS) {
        cg_error(cg, n->line, "this argument must be a variable");
        return false;
    }
    gen_lvalue_addr(cg, n);
    emit16(cg, 0x2F08);                         /* MOVE.L A0,-(SP) */
    return true;
}

static void apple_push_word(codegen_t *cg, ast_node_t *n) {
    cg->char_literal_context = true;
    gen_expression(cg, n);
    cg->char_literal_context = false;
    emit16(cg, 0x3F00);                         /* MOVE.W D0,-(SP) */
}

typedef enum { WK_UNKNOWN, WK_INT, WK_CHAR, WK_BOOL, WK_STRING } write_kind_t;

static write_kind_t apple_write_kind(codegen_t *cg, ast_node_t *n) {
    switch (n->type) {
        case AST_INT_LITERAL: return WK_INT;
        case AST_STRING_LITERAL: return strlen(n->str_val) == 1 ? WK_CHAR : WK_STRING;
        case AST_UNARY_OP: return n->op == TOK_NOT ? WK_BOOL : WK_INT;
        case AST_BINARY_OP:
            switch (n->op) {
                case TOK_PLUS: case TOK_MINUS: case TOK_STAR: case TOK_DIV: case TOK_MOD:
                    return apple_is_set_expr(cg, n) ? WK_UNKNOWN : WK_INT;
                case TOK_EQ: case TOK_NE: case TOK_LT: case TOK_LE: case TOK_GT: case TOK_GE:
                case TOK_IN: case TOK_AND: case TOK_OR:
                    return WK_BOOL;
                default: return WK_UNKNOWN;
            }
        case AST_FUNC_CALL:
            if (str_eq_nocase(n->name, "ORD") || str_eq_nocase(n->name, "ORD4") ||
                str_eq_nocase(n->name, "ABS") || str_eq_nocase(n->name, "SIZEOF") ||
                str_eq_nocase(n->name, "LENGTH"))
                return WK_INT;
            if (str_eq_nocase(n->name, "CHR")) return WK_CHAR;
            break;
        default: break;
    }
    type_desc_t *t = NULL;
    if (n->type == AST_IDENT_EXPR) {
        if (str_eq_nocase(n->name, "true") || str_eq_nocase(n->name, "false")) return WK_BOOL;
        cg_symbol_t *sym = find_symbol_any(cg, n->name);
        bool with_field = cg->with_depth > 0 && with_lookup_field(cg, n->name, NULL, NULL) >= 0;
        if (!with_field && sym && sym->is_const && !sym->type) return WK_INT;
    }
    t = apple_expr_type(cg, n);
    if (!t) return WK_UNKNOWN;
    switch (t->kind) {
        case TK_INTEGER: case TK_LONGINT: case TK_SUBRANGE: case TK_BYTE: return WK_INT;
        case TK_CHAR: return WK_CHAR;
        case TK_BOOLEAN: return WK_BOOL;
        case TK_STRING: return WK_STRING;
        default: return WK_UNKNOWN;
    }
}

static bool apple_operand_is_boolean(codegen_t *cg, ast_node_t *n) {
    return apple_write_kind(cg, n) == WK_BOOL;
}

static void apple_gen_write(codegen_t *cg, ast_node_t *node, bool newline) {
    for (int i = 0; i < node->num_children; i++) {
        ast_node_t *arg = node->children[i];
        ast_node_t *width = NULL;
        if (arg->type == AST_WRITE_ARG) {
            if (arg->num_children != 2) {
                cg_error(cg, arg->line, "write field with a fraction width is not supported under the Apple ABI");
                return;
            }
            width = arg->children[1];
            arg = arg->children[0];
        }
        write_kind_t kind = apple_write_kind(cg, arg);
        if (kind == WK_UNKNOWN || (kind == WK_BOOL && !width)) {
            cg_error(cg, arg->line, kind == WK_BOOL
                     ? "write of a BOOLEAN needs an explicit field width under the Apple ABI"
                     : "cannot write a value of this type");
            return;
        }
        emit16(cg, 0x2F2D); emit16(cg, 12);     /* MOVE.L 12(A5),-(SP) — output */
        int default_width = 0;
        const char *rt = NULL;
        if (kind == WK_INT) {
            gen_expression(cg, arg);
            if (expr_size(cg, arg) <= 2 && !rhs_has_wide_operand(cg, arg))
                emit_ext_l_d0(cg);             /* EXT.L D0 */
            emit16(cg, 0x2F00);                 /* MOVE.L D0,-(SP) */
            default_width = 8;
            rt = "%W_I";
        } else if (kind == WK_STRING) {
            if (!apple_push_string_addr(cg, arg)) return;
            rt = "%W_STR";
        } else {
            cg->char_literal_context = true;
            gen_expression(cg, arg);
            cg->char_literal_context = false;
            emit16(cg, 0x1F00);                 /* MOVE.B D0,-(SP) */
            default_width = 1;
            rt = kind == WK_CHAR ? "%W_C" : "%W_B";
        }
        if (width) {
            apple_push_word(cg, width);
        } else if (default_width == 0) {
            emit16(cg, 0x4267);                 /* CLR.W -(SP) */
        } else {
            emit16(cg, 0x3F3C); emit16(cg, (uint16_t)default_width);  /* MOVE.W #w,-(SP) */
        }
        apple_jsr_runtime(cg, rt);
    }
    if (newline) {
        emit16(cg, 0x2F2D); emit16(cg, 12);     /* MOVE.L 12(A5),-(SP) */
        apple_jsr_runtime(cg, "%W_LN");
    }
}

static void apple_gen_read(codegen_t *cg, ast_node_t *node, bool newline) {
    for (int i = 0; i < node->num_children; i++) {
        ast_node_t *arg = node->children[i];
        type_desc_t *t = apple_expr_type(cg, arg);
        if (!t || t->kind != TK_CHAR) {
            cg_error(cg, arg->line, "only READ of a CHAR variable is supported under the Apple ABI");
            return;
        }
        emit16(cg, 0x2F2D); emit16(cg, 8);      /* MOVE.L 8(A5),-(SP) — input */
        apple_jsr_runtime(cg, "%R_C");
        emit16(cg, 0x4240);                     /* CLR.W D0 */
        emit16(cg, 0x101F);                     /* MOVE.B (SP)+,D0 */
        emit16(cg, 0x3F00);                     /* MOVE.W D0,-(SP) */
        gen_lvalue_addr(cg, arg);
        emit16(cg, 0x301F);                     /* MOVE.W (SP)+,D0 */
        emit_write_d0_to_a0(cg, t->size);
    }
    if (newline) {
        emit16(cg, 0x2F2D); emit16(cg, 8);      /* MOVE.L 8(A5),-(SP) */
        apple_jsr_runtime(cg, "%R_LN");
    }
}

/* True when `node` is a runtime built-in and code for it was emitted (or
 * an error reported). Only names no visible procedure declares. */
static bool apple_gen_builtin_call(codegen_t *cg, ast_node_t *node) {
    const char *fn = node->name;
    int n = node->num_children;
    if (find_proc_sig(cg, fn) || find_local(cg, fn)) return false;
    if (str_eq_nocase(fn, "WRITE"))   { apple_gen_write(cg, node, false); return true; }
    if (str_eq_nocase(fn, "WRITELN")) { apple_gen_write(cg, node, true); return true; }
    if (str_eq_nocase(fn, "READ"))    { apple_gen_read(cg, node, false); return true; }
    if (str_eq_nocase(fn, "READLN"))  { apple_gen_read(cg, node, true); return true; }
    bool left = str_eq_nocase(fn, "MOVELEFT");
    if (left || str_eq_nocase(fn, "MOVERIGHT")) {
        if (n != 3) { cg_error(cg, node->line, "%s takes 3 arguments", fn); return true; }
        if (!apple_push_var_addr(cg, node->children[0]) || !apple_push_var_addr(cg, node->children[1]))
            return true;
        apple_push_word(cg, node->children[2]);
        apple_jsr_runtime(cg, left ? "%_MOVEL" : "%_MOVER");
        return true;
    }
    if (str_eq_nocase(fn, "FILLCHAR")) {
        if (n != 3) { cg_error(cg, node->line, "FILLCHAR takes 3 arguments"); return true; }
        if (!apple_push_var_addr(cg, node->children[0])) return true;
        apple_push_word(cg, node->children[1]);
        apple_push_word(cg, node->children[2]);
        apple_jsr_runtime(cg, "%_FILLC");
        return true;
    }
    if (str_eq_nocase(fn, "INSERT")) {
        if (n != 3) { cg_error(cg, node->line, "INSERT takes 3 arguments"); return true; }
        if (!apple_push_string_addr(cg, node->children[0]) || !apple_push_string_addr(cg, node->children[1]))
            return true;
        apple_push_word(cg, node->children[2]);
        apple_jsr_runtime(cg, "%_INS");
        return true;
    }
    if (str_eq_nocase(fn, "DELETE")) {
        if (n != 3) { cg_error(cg, node->line, "DELETE takes 3 arguments"); return true; }
        if (!apple_push_string_addr(cg, node->children[0])) return true;
        apple_push_word(cg, node->children[1]);
        apple_push_word(cg, node->children[2]);
        apple_jsr_runtime(cg, "%_DEL");
        return true;
    }
    if (str_eq_nocase(fn, "HALT")) {
        /* Apple's shell, heapError: IUJSR %_HALT, no arguments. */
        if (n != 0) { cg_error(cg, node->line, "HALT takes no arguments"); return true; }
        apple_jsr_runtime(cg, "%_HALT");
        return true;
    }
    if (str_eq_nocase(fn, "GOTOXY")) {
        /* Apple's shell, DrawBox: MOVE.W 10(A6),-(SP); MOVE.W 8(A6),-(SP); %_GOTOXY. */
        if (n != 2) { cg_error(cg, node->line, "GOTOXY takes 2 arguments"); return true; }
        for (int i = 0; i < 2; i++) {
            uint32_t at = cg->code_size;
            gen_expression(cg, node->children[i]);
            emit_push_d0(cg, at, 0x3F00);           /* MOVE.W D0,-(SP) */
        }
        apple_jsr_runtime(cg, "%_GOTOXY");
        return true;
    }
    if (str_eq_nocase(fn, "NEW")) {
        /* Apple's shell, `New(myPort)`: PEA myPort; MOVE.W #108,-(SP); %_NEW
         * (PASHEAP: procedure %_NEW(var ptr; size: integer)). */
        if (n != 1) {
            cg_error(cg, node->line, "NEW with variant tags is not supported (only NEW(p))");
            return true;
        }
        type_desc_t *pt = apple_expr_type(cg, node->children[0]);
        if (!pt || pt->kind != TK_POINTER || !pt->base_type) {
            cg_error(cg, node->line, "NEW needs a variable of a pointer type whose target type is known");
            return true;
        }
        int size = type_size(pt->base_type);
        if (size <= 0 || size > 32767) {
            cg_error(cg, node->line, "NEW of a %d-byte object is not supported (%%_NEW takes a 16-bit size)", size);
            return true;
        }
        uint32_t at = cg->code_size;
        gen_lvalue_addr(cg, node->children[0]);
        emit_push_a0(cg, at);
        emit16(cg, 0x3F3C); emit16(cg, (uint16_t)size);    /* MOVE.W #size,-(SP) */
        apple_jsr_runtime(cg, "%_NEW");
        return true;
    }
    if (str_eq_nocase(fn, "POS")) {
        if (n != 2) { cg_error(cg, node->line, "POS takes 2 arguments"); return true; }
        if (!apple_push_string_addr(cg, node->children[0]) || !apple_push_string_addr(cg, node->children[1]))
            return true;
        apple_jsr_runtime(cg, "%_POS");
        emit16(cg, 0x301F);                     /* MOVE.W (SP)+,D0 — %_POS leaves the result in the argument area */
        return true;
    }
    return false;
}

/* Apple ABI: push the arguments of a call to `sig`, left to right, each in
 * the form its parameter takes (see the call sites in gen_expression). */
static void apple_push_args(codegen_t *cg, cg_proc_sig_t *sig, ast_node_t **args, int nargs) {
    for (int i = 0; i < nargs; i++) {
        if (i < sig->num_params && sig->param_is_proc[i]) {
            apple_push_proc_arg(cg, args[i]);
            continue;
        }
        bool is_var_arg = i < sig->num_params && sig->param_is_var[i];
        bool by_ref = ARG_BY_REF(cg, sig, i);
        int psize = i < sig->num_params ? sig->param_size[i] : 4;
        int pkind = i < sig->num_params ? sig->param_type_kind[i] : 0;
        bool is_byte_param = !is_var_arg && !by_ref && i < sig->num_params && sig->param_type[i] &&
            type_size(sig->param_type[i]) == 1 &&
            (pkind == TK_CHAR || pkind == TK_BOOLEAN || pkind == TK_ENUM || pkind == TK_BYTE ||
             pkind == TK_SUBRANGE);
        uint32_t at = cg->code_size;
        if (apple_push_small_aggregate(cg, sig, i, args[i])) {
            continue;
        } else if (is_var_arg || by_ref) {
            gen_lvalue_addr(cg, args[i]);
            emit_push_a0(cg, at);
        } else if (is_byte_param) {
            gen_expression(cg, args[i]);
            emit_push_d0(cg, at, 0x1F00);           /* MOVE.B D0,-(SP) */
        } else if (psize <= 2) {
            gen_expression(cg, args[i]);
            emit_push_d0(cg, at, 0x3F00);           /* MOVE.W D0,-(SP) */
        } else {
            gen_expression(cg, args[i]);
            if (expr_size(cg, args[i]) <= 2 && !rhs_has_wide_operand(cg, args[i]))
                emit_ext_l_d0(cg);
            emit_push_d0(cg, at, 0x2F00);           /* MOVE.L D0,-(SP) */
        }
    }
}

/* Apple ABI, Clascal: call a method. Apple's compiler (blockio's
 * `PasTerm.VGotoxy(x, y)`: MOVE.W D7,-(SP); MOVE.W D6,-(SP);
 * MOVE.L -$C4(A4),-(SP); JSR (A5); DC.W $0103) pushes the arguments, then
 * the object, and calls the dispatcher the system keeps at 0(A5); the word
 * after the JSR is the slice number and the method number, which the
 * dispatcher (%_MethodCall) reads through its return address. */
static void apple_gen_method_call(codegen_t *cg, ast_node_t *node) {
    ast_node_t *obj, **args;
    int nargs;
    if (!apple_method_call_parts(cg, node, &obj, &args, &nargs)) {
        cg_error(cg, node->line, "'%s' is not a method call", node->name);
        return;
    }
    cg_proc_sig_t *sig = apple_method_call_sig(cg, node, true);
    if (!sig) return;
    if (nargs != sig->num_params) {
        cg_error(cg, node->line, "method '%s' takes %d arguments, %d given", node->name, sig->num_params, nargs);
        return;
    }
    if (sig->method_number < 1 || sig->method_number > 255 || sig->method_level < 0 || sig->method_level > 255) {
        cg_error(cg, node->line, "method '%s' has no slot in its class's method tables", node->name);
        return;
    }
    apple_reserve_result(cg, sig, node->name);
    apple_push_args(cg, sig, args, nargs);
    uint32_t at = cg->code_size;
    gen_expression(cg, obj);
    emit_push_d0(cg, at, 0x2F00);                   /* MOVE.L D0,-(SP) — SELF */
    emit16(cg, 0x4E95);                             /* JSR (A5) */
    emit16(cg, (uint16_t)(sig->method_level << 8 | sig->method_number));
    cg->const_load_end = 0; cg->ext_l_end = 0;
    cg->peep_read_end = 0; cg->peep_adda_end = 0; cg->peep_scc_end = 0;
    apple_pop_result(cg, sig);
}

/* Is `n` a call of the built-in CONCAT or COPY (not a routine of that name)? */
static bool apple_is_string_builtin(codegen_t *cg, ast_node_t *n) {
    if (!cg->apple_abi || !n || n->type != AST_FUNC_CALL || strcmp(n->str_val, "METHOD") == 0 ||
        find_proc_sig(cg, n->name) || find_local(cg, n->name))
        return false;
    return (str_eq_nocase(n->name, "CONCAT") && strlen(n->name) == 6) ||
           (str_eq_nocase(n->name, "COPY") && strlen(n->name) == 4);
}

/* Evaluate CONCAT(...) or COPY(src, index, count) into a new 256-byte
 * temporary; returns its offset from apple_temp_reg(), 0 on error. */
static int apple_gen_string_temp(codegen_t *cg, ast_node_t *rhs) {
    bool cat = str_eq_nocase(rhs->name, "CONCAT");
    if (!cat && rhs->num_children != 3) {
        cg_error(cg, rhs->line, "COPY takes 3 arguments");
        return 0;
    }
    int temp = apple_alloc_temp(cg, 256, rhs->line);
    if (!temp) return 0;
    uint16_t pea = (uint16_t)(0x4868 | apple_temp_reg(cg));
    if (cat) {
        for (int i = 0; i < rhs->num_children; i++)
            if (!apple_push_string_addr(cg, rhs->children[i])) return 0;
        emit16(cg, pea); emit16(cg, (uint16_t)(int16_t)temp);      /* PEA temp(A6) */
        emit16(cg, 0x3F3C); emit16(cg, (uint16_t)rhs->num_children); /* MOVE.W #N,-(SP) */
        apple_jsr_runtime(cg, "%_CAT");
    } else {
        if (!apple_push_string_addr(cg, rhs->children[0])) return 0;
        apple_push_word(cg, rhs->children[1]);
        apple_push_word(cg, rhs->children[2]);
        emit16(cg, pea); emit16(cg, (uint16_t)(int16_t)temp);      /* PEA temp(A6) */
        apple_jsr_runtime(cg, "%_COPY");
    }
    return temp;
}

/* `s := CONCAT(...)` / `s := COPY(src, index, count)`: the runtime builds
 * the result in a frame temporary (the target may be one of the operands),
 * then the target takes it, cut to its declared length. */
static bool apple_gen_string_func_assign(codegen_t *cg, ast_node_t *lhs, ast_node_t *rhs) {
    if (!apple_is_string_builtin(cg, rhs)) return false;
    type_desc_t *lt = apple_expr_type(cg, lhs);
    if (!lt || lt->kind != TK_STRING || lt->max_length < 1) {
        cg_error(cg, rhs->line, "%s must be assigned to a string variable", rhs->name);
        return true;
    }
    int temp = apple_gen_string_temp(cg, rhs);
    if (!temp) return true;
    int reg = apple_temp_reg(cg);
    /* Never let the length byte exceed what the target can hold. */
    emit16(cg, (uint16_t)(0x0C28 | reg)); emit16(cg, (uint16_t)lt->max_length);
    emit16(cg, (uint16_t)(int16_t)temp);                            /* CMPI.B #max,temp(A6) */
    emit16(cg, 0x6306);                                             /* BLS.S over the clamp */
    emit16(cg, (uint16_t)(0x117C | reg << 9)); emit16(cg, (uint16_t)lt->max_length);
    emit16(cg, (uint16_t)(int16_t)temp);                            /* MOVE.B #max,temp(A6) */
    gen_lvalue_addr(cg, lhs);
    emit16(cg, (uint16_t)(0x43E8 | reg)); emit16(cg, (uint16_t)(int16_t)temp);  /* LEA temp(A6),A1 */
    emit16(cg, 0x303C); emit16(cg, (uint16_t)lt->max_length);       /* MOVE.W #max,D0 — max+1 bytes */
    emit16(cg, 0x10D9);                                             /* MOVE.B (A1)+,(A0)+ */
    emit16(cg, 0x51C8); emit16(cg, 0xFFFC);                         /* DBRA D0,loop */
    return true;
}

/* Apple ABI: the bit-packed array type `node` indexes into, or NULL. */
static type_desc_t *apple_bit_array(codegen_t *cg, ast_node_t *node) {
    if (!cg->apple_abi || !node || node->type != AST_ARRAY_ACCESS || node->num_children != 2) return NULL;
    type_desc_t *at = apple_expr_type(cg, node->children[0]);
    return (at && at->kind == TK_ARRAY && at->bit_packed) ? at : NULL;
}

/* Apple ABI: A0 := the bit array's address, D0 := zero-based bit index. */
static void apple_bit_array_operands(codegen_t *cg, ast_node_t *node, type_desc_t *at) {
    gen_lvalue_addr(cg, node->children[0]);
    emit16(cg, 0x2F08);                         /* MOVE.L A0,-(SP) */
    gen_expression(cg, node->children[1]);
    emit16(cg, 0x205F);                         /* MOVEA.L (SP)+,A0 */
    if (at->array_low != 0) {
        emit16(cg, 0x0440);                     /* SUBI.W #low,D0 */
        emit16(cg, (uint16_t)(int16_t)at->array_low);
    }
}

/* Apple ABI: D0 := element of a PACKED ARRAY OF BOOLEAN (0 or 1). */
static void apple_gen_bit_read(codegen_t *cg, ast_node_t *node, type_desc_t *at) {
    apple_bit_array_operands(cg, node, at);
    emit16(cg, 0x3200);                         /* MOVE.W D0,D1 */
    emit16(cg, 0xE649);                         /* LSR.W #3,D1 */
    emit16(cg, 0x0130); emit16(cg, 0x1000);     /* BTST D0,0(A0,D1.W) — bit number mod 8 */
    emit16(cg, 0x56C0);                         /* SNE D0 */
    emit16(cg, 0x4400);                         /* NEG.B D0 */
    emit16(cg, 0x4880);                         /* EXT.W D0 */
    emit_ext_l_d0(cg);                         /* EXT.L D0 */
    cg->peep_scc_end = cg->code_size;
    cg->peep_scc_opcode = 0x56C0;
}

/* Apple ABI: store D0's low bit into an element of a PACKED ARRAY OF
 * BOOLEAN, with the sequence Apple's compiler emits. */
static void apple_gen_bit_write(codegen_t *cg, ast_node_t *lhs, type_desc_t *at, ast_node_t *rhs) {
    gen_expression(cg, rhs);
    emit16(cg, 0x3F00);                         /* MOVE.W D0,-(SP) */
    apple_bit_array_operands(cg, lhs, at);
    emit16(cg, 0x321F);                         /* MOVE.W (SP)+,D1 */
    emit16(cg, 0x0241); emit16(cg, 0x0001);     /* ANDI.W #1,D1 */
    emit16(cg, 0x3400);                         /* MOVE.W D0,D2 */
    emit16(cg, 0x0242); emit16(cg, 0x0007);     /* ANDI.W #7,D2 */
    emit16(cg, 0xE648);                         /* LSR.W #3,D0 */
    emit16(cg, 0x41F0); emit16(cg, 0x0000);     /* LEA 0(A0,D0.W),A0 */
    emit16(cg, 0x70FE);                         /* MOVEQ #$FE,D0 */
    emit16(cg, 0xE538);                         /* ROL.B D2,D0 */
    emit16(cg, 0xE529);                         /* LSL.B D2,D1 */
    emit16(cg, 0xC110);                         /* AND.B D0,(A0) */
    emit16(cg, 0x8310);                         /* OR.B D1,(A0) */
}

/* Apple ABI: true when evaluating `n` leaves D2 alone: no calls and no
 * operators (both use D2 as scratch), only plain variable access. */
static bool apple_expr_keeps_d2(codegen_t *cg, ast_node_t *n) {
    if (!n) return true;
    switch (n->type) {
        case AST_INT_LITERAL:
        case AST_NIL_EXPR:
        case AST_STRING_LITERAL:
            return true;
        case AST_IDENT_EXPR: {
            if (find_local(cg, n->name)) return true;
            int widx = -1;
            if (cg->with_depth > 0 && with_lookup_field(cg, n->name, NULL, &widx) >= 0) {
                /* The field's record address is re-derived from the WITH's
                 * expression, under the scopes open at that WITH. */
                if (cg->with_stack[widx].temp_off) return true;
                int depth = cg->with_depth;
                cg->with_depth = widx;
                bool keeps = apple_expr_keeps_d2(cg, cg->with_stack[widx].record_expr);
                cg->with_depth = depth;
                return keeps;
            }
            return find_proc_sig(cg, n->name) == NULL;
        }
        case AST_FIELD_ACCESS:
        case AST_DEREF:
        case AST_ARRAY_ACCESS: {
            ast_node_t *mobj, **margs;
            int mnargs;
            if (apple_method_call_parts(cg, n, &mobj, &margs, &mnargs)) return false;
            for (int i = 0; i < n->num_children; i++)
                if (!apple_expr_keeps_d2(cg, n->children[i])) return false;
            return true;
        }
        default:
            return false;
    }
}

/* Apple ABI: does `body` assign `name`, use it as a FOR variable, or pass
 * it where the callee may write it (a VAR parameter, or an unknown callee)? */
static bool apple_body_changes(codegen_t *cg, ast_node_t *body, const char *name) {
    if (!body) return false;
    if ((body->type == AST_ASSIGN && body->num_children > 0 &&
         body->children[0]->type == AST_IDENT_EXPR && str_eq_nocase(body->children[0]->name, name)) ||
        (body->type == AST_FOR && str_eq_nocase(body->name, name)))
        return true;
    if (body->type == AST_ADDR_OF && body->num_children > 0 &&
        body->children[0]->type == AST_IDENT_EXPR && str_eq_nocase(body->children[0]->name, name))
        return true;
    if (body->type == AST_CALL || body->type == AST_FUNC_CALL) {
        bool method = strcmp(body->str_val, "METHOD") == 0;
        cg_proc_sig_t *sig = method ? NULL : find_proc_sig(cg, body->name);
        for (int i = 0; i < body->num_children; i++) {
            ast_node_t *a = body->children[i];
            if (a->type != AST_IDENT_EXPR || !str_eq_nocase(a->name, name)) continue;
            if (method) return true;  /* a method may take it as a VAR argument */
            if (sig ? (i < sig->num_params && sig->param_is_var[i])
                    : (str_eq_nocase(body->name, "NEW") || str_eq_nocase(body->name, "READ") ||
                       str_eq_nocase(body->name, "READLN")))
                return true;
        }
    }
    for (int i = 0; i < body->num_children; i++)
        if (apple_body_changes(cg, body->children[i], name)) return true;
    return false;
}

/* Apple ABI: does a WITH's record expression read a variable (or call a
 * function) whose value the body may change? Then its address must be
 * computed once, at the WITH, as Pascal requires. */
static bool apple_with_needs_temp(codegen_t *cg, ast_node_t *expr, ast_node_t *body) {
    if (!expr) return false;
    if (expr->type == AST_FUNC_CALL) return true;
    if (expr->type == AST_FIELD_ACCESS) {
        ast_node_t *mobj, **margs;
        int mnargs;
        if (apple_method_call_parts(cg, expr, &mobj, &margs, &mnargs)) return true;
    }
    if (expr->type == AST_IDENT_EXPR) {
        cg_symbol_t *sym = find_symbol_any(cg, expr->name);
        if (find_proc_sig(cg, expr->name) && !find_local(cg, expr->name)) return true;
        if ((!sym || !sym->is_const) && apple_body_changes(cg, body, expr->name)) return true;
    }
    for (int i = 0; i < expr->num_children; i++)
        if (apple_with_needs_temp(cg, expr->children[i], body)) return true;
    return false;
}

/* Apple ABI: note the calls `n` makes: `*any` for a call of any routine,
 * `*nested` for one that can reach the current procedure's own locals (a
 * nested routine, a procedural parameter, a method). */
static void apple_scan_calls(codegen_t *cg, ast_node_t *n, bool *any, bool *nested) {
    if (!n) return;
    ast_node_t *mobj, **margs;
    int mnargs;
    if (n->type == AST_FIELD_ACCESS && apple_method_call_parts(cg, n, &mobj, &margs, &mnargs)) {
        *any = *nested = true;
    } else if ((n->type == AST_CALL || n->type == AST_FUNC_CALL) && strcmp(n->str_val, "METHOD") == 0) {
        *any = *nested = true;
    } else if (n->type == AST_CALL || n->type == AST_FUNC_CALL || n->type == AST_IDENT_EXPR) {
        cg_proc_sig_t *sig = find_proc_sig(cg, n->name);
        if (sig && (sig->is_proc_param || !find_local(cg, n->name))) {
            *any = true;
            if (sig->owner_scope || sig->is_proc_param) *nested = true;
        }
    }
    for (int i = 0; i < n->num_children; i++) apple_scan_calls(cg, n->children[i], any, nested);
}

/* Is `n` storage only the current procedure's own code (and routines
 * nested in it) can write: a local of this frame, or a part of one? */
static bool apple_storage_private(codegen_t *cg, ast_node_t *n) {
    if (n->type == AST_IDENT_EXPR) {
        cg_symbol_t *loc = find_local(cg, n->name);
        return loc && find_local_depth(cg, n->name) == 0 && !loc->is_var_param && !loc->value_copy_from;
    }
    if ((n->type == AST_FIELD_ACCESS || n->type == AST_ARRAY_ACCESS) && n->num_children > 0)
        return apple_storage_private(cg, n->children[0]);
    return false;
}

/* Apple ABI: can a routine the WITH body calls change a value the record
 * expression `n` reads (an index, a pointer it follows)? The shell's
 * `with CMDlist[i] do ... MouseState(...)` is the case: MouseState assigns
 * i. `value` is false where only the address of `n` is taken. */
static bool apple_with_reads_volatile(codegen_t *cg, ast_node_t *n, bool value, bool any, bool nested) {
    if (!n || !any) return false;
    switch (n->type) {
        case AST_INT_LITERAL:
        case AST_NIL_EXPR:
        case AST_STRING_LITERAL:
            return false;
        case AST_IDENT_EXPR: {
            if (!value) return false;
            /* A field of an enclosing WITH's record is memory anyone may write. */
            if (!find_local(cg, n->name) && cg->with_depth > 0 && with_lookup_field(cg, n->name, NULL, NULL) >= 0)
                return true;
            cg_symbol_t *sym = find_symbol_any(cg, n->name);
            if (!sym || sym->is_const) return false;
            return apple_storage_private(cg, n) ? nested : true;
        }
        case AST_DEREF:
            return n->num_children > 0 && apple_with_reads_volatile(cg, n->children[0], true, any, nested);
        case AST_FIELD_ACCESS:
        case AST_ARRAY_ACCESS:
            if (n->num_children == 0) return false;
            if (value && (nested || !apple_storage_private(cg, n))) return true;
            if (apple_with_reads_volatile(cg, n->children[0], false, any, nested)) return true;
            for (int i = 1; i < n->num_children; i++)
                if (apple_with_reads_volatile(cg, n->children[i], true, any, nested)) return true;
            return false;
        default:
            for (int i = 0; i < n->num_children; i++)
                if (apple_with_reads_volatile(cg, n->children[i], true, any, nested)) return true;
            return false;
    }
}

/* Apple ABI: true when the FOR fast path's `MOVE D0,d(A6)` really addresses
 * the loop variable: a word or long in the current procedure's own frame. */
static bool apple_for_var_is_simple(codegen_t *cg, const char *name, cg_symbol_t *var) {
    if (!var || var->is_global || var->is_const || var->is_var_param) return false;
    if (find_local_depth(cg, name) != 0) return false;
    if (cg->with_depth > 0 && with_lookup_field(cg, name, NULL, NULL) >= 0) return false;
    int sz = type_load_size(var->type);
    return sz == 2 || sz == 4;
}

/* Apple ABI FOR loop for any other loop variable (global, VAR parameter,
 * enclosing procedure's local, byte-sized). Tests for the limit before
 * stepping, so a byte variable may run to the end of its range. */
static void apple_gen_for_general(codegen_t *cg, ast_node_t *node) {
    ast_node_t id;
    memset(&id, 0, sizeof(id));
    id.type = AST_IDENT_EXPR;
    id.line = node->line;
    strncpy(id.name, node->name, sizeof(id.name) - 1);
    int vsz = expr_size(cg, &id);
    if (vsz != 1 && vsz != 2 && vsz != 4) {
        cg_error(cg, node->line, "FOR variable '%s' has unsupported size %d", node->name, vsz);
        return;
    }
    bool is_long = (vsz == 4);
    int tmp = is_long ? 4 : 2;

    gen_expression(cg, node->children[0]);
    emit16(cg, is_long ? 0x2F00 : 0x3F00);          /* MOVE D0,-(SP) */
    gen_lvalue_addr(cg, &id);
    emit16(cg, is_long ? 0x201F : 0x301F);          /* MOVE (SP)+,D0 */
    emit_write_d0_to_a0(cg, vsz);

    gen_expression(cg, node->children[1]);
    if (is_long && expr_size(cg, node->children[1]) <= 2 &&
        !rhs_has_wide_operand(cg, node->children[1]))
        emit_ext_l_d0(cg);                         /* EXT.L D0 */
    emit16(cg, is_long ? 0x2F00 : 0x3F00);          /* MOVE D0,-(SP) — the limit */
    cg->apple_sp_temp += tmp;

    gen_expression(cg, &id);
    emit16(cg, is_long ? 0x2217 : 0x3217);          /* MOVE (SP),D1 */
    emit16(cg, is_long ? 0xB081 : 0xB041);          /* CMP D1,D0 */
    emit16(cg, node->int_val > 0 ? 0x6E00 : 0x6D00);/* BGT.W / BLT.W end */
    uint32_t skip_pos = cg->code_size;
    emit16(cg, 0);

    uint32_t body_top = cg->code_size;
    gen_statement(cg, node->children[2]);

    gen_expression(cg, &id);
    emit16(cg, is_long ? 0x2217 : 0x3217);          /* MOVE (SP),D1 */
    emit16(cg, is_long ? 0xB081 : 0xB041);          /* CMP D1,D0 */
    emit16(cg, 0x6700);                             /* BEQ.W end */
    uint32_t done_pos = cg->code_size;
    emit16(cg, 0);
    gen_lvalue_addr(cg, &id);
    uint16_t step = (node->int_val > 0) ? 0x5210 : 0x5310;  /* ADDQ/SUBQ.B #1,(A0) */
    emit16(cg, (uint16_t)(step | (vsz == 4 ? 0x80 : vsz == 2 ? 0x40 : 0)));
    emit16(cg, 0x6000);                             /* BRA.W body_top */
    emit16(cg, 0);
    patch_pc16(cg, cg->code_size - 2, body_top, node->line);

    patch_pc16(cg, skip_pos, cg->code_size, node->line);
    patch_pc16(cg, done_pos, cg->code_size, node->line);
    emit16(cg, is_long ? 0x588F : 0x544F);          /* ADDQ #4/#2,SP */
    cg->apple_sp_temp -= tmp;
}

/* Apple ABI: `s := [constants]` for a set of more than 32 elements. The
 * constant sits in the code and is copied in, as Apple's compiler does
 * (CiTranslate: LEA charEuropean,A0; LEA const(PC),A1; MOVEQ #8,D0;
 * MOVE.L (A1)+,(A0)+ ...). Element e is bit e mod 8 of the byte e div 8
 * back from the last. Returns false if the statement is not that. */
static bool apple_gen_large_set_assign(codegen_t *cg, ast_node_t *lhs, ast_node_t *rhs) {
    if (!cg->apple_abi) return false;
    type_desc_t *lt = apple_expr_type(cg, lhs);
    if (!lt || lt->kind != TK_SET || lt->size <= 4) return false;
    if (rhs->type != AST_SET_EXPR) {
        type_desc_t *rt = apple_expr_type(cg, rhs);
        if (rt && rt->kind == TK_SET && rt->size == lt->size &&
            (rhs->type == AST_IDENT_EXPR || rhs->type == AST_FIELD_ACCESS || rhs->type == AST_DEREF ||
             rhs->type == AST_ARRAY_ACCESS))
            return false;                           /* a plain copy of another set */
        cg_error(cg, rhs->line, "this expression on sets of more than 32 elements is not supported under the Apple ABI");
        return true;
    }
    uint8_t bytes[256];
    if (lt->size > (int)sizeof(bytes) || (lt->size & 1)) {
        cg_error(cg, rhs->line, "set of %d bytes is not supported", lt->size);
        return true;
    }
    memset(bytes, 0, sizeof(bytes));
    for (int i = 0; i < rhs->num_children; i++) {
        ast_node_t *e = rhs->children[i];
        bool is_range = e->type == AST_SET_RANGE;
        long lo = 0, hi = 0;
        bool ok = apple_const_eval(cg, is_range ? e->children[0] : e, &lo);
        if (ok && is_range) ok = apple_const_eval(cg, e->children[1], &hi);
        if (!ok) {
            cg_error(cg, rhs->line, "a set constructor of more than 32 elements must be constant under the Apple ABI");
            return true;
        }
        if (!is_range) hi = lo;
        if (lo < 0 || hi >= lt->size * 8) {
            cg_error(cg, rhs->line, "set element %ld is outside the set's range", lo < 0 ? lo : hi);
            return true;
        }
        for (long b = lo; b <= hi; b++) bytes[lt->size - 1 - b / 8] |= (uint8_t)(1 << (b % 8));
    }
    gen_lvalue_addr(cg, lhs);
    emit16(cg, 0x43FA); emit16(cg, 6);              /* LEA const(PC),A1 */
    emit16(cg, 0x6000); emit16(cg, (uint16_t)(lt->size + 2));  /* BRA.W over the constant */
    for (int i = 0; i < lt->size; i++) emit8(cg, bytes[i]);
    emit16(cg, (uint16_t)(0x7000 | (lt->size / 2 - 1)));       /* MOVEQ #words-1,D0 */
    emit16(cg, 0x30D9);                             /* MOVE.W (A1)+,(A0)+ */
    emit16(cg, 0x51C8); emit16(cg, 0xFFFC);         /* DBRA D0,loop */
    cg->const_load_end = 0; cg->ext_l_end = 0;
    cg->peep_read_end = 0; cg->peep_adda_end = 0; cg->peep_scc_end = 0;
    return true;
}

static void gen_statement(codegen_t *cg, ast_node_t *node) {
    if (!node) return;

    switch (node->type) {
        case AST_EMPTY:
            break;

        case AST_BLOCK:
            for (int i = 0; i < node->num_children; i++) {
                gen_statement(cg, node->children[i]);
                align_code(cg);  /* Ensure even PC after every statement */
            }
            break;

        case AST_ASSIGN: {
            {
                type_desc_t *bat = apple_bit_array(cg, node->children[0]);
                if (bat) {
                    apple_gen_bit_write(cg, node->children[0], bat, node->children[1]);
                    break;
                }
                if (apple_gen_string_func_assign(cg, node->children[0], node->children[1])) break;
                if (apple_gen_large_set_assign(cg, node->children[0], node->children[1])) break;
            }
            /* P90: aggregate assignment (record/array). LHS and RHS are both
             * structured and exceed 4 bytes — emit a byte-copy loop instead
             * of the scalar-assignment path (which would truncate to a
             * single MOVE.W). Without this, `mypmem := pmptr^` in FIND_PM_IDS
             * copies only 2 bytes of the 64-byte pmemrec, and
             * `booter[i] := booter[devcd]` in INIT_BOOT_CDS leaves for_pos[2]
             * and for_pos[3] uninitialized — so the match loop compares
             * against garbage and foundall stays false. */
            {
                ast_node_t *lhs_a = node->children[0];
                ast_node_t *rhs_a = node->children[1];
                int lhs_type_sz = expr_size(cg, lhs_a);
                int rhs_type_sz = expr_size(cg, rhs_a);
                /* P128i: use destination size (LHS) as the copy count. Apple
                 * Pascal string assignment with different declared max lengths
                 * (e.g. `name: e_name (33 B) := volPath: pathname (256 B)`)
                 * must truncate the source to fit the destination — NOT
                 * copy the larger source size past the destination bounds.
                 * The old MAX rule smashed the stack frame header (saved-A6
                 * and return-PC slots) of the enclosing procedure whenever
                 * a larger string was assigned to a smaller one (ReadDir's
                 * `name := volPath` corrupted its own return address).
                 * Pure MIN broke unrelated assignments where expr_size
                 * under-reports RHS size due to type-resolution misses, so
                 * stick with LHS: always safe for the destination and
                 * preserves record/same-size-array semantics (where LHS ==
                 * RHS size). When LHS > RHS, we read some trailing bytes
                 * past the source's declared end but stay inside the dest —
                 * not crashy (cf. MAX's stack-smash failure mode). */
                int agg_sz = lhs_type_sz;
                if (agg_sz < rhs_type_sz && rhs_type_sz > 4) {
                    /* Keep the old larger size IF LHS looks under-resolved
                     * (<=4 bytes, i.e. default fallback) AND RHS is a clear
                     * structured type. This handles codegen corner cases
                     * where expr_size(LHS) falls through to the default 2. */
                    if (lhs_type_sz <= 4) agg_sz = rhs_type_sz;
                }
                /* A short string (string[2] is 4 bytes) is still copied, never moved as a scalar. */
                bool short_string = false;
                if (cg->apple_abi && agg_sz <= 4) {
                    type_desc_t *lt = apple_expr_type(cg, lhs_a);
                    short_string = lt && lt->kind == TK_STRING && lt->size >= 2;
                    if (short_string) agg_sz = lt->size;
                }
                bool is_aggregate = agg_sz > 4 || short_string;
                if (cg->apple_abi && is_aggregate) {
                    /* A string assignment moves no more than the source
                     * holds: Apple's shell copies 34 bytes for `fname :=
                     * defaultname` (string[255] := string[32]) and 8 for
                     * `prefix := 'shell.'`. Reading a whole target's worth
                     * from a literal can run off the end of its segment. */
                    type_desc_t *lt = apple_expr_type(cg, lhs_a);
                    if (lt && lt->kind == TK_STRING && rhs_a->type == AST_STRING_LITERAL) {
                        int n = (int)strlen(rhs_a->str_val);
                        if (n > lt->max_length)
                            cg_error(cg, node->line, "a %d-character literal does not fit a string[%d]", n, lt->max_length);
                        else
                            agg_sz = n + 1;
                    } else if (lt && lt->kind == TK_STRING) {
                        type_desc_t *rt = apple_expr_type(cg, rhs_a);
                        if (rt && rt->kind == TK_STRING && rt->size >= 2 && rt->size < agg_sz) agg_sz = rt->size;
                    }
                }
                if (is_aggregate) {
                    /* Compute LHS address on stack. */
                    gen_lvalue_addr(cg, lhs_a);
                    emit16(cg, 0x2F08);  /* MOVE.L A0,-(SP) */
                    /* RHS address into A0 — AST_DEREF uses the evaluated
                     * pointer, AST_STRING_LITERAL and any address-returning
                     * expression run as a value expression and move D0→A0,
                     * otherwise use lvalue_addr.
                     * P99: without the STRING_LITERAL branch, gen_lvalue_addr
                     * did nothing (no case for literals) and A0 kept its LHS
                     * value, so aggregate assignments like
                     * `devname := 'BITBKT'` silently copied the LHS onto
                     * itself. That left the BITBKT devrec's devname empty —
                     * FIND_EMPTYSLOT then couldn't find any BITBKT slot and
                     * MAKE_BUILTIN fired 10758 (cdtoomany). */
                    if (rhs_a->type == AST_DEREF && rhs_a->num_children > 0) {
                        gen_ptr_expression(cg, rhs_a->children[0]);
                        emit16(cg, 0x2040);  /* MOVEA.L D0,A0 */
                    } else if (rhs_a->type == AST_STRING_LITERAL) {
                        gen_string_literal_addr(cg, rhs_a);
                        emit16(cg, 0x2040);  /* MOVEA.L D0,A0 */
                        type_desc_t *dt = cg->apple_abi ? apple_expr_type(cg, lhs_a) : NULL;
                        if (dt && dt->kind != TK_STRING) {
                            /* A PACKED ARRAY OF CHAR has no length byte. */
                            if (dt->kind != TK_ARRAY || (int)strlen(rhs_a->str_val) != dt->size)
                                cg_error(cg, node->line, "a literal assigned to an array must have exactly its %d characters", dt->size);
                            emit16(cg, 0x5288);  /* ADDQ.L #1,A0 */
                        }
                    } else {
                        gen_lvalue_addr(cg, rhs_a);
                    }
                    emit16(cg, 0x225F);  /* MOVEA.L (SP)+,A1  (LHS addr) */
                    /* MOVE.W #(agg_sz - 1),D0 */
                    emit16(cg, 0x303C);
                    emit16(cg, (uint16_t)(agg_sz - 1));
                    uint32_t loop_pc = cg->code_size;
                    emit16(cg, 0x12D8);  /* MOVE.B (A0)+,(A1)+ */
                    emit16(cg, 0x51C8);  /* DBRA D0,<offset> */
                    /* DBRA displacement is relative to the displacement
                     * word's address (= cg->code_size immediately after the
                     * opcode emit). target = disp_addr + displacement. */
                    int32_t rel = (int32_t)loop_pc - (int32_t)cg->code_size;
                    emit16(cg, (uint16_t)(int16_t)rel);
                    break;
                }
            }
            /* Evaluate RHS into D0. P128h: if LHS resolves to a char-sized
             * target (1 byte), enable char_literal_context so a 1-char
             * string-literal RHS compiles to MOVEQ #ch,D0 (value) instead
             * of a string-pointer. Fixes `delimiter := ' '` (Gobble) and
             * every similar char-var assignment. */
            {
                int lhs_byte_sz = expr_size(cg, node->children[0]);
                if (lhs_byte_sz == 1) cg->char_literal_context = true;
            }
            int rhs_sz = expr_size(cg, node->children[1]);
            gen_expression(cg, node->children[1]);
            cg->char_literal_context = false;
            /* Post-hoc: if the generated code ends with a 32-bit producer
             * (MOVE.L A0,D0, MOVE.L #imm,D0, MOVE.L disp(An),D0, etc.),
             * ensure the store uses 4 bytes even if expr_size missed it. */
            /* Apple ABI: expr_size() is authoritative; guessing from the last
             * emitted bytes (and the MOVE.W→MOVE.L patch below, which reads
             * past a 2-byte field) is the legacy compiler's crutch. */
            if (!cg->apple_abi && rhs_sz < 4 && cg->code_size >= 2) {
                uint16_t last_op = (cg->code[cg->code_size - 2] << 8) | cg->code[cg->code_size - 1];
                /* Check for common MOVE.L ?,D0 patterns (opword 0x2xxx) */
                if ((last_op & 0xF1C0) == 0x2000 ||   /* MOVE.L <ea>,D0 */
                    last_op == 0x2008 ||                /* MOVE.L A0,D0 */
                    last_op == 0x201F)                  /* MOVE.L (SP)+,D0 */
                    rhs_sz = 4;
                /* Also check 4 bytes back for MOVE.L with displacement */
                if (rhs_sz < 4 && cg->code_size >= 4) {
                    uint16_t prev_op = (cg->code[cg->code_size - 4] << 8) | cg->code[cg->code_size - 3];
                    if (prev_op == 0x202E || /* MOVE.L disp(A6),D0 */
                        prev_op == 0x202D || /* MOVE.L disp(A5),D0 */
                        prev_op == 0x2028 || /* MOVE.L disp(A0),D0 */
                        prev_op == 0x2010 || /* MOVE.L (A0),D0 */
                        prev_op == 0x203C)   /* MOVE.L #imm,D0 */
                        rhs_sz = 4;
                }
            }
            /* P3 post-hoc: if the LHS is pointer-sized (4 bytes) but the RHS
             * emitted MOVE.W (A0),D0 or MOVE.W disp(An),D0, patch it to
             * MOVE.L. This handles ptr := ptr^.field where the field type
             * couldn't be resolved through the type chain. Note: this does
             * NOT apply to TK_INTEGER params at positive frame offsets —
             * those emit MOVE.W + EXT.L at the load site (see P91 in the
             * AST_IDENT_EXPR load path) so they already present a 32-bit
             * D0 here and the MOVE.L-detector at the earlier post-hoc
             * bumps rhs_sz to 4. */
            {
                ast_node_t *lhs = node->children[0];
                int lhs_sz = expr_size(cg, lhs);
                /* Also check direct type_load_size for LHS ident */
                if (lhs_sz < 4 && lhs->type == AST_IDENT_EXPR) {
                    cg_symbol_t *ls = find_symbol_any(cg, lhs->name);
                    if (ls && ls->type) {
                        int tls = type_load_size(ls->type);
                        if (tls > lhs_sz) lhs_sz = tls;
                    }
                }
                if (!cg->apple_abi && lhs_sz >= 4 && rhs_sz < 4 && cg->code_size >= 2) {
                    uint16_t last_op = (cg->code[cg->code_size - 2] << 8) | cg->code[cg->code_size - 1];
                    if (last_op == 0x3010 ||  /* MOVE.W (A0),D0 */
                        last_op == 0x3018) {  /* MOVE.W (A0)+,D0 */
                        cg->code[cg->code_size - 2] = 0x20;  /* → MOVE.L */
                        rhs_sz = 4;
                    }
                }
                if (!cg->apple_abi && lhs_sz >= 4 && rhs_sz < 4 && cg->code_size >= 4) {
                    uint16_t prev_op = (cg->code[cg->code_size - 4] << 8) | cg->code[cg->code_size - 3];
                    if (prev_op == 0x3028 || /* MOVE.W disp(A0),D0 */
                        prev_op == 0x302E || /* MOVE.W disp(A6),D0 */
                        prev_op == 0x302D) { /* MOVE.W disp(A5),D0 */
                        cg->code[cg->code_size - 4] = 0x20;  /* → MOVE.L */
                        rhs_sz = 4;
                    }
                }
            }
            /* Store to LHS — use the larger of target type size and RHS
             * expression size to avoid truncating pointer/longint values
             * when the target type descriptor has incorrect size info. */
            ast_node_t *lhs = node->children[0];
            cg_symbol_t *sym = NULL;
            /* Check if LHS is a WITH field before normal lookup */
            if (lhs->type == AST_IDENT_EXPR && cg->with_depth > 0) {
                type_desc_t *wrt = NULL;
                int widx = -1;
                int fld = with_lookup_field(cg, lhs->name, &wrt, &widx);
                if (fld >= 0 && wrt) {
                    /* P87d: bit-packed WITH field write. Emit read-modify-
                     * write so we don't clobber neighboring bits (e.g.
                     * assigning NormCont must leave BootVol intact). */
                    int fbw = wrt->fields[fld].bit_width;
                    if (fbw > 0) {
                        emit16(cg, 0x3F00);  /* MOVE.W D0,-(SP) */
                        gen_with_base(cg, widx);
                        int foff = wrt->fields[fld].offset;
                        if (foff != 0) {
                            emit16(cg, 0xD0FC);
                            emit16(cg, (uint16_t)(int16_t)foff);
                            cg->peep_adda_end = cg->code_size;
                        }
                        emit_write_d0_to_a0_bit(cg, wrt->fields[fld].bit_offset, fbw);
                        break;
                    }
                    /* WITH field assignment: save RHS, load base, add offset, store */
                    int fsz = type_load_size(wrt->fields[fld].type);
                    if (fsz > 4) fsz = 4;
                    /* Only widen store for pointer/longint fields — widening
                     * int2 fields with MOVE.L overwrites adjacent record fields. */
                    if (rhs_sz > fsz && wrt->fields[fld].type &&
                        (wrt->fields[fld].type->kind == TK_POINTER ||
                         (wrt->fields[fld].type->kind == TK_LONGINT && fsz < 4)))
                        fsz = rhs_sz;
                    /* Widen narrow RHS to match a longint/pointer field so the
                     * upper 16 bits of D0 aren't stale scratch. Mirrors ORD4. */
                    if (fsz == 4 && rhs_sz < 4 && wrt->fields[fld].type &&
                        (wrt->fields[fld].type->kind == TK_LONGINT ||
                         wrt->fields[fld].type->kind == TK_POINTER) &&
                        !rhs_has_wide_operand(cg, node->children[1])) {
                        emit_ext_l_d0(cg);  /* EXT.L D0 */
                    }
                    uint32_t push_at = cg->code_size;
                    if (fsz == 4) {
                        emit16(cg, 0x2F00);  /* MOVE.L D0,-(SP) save RHS */
                    } else {
                        emit16(cg, 0x3F00);  /* MOVE.W D0,-(SP) save RHS */
                    }
                    gen_with_base(cg, widx);
                    int foff = wrt->fields[fld].offset;
                    if (foff != 0) {
                        emit16(cg, 0xD0FC);  /* ADDA.W #offset,A0 */
                        emit16(cg, (uint16_t)(int16_t)foff);
                        cg->peep_adda_end = cg->code_size;
                    }
                    if (!peep_drop_saved_d0(cg, push_at))
                        emit16(cg, fsz == 4 ? 0x201F : 0x301F);  /* MOVE (SP)+,D0 */
                    emit_write_d0_to_a0(cg, fsz);
                    break;  /* Done with this assignment */
                }
            }
            if (lhs->type == AST_IDENT_EXPR)
                sym = find_symbol_any(cg, lhs->name);
            if (sym) {
                if (sym->is_param && sym->is_var_param) {
                    int sz = type_load_size(sym->type);
                    if (sz > 4) sz = 4;
                    /* Only widen for pointer/longint — same guard as global store */
                    if (rhs_sz > sz && sym->type &&
                        (sym->type->kind == TK_POINTER ||
                         (sym->type->kind == TK_LONGINT && sz < 4)))
                        sz = rhs_sz;
                    /* Narrow RHS → wide longint/pointer LHS: sign-extend to
                     * prevent stale upper word. P77: skip if RHS already 32-bit. */
                    if (sz == 4 && rhs_sz < 4 && sym->type &&
                        (sym->type->kind == TK_LONGINT ||
                         sym->type->kind == TK_POINTER) &&
                        !rhs_has_wide_operand(cg, node->children[1])) {
                        emit_ext_l_d0(cg);  /* EXT.L D0 */
                    }
                    int depth = find_local_depth(cg, lhs->name);
                    if (depth > 0) {
                        emit16(cg, 0x2200);  /* MOVE.L D0,D1 — save value */
                        emit_frame_access(cg, depth);  /* parent FP → A0 */
                        emit16(cg, 0x2068);  /* MOVEA.L offset(A0),A0 */
                        emit16(cg, (uint16_t)(int16_t)sym->offset);
                        emit_write_d1_to_a0(cg, sz);
                    } else {
                        emit16(cg, 0x206E);  /* MOVEA.L offset(A6),A0 */
                        emit16(cg, (uint16_t)(int16_t)sym->offset);
                        emit_write_d0_to_a0(cg, sz);
                    }
                } else if (sym->is_param || !sym->is_global) {
                    int depth = find_local_depth(cg, lhs->name);
                    int sz = type_load_size(sym->type);
                    /* Clamp to a valid MOVE size (1, 2, or 4). Large types
                     * (strings, records) would need block copy; for now use 4
                     * which is the widest single MOVE can transfer. */
                    if (sz > 4) sz = 4;
                    /* Only widen for pointer-typed LHS */
                    if (rhs_sz > sz && sym->type &&
                        (sym->type->kind == TK_POINTER ||
                         (sym->type->kind == TK_LONGINT && sz < 4)))
                        sz = rhs_sz;
                    /* Narrow RHS → wide longint/pointer LHS: sign-extend.
                     * P77: skip if RHS already 32-bit. */
                    if (sz == 4 && rhs_sz < 4 && sym->type &&
                        (sym->type->kind == TK_LONGINT ||
                         sym->type->kind == TK_POINTER) &&
                        !rhs_has_wide_operand(cg, node->children[1])) {
                        emit_ext_l_d0(cg);  /* EXT.L D0 */
                    }
                    if (depth > 0) {
                        /* Outer scope: save D0, get frame, write via A0 */
                        emit16(cg, 0x2200);  /* MOVE.L D0,D1 — save value */
                        emit_frame_access(cg, depth);
                        if (sz == 4)      emit16(cg, 0x2141);  /* MOVE.L D1,offset(A0) */
                        else if (sz == 1) emit16(cg, 0x1141);  /* MOVE.B D1,offset(A0) */
                        else              emit16(cg, 0x3141);  /* MOVE.W D1,offset(A0) */
                    } else if (apple_take_zero_load(cg)) {
                        emit16(cg, sz == 4 ? 0x42AE : sz == 1 ? 0x422E : 0x426E);  /* CLR offset(A6) */
                    } else {
                        if (sz == 4)      emit16(cg, 0x2D40);  /* MOVE.L D0,offset(A6) */
                        else if (sz == 1) emit16(cg, 0x1D40);  /* MOVE.B D0,offset(A6) */
                        else              emit16(cg, 0x3D40);  /* MOVE.W D0,offset(A6) */
                    }
                    emit16(cg, (uint16_t)(int16_t)sym->offset);
                } else {
                    int sz = type_load_size(sym->type);
                    if (sz > 4) sz = 4;
                    /* Only widen store for pointer-typed LHS to prevent pointer
                     * truncation. Non-pointer variables (int2, boolean, etc.)
                     * must use their declared size — widening overwrites adjacent
                     * globals in the shared A5 data area. */
                    if (rhs_sz > sz && sym->type &&
                        (sym->type->kind == TK_POINTER ||
                         (sym->type->kind == TK_LONGINT && sz < 4)))
                        sz = rhs_sz;
                    /* Narrow RHS → wide longint/pointer global: sign-extend.
                     * P77: skip if RHS already 32-bit. */
                    if (sz == 4 && rhs_sz < 4 && sym->type &&
                        (sym->type->kind == TK_LONGINT ||
                         sym->type->kind == TK_POINTER) &&
                        !rhs_has_wide_operand(cg, node->children[1])) {
                        emit_ext_l_d0(cg);  /* EXT.L D0 */
                    }
                    if (sym->iu_number) {
                        bool zero = apple_take_zero_load(cg);
                        emit_iu_base(cg, sym->iu_number);
                        if (zero) emit16(cg, sz == 4 ? 0x42A8 : sz == 1 ? 0x4228 : 0x4268);  /* CLR offset(A0) */
                        else emit16(cg, sz == 4 ? 0x2140 : sz == 1 ? 0x1140 : 0x3140);       /* MOVE D0,offset(A0) */
                    } else
                    if (apple_take_zero_load(cg))
                        emit16(cg, sz == 4 ? 0x42AD : sz == 1 ? 0x422D : 0x426D);  /* CLR offset(A5) */
                    else if (sz == 4) emit16(cg, 0x2B40);
                    else if (sz == 1) emit16(cg, 0x1B40);
                    else emit16(cg, 0x3B40);  /* MOVE.W D0,offset(A5) */
                    emit16(cg, (uint16_t)(int16_t)sym->offset);
                }
            } else if (lhs->type == AST_ARRAY_ACCESS || lhs->type == AST_FIELD_ACCESS || lhs->type == AST_DEREF) {
                /* P87d: bit-packed FIELD_ACCESS write. Emit a read-modify-
                 * write that leaves neighbor bits intact. */
                if (lhs->type == AST_FIELD_ACCESS && lhs->num_children > 0) {
                    int bit_off = 0, bit_w = 0;
                    if (lvalue_field_info_full(cg, lhs->children[0], lhs->name,
                                               NULL, NULL, &bit_off, &bit_w) &&
                        bit_w > 0) {
                        emit16(cg, 0x3F00);          /* MOVE.W D0,-(SP) */
                        gen_lvalue_addr(cg, lhs);
                        emit_write_d0_to_a0_bit(cg, bit_off, bit_w);
                        break;
                    }
                }
                /* Complex LHS: size-aware save/restore/store.
                 * expr_size already returns 4 for pointer/longint via type_load_size,
                 * so no unconditional widening — that overwrites adjacent fields. */
                int sz = expr_size(cg, lhs);
                if (sz > 4) sz = 4;
                /* Narrow RHS → wide longint/pointer target via field/array:
                 * the element type drives sz, so when sz=4 but rhs_sz<4 and
                 * the load was MOVE.W, the upper word of D0 is stale. EXT.L
                 * sign-extends to a proper 32-bit value. */
                /* P54: skip EXT.L if RHS computes from a function whose
                 * return type might be 4 bytes. expr_size's default of 2
                 * for unresolved-type FUNC_CALLs mis-classifies pointer
                 * returns; EXT.L would then zero the upper word of a
                 * legitimate 32-bit pointer result (e.g. `MMU_Base(x) +
                 * Sizeof(y)` where MMU_Base returns absptr). Conservatively
                 * preserve the full longword when we see a func call in
                 * the RHS subtree. */
                bool rhs_has_funcall = false;
                {
                    ast_node_t *rhs_root = node->children[1];
                    ast_node_t *stk[16]; int stki = 0;
                    if (rhs_root) stk[stki++] = rhs_root;
                    while (stki && !rhs_has_funcall) {
                        ast_node_t *nd = stk[--stki];
                        if (nd->type == AST_FUNC_CALL) { rhs_has_funcall = true; break; }
                        for (int i = 0; i < nd->num_children && stki < 16; i++)
                            if (nd->children[i]) stk[stki++] = nd->children[i];
                    }
                }
                if (sz == 4 && rhs_sz < 4 && !rhs_has_funcall &&
                    !rhs_has_wide_operand(cg, node->children[1])) {
                    emit_ext_l_d0(cg);  /* EXT.L D0 */
                }
                uint8_t const_load[6];
                uint32_t const_len = 0;
                if (cg->apple_abi && cg->const_load_end != 0 && cg->const_load_end == cg->code_size &&
                    cg->code_size - cg->const_load_at <= sizeof(const_load)) {
                    /* A constant needs no saving: load it after the address. */
                    const_len = cg->code_size - cg->const_load_at;
                    memcpy(const_load, &cg->code[cg->const_load_at], const_len);
                    cg->code_size = cg->const_load_at;
                    cg->const_load_end = 0; cg->ext_l_end = 0;
                    cg->peep_read_end = 0;
                    cg->peep_adda_end = 0;
                    cg->peep_scc_end = 0;
                }
                if (const_len > 0) {
                    gen_lvalue_addr(cg, lhs);
                    for (uint32_t k = 0; k < const_len; k += 2)
                        emit16(cg, (uint16_t)((const_load[k] << 8) | const_load[k + 1]));
                } else if (sz == 4) {
                    uint32_t push_at = cg->code_size;
                    emit16(cg, 0x2F00);  /* MOVE.L D0,-(SP) */
                    gen_lvalue_addr(cg, lhs);
                    if (!peep_drop_saved_d0(cg, push_at))
                        emit16(cg, 0x201F);  /* MOVE.L (SP)+,D0 */
                } else {
                    uint32_t push_at = cg->code_size;
                    emit16(cg, 0x3F00);  /* MOVE.W D0,-(SP) */
                    gen_lvalue_addr(cg, lhs);
                    if (!peep_drop_saved_d0(cg, push_at))
                        emit16(cg, 0x301F);  /* MOVE.W (SP)+,D0 */
                }
                emit_write_d0_to_a0(cg, sz);
            }
            break;
        }

        case AST_CALL: {
            /* Pascal runtime builtins invoked as statements — no external
             * JSR, just evaluate args for side effects. Without this check
             * every `writeln(x)` call became an unresolved relocation to
             * the (non-existent) symbol "WRITELN". */
            if (cg->apple_abi && strcmp(node->str_val, "METHOD") == 0) {
                apple_gen_method_call(cg, node);
                break;
            }
            if (cg->apple_abi && apple_gen_builtin_call(cg, node)) break;
            if (is_pascal_runtime_stub_proc(node->name)) {
                if (!str_eq_nocase(node->name, "HALT"))
                    apple_unsupported(cg, node->line, "built-in", node->name);
                /* Emit nothing for arg evaluation — these procs are no-ops
                 * and args are almost always pure literals or simple reads
                 * with no real side effects. Emitting arg-eval bytes leaves
                 * dead code in the output that corrupts execution if PC
                 * ever lands there (e.g. via a mangled exception return). */
                if (str_eq_nocase(node->name, "HALT")) {
                    emit16(cg, 0x4E71);  /* NOP */
                    emit16(cg, 0x60FC);  /* BRA.S self */
                }
                break;
            }
            /* Check if calling a procedure parameter (indirect call).
             * A procedure parameter is a local with is_param=true and
             * no type child in the AST (type defaults to "integer"). */
            {
                cg_symbol_t *sym = find_local(cg, node->name);
                if (sym && sym->is_param && !cg->apple_abi) {
                    /* Push any arguments */
                    for (int a = node->num_children - 1; a >= 0; a--) {
                        gen_expression(cg, node->children[a]);
                        emit16(cg, 0x2F00);  /* MOVE.L D0,-(SP) */
                    }
                    /* Load procedure address from stack frame and call indirect */
                    emit16(cg, 0x206E);  /* MOVEA.L offset(A6),A0 */
                    emit16(cg, (uint16_t)(int16_t)sym->offset);
                    emit16(cg, 0x4E90);  /* JSR (A0) */
                    /* Caller cleans up args */
                    int arg_bytes = node->num_children * 4;
                    if (arg_bytes > 0 && arg_bytes <= 8)
                        emit16(cg, 0x508F | ((arg_bytes & 7) << 9));
                    else if (arg_bytes > 8) {
                        emit16(cg, 0xDEFC);
                        emit16(cg, (uint16_t)arg_bytes);
                    }
                    break;
                }
            }
            /* Direct procedure call */
            /* Look up procedure signature for param sizes */
            {
                cg_proc_sig_t *call_sig = find_proc_sig(cg, node->name);
                cg_symbol_t *call_sym = find_global(cg, node->name);
                if (!call_sym) call_sym = find_imported(cg, node->name);
                /* P79: same fix as PROC_CALL — prefer sig's is_external */
                bool call_callee_clean = call_sig ? call_sig->is_external :
                                         (call_sym && call_sym->is_external);
                if (cg->apple_abi) {
                    call_callee_clean = true;
                    apple_reserve_result(cg, call_sig, node->name);
                }

                /* Push arguments with correct sizes.
                 * Non-primitive value params (RECORD/STRING/ARRAY) are passed
                 * by reference per P16 — push @arg, not the value. */
                if (call_callee_clean) {
                    for (int a = 0; a < node->num_children; a++) {
                        if (cg->apple_abi && call_sig && a < call_sig->num_params && call_sig->param_is_proc[a]) {
                            apple_push_proc_arg(cg, node->children[a]);
                            continue;
                        }
                        bool is_var_arg = (call_sig && a < call_sig->num_params && call_sig->param_is_var[a]);
                        bool by_ref = ARG_BY_REF(cg, call_sig, a);
                        int psize = (call_sig && a < call_sig->num_params) ? call_sig->param_size[a] : 4;
                        /* P128c: see PROC_CALL site. Byte-sized args to asm
                         * procs must land in the HIGH byte of the 2-byte slot. */
                        int pkind = (call_sig && a < call_sig->num_params) ? call_sig->param_type_kind[a] : 0;
                        bool is_byte_param = !is_var_arg && !by_ref &&
                            call_sig && a < call_sig->num_params && call_sig->param_type[a] &&
                            type_size(call_sig->param_type[a]) == 1 &&
                            (pkind == TK_CHAR || pkind == TK_BOOLEAN ||
                             pkind == TK_ENUM || pkind == TK_BYTE ||
                             pkind == TK_SUBRANGE);
                        if (apple_push_small_aggregate(cg, call_sig, a, node->children[a])) {
                            continue;
                        } else if (is_var_arg || by_ref) {
                            uint32_t ref_at = cg->code_size;
                            gen_lvalue_addr(cg, node->children[a]);
                            emit_push_a0(cg, ref_at);
                        } else if (is_byte_param) {
                            uint32_t arg_at = cg->code_size;
                            gen_expression(cg, node->children[a]);
                            emit_push_d0(cg, arg_at, 0x1F00);  /* MOVE.B D0,-(SP) */
                        } else if (psize <= 2) {
                            uint32_t arg_at = cg->code_size;
                            gen_expression(cg, node->children[a]);
                            emit_push_d0(cg, arg_at, 0x3F00);
                        } else {
                            uint32_t arg_at = cg->code_size;
                            gen_expression(cg, node->children[a]);
                            /* Same widening as the P108 fix at the function-call site. */
                            if (cg->apple_abi && expr_size(cg, node->children[a]) <= 2 &&
                                !rhs_has_wide_operand(cg, node->children[a]))
                                emit_ext_l_d0(cg);  /* EXT.L D0 */
                            emit_push_d0(cg, arg_at, 0x2F00);
                        }
                    }
                } else {
                    for (int a = node->num_children - 1; a >= 0; a--) {
                        bool is_var_arg = (call_sig && a < call_sig->num_params && call_sig->param_is_var[a]);
                        bool by_ref = ARG_BY_REF(cg, call_sig, a);
                        int psize = (call_sig && a < call_sig->num_params) ? call_sig->param_size[a] : 4;
                        if (is_var_arg || by_ref) {
                            uint32_t ref_at = cg->code_size;
                            gen_lvalue_addr(cg, node->children[a]);
                            emit_push_a0(cg, ref_at);
                        } else if (psize <= 2) {
                            gen_expression(cg, node->children[a]);
                            emit16(cg, 0x3F00);
                        } else {
                            gen_expression(cg, node->children[a]);
                            emit16(cg, 0x2F00);
                        }
                    }
                }
                if (!cg->apple_abi) emit_static_link_load(cg, call_sig);
                emit_jsr_symbol(cg, call_sig, node->name);
                /* A function called as a statement: discard its result. */
                if (cg->apple_abi) apple_pop_result(cg, call_sig);
                /* Clean up args -- only for caller-clean routines */
                if (!call_callee_clean) {
                    int arg_bytes = 0;
                    for (int a = 0; a < node->num_children; a++) {
                        bool is_var_arg = (call_sig && a < call_sig->num_params && call_sig->param_is_var[a]);
                        int psize = (call_sig && a < call_sig->num_params) ? call_sig->param_size[a] : 4;
                        arg_bytes += is_var_arg ? 4 : (psize <= 2 ? 2 : 4);
                    }
                    if (arg_bytes > 0 && arg_bytes <= 8)
                        emit16(cg, 0x508F | ((arg_bytes & 7) << 9));
                    else if (arg_bytes > 8) {
                        emit16(cg, 0xDEFC);
                        emit16(cg, (uint16_t)arg_bytes);
                    }
                }
            }
            break;
        }

        case AST_FUNC_CALL:
            gen_expression(cg, node);
            break;

        case AST_LABEL_DECL: {
            /* Record label's code offset, patch any pending forward GOTOs,
             * then emit the labeled statement. */
            int lbl = (int)node->int_val;
            if (cg->apple_abi) {
                cg_scope_t *lsc = current_scope(cg);
                int li = -1;
                for (int i = 0; lsc && i < lsc->num_labels; i++)
                    if (lsc->labels[i].label == lbl) { li = i; break; }
                if (li < 0 || lsc->labels[li].offset >= 0) {
                    cg_error(cg, node->line, li < 0 ? "label %d outside a procedure body"
                                                    : "label %d is defined twice", lbl);
                    break;
                }
                lsc->labels[li].offset = (int32_t)cg->code_size;
                lsc->labels[li].sp_temp = cg->apple_sp_temp;
                resolve_local_fixups(cg, CG_FIX_LABEL, lsc->id, lbl, cg->code_size, cg->apple_sp_temp);
                if (lsc->labels[li].nonlocal)
                    apple_emit_nonlocal_arrival(cg, lsc, cg->apple_sp_temp);
                if (node->num_children > 0)
                    gen_statement(cg, node->children[0]);
                break;
            }
            if (cg->num_labels < 128) {
                cg->labels[cg->num_labels].label = lbl;
                cg->labels[cg->num_labels].code_offset = cg->code_size;
                cg->num_labels++;
            }
            /* Patch any pending forward BRA.W's targeting this label.
             * BRA.W displacement = (target - branch_instr_addr - 2), where
             * the 16-bit offset slot lives at patch_offset (2 bytes after
             * the opcode). So displacement is (target - (patch_offset - 2) - 2)
             * = target - patch_offset. */
            for (int g = 0; g < cg->num_pending_gotos; g++) {
                if (cg->pending_gotos[g].label == lbl) {
                    uint32_t patch = cg->pending_gotos[g].patch_offset;
                    int32_t disp = (int32_t)cg->code_size - (int32_t)patch;
                    if (disp > 32767 || disp < -32768) {
                        /* Out of BRA.W range — not expected for normal Pascal
                         * procedures; emit an error and proceed. */
                        fprintf(stderr, "GOTO: label %d out of BRA.W range (disp=%d) in %s\n",
                                lbl, disp, cg->current_file);
                    }
                    cg->code[patch]     = (disp >> 8) & 0xFF;
                    cg->code[patch + 1] = disp & 0xFF;
                    cg->pending_gotos[g] = cg->pending_gotos[--cg->num_pending_gotos];
                    g--;
                }
            }
            if (node->num_children > 0)
                gen_statement(cg, node->children[0]);
            break;
        }

        case AST_GOTO: {
            int lbl = (int)node->int_val;
            if (cg->apple_abi) {
                int owner = -1, li = -1;
                for (int d = cg->scope_depth - 1; d >= 0 && owner < 0; d--)
                    for (int i = 0; i < cg->scopes[d].num_labels; i++)
                        if (cg->scopes[d].labels[i].label == lbl) { owner = d; li = i; break; }
                if (owner < 0) {
                    cg_error(cg, node->line, "GOTO %d: no such label in this or an enclosing procedure", lbl);
                    break;
                }
                cg_scope_t *osc = &cg->scopes[owner];
                if (owner != cg->scope_depth - 1) {
                    /* The label's own arrival code re-bases SP. */
                    osc->labels[li].nonlocal = true;
                    osc->nonlocal_target = true;
                    uint32_t patch = apple_emit_nonlocal_jump(cg, (cg->scope_depth - 1) - owner);
                    add_local_fixup(cg, CG_FIX_LABEL, osc->id, lbl, patch, 0, node->line);
                    cg->local_fixups[cg->num_local_fixups - 1].sp_temp = -1;
                    break;
                }
                if (osc->labels[li].offset >= 0) {
                    int drop = cg->apple_sp_temp - osc->labels[li].sp_temp;
                    if (drop < 0) {
                        cg_error(cg, node->line, "GOTO %d jumps into a FOR or CASE statement", lbl);
                        break;
                    }
                    if (drop > 0) { emit16(cg, 0x4FEF); emit16(cg, (uint16_t)drop); }  /* LEA drop(SP),SP */
                    emit16(cg, 0x6000);          /* BRA.W */
                    emit16(cg, 0);
                    patch_pc16(cg, cg->code_size - 2, (uint32_t)osc->labels[li].offset, node->line);
                } else {
                    uint32_t lea_patch = 0;
                    if (cg->apple_sp_temp > 0) {
                        emit16(cg, 0x4FEF);      /* LEA drop(SP),SP — drop set at the label */
                        emit16(cg, 0);
                        lea_patch = cg->code_size - 2;
                    }
                    emit16(cg, 0x6000);          /* BRA.W */
                    emit16(cg, 0);
                    add_local_fixup(cg, CG_FIX_LABEL, osc->id, lbl, cg->code_size - 2, lea_patch, node->line);
                }
                break;
            }
            uint32_t target = 0xFFFFFFFF;
            for (int i = 0; i < cg->num_labels; i++) {
                if (cg->labels[i].label == lbl) { target = cg->labels[i].code_offset; break; }
            }
            /* P80e: non-local goto — restore A6 by following the static link
             * chain. A nested procedure's A6 frame contains the saved A6 of
             * the enclosing scope at [A6]. For gotos from nested procs to
             * enclosing labels (e.g., RECOVER's goto 10 → MAKE_DATASEG),
             * we must unwind A6 so the target code accesses the right locals.
             * Also restore SP from the unwound A6. */
            if (cg->scope_depth > 1) {
                /* P80e: Non-local goto from nested procedure. Restore A6 to
                 * the enclosing scope's frame so the label's code accesses
                 * the right locals. Follow the static link chain (saved A6
                 * at [A6]) for each nesting level.
                 * DON'T adjust SP — the label code manages its own stack.
                 * For non-local exits like RECOVER's goto, the stack is
                 * deeper than the target scope expects, but A6-relative
                 * access will work correctly. */
                for (int d = cg->scope_depth - 1; d >= 1; d--) {
                    emit16(cg, 0x2C56);  /* MOVEA.L (A6),A6 — follow static link */
                }
            }
            emit16(cg, 0x6000);  /* BRA.W */
            uint32_t patch = cg->code_size;
            emit16(cg, 0);       /* 16-bit displacement placeholder */
            if (target != 0xFFFFFFFF) {
                int32_t disp = (int32_t)target - (int32_t)patch;
                if (disp > 32767 || disp < -32768) {
                    fprintf(stderr, "GOTO: label %d back-branch out of range (disp=%d) in %s\n",
                            lbl, disp, cg->current_file);
                }
                cg->code[patch]     = (disp >> 8) & 0xFF;
                cg->code[patch + 1] = disp & 0xFF;
            } else {
                /* Forward reference — queue for patching */
                if (cg->num_pending_gotos < 128) {
                    cg->pending_gotos[cg->num_pending_gotos].label = lbl;
                    cg->pending_gotos[cg->num_pending_gotos].patch_offset = patch;
                    cg->num_pending_gotos++;
                }
            }
            break;
        }

        case AST_IF: {
            gen_expression(cg, node->children[0]);
            emit_branch_if_false(cg);  /* to else_branch */
            uint32_t else_pos = cg->code_size;
            emit16(cg, 0);       /* displacement - patch later */

            gen_statement(cg, node->children[1]);

            if (node->num_children > 2) {
                emit16(cg, 0x6000);  /* BRA.W end_if */
                uint32_t end_pos = cg->code_size;
                emit16(cg, 0);
                align_code(cg);
                patch16(cg, else_pos, (uint16_t)(cg->code_size - else_pos));
                gen_statement(cg, node->children[2]);
                align_code(cg);
                patch16(cg, end_pos, (uint16_t)(cg->code_size - end_pos));
            } else {
                align_code(cg);
                patch16(cg, else_pos, (uint16_t)(cg->code_size - else_pos));
            }
            break;
        }

        case AST_WHILE: {
            uint32_t loop_start = cg->code_size;
            gen_expression(cg, node->children[0]);
            emit_branch_if_false(cg);  /* to end_while */
            uint32_t end_pos = cg->code_size;
            emit16(cg, 0);

            gen_statement(cg, node->children[1]);
            align_code(cg);
            emit16(cg, 0x6000);  /* BRA.W loop_start */
            emit16(cg, (uint16_t)((int32_t)loop_start - (int32_t)cg->code_size));

            align_code(cg);
            patch16(cg, end_pos, (uint16_t)(cg->code_size - end_pos));
            break;
        }

        case AST_REPEAT: {
            uint32_t loop_start = cg->code_size;
            /* Statements are children 0..n-2, condition is last child */
            for (int i = 0; i < node->num_children - 1; i++) {
                gen_statement(cg, node->children[i]);
            }
            gen_expression(cg, node->children[node->num_children - 1]);
            emit_branch_if_false(cg);  /* to loop_start */
            emit16(cg, (uint16_t)((int32_t)loop_start - (int32_t)cg->code_size));
            break;
        }

        case AST_FOR: {
            /* For var := start to/downto end do body */
            cg_symbol_t *var = find_symbol_any(cg, node->name);
            if (cg->apple_abi && !apple_for_var_is_simple(cg, node->name, var)) {
                apple_gen_for_general(cg, node);
                break;
            }

            /* Initialize loop variable (size-aware store) */
            int for_rhs_sz = expr_size(cg, node->children[0]);
            gen_expression(cg, node->children[0]);
            if (var) {
                int sz = type_load_size(var->type);
                if (for_rhs_sz > sz) sz = for_rhs_sz;
                if (sz == 4)
                    emit16(cg, 0x2D40);  /* MOVE.L D0,offset(A6) */
                else
                    emit16(cg, 0x3D40);  /* MOVE.W D0,offset(A6) */
                emit16(cg, (uint16_t)(int16_t)(var ? var->offset : 0));
            }

            /* P75: evaluate end value and PUSH onto stack (not D3).
             * Previously we kept end value in D3 across the body, but
             * any proc call inside the body (or case statement) can
             * clobber D3, causing the next iteration's CMP to use
             * garbage and the loop to exit early. Push to stack; reload
             * into D3 before each CMP; pop at loop exit. */
            int vsz = type_load_size(var ? var->type : NULL);
            gen_expression(cg, node->children[1]);
            if (vsz == 4)
                emit16(cg, 0x2F00);  /* MOVE.L D0,-(SP) */
            else
                emit16(cg, 0x3F00);  /* MOVE.W D0,-(SP) */
            cg->apple_sp_temp += (vsz == 4) ? 4 : 2;

            /* Loop start */
            uint32_t loop_start = cg->code_size;

            /* Reload end value into D3 from stack top. */
            emit_sel_load(cg, vsz == 4);

            /* Compare loop var to end (size-aware) */
            if (var) {
                if (vsz == 4)
                    emit16(cg, 0x202E);  /* MOVE.L offset(A6),D0 */
                else
                    emit16(cg, 0x302E);  /* MOVE.W offset(A6),D0 */
                emit16(cg, (uint16_t)(int16_t)var->offset);
            }
            emit_sel_cmp(cg, vsz == 4);
            if (node->int_val > 0) {
                emit16(cg, 0x6E00);  /* BGT.W end */
            } else {
                emit16(cg, 0x6D00);  /* BLT.W end */
            }
            uint32_t end_pos = cg->code_size;
            emit16(cg, 0);

            /* Body */
            gen_statement(cg, node->children[2]);

            /* Increment/decrement (size-aware) */
            if (var) {
                if (node->int_val > 0) {
                    if (vsz == 4)
                        emit16(cg, 0x52AE);  /* ADDQ.L #1,offset(A6) */
                    else
                        emit16(cg, 0x526E);  /* ADDQ.W #1,offset(A6) */
                } else {
                    if (vsz == 4)
                        emit16(cg, 0x53AE);  /* SUBQ.L #1,offset(A6) */
                    else
                        emit16(cg, 0x536E);  /* SUBQ.W #1,offset(A6) */
                }
                emit16(cg, (uint16_t)(int16_t)var->offset);
            }

            /* Branch back. Apple ABI: BVC, so stepping past the type's limit
             * (a loop that runs to maxint) leaves the loop instead of wrapping. */
            align_code(cg);
            emit16(cg, cg->apple_abi && var ? 0x6800 : 0x6000);
            emit16(cg, (uint16_t)((int32_t)loop_start - (int32_t)cg->code_size));

            align_code(cg);
            patch16(cg, end_pos, (uint16_t)(cg->code_size - end_pos));
            /* Pop the end value we pushed at loop entry. */
            if (vsz == 2)      emit16(cg, 0x544F);  /* ADDQ.W #2,A7 */
            else if (vsz == 4) emit16(cg, 0x588F);  /* ADDQ.L #4,A7 */
            cg->apple_sp_temp -= (vsz == 4) ? 4 : 2;
            break;
        }

        case AST_WITH: {
            /* WITH record1, record2, ... DO body
             * Push each record expression onto the WITH context stack
             * so field names are resolved implicitly. */
            int body_idx = node->num_children - 1;
            int num_withs = body_idx;  /* All children except last are records */
            int saved_depth = cg->with_depth;

            for (int wi = 0; wi < num_withs && cg->with_depth < 16; wi++) {
                ast_node_t *rec_expr = node->children[wi];
                type_desc_t *rt = NULL;

                /* Determine the record type from the expression */
                if (rec_expr->type == AST_DEREF && rec_expr->children[0]) {
                    /* WITH ptr^ DO ... — get pointed-to type */
                    ast_node_t *ptr_node = rec_expr->children[0];
                    if (ptr_node->type == AST_IDENT_EXPR) {
                        cg_symbol_t *sym = find_symbol_any(cg, ptr_node->name);
                        if (sym && sym->type && sym->type->kind == TK_POINTER && sym->type->base_type)
                            rt = sym->type->base_type;
                        /* P105: `with MDDFdata^ do ...` where MDDFdata is a
                         * FIELD of an outer WITH's record (not a standalone
                         * symbol). Resolve via the WITH stack, then deref
                         * its pointer base type. Without this the inner
                         * WITH's record_type is NULL, all field lookups
                         * fall through to find_symbol_any, and names that
                         * collide with enum-ordinal globals (e.g.
                         * `fsversion` == terror.fsversion==0 from LDUTIL)
                         * resolve to 0. Mirrors the non-deref nested-WITH
                         * fallback a few lines below. */
                        if (!rt && cg->with_depth > 0) {
                            type_desc_t *wrt = NULL;
                            int widx = -1;
                            int fld = with_lookup_field(cg, ptr_node->name, &wrt, &widx);
                            if (fld >= 0 && wrt) {
                                type_desc_t *ft = wrt->fields[fld].type;
                                if (ft && ft->kind == TK_POINTER && ft->base_type)
                                    rt = ft->base_type;
                            }
                        }
                    } else if (ptr_node->type == AST_DEREF && ptr_node->children[0]) {
                        /* WITH ptr^^ DO ... — double-deref: follow the
                         * pointer chain twice. Required for patterns like
                         * INIT_JTDRIVER's `WITH jtpointer^^ do`. */
                        ast_node_t *inner = ptr_node->children[0];
                        if (inner->type == AST_IDENT_EXPR) {
                            cg_symbol_t *sym = find_symbol_any(cg, inner->name);
                            if (sym && sym->type && sym->type->kind == TK_POINTER && sym->type->base_type) {
                                type_desc_t *t1 = sym->type->base_type;
                                if (t1 && t1->kind == TK_POINTER && t1->base_type)
                                    rt = t1->base_type;
                                else
                                    rt = t1;  /* one level was enough */
                            }
                        }
                    } else if (ptr_node->type == AST_FIELD_ACCESS && ptr_node->children[0]) {
                        /* P107: WITH rec.fieldptr^ DO ... — the WITH expr
                         * is a dereferenced pointer field of a record
                         * (local variable or outer structure). fs_mount's
                         * `with ptrDCB^.MDDFdata^ do ...` pre-P107 hit this
                         * branch with NULL rt because no FIELD_ACCESS
                         * handler existed — the inner AST_DEREF(ptr_node)
                         * saw ptr_node->type != IDENT/DEREF/ARRAY and fell
                         * through. Result: WITH record_type stayed NULL,
                         * and `rootsnum` inside the body couldn't resolve
                         * via with_lookup_field. find_symbol_any returned
                         * NULL too, so codegen emitted MOVE.W #0,D0 — i.e.
                         * open_sfile was called with snum=0 instead of
                         * MDDFdata.rootsnum(=3). The sfile-0 s_entry is
                         * all-zeros on our disk image, so slist_io returned
                         * hintaddr=0 and OPEN_SFILE fired E1_SENTRY_BAD →
                         * 10707 stup_fsinit.
                         *
                         * Resolve the field via lvalue_field_info on the
                         * parent node; if the field type is a pointer,
                         * deref to get the record type. */
                        int fld_off;
                        type_desc_t *fld_type = NULL;
                        if (lvalue_field_info(cg, ptr_node->children[0],
                                              ptr_node->name, &fld_off, &fld_type)) {
                            if (fld_type && fld_type->kind == TK_POINTER &&
                                fld_type->base_type)
                                rt = fld_type->base_type;
                        }
                    } else if (ptr_node->type == AST_ARRAY_ACCESS && ptr_node->children[0]) {
                        /* P97: WITH arr[i]^ DO ... — array element is a
                         * pointer, deref gives the record. Used throughout
                         * NEW_CONFIG: `with configinfo[config_index]^ do`.
                         * Without this, the inner WITH's record_type was
                         * NULL and all field references (drvrec_ptr,
                         * required_drvr, permanent) fell through to the
                         * placeholder path — silently dropping 3 field
                         * writes and causing workptr to read uninitialized
                         * stack memory, UP() to never get a valid driver,
                         * and 10740/10741 at bootdev init. */
                        ast_node_t *arr = ptr_node->children[0];
                        type_desc_t *at = NULL;
                        if (arr->type == AST_IDENT_EXPR) {
                            cg_symbol_t *sym = find_symbol_any(cg, arr->name);
                            if (sym && sym->type) at = sym->type;
                        }
                        if (at) {
                            if (at->kind == TK_POINTER && at->base_type)
                                at = at->base_type;
                            if (at->kind == TK_ARRAY && at->element_type) {
                                type_desc_t *et = at->element_type;
                                if (et && et->kind == TK_POINTER && et->base_type)
                                    et = et->base_type;
                                rt = et;
                            }
                        }
                    }
                } else if (rec_expr->type == AST_IDENT_EXPR) {
                    /* WITH var DO ... — get variable's type */
                    cg_symbol_t *sym = find_symbol_any(cg, rec_expr->name);
                    if (sym && sym->type) {
                        rt = sym->type;
                        if (rt->kind == TK_POINTER && rt->base_type)
                            rt = rt->base_type;
                    } else if (cg->with_depth > 0) {
                        /* Nested WITH: `with c_mmrb^ do ... with head_sdb do ...`
                         * head_sdb is a field of the outer WITH's record, not a
                         * standalone symbol. Resolve it via the WITH stack.
                         * gen_with_base/gen_lvalue_addr already know how to emit
                         * the field's address via the outer WITH — we just need
                         * the correct field type here so the inner WITH's
                         * record_type is non-NULL (otherwise field name lookups
                         * in the body fall through to 'Unknown symbol' and emit
                         * LEA #0,A0 — silently corrupting low memory). */
                        type_desc_t *wrt = NULL;
                        int widx = -1;
                        int fld = with_lookup_field(cg, rec_expr->name, &wrt, &widx);
                        if (fld >= 0 && wrt) {
                            type_desc_t *ft = wrt->fields[fld].type;
                            if (ft && ft->kind == TK_POINTER && ft->base_type)
                                ft = ft->base_type;
                            rt = ft;
                        }
                    }
                } else if (rec_expr->type == AST_ARRAY_ACCESS && rec_expr->children[0]) {
                    /* WITH arr[i] DO ... — get element type. Cases:
                     *   arr[i]     where arr is a direct array variable
                     *   ptr^[i]    where ptr is a pointer-to-array — used in
                     *              SETMMU's `with ptr_smt^[128*domain+index] do`
                     *              and source-LOADER's `with smt_adr^[i] do`.
                     *              Without this branch the WITH body loses its
                     *              record context; field writes silently become
                     *              no-ops and the SMT never gets written. */
                    ast_node_t *base = rec_expr->children[0];
                    if (base->type == AST_IDENT_EXPR) {
                        cg_symbol_t *sym = find_symbol_any(cg, base->name);
                        type_desc_t *at = (sym && sym->type) ? sym->type : NULL;
                        if (at && at->kind == TK_POINTER && at->base_type)
                            at = at->base_type;
                        if (at && at->kind == TK_ARRAY && at->element_type)
                            rt = at->element_type;
                    } else if (base->type == AST_DEREF && base->children[0] &&
                               base->children[0]->type == AST_IDENT_EXPR) {
                        cg_symbol_t *sym = find_symbol_any(cg, base->children[0]->name);
                        if (sym && sym->type && sym->type->kind == TK_POINTER &&
                            sym->type->base_type &&
                            sym->type->base_type->kind == TK_ARRAY &&
                            sym->type->base_type->element_type)
                            rt = sym->type->base_type->element_type;
                    }
                } else if (rec_expr->type == AST_FIELD_ACCESS) {
                    /* P89e — WITH rec.subfield DO ... — walk the field chain
                     * via lvalue_record_type, which handles AST_IDENT_EXPR /
                     * AST_DEREF / nested AST_FIELD_ACCESS bases. Without this,
                     * Build_Stack's `with sloc_ptr^.env_save_area, stk_handle
                     * do begin SR := 0; PC := ord(@Initiate) end` had rt=NULL,
                     * field stores silently became no-ops, env_save_area.PC
                     * stayed $0 (later stomped to $CBFF by adjacent code), and
                     * Launch RTE'd to an odd PC → hard_excep → boot halt. */
                    type_desc_t *parent = lvalue_record_type(cg, rec_expr->children[0]);
                    if (parent && parent->kind == TK_RECORD) {
                        for (int pfi = 0; pfi < parent->num_fields; pfi++) {
                            if (str_eq_nocase(parent->fields[pfi].name, rec_expr->name)) {
                                type_desc_t *ft = parent->fields[pfi].type;
                                if (ft && ft->kind == TK_POINTER && ft->base_type)
                                    ft = ft->base_type;
                                rt = ft;
                                break;
                            }
                        }
                    }
                }

                if (cg->apple_abi) {
                    rt = apple_expr_type(cg, rec_expr);
                    if (!rt || rt->kind != TK_RECORD)
                        cg_error(cg, node->line, "WITH needs a record-typed expression");
                }
                cg->with_stack[cg->with_depth].temp_off = 0;
                bool with_calls = false, with_nested_calls = false;
                if (cg->apple_abi && body_idx >= 0)
                    apple_scan_calls(cg, node->children[body_idx], &with_calls, &with_nested_calls);
                if (cg->apple_abi && rt && rt->kind == TK_RECORD && body_idx >= 0 &&
                    (apple_with_needs_temp(cg, rec_expr, node->children[body_idx]) ||
                     apple_with_reads_volatile(cg, rec_expr, false, with_calls, with_nested_calls))) {
                    int wtemp = apple_alloc_temp(cg, 4, node->line);
                    if (wtemp) {
                        gen_lvalue_addr(cg, rec_expr);
                        emit16(cg, (uint16_t)(0x2148 | apple_temp_reg(cg) << 9));  /* MOVE.L A0,temp(A6) */
                        emit16(cg, (uint16_t)(int16_t)wtemp);
                        cg->with_stack[cg->with_depth].temp_off = wtemp;
                    }
                }
                cg->with_stack[cg->with_depth].record_type = (rt && rt->kind == TK_RECORD) ? rt : NULL;
                cg->with_stack[cg->with_depth].record_expr = rec_expr;
                cg->with_depth++;
            }

            /* Generate body */
            if (body_idx >= 0) {
                gen_statement(cg, node->children[body_idx]);
            }

            /* Pop WITH context */
            cg->with_depth = saved_depth;
            break;
        }

        case AST_CASE: {
            /* P66: Evaluate selector into D0 and PUSH onto stack. Case
             * bodies may call procs that clobber D3 (our prior scratch
             * register), which broke dispatch for later arms — e.g.
             * case 1,2's MAKE_NAME call corrupted D3 so CMP for case 4
             * compared against a stale register. Safer: keep selector
             * on stack, reload into D3 before each CMP. */
            int csz = expr_size(cg, node->children[0]);
            /* A byte selector is pushed (and must be popped) as a word. */
            if (cg->apple_abi && csz != 4) csz = 2;
            gen_expression(cg, node->children[0]);
            if (csz == 4)
                emit16(cg, 0x2F00);  /* MOVE.L D0,-(SP) */
            else
                emit16(cg, 0x3F00);  /* MOVE.W D0,-(SP) */
            cg->apple_sp_temp += (csz == 4) ? 4 : 2;

            uint32_t end_fixups[128];
            int num_fixups = 0;

            /* Case branches: pairs of (label_or_labels_group, statement)
             * starting at child[1]. Single-label arm: child = expr.
             * Multi-label arm: child = AST_CASE_LABELS with N label
             * children; emit one BEQ per label to the shared body. */
            int ci = 1;
            while (ci + 1 < node->num_children) {
                ast_node_t *label_node = node->children[ci];
                uint32_t body_pos = 0;
                uint32_t skip_fixups[16]; int num_skips = 0;

                if (label_node->type == AST_CASE_LABELS) {
                    uint32_t beq_positions[16]; int num_beqs = 0;
                    for (int li = 0; li < label_node->num_children; li++) {
                        /* P128h: case label is semantically a CHAR (for
                         * `case of char`) or an ordinal. Enable the
                         * char-literal short-circuit so 1-char string
                         * literals compile to MOVEQ #ch,D0 (value), not
                         * a string pointer. See comment in AST_STRING_LITERAL. */
                        cg->char_literal_context = true;
                        gen_expression(cg, label_node->children[li]);
                        cg->char_literal_context = false;
                        /* Reload selector from stack top into D3. */
                        emit_sel_load(cg, csz == 4);
                        emit_sel_cmp(cg, csz == 4);
                        emit16(cg, 0x6700);  /* BEQ.W body */
                        if (num_beqs >= 16 && cg->apple_abi)
                            cg_error(cg, node->line, "more than 16 labels on one CASE arm");
                        if (num_beqs < 16) beq_positions[num_beqs++] = cg->code_size;
                        emit16(cg, 0);
                    }
                    emit16(cg, 0x6000);  /* BRA.W past_body */
                    if (num_skips < 16) skip_fixups[num_skips++] = cg->code_size;
                    emit16(cg, 0);
                    align_code(cg);
                    body_pos = cg->code_size;
                    for (int bi = 0; bi < num_beqs; bi++) {
                        patch16(cg, beq_positions[bi],
                                (uint16_t)(body_pos - beq_positions[bi]));
                    }
                } else {
                    /* Single-label arm — same P128h char-label context. */
                    cg->char_literal_context = true;
                    gen_expression(cg, label_node);
                    cg->char_literal_context = false;
                    emit_sel_load(cg, csz == 4);
                    emit_sel_cmp(cg, csz == 4);
                    emit16(cg, 0x6600);  /* BNE.W next_case */
                    if (num_skips < 16) skip_fixups[num_skips++] = cg->code_size;
                    emit16(cg, 0);
                }

                /* Case body */
                gen_statement(cg, node->children[ci + 1]);

                /* BRA.W end_case */
                align_code(cg);
                emit16(cg, 0x6000);
                if (num_fixups >= 128 && cg->apple_abi)
                    cg_error(cg, node->line, "more than 128 CASE arms");
                if (num_fixups < 128) end_fixups[num_fixups++] = cg->code_size;
                emit16(cg, 0);

                /* Patch the "skip body" branches to land here. */
                align_code(cg);
                for (int si = 0; si < num_skips; si++) {
                    patch16(cg, skip_fixups[si],
                            (uint16_t)(cg->code_size - skip_fixups[si]));
                }
                ci += 2;
                (void)body_pos;
            }

            /* OTHERWISE: any remaining odd children */
            while (ci < node->num_children) {
                gen_statement(cg, node->children[ci]);
                ci++;
            }

            /* Patch all end_case branches to here */
            align_code(cg);
            for (int j = 0; j < num_fixups; j++) {
                patch16(cg, end_fixups[j], (uint16_t)(cg->code_size - end_fixups[j]));
            }
            /* Pop the selector we pushed at case entry. */
            if (csz == 2)      emit16(cg, 0x544F);  /* ADDQ.W #2,A7 */
            else if (csz == 4) emit16(cg, 0x588F);  /* ADDQ.L #4,A7 */
            cg->apple_sp_temp -= (csz == 4) ? 4 : 2;
            break;
        }

        case AST_DIRECTIVE:
            /* Process segment directives */
            if (node->str_val[0] == '$' && (node->str_val[1] == 'S' || node->str_val[1] == 's')) {
                /* $S segmentname — change current segment */
                const char *seg = node->str_val + 2;
                while (*seg == ' ') seg++;
                strncpy(cg->segment, seg, sizeof(cg->segment) - 1);
            }
            break;

        default:
            break;
    }
}

/* ========================================================================
 * Declaration processing
 * ======================================================================== */

/* Apple ABI: place a unit-level VAR. Apple's compiler allocates downward
 * from A5 in declaration order; a one-byte variable takes the next byte,
 * anything larger starts on an even address (PASCALDEFS records the
 * resulting SYSGLOBAL offsets, e.g. Invoke_sched at -215 between
 * b_syslocal_ptr at -214 and param_mem ending at -217). */
static void apple_alloc_unit_var(codegen_t *cg, const char *name, type_desc_t *type, int sz, int line) {
    if (sz <= 0) {
        cg_error(cg, line, "variable '%s' has no size", name);
        return;
    }
    if (find_global(cg, name)) {
        cg_error(cg, line, "duplicate unit-level identifier '%s'", name);
        return;
    }
    cg_symbol_t *s = add_global_sym(cg, name, type);
    if (!s) {
        cg_error(cg, line, "too many global symbols");
        return;
    }
    s->var_unit = cg->apple_unit_id;
    s->var_private = cg->apple_decl_private;
    /* The first compile pass of this unit already placed it. */
    for (int i = 0; i < cg->imported_globals_count; i++) {
        cg_symbol_t *g = &cg->imported_globals[i];
        if (g->var_unit == cg->apple_unit_id && str_eq_nocase(g->name, name)) {
            s->offset = g->offset;
            s->iu_number = g->iu_number;
            if (s->iu_number && -s->offset > cg->apple_iu_top) cg->apple_iu_top = -s->offset;
            return;
        }
    }
    if (cg->apple_in_iu) {
        /* An intrinsic unit's variables go downward from its own data
         * pointer, by the same rules as the A5 globals (Apple's PASHEAP
         * reaches its last variable, plinitok, at -$22 of unit 104's
         * pointer; the library file gives that unit $22 bytes of data). */
        if (cg->apple_iu_number == 0) {
            cg_error(cg, line, "unit is INTRINSIC but has no number in the system's intrinsic "
                     "directory: variable '%s' cannot be placed", name);
            return;
        }
        int top = cg->apple_iu_top;
        if (sz >= 2 && (top & 1)) top++;
        top += sz;
        if (top > 32768) {
            cg_error(cg, line, "unit-level variables exceed 32K at '%s'", name);
            return;
        }
        cg->apple_iu_top = top;
        s->offset = -top;
        s->iu_number = cg->apple_iu_number;
        return;
    }
    if (!cg->apple_global_top || cg->apple_unit_id == 0) {
        cg_error(cg, line, "no global data allocator for '%s'", name);
        return;
    }
    int top = *cg->apple_global_top;
    if (sz >= 2 && (top & 1)) top++;
    top += sz;
    if (top > 32768) {
        cg_error(cg, line, "unit-level variables exceed 32K below A5 at '%s'", name);
        return;
    }
    *cg->apple_global_top = top;
    s->offset = -top;
}

/* ---- Apple ABI: Clascal ---------------------------------------------------
 * The subset blkiointr's TTerminal needs, each convention read out of
 * Apple's iospaslib.obj and UCLASCAL/CLASLIB: a class that is a SUBCLASS OF
 * NIL with no fields, whose methods are either ABSTRACT or implemented in
 * its unit's METHODS OF block. Everything else is a compile error. */

/* Declare class `decl->name`. Its methods get signatures of their own kind
 * (never found as plain procedures). The ones with no attribute fill the
 * class's even slice in declaration order, the ABSTRACT ones its odd
 * slice; CREATE takes no slot. Apple's TTerminal: %_CLASS is told 2 even
 * and 10 odd methods, VGotoxy (third ABSTRACT method after CREATE) is
 * called as slice 1 method 3, and SetupIOFile, InWindow are slice 0
 * methods 1 and 2. */
static void apple_declare_class(codegen_t *cg, ast_node_t *decl) {
    ast_node_t *cn = decl->children[0];
    if (cg->num_classes >= CODEGEN_MAX_CLASSES) {
        cg_error(cg, decl->line, "more than %d classes in one unit", CODEGEN_MAX_CLASSES);
        return;
    }
    if (!str_eq_nocase(cn->name, "NIL") || strlen(cn->name) != 3) {
        cg_error(cg, decl->line, "class '%s': only SUBCLASS OF NIL is supported under the Apple ABI", decl->name);
        return;
    }
    if (find_global(cg, decl->name)) {
        cg_error(cg, decl->line, "duplicate unit-level identifier '%s'", decl->name);
        return;
    }
    type_desc_t *ct = add_type(cg, decl->name, TK_CLASS, 4);
    if (!ct) return;
    int ci = cg->num_classes++;
    memset(&cg->classes[ci], 0, sizeof(cg->classes[ci]));
    snprintf(cg->classes[ci].name, sizeof(cg->classes[ci].name), "%s", decl->name);
    snprintf(cg->classes[ci].super, sizeof(cg->classes[ci].super), "NIL");
    cg->classes[ci].level = 0;
    cg->classes[ci].object_size = 4;        /* the class pointer alone */
    cg->classes[ci].init_entry = -1;
    cg->classes[ci].stp_offset = 0;
    for (int i = 0; i < cn->num_children; i++) {
        ast_node_t *m = cn->children[i];
        if (m->type == AST_FIELD) {
            cg_error(cg, m->line, "class '%s': fields are not supported under the Apple ABI", decl->name);
            continue;
        }
        if (m->type != AST_PROC_DECL && m->type != AST_FUNC_DECL) continue;
        if (m->type == AST_FUNC_DECL && str_eq_nocase(m->name, "CREATE") && strlen(m->name) == 6) continue;
        bool abstract = strcmp(m->str_val, "ABSTRACT") == 0;
        if (m->str_val[0] && !abstract) {
            cg_error(cg, m->line, "method '%s': %s methods are not supported under the Apple ABI", m->name, m->str_val);
            continue;
        }
        if (cg->classes[ci].num_methods >= CODEGEN_MAX_METHODS) {
            cg_error(cg, m->line, "class '%s' has more than %d methods", decl->name, CODEGEN_MAX_METHODS);
            break;
        }
        ast_node_t *plist = NULL;
        for (int j = 0; j < m->num_children; j++)
            if (m->children[j]->type == AST_PARAM_LIST) plist = m->children[j];
        if (!cg->proc_sigs || cg->num_proc_sigs >= CODEGEN_MAX_PROC_SIGS) {
            cg_error(cg, m->line, "too many procedure signatures");
            break;
        }
        register_proc_sig(cg, m->name, plist ? plist->children : NULL, plist ? plist->num_children : 0, 1);
        cg_proc_sig_t *sig = &cg->proc_sigs[cg->num_proc_sigs - 1];
        snprintf(sig->method_class, sizeof(sig->method_class), "%s", decl->name);
        sig->method_abstract = abstract;
        sig->method_level = cg->classes[ci].level + (abstract ? 1 : 0);
        sig->method_number = abstract ? ++cg->classes[ci].odd_methods : ++cg->classes[ci].even_methods;
        sig->is_function = m->type == AST_FUNC_DECL;
        if (sig->is_function) {
            type_desc_t *rt = func_decl_result_type(cg, m);
            sig->result_size = rt ? type_load_size(rt) : 0;
            set_sig_result_type(sig, m);
        }
        int mi = cg->classes[ci].num_methods++;
        snprintf(cg->classes[ci].methods[mi].name, sizeof(cg->classes[ci].methods[mi].name), "%s", m->name);
        cg->classes[ci].methods[mi].level = sig->method_level;
        cg->classes[ci].methods[mi].number = sig->method_number;
        cg->classes[ci].methods[mi].abstract = abstract;
        cg->classes[ci].methods[mi].entry = -1;
    }
}

/* Give each class declared so far its slice table: two longs per class
 * level (the even and the odd slice's method array) preceded by a long
 * that %_CLASS fills with the two method counts. It is unit data placed
 * after the variables declared up to here: Apple's blkiointr, whose own
 * variables end at -$CC, passes %_CLASS the address -$D4 and has $D8 bytes
 * of data. */
static void apple_place_class_tables(codegen_t *cg, int line) {
    for (int ci = 0; ci < cg->num_classes; ci++) {
        if (cg->classes[ci].stp_offset != 0) continue;
        char name[32];
        snprintf(name, sizeof(name), "%%C%d.%d", ci + 1, cg->apple_unit_id);
        int size = 4 + 8 * (cg->classes[ci].level / 2 + 1);
        int errors = cg->num_errors;
        apple_alloc_unit_var(cg, name, NULL, size, line);
        cg_symbol_t *tbl = find_global(cg, name);
        if (cg->num_errors != errors || !tbl) continue;
        cg->classes[ci].stp_offset = tbl->offset + 4;
        cg->classes[ci].stp_iu = tbl->iu_number;
    }
}

static void process_var_decl(codegen_t *cg, ast_node_t *node, bool is_global) {
    type_desc_t *type = (node->num_children > 0) ? resolve_type(cg, node->children[0]) : find_type(cg, "integer");
    /* If type wasn't found, default to 4 bytes (longint/pointer).
     * In Lisa Pascal, most non-trivial types are at least 4 bytes: pointers,
     * longints, absptr, records. Defaulting to 2 (integer) causes pointer
     * truncation and stack frame underallocation throughout the OS code.
     * The 4-byte default is safer: worst case wastes 2 bytes per variable;
     * the 2-byte default silently corrupts pointers and addresses. */
    if (!type && node->num_children > 0) {
        type = find_type(cg, "longint");  /* Default unresolved types to 4 bytes */
    }

    /* Handle multiple names: "a,b,c" */
    char names[256];
    strncpy(names, node->name, sizeof(names) - 1);
    names[sizeof(names) - 1] = '\0';
    if (cg->apple_abi && strchr(names, ',')) {
        /* Apple's compiler places the names of one declaration last name
         * first: in its kernel, `himem,lomem : absptr` (parms.text) has
         * lomem at -$CA and himem at -$CE of INITSYS's frame. The loader
         * hands that block over byte for byte, so the order is ABI. */
        char reversed[256];
        size_t out = 0;
        for (char *end = names + strlen(names); end > names;) {
            char *start = end;
            while (start > names && start[-1] != ',') start--;
            size_t len = (size_t)(end - start);
            if (out) reversed[out++] = ',';
            memcpy(reversed + out, start, len);
            out += len;
            end = start > names ? start - 1 : names;
        }
        reversed[out] = '\0';
        memcpy(names, reversed, out + 1);
    }
    /* P39 structural: PASCALDEFS-pinned globals. When a Pascal VAR name
     * matches one of these names (case-insensitive), force its A5-relative
     * offset to the PASCALDEFS-hardcoded value. This retires a whole class
     * of tactical HLE bypasses (P32, P33 etc.) where Pascal-compiled global
     * offsets disagree with asm code's hardcoded PASCALDEFS offsets. */
    struct { const char *name; int offset; } pdefs_pins[] = {
        /* Scheduler queue heads — asm PROCASM.TEXT addresses them
         * directly as PFWD_REA(A5), PFWD_BLO(A5), etc. The asm treats each
         * head as a 2-field struct { next, prev } where prev is at
         * PREV_SCH(head) = 4(head). Apple's layout therefore places
         * bkwd_* at fwd_* + 4 (higher A5-relative offset = less negative).
         * Pre-P128c had bkwd_* at fwd_* - 4 which caused QUEUE_PR's
         * `MOVEA.L PREV_SCH(A0),A2` to read the WRONG global (0 for an
         * unused slot), which then corrupted the vector table on the
         * subsequent Q_PCB enqueue. */
        { "fwd_ReadyQ",  -1116 },   /* PFWD_REA */
        { "bkwd_ReadyQ", -1112 },   /* PFWD_REA + 4 */
        { "fwd_BlockQ",  -1108 },   /* PFWD_BLO */
        { "bkwd_BlockQ", -1104 },   /* PFWD_BLO + 4 */
        /* Sysglobal pointer — asm uses B_SYSLOCAL_PTR(A5) at -24785 */
        { "b_syslocal_ptr", -24785 },
        /* System globals referenced from asm */
        { "Invoke_sched", -24786 },
        { "sct_ptr",      -24781 },
        { "c_pcb_ptr",    -24617 },
        { "sysA5",        -24613 },
        { "port_cb_ptrs", -24609 },
        { "size_sglobal", -24577 },
        { "sg_free_pool_addr", -24575 },
        /* P62: add remaining PASCALDEFS-hardcoded globals so MM_INIT and
         * other early init code can find these via asm-pinned offsets.
         * Without these, Pascal's natural A5-relative placement differs
         * from PASCALDEFS and asm code reads wrong memory. */
        { "param_mem",    -24853 },
        { "dct",          -24883 },
        { "smt_addr",     -24887 },
        { "pe_loc1",      -24889 },
        { "pe_loc2",      -24893 },
        { "pe_phase",     -24894 },
        { "pe_access",    -24895 },
        { "membase",      -24899 },
        { "memleng",      -24903 },
        { "schdaddr",     -24907 },
        { "stataddr",     -24911 },
        { "sctab",        -25661 },
        { "lb_loaded",    -25662 },
        { "lb_enabled",   -25663 },
        { "domsmtba",     -25671 },
        { "mmrb_addr",    -25691 },
        { "meastabl",     -26491 },
        { NULL, 0 }
    };

    char *tok = strtok(names, ",");
    while (tok) {
        while (*tok == ' ') tok++;
        int sz = type_size(type);
        if (is_global && cg->apple_abi) {
            apple_alloc_unit_var(cg, tok, type, sz, node->line);
        } else if (is_global) {
            /* Check if this global was already defined in a previously compiled
             * unit (imported). If so, reuse its offset to avoid double-allocation
             * of the shared A5-relative global data area. All OS kernel units share
             * one A5 frame; allocating a new offset for an already-placed global
             * causes overlapping variables (e.g., sg_free_pool_addr at A5-192
             * overlapping with size_sglobal at A5-194). */
            cg_symbol_t *existing_import = NULL;
            if (cg->imported_globals) {
                for (int ig = 0; ig < cg->imported_globals_count; ig++) {
                    if (str_eq_nocase(cg->imported_globals[ig].name, tok)) {
                        existing_import = &cg->imported_globals[ig];
                        break;
                    }
                }
            }
            /* Check PASCALDEFS-pinned list (P39 structural). Case-insensitive. */
            int pinned_offset = 0;
            for (int pi = 0; pdefs_pins[pi].name; pi++) {
                if (str_eq_nocase(pdefs_pins[pi].name, tok)) {
                    pinned_offset = pdefs_pins[pi].offset;
                    break;
                }
            }
            cg_symbol_t *s = add_global_sym(cg, tok, type);
            if (s) {
                bool trace = s->name[0] && (strcasecmp(s->name, "param_mem") == 0 ||
                                            strcasecmp(s->name, "Invoke_sched") == 0 ||
                                            strcasecmp(s->name, "b_syslocal_ptr") == 0 ||
                                            strcasecmp(s->name, "sct_ptr") == 0);
                if (trace) {
                    fprintf(stderr, "[GA-ENTER] %s sz=%d pinned=%d import=%p(off=%d) type_kind=%d\n",
                            s->name, sz, pinned_offset,
                            (void*)existing_import,
                            existing_import ? existing_import->offset : 0,
                            type ? (int)type->kind : -1);
                }
                if (pinned_offset != 0) {
                    /* PASCALDEFS pin wins over natural offset */
                    s->offset = pinned_offset;
                    if (trace) fprintf(stderr, "  -> PINNED offset=%d\n", s->offset);
                } else if (existing_import && existing_import->offset != 0) {
                    /* Use the previously assigned offset */
                    s->offset = existing_import->offset;
                    if (trace) fprintf(stderr, "  -> IMPORTED offset=%d\n", s->offset);
                } else {
                    /* Assign new global offset (grow DOWNWARD from A5).
                     * Lisa Pascal convention: A5 points to the top of the global
                     * data area. Globals use negative offsets: A5-2, A5-4, etc.
                     * Uses a process-wide counter because all kernel units
                     * share the same A5-relative global data area. */
                    static int global_offset = 0;
                    if (sz >= 2 && (global_offset % 2)) global_offset++;
                    global_offset += sz;
                    s->offset = -global_offset;
                    if (s->name[0] && (strcasecmp(s->name, "param_mem") == 0 ||
                                       strcasecmp(s->name, "Invoke_sched") == 0 ||
                                       strcasecmp(s->name, "b_syslocal_ptr") == 0 ||
                                       strcasecmp(s->name, "sct_ptr") == 0)) {
                        fprintf(stderr, "[GLOBAL_ALLOC] %s: sz=%d global_offset(after)=%d offset=%d (=$%08X) type_kind=%d\n",
                                s->name, sz, global_offset, s->offset,
                                (uint32_t)s->offset,
                                s->type ? (int)s->type->kind : -1);
                    }
                }
            }
        } else {
            cg_scope_t *sc = current_scope(cg);
            if (sc) {
                if (sz >= 2 && (sc->frame_size % 2)) sc->frame_size++;
                sc->frame_size += sz;
                cg_symbol_t *s = add_local(cg, tok, type, false, false);
                if (s) s->offset = -(int)sc->frame_size;
            }
        }
        tok = strtok(NULL, ",");
    }
}

static void process_declarations(codegen_t *cg, ast_node_t *node, bool is_global) {
    for (int i = 0; i < node->num_children; i++) {
        ast_node_t *child = node->children[i];
        switch (child->type) {
            case AST_CONST_DECL: {
                /* Add as a type or symbol */
                type_desc_t *t = find_type(cg, "integer");
                cg_symbol_t *s = add_global_sym(cg, child->name, t);
                if (s && child->num_children > 0) {
                    /* P71: evaluate simple constant expressions. Apple's
                     * Pascal allows `const X = -1` (unary minus on literal)
                     * which parses as UNOP(MINUS, INT(1)). Taking int_val
                     * directly from the UNOP node yields 0, not -1.
                     * Handle unary +/- and identifier refs to prior CONSTs. */
                    ast_node_t *v = child->children[0];
                    int val = 0;
                    if (v->type == AST_UNARY_OP &&
                        v->num_children > 0 &&
                        v->children[0]->type == AST_INT_LITERAL) {
                        int inner = (int)v->children[0]->int_val;
                        val = (v->op == TOK_MINUS) ? -inner : inner;
                    } else if (v->type == AST_IDENT_EXPR) {
                        cg_symbol_t *ref = find_global(cg, v->name);
                        if (!ref) ref = find_imported(cg, v->name);
                        if (ref && ref->is_const) val = ref->offset;
                    } else {
                        val = (int)v->int_val;
                    }
                    if (cg->apple_abi) apple_const_decl(cg, s, child, v, &val, &s->type);
                    s->offset = val;
                    s->is_const = true;
                }
                break;
            }
            case AST_TYPE_DECL: {
                if (cg->apple_abi && child->num_children > 0 && child->children[0]->type == AST_TYPE_CLASS) {
                    if (is_global) apple_declare_class(cg, child);
                    else cg_error(cg, child->line, "class '%s' must be declared at unit level", child->name);
                    break;
                }
                if (child->num_children > 0) {
                    type_desc_t *t = resolve_type(cg, child->children[0]);
                    if (t && child->name[0]) {
                        /* If this type already has a different name, create a new
                         * alias entry instead of overwriting the existing name.
                         * Otherwise types like tenbite→fp_extended→extended
                         * would lose intermediate names. */
                        if (t->name[0] && !str_eq_nocase(t->name, child->name)) {
                            type_desc_t *alias = add_type(cg, child->name, t->kind, t->size);
                            if (alias) {
                                /* Copy all type info from original */
                                char saved_name[64];
                                strncpy(saved_name, child->name, sizeof(saved_name) - 1);
                                saved_name[63] = '\0';
                                *alias = *t;
                                strncpy(alias->name, saved_name, sizeof(alias->name) - 1);
                            }
                        } else {
                            strncpy(t->name, child->name, sizeof(t->name) - 1);
                        }
                    }
                }
                break;
            }
            case AST_VAR_DECL:
                process_var_decl(cg, child, is_global);
                break;
            case AST_DIRECTIVE:
                gen_statement(cg, child);
                break;
            case AST_PROC_DECL:
            case AST_FUNC_DECL: {
                bool is_ext = str_eq_nocase(child->str_val, "EXTERNAL");
                bool is_func = (child->type == AST_FUNC_DECL);
                /* Register signature for VAR parameter tracking */
                bool has_params = false;
                for (int j = 0; j < child->num_children; j++) {
                    if (child->children[j]->type == AST_PARAM_LIST) {
                        /* INTERFACE/top-level declarations: nest_depth = 1. */
                        register_proc_sig(cg, child->name,
                                          child->children[j]->children,
                                          child->children[j]->num_children,
                                          1);
                        has_params = true;
                        break;
                    }
                }
                /* P80h2: always register a sig for every proc/func decl, even
                 * parameterless non-external ones. Without this, bodies like
                 * `procedure MEMMGR;` never enter proc_sigs, so find_proc_sig
                 * returns NULL at @MEMMGR sites and the codegen falls back to
                 * treating the name as an A5-relative global variable. That
                 * shipped garbage addresses into PCB.start_PC (e.g. $CCB802
                 * instead of MEMMGR's actual entry $043F56). */
                if (!has_params && !find_proc_sig(cg, child->name) &&
                    cg->proc_sigs && cg->num_proc_sigs < CODEGEN_MAX_PROC_SIGS) {
                    cg_proc_sig_t *sig = &cg->proc_sigs[cg->num_proc_sigs++];
                    memset(sig, 0, sizeof(*sig));
                    strncpy(sig->name, child->name, 63);
                    sig->is_external = is_ext;
                    sig->is_function = is_func;
                    /* Interface/top-level declaration: nest_depth = 1. */
                    sig->nest_depth = 1;
                    sig->takes_static_link = false;
                }
                /* Set is_function flag on the registered signature */
                {
                    cg_proc_sig_t *sig = find_proc_sig(cg, child->name);
                    if (sig) sig->is_function = is_func;
                }
                /* If external declaration, mark existing signature */
                if (is_ext) {
                    cg_proc_sig_t *existing = find_proc_sig(cg, child->name);
                    if (existing) { existing->is_external = true; existing->is_function = is_func; }
                }
                /* P54: capture the return type of functions so expr_size()
                 * correctly sizes FUNC_CALL expressions. Without this, a
                 * function returning absptr (e.g. MMU_Base) looks like a
                 * 2-byte return → binary-op use_long=false → ADD.W + an
                 * EXT.L store-widen that zeroes the high word of a 32-bit
                 * pointer sum. Bug: Build_Syslocal's final assignment
                 * `sloc_ptr^.sl_free_pool_addr := MMU_Base(syslocmmu) +
                 * Sizeof(syslocal)` wrote \$0B0000 (EXT.L-of-\$01EE) to
                 * the wrong place, cascading into the unitio spin. */
                type_desc_t *ret_type = NULL;
                if (is_func) {
                    for (int j = 0; j < child->num_children; j++) {
                        ast_node_t *c = child->children[j];
                        /* RETURN_TYPE is a TYPE_* node sitting between
                         * PARAM_LIST and the body (BLOCK/decls). */
                        if (c->type == AST_TYPE_IDENT ||
                            c->type == AST_TYPE_SUBRANGE ||
                            c->type == AST_TYPE_ARRAY ||
                            c->type == AST_TYPE_RECORD ||
                            c->type == AST_TYPE_SET ||
                            c->type == AST_TYPE_POINTER ||
                            c->type == AST_TYPE_STRING ||
                            c->type == AST_TYPE_PACKED ||
                            c->type == AST_TYPE_ENUM ||
                            c->type == AST_TYPE_FILE) {
                            ret_type = resolve_type(cg, c);
                            break;
                        }
                    }
                }
                if (is_func && ret_type) {
                    cg_proc_sig_t *fsig = find_proc_sig(cg, child->name);
                    if (fsig) fsig->result_size = type_load_size(ret_type);
                    if (cg->apple_abi) set_sig_result_type(fsig, child);
                }
                /* Only register as a linker symbol if EXTERNAL.
                 * INTERFACE/FORWARD declarations must NOT create linker symbols
                 * at offset 0 — that shadows the real IMPLEMENTATION symbol.
                 * gen_proc_or_func handles symbol creation for implementations. */
                if (is_ext) {
                    cg_symbol_t *psym = add_global_sym(cg, child->name, ret_type);
                    if (psym) psym->is_external = true;
                }
                break;
            }
            default:
                break;
        }
    }

    /* Forward-reference fixup: resolve pointer base_type that was NULL
     * because the pointed-to type hadn't been declared yet. */
    for (int i = 0; i < cg->num_types; i++) {
        type_desc_t *t = &cg->types[i];
        if (t->kind == TK_POINTER && !t->base_type && t->base_name[0]) {
            t->base_type = find_type(cg, t->base_name);
        }
    }
    if (cg->apple_abi && is_global) apple_place_class_tables(cg, node->line);
}

/* Apple ABI: record the statement labels defined in a procedure's body.
 * Nested procedures are separate declaration nodes, never inside it. */
static void apple_collect_labels(codegen_t *cg, cg_scope_t *sc, ast_node_t *n) {
    if (!n) return;
    if (n->type == AST_LABEL_DECL) {
        if (sc->num_labels >= CODEGEN_MAX_PROC_LABELS) {
            cg_error(cg, n->line, "more than %d labels in one procedure", CODEGEN_MAX_PROC_LABELS);
            return;
        }
        sc->labels[sc->num_labels].label = (int)n->int_val;
        sc->labels[sc->num_labels].offset = -1;
        sc->labels[sc->num_labels].sp_temp = 0;
        sc->labels[sc->num_labels].nonlocal = false;
        sc->num_labels++;
    }
    for (int i = 0; i < n->num_children; i++) apple_collect_labels(cg, sc, n->children[i]);
}

/* Apple ABI: code at a label or exit point that a nested procedure jumps
 * to. The jump arrives with A6 already this frame's; SP is re-based below
 * the locals (and any FOR/CASE temporaries live there), then the runtime's
 * %_GOTO gets the segment marker the prologue saved. */
static void apple_emit_nonlocal_arrival(codegen_t *cg, cg_scope_t *sc, int sp_temp) {
    emit16(cg, 0x4FEE);                          /* LEA -(frame+temps)(A6),A7 */
    emit16(cg, 0);                               /* set once the frame size is final */
    if (cg->num_frame_patches >= 64) {
        cg_error(cg, 0, "too many non-local jump targets");
        return;
    }
    cg->frame_patches[cg->num_frame_patches].patch = cg->code_size - 2;
    cg->frame_patches[cg->num_frame_patches].extra = sp_temp;
    cg->frame_patches[cg->num_frame_patches].scope = sc->id;
    cg->num_frame_patches++;
    emit16(cg, 0x202E);                          /* MOVE.L marker(A6),D0 */
    emit16(cg, (uint16_t)(int16_t)sc->hidden_off);
    emit16(cg, 0x2F00);                          /* MOVE.L D0,-(SP) */
    emit_jsr_symbol(cg, NULL, "%_GOTO");
}

/* Apple ABI: leave the current procedure for a point in the enclosing
 * procedure `hops` levels up: make its frame current, then jump. Returns
 * the offset of the jump's displacement field. */
static uint32_t apple_emit_nonlocal_jump(codegen_t *cg, int hops) {
    emit16(cg, 0x206E); emit16(cg, 8);           /* MOVEA.L 8(A6),A0 */
    for (int i = 1; i < hops; i++) {
        emit16(cg, 0x2068); emit16(cg, 8);       /* MOVEA.L 8(A0),A0 */
    }
    emit16(cg, 0x2C48);                          /* MOVEA.L A0,A6 */
    emit16(cg, 0x4EFA);                          /* JMP d16(PC) */
    emit16(cg, 0);
    uint32_t patch = cg->code_size - 2;
    emit16(cg, 0);                               /* Apple's compiler emits this word after the jump */
    return patch;
}

/* Apple ABI: touch the stack below the frame about to be made, so the OS
 * grows a user stack before it is used. Apple's compiler emits
 * `TST.W -(n + $1000)(SP)` ahead of LINK, n being the declared locals and
 * the by-value copies but not the temporaries it adds to the frame later
 * (%_CLASS: TST.W -$1036(SP), LINK A6,#-$38). */
static void apple_emit_stack_probe(codegen_t *cg, int frame_size, int line) {
    if (frame_size + 0x1000 > 32767) {
        cg_error(cg, line, "locals of %d bytes are beyond the reach of the stack probe", frame_size);
        return;
    }
    emit16(cg, 0x4A6F);                             /* TST.W d16(SP) */
    emit16(cg, (uint16_t)(int16_t)(-(frame_size + 0x1000)));
}

static void gen_proc_or_func(codegen_t *cg, ast_node_t *node) {
    if (!node->name[0]) return;

    /* Apple ABI, Clascal: a body inside METHODS OF. It is reached only
     * through its class's method table, so it has no linker symbol; SELF
     * is one more argument, pushed last. */
    bool apple_method = cg->apple_abi && cg->apple_method_class[0] && cg->scope_depth == 0;
    const char *own_name = node->name;
    cg_proc_sig_t *method_sig = NULL;
    int method_class = -1, method_index = -1;
    if (apple_method) {
        const char *dot = strchr(node->name, '.');
        if (dot) own_name = dot + 1;
        method_sig = apple_find_method(cg, cg->apple_method_class, own_name);
        for (int ci = 0; ci < cg->num_classes; ci++)
            if (str_eq_nocase(cg->classes[ci].name, cg->apple_method_class)) method_class = ci;
        for (int mi = 0; method_class >= 0 && mi < cg->classes[method_class].num_methods; mi++)
            if (str_eq_nocase(cg->classes[method_class].methods[mi].name, own_name)) method_index = mi;
        if (!method_sig || method_index < 0) {
            cg_error(cg, node->line, "class '%s' declares no method '%s'", cg->apple_method_class, own_name);
            return;
        }
        if (method_sig->method_abstract || node->str_val[0]) {
            cg_error(cg, node->line, "method '%s': only a plain body of a method declared without ABSTRACT is supported",
                     own_name);
            return;
        }
        if (cg->classes[method_class].methods[method_index].entry >= 0) {
            cg_error(cg, node->line, "method '%s' is defined twice", own_name);
            return;
        }
    }

    /* Check for EXTERNAL/FORWARD */
    bool apple_nested = cg->apple_abi && cg->scope_depth >= 1;
    if (apple_nested && str_eq_nocase(node->str_val, "EXTERNAL")) {
        cg_error(cg, node->line, "nested EXTERNAL procedure '%s' is not supported under the Apple ABI", node->name);
        return;
    }
    if (apple_nested && str_eq_nocase(node->str_val, "FORWARD")) {
        /* Register the signature under the enclosing procedure; a scratch
         * scope stands in for the body's own so the owner comes out right. */
        ast_node_t *plist = NULL;
        for (int i = 0; i < node->num_children; i++)
            if (node->children[i]->type == AST_PARAM_LIST) plist = node->children[i];
        push_scope(cg);
        register_proc_sig(cg, node->name, plist ? plist->children : NULL,
                          plist ? plist->num_children : 0, cg->scope_depth);
        cg_proc_sig_t *fsig = &cg->proc_sigs[cg->num_proc_sigs - 1];
        pop_scope(cg);
        fsig->is_function = (node->type == AST_FUNC_DECL);
        if (fsig->is_function) {
            type_desc_t *rt = func_decl_result_type(cg, node);
            fsig->result_size = rt ? type_load_size(rt) : 0;
            set_sig_result_type(fsig, node);
        }
        return;
    }
    if (str_eq_nocase(node->str_val, "EXTERNAL") || str_eq_nocase(node->str_val, "FORWARD")) {
        /* P54: capture the function return type so callers' expr_size()
         * can correctly size FUNC_CALL expressions. Crucial for pointer-
         * returning funcs like MMU_Base(). */
        type_desc_t *ret_type = NULL;
        if (node->type == AST_FUNC_DECL) {
            for (int j = 0; j < node->num_children; j++) {
                ast_node_t *c = node->children[j];
                if (c->type == AST_TYPE_IDENT ||
                    c->type == AST_TYPE_SUBRANGE ||
                    c->type == AST_TYPE_ARRAY ||
                    c->type == AST_TYPE_RECORD ||
                    c->type == AST_TYPE_SET ||
                    c->type == AST_TYPE_POINTER ||
                    c->type == AST_TYPE_STRING ||
                    c->type == AST_TYPE_PACKED ||
                    c->type == AST_TYPE_ENUM ||
                    c->type == AST_TYPE_FILE) {
                    ret_type = resolve_type(cg, c);
                    break;
                }
            }
        }
        cg_symbol_t *s = add_global_sym(cg, node->name, ret_type);
        if (s) {
            s->is_external = str_eq_nocase(node->str_val, "EXTERNAL");
            s->is_forward = str_eq_nocase(node->str_val, "FORWARD");
        }
        return;
    }

    /* Ensure word alignment before entry point */
    align_code(cg);

    /* P128k: mangle specific known-clashing nested procedure names with
     * the enclosing parent's name ("Parent.Child") so the linker can
     * disambiguate them. We restrict mangling to `Recover` for now —
     * it's declared as a nested procedure in ~19 different parents
     * across the OS source with different semantics (MAKE_DATASEG's
     * does `errnum := error + e_dsbase` while Get_Resources's does
     * `errnum := error`), and an unmangled registration lets the
     * linker pick the wrong body for a caller. Broader nested-proc
     * mangling (every nested proc) breaks other paths where callers
     * legitimately reach a nested proc by its unmangled name through
     * forward declarations. Linker's P128k dot-exact-match rule
     * ensures "Parent.Child" never prefix-matches the parent's own
     * unmangled entry. */
    char entry_name[128];
    const char *reg_name = node->name;
    if (cg->scope_depth >= 1 && cg->scopes[cg->scope_depth - 1].proc_name[0] &&
        strcasecmp(node->name, "Recover") == 0) {
        snprintf(entry_name, sizeof(entry_name), "%s.%s",
                 cg->scopes[cg->scope_depth - 1].proc_name, node->name);
        reg_name = entry_name;
    }

    /* Record entry point. Apple ABI: a nested procedure is private to its
     * module and reached through its signature, not a linker symbol. */
    cg_symbol_t *entry = (apple_nested || apple_method) ? NULL : add_global_sym(cg, reg_name, NULL);
    if (entry) entry->offset = (int)cg->code_size;

    /* Apple ABI: this nested procedure's FORWARD declaration, if any. */
    cg_proc_sig_t *nested_sig = NULL;
    if (apple_nested) {
        int owner = cg->scopes[cg->scope_depth - 1].id;
        for (int i = 0; i < cg->num_proc_sigs; i++)
            if (cg->proc_sigs[i].owner_scope == owner && ident_eq8(cg->proc_sigs[i].name, node->name))
                nested_sig = &cg->proc_sigs[i];
        if (nested_sig && nested_sig->local_entry >= 0) {
            cg_error(cg, node->line, "nested procedure '%s' is defined twice", node->name);
            return;
        }
    }

    push_scope(cg);
    /* P80h3: remember this scope's proc name so exit(name) can tell
     * whether it's exiting the current proc (no static-link walk) or an
     * enclosing proc (walk up N levels). */
    {
        cg_scope_t *sc = current_scope(cg);
        if (sc && own_name[0])
            strncpy(sc->proc_name, own_name, sizeof(sc->proc_name) - 1);
    }
    /* P81 static-link ABI: for procs at depth >= 2, reserve 4 bytes at the
     * top of the local area (-4(A6)) for a static-link slot. Caller passes
     * the correct static-parent A6 in A2; callee copies A2 to -4(A6) in
     * its prologue. emit_frame_access walks this chain to reach outer
     * scopes' locals. Without this, sibling-nested calls corrupted A0
     * because the compiler used the dynamic link as the static link. */
    {
        cg_scope_t *sc = current_scope(cg);
        if (sc && cg->scope_depth >= 2 && !cg->apple_abi) {
            sc->frame_size = 4;  /* reserved for static link at -4(A6) */
        }
    }

    /* Reset per-procedure label state */
    cg->num_labels = 0;
    cg->num_pending_gotos = 0;

    /* Process parameters */
    int param_offset = 8; /* After saved A6 and return address */
    bool has_param_list = false;
    for (int i = 0; i < node->num_children; i++) {
        if (node->children[i]->type == AST_PARAM_LIST) {
            has_param_list = true;
            ast_node_t *params = node->children[i];
            for (int j = 0; j < params->num_children; j++) {
                ast_node_t *param = params->children[j];
                bool is_var = (param->str_val[0] != '\0');
                bool is_routine = cg->apple_abi && (strcmp(param->str_val, "PROCPARAM") == 0 ||
                                                    strcmp(param->str_val, "FUNCPARAM") == 0);
                if (is_routine) is_var = false;
                type_desc_t *ptype = is_routine ? NULL :
                    (param->num_children > 0) ? resolve_type(cg, param->children[0]) : find_type(cg, "integer");
                cg_symbol_t *s = add_local(cg, param->name, ptype, true, is_var);
                if (s) {
                    s->offset = param_offset;
                    int psz;
                    if (is_routine) psz = 8;
                    else if (is_var) psz = 4;
                    else if (!ptype) psz = 2;
                    else if (ptype->size == 4) psz = 4;
                    else if (ptype->size == 1 || ptype->size == 2) psz = 2;
                    else psz = 4;  /* strings/records/arrays by ref (match register_proc_sig) */
                    param_offset += psz;
                    if (param_offset % 2) param_offset++;
                }
            }
        }
    }
    /* If IMPLEMENTATION body has no param list, reconstruct params from
     * the INTERFACE/FORWARD declaration's stored signature */
    if (!has_param_list) {
        cg_proc_sig_t *sig = apple_nested ? nested_sig : apple_method ? method_sig : find_proc_sig(cg, node->name);
        if (!sig && strcasestr(cg->current_file, "SYSG1"))
            fprintf(stderr, "  WARNING: no sig for '%s' in %s (has_param_list=0)\n",
                    node->name, cg->current_file);
        if (sig && sig->num_params > 0) {
            if (strcasestr(cg->current_file, "SYSG1"))
                fprintf(stderr, "  RECONST '%s': %d params\n", node->name, sig->num_params);
            for (int j = 0; j < sig->num_params; j++) {
                type_desc_t *ptype = sig->param_type[j];
                if (!ptype) ptype = find_type(cg, "integer");
                cg_symbol_t *s = add_local(cg, sig->param_name[j], ptype, true, sig->param_is_var[j]);
                if (s) {
                    s->offset = param_offset;
                    /* Prefer sig->param_size[j] (set correctly at
                     * register_proc_sig time when types were fully
                     * resolved). Fall back to ptype-derived calc. */
                    int psz;
                    if (cg->apple_abi && sig->param_is_proc[j]) {
                        psz = 8;
                    } else if (sig->param_size[j] == 2 || sig->param_size[j] == 4) {
                        psz = sig->param_size[j];
                    } else if (sig->param_is_var[j]) psz = 4;
                    else if (!ptype) psz = 2;
                    else if (ptype->size == 4) psz = 4;
                    else if (ptype->size == 1 || ptype->size == 2) psz = 2;
                    else psz = 4;
                    param_offset += psz;
                    if (param_offset % 2) param_offset++;
                }
            }
        }
    }

    int saved_apple_arg_bytes = cg->apple_arg_bytes;
    if (cg->apple_abi) {
        /* Arguments are pushed left to right, so the LAST one sits at
         * 8(A6): mirror the ascending offsets assigned above. */
        cg_scope_t *psc = current_scope(cg);
        int total = param_offset - 8;
        /* A nested procedure's static link is pushed last: it sits at
         * 8(A6), below the declared parameters. */
        int link = (apple_nested || apple_method) ? 4 : 0;
        for (int i = 0; psc && i < psc->num_locals; i++) {
            int next = (i + 1 < psc->num_locals) ? psc->locals[i + 1].offset : param_offset;
            int slot = next - psc->locals[i].offset;
            psc->locals[i].offset = 8 + link + total - (psc->locals[i].offset - 8) - slot;
        }
        cg->apple_arg_bytes = total + link;
        if (apple_method) {
            /* Apple's InWindow(yesno) reads yesno at 12(A6) and pops 6
             * bytes: SELF is at 8(A6). */
            if (method_sig->num_params != (psc ? psc->num_locals : 0))
                cg_error(cg, node->line, "method '%s': parameter list differs from its declaration in the class", own_name);
            cg_symbol_t *self = add_local(cg, "SELF", find_type(cg, cg->apple_method_class), true, false);
            if (self) self->offset = 8;
        }
        for (int i = 0; psc && i < psc->num_locals; i++) {
            /* A one-byte set travels in the LOW byte of its word slot
             * (Apple's Block_Process reads blk_reasons at 9(A6)). */
            type_desc_t *lt = psc->locals[i].type;
            if (lt && lt->kind == TK_SET && lt->size == 1 && !psc->locals[i].is_var_param)
                psc->locals[i].offset += 1;
        }
        /* A by-value aggregate arrives as a pointer; the callee owns a copy
         * in its frame (Apple's prologues: MOVEA.L 8(A6),A0; LEA -34(A6),A1;
         * copy), so assigning to the parameter leaves the caller's alone. */
        for (int i = 0; psc && i < psc->num_locals; i++) {
            cg_symbol_t *ps = &psc->locals[i];
            type_desc_t *lt = ps->type;
            if (!ps->is_param || ps->is_var_param || !lt) continue;
            bool by_address = lt->kind == TK_STRING ||
                              ((lt->kind == TK_RECORD || lt->kind == TK_ARRAY) && lt->size > 4);
            if (!by_address) continue;
            if (lt->size < 4) {
                cg_error(cg, node->line, "by-value string parameter '%s' is shorter than its pointer slot", ps->name);
                continue;
            }
            psc->frame_size += (lt->size + 1) & ~1;
            ps->value_copy_from = ps->offset;
            ps->offset = -psc->frame_size;
            ps->is_param = false;
        }
        /* Procedural parameters: callable through a signature of their own. */
        for (int i = 0; psc && i < node->num_children; i++) {
            if (node->children[i]->type != AST_PARAM_LIST) continue;
            ast_node_t *params = node->children[i];
            for (int j = 0; j < params->num_children; j++) {
                ast_node_t *param = params->children[j];
                bool is_fn = strcmp(param->str_val, "FUNCPARAM") == 0;
                if (!is_fn && strcmp(param->str_val, "PROCPARAM") != 0) continue;
                cg_symbol_t *ps = find_local(cg, param->name);
                ast_node_t *plist = param->num_children > 0 ? param->children[0] : NULL;
                if (!ps || !plist || plist->type != AST_PARAM_LIST) {
                    cg_error(cg, param->line, "procedural parameter '%s' has no usable signature", param->name);
                    continue;
                }
                register_proc_sig(cg, param->name, plist->children, plist->num_children, cg->scope_depth + 1);
                cg_proc_sig_t *psig = &cg->proc_sigs[cg->num_proc_sigs - 1];
                psig->owner_scope = psc->id;
                psig->is_proc_param = true;
                psig->param_frame_off = ps->offset;
                psig->takes_static_link = false;
                psig->is_function = is_fn;
                if (is_fn) {
                    type_desc_t *rt = param->num_children > 1 ? resolve_type(cg, param->children[1]) : NULL;
                    psig->result_size = rt ? type_load_size(rt) : 0;
                    if (param->num_children > 1 && param->children[1]->type == AST_TYPE_IDENT)
                        snprintf(psig->result_type_name, sizeof(psig->result_type_name), "%s",
                                 param->children[1]->name);
                }
            }
        }
        if (!has_param_list) {
            cg_proc_sig_t *rsig = apple_nested ? nested_sig : apple_method ? method_sig : find_proc_sig(cg, node->name);
            for (int j = 0; rsig && j < rsig->num_params; j++)
                if (rsig->param_is_proc[j])
                    cg_error(cg, node->line, "'%s': a body with procedural parameters must repeat its parameter list", node->name);
        }
    }

    /* Register procedure signature for VAR parameter tracking at call sites.
     * nest_depth is the current scope depth (already pushed above).
     * P81b: register a sig for EVERY proc/func body, including parameterless
     * ones. Without this, nested parameterless procs (e.g. SET_INMOTION_SEG)
     * had no sig, so callers didn't pass the static link — the callee's
     * prologue then saved stale A2 into -4(A6), poisoning the static chain.
     *
     * P103: IMPLEMENTATION bodies declared with `(* var x:T *)` asterisk-
     * comment args (Apple Pascal convention to avoid repeating signature)
     * arrive here with NO PARAM_LIST child — the lexer ate the entire
     * `( ... )` as a comment. The INTERFACE pre-pass already registered
     * the real signature (e.g. sfileio's def_mount/real_mount/fs_mount
     * with `var ecode: error; device: integer`). Re-registering with 0
     * params would create a duplicate sig that fs_mount's callers could
     * find first — pushing (value, value) instead of (@ecode, device),
     * passing a nil ecode pointer into def_mount and aborting FS_Mount
     * with error>0 → SYSTEM_ERROR(10707). So only create a new sig when
     * the body genuinely has no prior-registered sig. */
    if (apple_method) {
        /* Declared with its class. */
    } else if (apple_nested) {
        if (!nested_sig) {
            ast_node_t *plist = NULL;
            for (int i = 0; i < node->num_children; i++)
                if (node->children[i]->type == AST_PARAM_LIST) plist = node->children[i];
            register_proc_sig(cg, node->name, plist ? plist->children : NULL,
                              plist ? plist->num_children : 0, cg->scope_depth);
            nested_sig = &cg->proc_sigs[cg->num_proc_sigs - 1];
        }
        nested_sig->nest_depth = cg->scope_depth;
        nested_sig->takes_static_link = true;
        nested_sig->is_function = (node->type == AST_FUNC_DECL);
    } else {
        bool had_params = false;
        for (int i = 0; i < node->num_children; i++) {
            if (node->children[i]->type == AST_PARAM_LIST) {
                ast_node_t *params = node->children[i];
                register_proc_sig(cg, node->name, params->children,
                                  params->num_children, cg->scope_depth);
                had_params = true;
                break;
            }
        }
        if (!had_params) {
            cg_proc_sig_t *existing = find_proc_sig(cg, node->name);
            /* A sig owned by a different parent is a same-named sibling's
             * nested proc (e.g. Get_ProgInfo.Recover vs Make_SProcess's
             * parameterless Recover), never this body's interface decl. */
            const char *my_parent = (cg->scope_depth >= 2)
                ? cg->scopes[cg->scope_depth - 2].proc_name : "";
            bool foreign = existing && existing->parent_proc[0] &&
                           strcasecmp(existing->parent_proc, my_parent) != 0;
            if (!existing || existing->num_params == 0 || foreign) {
                register_proc_sig(cg, node->name, NULL, 0, cg->scope_depth);
                if (cg->apple_abi && existing && !foreign) {
                    /* The interface declaration (maybe imported) carries the result type. */
                    cg_proc_sig_t *body_sig = &cg->proc_sigs[cg->num_proc_sigs - 1];
                    body_sig->is_function = existing->is_function;
                    body_sig->result_size = existing->result_size;
                    memcpy(body_sig->result_type_name, existing->result_type_name,
                           sizeof(body_sig->result_type_name));
                }
            } else if (existing) {
                /* Body for an INTERFACE-declared proc. Keep the real sig;
                 * just refresh its nest_depth to the body's scope. */
                existing->nest_depth = cg->scope_depth;
                existing->takes_static_link = (cg->scope_depth >= 2);
            }
        }
    }

    /* Compiling a procedure BODY clears any prior EXTERNAL flag on this
     * procedure's signature — the body exists, so callers should use the
     * Pascal caller-clean convention for it. */
    if (!apple_nested && !apple_method) {
        cg_proc_sig_t *own_sig = find_proc_sig(cg, node->name);
        if (own_sig) own_sig->is_external = false;
        cg_symbol_t *own_sym = find_global(cg, node->name);
        if (own_sym) own_sym->is_external = false;
    }

    /* Process local declarations (vars, consts, types).
     * Order matters: CONSTs first (so TYPEs can reference them in
     * array bounds and enum ranges), then TYPEs (so VARs can resolve
     * their type names), then VARs. Previously TYPEs were never
     * registered as local, so a local `type djt = ^driverjt` inside
     * a proc stayed unresolved and `var x: ^djt` got an opaque base,
     * making sizeof and array-stride wrong — the bug that let
     * INIT_JTDRIVER corrupt the CPU vector table. */
    for (int i = 0; i < node->num_children; i++) {
        ast_node_t *child = node->children[i];
        if (child->type == AST_CONST_DECL) {
            type_desc_t *tc = find_type(cg, "integer");
            /* Apple ABI: a local CONST belongs to this procedure's scope
             * (scavenger's SetDiskMode declares a constant SETDISKMODE). */
            cg_symbol_t *s = cg->apple_abi ? add_local(cg, child->name, tc, false, false)
                                           : add_global_sym(cg, child->name, tc);
            if (s && child->num_children > 0) {
                /* P71: evaluate unary-minus + ident-ref CONST expressions. */
                ast_node_t *v = child->children[0];
                int val = 0;
                if (v->type == AST_UNARY_OP &&
                    v->num_children > 0 &&
                    v->children[0]->type == AST_INT_LITERAL) {
                    int inner = (int)v->children[0]->int_val;
                    val = (v->op == TOK_MINUS) ? -inner : inner;
                } else if (v->type == AST_IDENT_EXPR) {
                    cg_symbol_t *ref = find_global(cg, v->name);
                    if (!ref) ref = find_imported(cg, v->name);
                    if (ref && ref->is_const) val = ref->offset;
                } else {
                    val = (int)v->int_val;
                }
                if (cg->apple_abi) apple_const_decl(cg, s, child, v, &val, &s->type);
                s->offset = val;
                s->is_const = true;
            }
        }
    }
    /* Two-pass TYPE processing: (1) register each name as a stub so
     * forward references resolve; (2) resolve the actual type
     * definitions. This mirrors what process_declarations does for
     * global types and lets `type djt = ^driverjt; driverjt = record...`
     * work in either source order. */
    for (int i = 0; i < node->num_children; i++) {
        ast_node_t *child = node->children[i];
        if (child->type == AST_TYPE_DECL && child->name[0]) {
            if (!find_type(cg, child->name))
                add_type(cg, child->name, TK_VOID, 0);
        }
    }
    for (int i = 0; i < node->num_children; i++) {
        ast_node_t *child = node->children[i];
        if (child->type == AST_TYPE_DECL && child->num_children > 0 && child->name[0]) {
            type_desc_t *t = resolve_type(cg, child->children[0]);
            if (t) {
                if (t->name[0] && !str_eq_nocase(t->name, child->name)) {
                    type_desc_t *alias = find_type(cg, child->name);
                    if (!alias) alias = add_type(cg, child->name, t->kind, t->size);
                    if (alias) {
                        char saved_name[64];
                        strncpy(saved_name, child->name, sizeof(saved_name) - 1);
                        saved_name[63] = '\0';
                        *alias = *t;
                        strncpy(alias->name, saved_name, sizeof(alias->name) - 1);
                    }
                } else {
                    /* If stub already exists with this name, overwrite in place.
                     * P80c: if the existing type is an IMPORTED record with valid
                     * offsets (from the pre-pass fixup), DON'T overwrite it — the
                     * local resolve_type may produce a copy with zeroed offsets
                     * due to the struct copy corruption bug. Instead, just discard
                     * the locally resolved type and keep the imported one. */
                    type_desc_t *existing = find_type(cg, child->name);
                    if (existing && existing != t) {
                        /* P80g: protect ANY record with valid field offsets from
                     * being overwritten by *existing = *t. The struct copy
                     * creates dangling type pointers (into cg->types which
                     * gets freed after compilation), causing the safety-net
                     * offset recomputation to read garbage sizes. If the
                     * existing record already has correct offsets, keep it. */
                        bool keep_existing = false;
                        if (existing->kind == TK_RECORD &&
                            existing->num_fields > 1 && existing->fields[1].offset > 0) {
                            keep_existing = true;
                        }
                        if (!keep_existing) {
                        char saved_name[64];
                        strncpy(saved_name, child->name, sizeof(saved_name) - 1);
                        saved_name[63] = '\0';
                        *existing = *t;
                        strncpy(existing->name, saved_name, sizeof(existing->name) - 1);
                        /* P80c: verify record field offsets after struct copy.
                         * The *existing = *t copy sometimes produces zeroed offsets
                         * (suspected memory corruption from large type arrays).
                         * Recompute offsets from field sizes as a safety net. */
                        if (existing->kind == TK_RECORD && existing->num_fields > 1 &&
                            existing->fields[1].offset == 0) {
                            int off = 0;
                            for (int fi = 0; fi < existing->num_fields; fi++) {
                                int fs = existing->fields[fi].type ? existing->fields[fi].type->size : 2;
                                if (existing->fields[fi].type && existing->fields[fi].type->kind == TK_STRING && (fs % 2)) fs++;
                                if (fs == 1 && existing->fields[fi].type &&
                                    (existing->fields[fi].type->kind == TK_BYTE || existing->fields[fi].type->kind == TK_CHAR ||
                                     existing->fields[fi].type->kind == TK_SUBRANGE))
                                    fs = 2;
                                if (fs >= 2 && (off % 2)) off++;
                                existing->fields[fi].offset = off;
                                off += fs;
                            }
                            if (off % 2) off++;
                            existing->size = off;
                        }
                        } /* end if (!imported_ok) */
                    } else {
                        strncpy(t->name, child->name, sizeof(t->name) - 1);
                    }
                }
            }
        }
    }
    for (int i = 0; i < node->num_children; i++) {
        ast_node_t *child = node->children[i];
        if (child->type == AST_VAR_DECL)
            process_var_decl(cg, child, false);
    }

    bool is_function = (node->type == AST_FUNC_DECL);
    if (cg->apple_abi) {
        cg_scope_t *lsc = current_scope(cg);
        for (int i = 0; lsc && i < node->num_children; i++)
            if (node->children[i]->type == AST_BLOCK)
                apple_collect_labels(cg, lsc, node->children[i]);
    }
    if (is_function && cg->apple_abi) {
        /* The result variable IS the caller's slot above the arguments.
         * Declared before the nested procedures so they can assign it. */
        cg_proc_sig_t *fsig = apple_nested ? nested_sig : apple_method ? method_sig : find_proc_sig(cg, node->name);
        type_desc_t *rtype = func_decl_result_type(cg, node);
        int rsz = rtype ? type_load_size(rtype) : (fsig ? fsig->result_size : 0);
        if (fsig && rtype && !apple_method) { fsig->result_size = rsz; set_sig_result_type(fsig, node); }
        if (!rtype)
            rtype = find_type(cg, rsz == 4 ? "longint" : rsz == 2 ? "integer" : "boolean");
        if (rsz != 1 && rsz != 2 && rsz != 4) {
            cg_error(cg, node->line, "function '%s' has an unsupported result size %d", node->name, rsz);
        } else {
            cg_symbol_t *rv = add_local(cg, own_name, rtype, false, false);
            if (rv) rv->offset = 8 + cg->apple_arg_bytes;
        }
    }

    /* Generate code for nested procedures/functions FIRST.
     * In Pascal, nested procs are callable from the parent's body.
     * They get their own LINK/UNLK frames and are placed before
     * the parent's code in the output.
     *
     * P114: save/restore label + pending_goto state around nested proc
     * compilation. gen_proc_or_func resets num_labels and num_pending_gotos
     * to 0 (line 4881-2), which drops any pending forward GOTOs from the
     * nested proc that target labels in the parent (e.g. RECOVER's
     * `goto 10` → DS_OPEN's label 10). After the nested proc finishes,
     * its unresolved pending_gotos must be merged back so the parent's
     * AST_LABEL_DECL patching sees them. */
    for (int i = 0; i < node->num_children; i++) {
        ast_node_t *child = node->children[i];
        if (child->type == AST_PROC_DECL || child->type == AST_FUNC_DECL) {
            int save_num_labels = cg->num_labels;
            int save_num_pending = cg->num_pending_gotos;
            typeof(cg->labels) save_labels;
            typeof(cg->pending_gotos) save_pending;
            memcpy(save_labels, cg->labels, sizeof(save_labels));
            memcpy(save_pending, cg->pending_gotos, sizeof(save_pending));

            gen_proc_or_func(cg, child);

            int nested_pending = cg->num_pending_gotos;
            typeof(cg->pending_gotos) nested_gotos;
            memcpy(nested_gotos, cg->pending_gotos, sizeof(nested_gotos));

            memcpy(cg->labels, save_labels, sizeof(cg->labels));
            cg->num_labels = save_num_labels;
            memcpy(cg->pending_gotos, save_pending, sizeof(cg->pending_gotos));
            cg->num_pending_gotos = save_num_pending;

            for (int g = 0; g < nested_pending && cg->num_pending_gotos < 128; g++) {
                cg->pending_gotos[cg->num_pending_gotos] = nested_gotos[g];
                cg->num_pending_gotos++;
            }
        }
    }

    /* For functions, create a local variable for the return value.
     * Must be done BEFORE LINK so frame_size includes the result slot. */
    /* For functions, create a local variable for the return value.
     * In Lisa Pascal, `funcname := expr` assigns to the result slot.
     * We load D0 from this slot before RTS. */
    int func_result_offset = 0;
    if (is_function && node->name[0] && !cg->apple_abi) {
        cg_symbol_t *existing = find_local(cg, node->name);
        if (!existing) {
            /* Try to find return type from function declaration children */
            type_desc_t *rtype = NULL;
            for (int i = 0; i < node->num_children; i++) {
                ast_node_t *ch = node->children[i];
                if (ch->type == AST_IDENT_EXPR && ch->name[0]) {
                    type_desc_t *t = find_type(cg, ch->name);
                    if (t) { rtype = t; break; }
                }
            }
            if (!rtype) rtype = find_type(cg, "boolean"); /* common default for functions */
            int rsz = rtype ? rtype->size : 2;
            if (rsz < 2) rsz = 2;
            cg_scope_t *fsc2 = current_scope(cg);
            if (fsc2) {
                if (rsz >= 2 && (fsc2->frame_size % 2)) fsc2->frame_size++;
                fsc2->frame_size += rsz;
                cg_symbol_t *rv = add_local(cg, node->name, rtype, false, false);
                if (rv) {
                    rv->offset = -(int)fsc2->frame_size;
                    func_result_offset = rv->offset;
                    if (strcasestr(node->name, "GETSPACE") || strcasestr(node->name, "GETFREE"))
                        fprintf(stderr, "  FUNC_RESULT '%s' offset=%d sz=%d type=%s\n",
                                node->name, rv->offset, rsz, rtype ? rtype->name : "?");
                }
            }
        } else {
            func_result_offset = existing->offset;
        }
    }

    cg_scope_t *sc = current_scope(cg);
    int frame_size = sc ? sc->frame_size : 0;
    /* P89g: round frame_size up to an even byte count. LINK A6,#-disp pushes
     * A6 (4 bytes, keeps alignment) then subtracts disp from A7. An odd disp
     * leaves A7 misaligned, which 68000 word/long memory ops require to be
     * even. Block_Process had a single int1 (1-byte) local — frame_size=3
     * (rounded up from 1 to even isn't applied because the local-add code
     * only pads when the next field is >=2 bytes; a lone odd-sized last
     * local stays odd). The misaligned A7 propagates: an interrupt fired
     * on odd SP corrupts the saved exception frame, dispatching Scheduler
     * with garbage and crashing on POP's uninitialized env_save_area. */
    if (frame_size & 1) frame_size++;

    /* Record the actual entry point AFTER nested procs are emitted.
     * Update the global symbol offset to point here, not to the
     * first nested proc's code. */
    align_code(cg);
    if (entry) entry->offset = (int)cg->code_size;

    /* LINK A6,#-frame_size */
    if (strcasestr(cg->current_file, "STARTUP") && strcasestr(node->name, "INITSYS"))
        fprintf(stderr, "  INITSYS LINK: frame_size=%d at offset %u\n", frame_size, cg->code_size);
    if (cg->apple_abi && sc && sc->nonlocal_target) frame_size += 4;
    if (sc) { sc->frame_size = frame_size; sc->hidden_off = -frame_size; }
    if (nested_sig) {
        nested_sig->local_entry = (int32_t)cg->code_size;
        resolve_local_fixups(cg, CG_FIX_CALL, (int)(nested_sig - cg->proc_sigs), 0, cg->code_size, 0);
    }
    cg->apple_sp_temp = 0;
    if (apple_method) cg->classes[method_class].methods[method_index].entry = (int32_t)cg->code_size;
    if (cg->apple_abi && cg->apple_stack_probe) apple_emit_stack_probe(cg, frame_size, node->line);
    emit16(cg, 0x4E56);
    emit16(cg, (uint16_t)(int16_t)(-frame_size));
    if (sc) sc->link_patch = cg->code_size - 2;
    /* P81 static-link ABI: stash caller-provided static parent (passed in A2)
     * into the reserved -4(A6) slot so emit_frame_access can find it. */
    if (cg->scope_depth >= 2 && !cg->apple_abi) {
        emit16(cg, 0x2D4A);  /* MOVE.L A2,-4(A6) */
        emit16(cg, 0xFFFC);
    }
    if (cg->apple_abi && sc && sc->nonlocal_target) {
        /* Apple's prologue for a procedure a nested one jumps into: keep
         * the runtime's segment marker in a hidden local at the bottom of
         * the frame; the arrival code hands it back to %_GOTO. */
        emit16(cg, 0x42A7);                      /* CLR.L -(SP) */
        emit_jsr_symbol(cg, NULL, "%_LSTSG");
        emit16(cg, 0x2D5F);                      /* MOVE.L (SP)+,marker(A6) */
        emit16(cg, (uint16_t)(int16_t)sc->hidden_off);
    }
    for (int i = 0; cg->apple_abi && sc && i < sc->num_locals; i++) {
        cg_symbol_t *ps = &sc->locals[i];
        if (!ps->value_copy_from) continue;
        int longs = ps->type->size / 4, rest = ps->type->size % 4;
        emit16(cg, 0x206E); emit16(cg, (uint16_t)(int16_t)ps->value_copy_from);  /* MOVEA.L slot(A6),A0 */
        emit16(cg, 0x43EE); emit16(cg, (uint16_t)(int16_t)ps->offset);           /* LEA copy(A6),A1 */
        if (longs <= 3) {
            for (int k = 0; k < longs; k++) emit16(cg, 0x22D8);                  /* MOVE.L (A0)+,(A1)+ */
        } else {
            if (longs <= 127) emit16(cg, (uint16_t)(0x7000 | longs));            /* MOVEQ #longs,D0 */
            else { emit16(cg, 0x303C); emit16(cg, (uint16_t)longs); }            /* MOVE.W #longs,D0 */
            emit16(cg, 0x22D8);                                                  /* MOVE.L (A0)+,(A1)+ */
            emit16(cg, 0x5340);                                                  /* SUBQ.W #1,D0 */
            emit16(cg, 0x6EFA);                                                  /* BGT.S loop */
        }
        if (rest & 2) emit16(cg, 0x32D8);                                        /* MOVE.W (A0)+,(A1)+ */
        if (rest & 1) emit16(cg, 0x1290);                                        /* MOVE.B (A0),(A1) */
    }

    /* Generate body */
    for (int i = 0; i < node->num_children; i++) {
        if (node->children[i]->type == AST_BLOCK) {
            gen_statement(cg, node->children[i]);
        }
    }

    /* For functions: load result variable into D0 before returning */
    if (is_function && func_result_offset != 0) {
        int rsz = 2; /* default */
        cg_symbol_t *rv = find_local(cg, node->name);
        if (rv && rv->type) rsz = type_load_size(rv->type);
        if (rsz == 4)
            emit16(cg, 0x202E);  /* MOVE.L offset(A6),D0 */
        else
            emit16(cg, 0x302E);  /* MOVE.W offset(A6),D0 */
        emit16(cg, (uint16_t)(int16_t)func_result_offset);
    }

    if (cg->apple_abi) {
        if (sc && sc->exit_nonlocal) {
            resolve_local_fixups(cg, CG_FIX_EXIT, sc->id, 0, cg->code_size, 0);
            apple_emit_nonlocal_arrival(cg, sc, 0);
        }
        apple_emit_return(cg);
        if (sc) {
            /* WITH temporaries may have grown the frame since LINK. */
            if (sc->frame_size & 1) sc->frame_size++;
            if (sc->frame_size > 32767)
                cg_error(cg, node->line, "locals of '%s' take %d bytes, more than LINK can reserve",
                         node->name, sc->frame_size);
            patch16(cg, sc->link_patch, (uint16_t)(int16_t)(-sc->frame_size));
            for (int i = 0; i < cg->num_frame_patches; i++) {
                if (cg->frame_patches[i].scope != sc->id) continue;
                patch16(cg, cg->frame_patches[i].patch,
                        (uint16_t)(int16_t)(-(sc->frame_size + cg->frame_patches[i].extra)));
                cg->frame_patches[i] = cg->frame_patches[--cg->num_frame_patches];
                i--;
            }
        }
        for (int i = 0; sc && i < cg->num_local_fixups; i++) {
            if (cg->local_fixups[i].kind == CG_FIX_LABEL && cg->local_fixups[i].target == sc->id)
                cg_error(cg, cg->local_fixups[i].line, "GOTO %d: label is never defined in '%s'",
                         cg->local_fixups[i].label, node->name);
            else if (cg->local_fixups[i].kind == CG_FIX_CALL &&
                     cg->proc_sigs[cg->local_fixups[i].target].owner_scope == sc->id)
                cg_error(cg, node->line, "nested procedure '%s' is declared FORWARD but never defined",
                         cg->proc_sigs[cg->local_fixups[i].target].name);
            else
                continue;
            cg->local_fixups[i] = cg->local_fixups[--cg->num_local_fixups];
            i--;
        }
        cg->apple_arg_bytes = saved_apple_arg_bytes;
        pop_scope(cg);
        return;
    }

    /* UNLK A6; RTS */
    emit16(cg, 0x4E5E);
    emit16(cg, 0x4E75);

    pop_scope(cg);
}

/* ========================================================================
 * Top-level generation
 * ======================================================================== */

/* Apple ABI: follow {$S name} at declaration level. */
static void apple_note_segment(codegen_t *cg, ast_node_t *d) {
    if (!cg->apple_abi || d->type != AST_DIRECTIVE || d->str_val[0] != '$' ||
        (d->str_val[1] != 'S' && d->str_val[1] != 's') || (d->str_val[2] != ' ' && d->str_val[2] != '\t'))
        return;
    const char *seg = d->str_val + 2;
    while (*seg == ' ' || *seg == '\t') seg++;
    size_t n = 0;
    while (seg[n] && seg[n] != ' ' && seg[n] != '}' && seg[n] != '*' && n < sizeof(cg->decl_segment) - 1) n++;
    memcpy(cg->decl_segment, seg, n);
    cg->decl_segment[n] = '\0';
}

/* Apple ABI: generate one top-level routine and record its segment. */
static void gen_toplevel_proc(codegen_t *cg, ast_node_t *decl) {
    uint32_t start = cg->code_size;
    gen_proc_or_func(cg, decl);
    if (!cg->apple_abi || cg->code_size == start) return;
    if (cg->num_seg_extents >= CODEGEN_MAX_SEG_EXTENTS) {
        cg_error(cg, decl->line, "too many procedures in one unit to track their segments");
        return;
    }
    snprintf(cg->seg_extents[cg->num_seg_extents].seg, sizeof(cg->seg_extents[0].seg), "%s", cg->decl_segment);
    cg->seg_extents[cg->num_seg_extents].start = start;
    cg->seg_extents[cg->num_seg_extents].end = cg->code_size;
    cg->num_seg_extents++;
}

/* Apple ABI: record `start`..here as one piece of code in the segment in force. */
static void apple_add_extent(codegen_t *cg, uint32_t start, int line) {
    if (cg->code_size == start) return;
    if (cg->num_seg_extents >= CODEGEN_MAX_SEG_EXTENTS) {
        cg_error(cg, line, "too many procedures in one unit to track their segments");
        return;
    }
    snprintf(cg->seg_extents[cg->num_seg_extents].seg, sizeof(cg->seg_extents[0].seg), "%s", cg->decl_segment);
    cg->seg_extents[cg->num_seg_extents].start = start;
    cg->seg_extents[cg->num_seg_extents].end = cg->code_size;
    cg->num_seg_extents++;
}

/* Apple ABI, Clascal: the class-init routine, as Apple's compiler writes it
 * (blkiointr's TTerminal, and the description in UCLASCAL):
 *     PEA 'TTERMINA'; PEA 'NIL     '; PEA sliceTable;
 *     MOVE.W #even,-(SP); MOVE.W #odd,-(SP); MOVE.W #objSize,-(SP)
 *     JSR %_CLASS
 *     JSR method ...        ; never executed: %_CLASS reads them
 *     JSR %_CLASS           ; ends the list
 * %_CLASS takes each JSR for the next method of the class's even slice; a
 * `MOVE.W #slice*256+method,-(SP)` in front of one says otherwise. */
static void apple_emit_class_init(codegen_t *cg, int ci, int line) {
    align_code(cg);
    cg->classes[ci].init_entry = (int32_t)cg->code_size;
    if (cg->apple_stack_probe) apple_emit_stack_probe(cg, 0, line);
    emit16(cg, 0x4E56); emit16(cg, 0);              /* LINK A6,#0 */
    emit16(cg, 0x487A); emit16(cg, 0);              /* PEA name(PC) */
    uint32_t name_patch = cg->code_size - 2;
    emit16(cg, 0x487A); emit16(cg, 0);              /* PEA super(PC) */
    uint32_t super_patch = cg->code_size - 2;
    if (cg->classes[ci].stp_offset == 0) {
        cg_error(cg, line, "class '%s' has no slice table", cg->classes[ci].name);
        return;
    }
    if (cg->classes[ci].stp_iu) {
        emit_iu_base(cg, cg->classes[ci].stp_iu);
        emit16(cg, 0x4868);                         /* PEA table(A0) */
    } else {
        emit16(cg, 0x486D);                         /* PEA table(A5) */
    }
    emit16(cg, (uint16_t)(int16_t)cg->classes[ci].stp_offset);
    emit16(cg, 0x3F3C); emit16(cg, (uint16_t)cg->classes[ci].even_methods);
    emit16(cg, 0x3F3C); emit16(cg, (uint16_t)cg->classes[ci].odd_methods);
    emit16(cg, 0x3F3C); emit16(cg, (uint16_t)cg->classes[ci].object_size);
    emit_jsr_symbol(cg, NULL, "%_CLASS");
    int level = cg->classes[ci].level, number = 0;
    int32_t after = -1;
    for (;;) {
        /* Bodies in the order they were compiled. */
        int next = -1;
        for (int mi = 0; mi < cg->classes[ci].num_methods; mi++) {
            int32_t e = cg->classes[ci].methods[mi].entry;
            if (e > after && (next < 0 || e < cg->classes[ci].methods[next].entry)) next = mi;
        }
        if (next < 0) break;
        after = cg->classes[ci].methods[next].entry;
        if (cg->classes[ci].methods[next].level != level || cg->classes[ci].methods[next].number != number + 1) {
            level = cg->classes[ci].methods[next].level;
            number = cg->classes[ci].methods[next].number - 1;
            emit16(cg, 0x3F3C);                     /* MOVE.W #slice*256+method,-(SP) */
            emit16(cg, (uint16_t)(level << 8 | (number + 1)));
        }
        number++;
        emit16(cg, 0x4EBA); emit16(cg, 0);          /* JSR method(PC) */
        patch_pc16(cg, cg->code_size - 2, (uint32_t)after, line);
    }
    emit_jsr_symbol(cg, NULL, "%_CLASS");
    emit16(cg, 0x4E5E);                             /* UNLK A6 */
    emit16(cg, 0x4E75);                             /* RTS */
    /* The two names: STRING[8], upper case, padded with spaces. */
    const char *names[2] = { cg->classes[ci].super, cg->classes[ci].name };
    uint32_t patches[2] = { super_patch, name_patch };
    for (int k = 0; k < 2; k++) {
        patch_pc16(cg, patches[k], cg->code_size, line);
        emit8(cg, 8);
        size_t len = strlen(names[k]);
        for (size_t c = 0; c < 8; c++)
            emit8(cg, c < len ? (uint8_t)toupper((unsigned char)names[k][c]) : ' ');
        emit8(cg, 0);
    }
}

/* Apple ABI, Clascal: compile a METHODS OF block and its class-init routine. */
static void apple_gen_methods(codegen_t *cg, ast_node_t *methods) {
    int ci = -1;
    for (int i = 0; i < cg->num_classes; i++)
        if (str_eq_nocase(cg->classes[i].name, methods->name)) ci = i;
    if (ci < 0) {
        cg_error(cg, methods->line, "METHODS OF %s: no such class is declared in this unit", methods->name);
        return;
    }
    if (cg->classes[ci].implemented) {
        cg_error(cg, methods->line, "METHODS OF %s appears twice", methods->name);
        return;
    }
    cg->classes[ci].implemented = true;
    char segment[sizeof(cg->decl_segment)];
    memcpy(segment, cg->decl_segment, sizeof(segment));
    snprintf(cg->apple_method_class, sizeof(cg->apple_method_class), "%s", cg->classes[ci].name);
    for (int k = 0; k < methods->num_children; k++) {
        ast_node_t *m = methods->children[k];
        apple_note_segment(cg, m);
        if (m->type == AST_PROC_DECL || m->type == AST_FUNC_DECL) {
            gen_toplevel_proc(cg, m);
        } else if (m->type == AST_BLOCK && m->num_children > 0) {
            cg_error(cg, m->line, "class '%s': a creation block with statements is not supported under the Apple ABI",
                     methods->name);
        }
    }
    cg->apple_method_class[0] = '\0';
    /* The class-init routine reaches the bodies with JSR d16(PC). */
    if (strcmp(segment, cg->decl_segment) != 0) {
        cg_error(cg, methods->line, "METHODS OF %s: all of it must be in one segment", methods->name);
        return;
    }
    uint32_t start = cg->code_size;
    apple_emit_class_init(cg, ci, methods->line);
    apple_add_extent(cg, start, methods->line);
}

/* Apple ABI: the initialization entry a unit used by a Clascal unit has. */
static cg_proc_sig_t *apple_find_unit_body(codegen_t *cg, const char *unit_name) {
    for (int i = 0; i < cg->imported_proc_sigs_count; i++) {
        cg_proc_sig_t *b = &cg->imported_proc_sigs[i];
        if (b->is_unit_body && str_eq_nocase(b->name, unit_name)) return b;
    }
    return NULL;
}

/* Apple ABI: the unit's initialization entry, named after the unit. Apple's
 * compiler gives one to a unit that implements classes or USES a unit that
 * has one (blkiointr and blockio have it, UClascal and pasheap do not):
 *     LINK A6,#0; JSR %_UNIT; JSR <each used unit's entry, in USES order>;
 *     JSR <each class-init routine>; UNLK A6; RTS
 * %_UNIT returns past the rest when the unit was initialized before. */
static void apple_emit_unit_body(codegen_t *cg, ast_node_t *unit) {
    bool needed = false;
    for (int ci = 0; ci < cg->num_classes; ci++)
        if (cg->classes[ci].implemented) needed = true;
    for (int s = 0; s < unit->num_children; s++)
        for (int u = 0; u < unit->children[s]->num_children; u++) {
            ast_node_t *uses = unit->children[s]->children[u];
            for (int k = 0; uses->type == AST_USES && k < uses->num_children; k++)
                if (apple_find_unit_body(cg, uses->children[k]->name)) needed = true;
        }
    for (int ci = 0; ci < cg->num_classes; ci++)
        if (!cg->classes[ci].implemented)
            cg_error(cg, unit->line, "class '%s' has no METHODS OF block in this unit", cg->classes[ci].name);
    if (!needed) return;

    align_code(cg);
    uint32_t start = cg->code_size;
    cg_symbol_t *entry = add_global_sym(cg, unit->name, NULL);
    if (!entry || !cg->proc_sigs || cg->num_proc_sigs >= CODEGEN_MAX_PROC_SIGS) {
        cg_error(cg, unit->line, "no room for the unit's initialization entry");
        return;
    }
    entry->offset = (int)start;
    cg_proc_sig_t *sig = &cg->proc_sigs[cg->num_proc_sigs++];
    memset(sig, 0, sizeof(*sig));
    snprintf(sig->name, sizeof(sig->name), "%s", unit->name);
    sig->is_unit_body = true;
    sig->nest_depth = 1;
    sig->local_entry = -1;
    snprintf(cg->apple_unit_entry, sizeof(cg->apple_unit_entry), "%s", unit->name);

    if (cg->apple_stack_probe) apple_emit_stack_probe(cg, 0, unit->line);
    emit16(cg, 0x4E56); emit16(cg, 0);              /* LINK A6,#0 */
    emit_jsr_symbol(cg, NULL, "%_UNIT");
    for (int s = 0; s < unit->num_children; s++)
        for (int u = 0; u < unit->children[s]->num_children; u++) {
            ast_node_t *uses = unit->children[s]->children[u];
            for (int k = 0; uses->type == AST_USES && k < uses->num_children; k++) {
                cg_proc_sig_t *body = apple_find_unit_body(cg, uses->children[k]->name);
                if (body) emit_jsr_symbol(cg, NULL, body->name);
            }
        }
    for (int ci = 0; ci < cg->num_classes; ci++) {
        if (cg->classes[ci].init_entry < 0) continue;
        emit16(cg, 0x4EBA); emit16(cg, 0);          /* JSR class-init(PC) */
        patch_pc16(cg, cg->code_size - 2, (uint32_t)cg->classes[ci].init_entry, unit->line);
    }
    emit16(cg, 0x4E5E);                             /* UNLK A6 */
    emit16(cg, 0x4E75);                             /* RTS */
    apple_add_extent(cg, start, unit->line);
}

static void gen_unit(codegen_t *cg, ast_node_t *unit) {
    if (cg->apple_abi && cg->apple_iu_number_of && unit->int_val) {
        cg->apple_in_iu = true;
        cg->apple_iu_number = cg->apple_iu_number_of(unit->name);
        cg->apple_iu_shared = unit->int_val == 2;
    }

    if (cg->apple_abi) {
        /* {$S} given before the header, after it, or in the INTERFACE. */
        ast_node_t lead;
        memset(&lead, 0, sizeof(lead));
        lead.type = AST_DIRECTIVE;
        memcpy(lead.str_val, unit->str_val, sizeof(lead.str_val));
        apple_note_segment(cg, &lead);
        for (int i = 0; i < unit->num_children; i++) {
            apple_note_segment(cg, unit->children[i]);
            for (int j = 0; unit->children[i]->type == AST_INTERFACE && j < unit->children[i]->num_children; j++)
                apple_note_segment(cg, unit->children[i]->children[j]);
        }
    }

    /* Process INTERFACE section — just collect declarations */
    for (int i = 0; i < unit->num_children; i++) {
        if (unit->children[i]->type == AST_INTERFACE) {
            process_declarations(cg, unit->children[i], true);
        }
    }

    /* Process IMPLEMENTATION section — generate code */
    for (int i = 0; i < unit->num_children; i++) {
        if (unit->children[i]->type == AST_IMPLEMENTATION) {
            ast_node_t *impl = unit->children[i];
            cg->apple_decl_private = true;
            process_declarations(cg, impl, true);
            cg->apple_decl_private = false;

            /* Generate code for procedures/functions and methods */
            for (int j = 0; j < impl->num_children; j++) {
                apple_note_segment(cg, impl->children[j]);
                if (impl->children[j]->type == AST_PROC_DECL ||
                    impl->children[j]->type == AST_FUNC_DECL) {
                    gen_toplevel_proc(cg, impl->children[j]);
                } else if (impl->children[j]->type == AST_METHODS && cg->apple_abi) {
                    apple_gen_methods(cg, impl->children[j]);
                } else if (impl->children[j]->type == AST_METHODS) {
                    /* METHODS OF section */
                    ast_node_t *methods = impl->children[j];
                    for (int k = 0; k < methods->num_children; k++) {
                        if (methods->children[k]->type == AST_PROC_DECL ||
                            methods->children[k]->type == AST_FUNC_DECL) {
                            gen_proc_or_func(cg, methods->children[k]);
                        }
                    }
                }
            }
        }
    }
    if (cg->apple_abi) {
        apple_emit_unit_body(cg, unit);
        cg->apple_iu_data_size = (cg->apple_iu_top + 1) & ~1;
    }
}

static void gen_program(codegen_t *cg, ast_node_t *prog) {
    process_declarations(cg, prog, true);

    /* Emit a BRA.W forward to the main body — nested procs come first
     * but the entry point must be at offset 0 for the boot ROM.
     * BRA.W uses PC-relative displacement, no relocation needed. */
    bool apple_main = cg->apple_abi && cg->apple_main_program;
    uint32_t bra_fixup = cg->code_size;
    if (!apple_main) {
        emit16(cg, 0x6000);  /* BRA.W */
        emit16(cg, 0x0000);  /* Placeholder displacement — patched below */
    }

    /* Generate code for all procedures/functions */
    for (int i = 0; i < prog->num_children; i++) {
        ast_node_t *child = prog->children[i];
        apple_note_segment(cg, child);
        if (child->type == AST_PROC_DECL || child->type == AST_FUNC_DECL) {
            gen_toplevel_proc(cg, child);
        } else if (child->type == AST_METHODS && cg->apple_abi) {
            cg_error(cg, child->line, "METHODS OF in a PROGRAM is not supported under the Apple ABI");
        } else if (child->type == AST_METHODS) {
            for (int j = 0; j < child->num_children; j++) {
                if (child->children[j]->type == AST_PROC_DECL ||
                    child->children[j]->type == AST_FUNC_DECL) {
                    gen_proc_or_func(cg, child->children[j]);
                }
            }
        }
    }

    /* Ensure word alignment before main body — 68000 requires even PC */
    align_code(cg);
    /* Patch the BRA.W displacement to jump to the main body.
     * BRA.W: target = PC + displacement, where PC = BRA_addr + 2.
     * So displacement = body_offset - (bra_fixup + 2). */
    uint32_t body_offset = cg->code_size;
    if (apple_main) {
        /* The preamble %_INIT documents (source-osintpaslib) and Apple's
         * kernel main program has: the loader enters here with the eight
         * A5-link longs on the stack; LINK A5 makes them 0..28(A5). */
        cg->program_entry = (int32_t)body_offset;
        emit_jsr_symbol(cg, NULL, "%_BEGIN");
        emit16(cg, 0x4E56); emit16(cg, 0);      /* LINK A6,#0 */
        emit16(cg, 0x2C5F);                     /* MOVEA.L (SP)+,A6 */
        emit16(cg, 0x4E55); emit16(cg, 0);      /* LINK A5,#0 */
        emit16(cg, 0x9FED); emit16(cg, 0x0010); /* SUBA.L 16(A5),SP — unit globals */
        emit_jsr_symbol(cg, NULL, "%_INIT");
    } else {
        int16_t displacement = (int16_t)(body_offset - (bra_fixup + 2));
        if (strcasestr(cg->current_file, "STARTUP")) {
            fprintf(stderr, "STARTUP BRA.W: bra_fixup=%u body_offset=%u displacement=%d (0x%04X) target_odd=%d\n",
                    bra_fixup, body_offset, displacement, (uint16_t)displacement, body_offset & 1);
        }
        cg->code[bra_fixup + 2] = (displacement >> 8) & 0xFF;
        cg->code[bra_fixup + 3] = displacement & 0xFF;
    }

    /* Generate the main body (BEGIN...END block) */
    for (int i = 0; i < prog->num_children; i++) {
        if (prog->children[i]->type == AST_BLOCK) {
            gen_statement(cg, prog->children[i]);
        }
    }
    if (apple_main) {
        emit_jsr_symbol(cg, NULL, "%_TERM");
        emit16(cg, 0x4E5D);                     /* UNLK A5 */
        emit_jsr_symbol(cg, NULL, "%_END");
        emit16(cg, 0x4E75);                     /* RTS */
        emit16(cg, 0x4E5E);                     /* UNLK A6 */
        emit16(cg, 0x4E75);                     /* RTS */
        return;
    }

    /* RTS at end of program (if there was executable code) */
    if (cg->code_size > 4) {  /* More than just the BRA */
        emit16(cg, 0x4E75);
    }
}

/* ========================================================================
 * Public API
 * ======================================================================== */

void codegen_init(codegen_t *cg) {
    memset(cg, 0, sizeof(codegen_t));
    cg->program_entry = -1;
    cg->proc_sigs = calloc(CODEGEN_MAX_PROC_SIGS, sizeof(cg_proc_sig_t));
    init_builtin_types(cg);
}

void codegen_free(codegen_t *cg) {
    if (cg->proc_sigs) free(cg->proc_sigs);
    memset(cg, 0, sizeof(codegen_t));
}

/* Register a procedure signature for VAR parameter tracking */
static void register_proc_sig(codegen_t *cg, const char *name, ast_node_t *params[], int num_params, int nest_depth) {
    if (!cg->proc_sigs || cg->num_proc_sigs >= CODEGEN_MAX_PROC_SIGS) return;
    /* If a sig for this name already exists (forward/interface declaration),
     * update its nest_depth when we see the real body. */
    for (int i = 0; i < cg->num_proc_sigs && !(cg->apple_abi && nest_depth >= 2); i++) {
        if (strcasecmp(cg->proc_sigs[i].name, name) == 0) {
            if (nest_depth > 0) {
                cg->proc_sigs[i].nest_depth = nest_depth;
                cg->proc_sigs[i].takes_static_link = (nest_depth >= 2);
            }
            /* Fall through and still create a new entry to keep existing
             * behavior (caller may add another sig for the body). */
            break;
        }
    }
    /* Log signature registrations for key boot procedures */
    cg_proc_sig_t *sig = &cg->proc_sigs[cg->num_proc_sigs++];
    strncpy(sig->name, name, 63);
    sig->nest_depth = nest_depth;
    sig->takes_static_link = (nest_depth >= 2);
    /* P128k: capture the enclosing (parent) procedure's name so
     * find_proc_sig can prefer a nested sig whose parent matches the
     * current compilation scope. A top-level (depth 1) proc has no
     * parent. When nest_depth >= 2, the parent is the innermost scope
     * that's ALREADY open at registration time. register_proc_sig is
     * called during parse/analysis of the parent's declaration block —
     * the parent's scope is cg->scopes[cg->scope_depth-1]. */
    /* register_proc_sig is called AFTER push_scope for the procedure being
     * registered — so scopes[scope_depth-1] is the current proc's own scope.
     * The real enclosing parent is at scopes[scope_depth-2]. Top-level procs
     * have scope_depth == 1 and thus no parent. */
    sig->parent_proc[0] = '\0';
    sig->owner_scope = 0;
    sig->local_entry = -1;
    if (nest_depth >= 2 && cg->scope_depth >= 2) {
        const char *p = cg->scopes[cg->scope_depth - 2].proc_name;
        if (p && p[0]) strncpy(sig->parent_proc, p, 63);
        if (cg->apple_abi) sig->owner_scope = cg->scopes[cg->scope_depth - 2].id;
    }
    sig->num_params = num_params < CODEGEN_MAX_PARAMS ? num_params : CODEGEN_MAX_PARAMS;
    for (int i = 0; i < sig->num_params; i++) {
        /* str_val[0] != '\0' means VAR parameter (set by parser) */
        sig->param_is_var[i] = (params[i]->str_val[0] != '\0');
        strncpy(sig->param_name[i], params[i]->name, 63);
        /* Resolve and store the parameter type */
        type_desc_t *ptype = NULL;
        if (params[i]->num_children > 0)
            ptype = resolve_type(cg, params[i]->children[0]);
        sig->param_type[i] = ptype;
        /* P102: snapshot the type name (if any) at registration time so
         * callers can re-resolve by name if the pointer becomes stale
         * across compilation-unit boundaries. Also capture from the AST
         * directly when the type node is a plain identifier — even if
         * resolve_type returned NULL or an entry with a different name
         * (e.g. 8-char collision mapping LogicalAddress → logicaladr). */
        sig->param_type_name[i][0] = '\0';
        if (params[i]->num_children > 0) {
            ast_node_t *tn = params[i]->children[0];
            if (tn && tn->type == AST_TYPE_IDENT && tn->name[0])
                strncpy(sig->param_type_name[i], tn->name, 63);
        }
        if (!sig->param_type_name[i][0] && ptype && ptype->name[0])
            strncpy(sig->param_type_name[i], ptype->name, 63);
        /* Snapshot the kind at registration time. The ptype pointer can go
         * stale across compilation units because shared_types entries get
         * re-used for unrelated types with 8-char-colliding names (e.g.
         * HWINT's LogicalAddress and EXCEPRES's local logicaladr record).
         * This captures the correct kind so ARG_BY_REF doesn't flip. */
        sig->param_type_kind[i] = ptype ? (int)ptype->kind : 0;
        sig->param_is_proc[i] = false;
        if (cg->apple_abi && (strcmp(params[i]->str_val, "PROCPARAM") == 0 ||
                              strcmp(params[i]->str_val, "FUNCPARAM") == 0)) {
            /* Apple: routine address pushed first, then its static link. */
            sig->param_is_proc[i] = true;
            sig->param_is_var[i] = false;
            sig->param_type[i] = NULL;
            sig->param_type_kind[i] = 0;
            sig->param_size[i] = 8;
        } else
        if (sig->param_is_var[i]) {
            sig->param_size[i] = 4;  /* VAR params are always pointers */
        } else if (!ptype) {
            sig->param_size[i] = 2;  /* unresolved — fallback to word */
        } else if (ptype->size == 4) {
            sig->param_size[i] = 4;  /* longint, pointer, real */
        } else if (ptype->size == 1 || ptype->size == 2) {
            sig->param_size[i] = 2;  /* byte/char/int/bool/enum all push as word */
        } else {
            /* String, record, array value params: Apple Pascal passes by
             * reference (4-byte pointer to the data). Frame layout below
             * must match this — non-primitive value params occupy 4 bytes. */
            sig->param_size[i] = 4;
        }
    }
}

/* Lisa Pascal identifiers are significant to 8 characters. */
static bool ident_eq8(const char *a, const char *b) {
    for (int i = 0; i < 8; i++) {
        if (toupper((unsigned char)a[i]) != toupper((unsigned char)b[i])) return false;
        if (!a[i]) return true;
    }
    return true;
}

/* Helper — does this sig have all params resolved to non-null types? */
static bool sig_is_fully_resolved(cg_proc_sig_t *sig) {
    for (int j = 0; j < sig->num_params; j++) {
        if (!sig->param_type[j]) return false;
    }
    return true;
}

/* Look up a procedure signature by name.
 *
 * Priority (most to least preferred):
 *   1. Local non-external with all params resolved.
 *   2. Local non-external (params may be partial).
 *   3. Imported non-external with all params resolved.
 *   4. Imported non-external (params may be partial).
 *   5. Any external declaration (forward decl).
 *
 * P89d: added the "fully resolved" tier. Without it, the first non-external
 * entry wins even if its param_type[*] are NULL (forward-decl parsed before
 * the param's type was known). For MAP_SYSLOCAL(c_pcb: ptr_pcb) that meant
 * Scheduler's cross-unit call pushed c_pcb as a WORD (param_size=2 fallback
 * for unresolved ptype), truncating the pointer and making MAP_SYSLOCAL
 * read junk via the MMU-mapped frame. With this fix, Scheduler picks the
 * later registration where ptr_PCB resolved to a 4-byte pointer. */
static cg_proc_sig_t *find_proc_sig(codegen_t *cg, const char *name) {
    cg_proc_sig_t *local_partial = NULL;
    cg_proc_sig_t *imp_resolved = NULL;
    cg_proc_sig_t *imp_partial = NULL;
    cg_proc_sig_t *fallback = NULL;
    if (cg->apple_abi) {
        /* Nested procedures are visible only inside the procedure that
         * declares them; the innermost declaration wins. */
        for (int d = cg->scope_depth - 1; d >= 0; d--)
            for (int i = 0; i < cg->num_proc_sigs; i++)
                if (cg->proc_sigs[i].owner_scope == cg->scopes[d].id &&
                    ident_eq8(cg->proc_sigs[i].name, name))
                    return &cg->proc_sigs[i];
    }
    /* P128k tier-0: for known-clashing nested procedure names (just
     * "Recover" for now), prefer a sig whose parent_proc matches an
     * ancestor scope. Keeps the resolution correct inside Get_Resources
     * (returns Get_Resources.Recover) while leaving other nested procs
     * alone. Kept narrow because broader tier-0 affected callers that
     * reach nested procs through forward declarations. */
    if (cg->proc_sigs && cg->scope_depth >= 1 &&
        strcasecmp(name, "Recover") == 0) {
        cg_proc_sig_t *parent_resolved = NULL;
        cg_proc_sig_t *parent_partial = NULL;
        for (int i = 0; i < cg->num_proc_sigs; i++) {
            cg_proc_sig_t *s = &cg->proc_sigs[i];
            if (strcasecmp(s->name, name) != 0) continue;
            if (s->method_class[0] || s->is_unit_body) continue;
            if (s->is_external) continue;
            if (!s->parent_proc[0]) continue;
            for (int d = cg->scope_depth - 1; d >= 0; d--) {
                const char *anc = cg->scopes[d].proc_name;
                if (!anc || !anc[0]) continue;
                if (strcasecmp(s->parent_proc, anc) == 0) {
                    if (sig_is_fully_resolved(s)) {
                        if (!parent_resolved) parent_resolved = s;
                    } else if (!parent_partial) {
                        parent_partial = s;
                    }
                    break;
                }
            }
        }
        if (parent_resolved) return parent_resolved;
        if (parent_partial) return parent_partial;
    }
    /* Search local signatures */
    if (cg->proc_sigs) {
        for (int i = 0; i < cg->num_proc_sigs; i++) {
            cg_proc_sig_t *s = &cg->proc_sigs[i];
            if (strcasecmp(s->name, name) != 0) continue;
            if (s->method_class[0] || s->is_unit_body) continue;
            if (s->owner_scope) continue;
            if (!s->is_external) {
                if (sig_is_fully_resolved(s)) return s;   /* tier 1 */
                if (!local_partial) local_partial = s;
            } else if (!fallback) {
                fallback = s;
            }
        }
    }
    if (local_partial) return local_partial;              /* tier 2 */
    /* Search imported signatures */
    if (cg->imported_proc_sigs) {
        for (int i = 0; i < cg->imported_proc_sigs_count; i++) {
            cg_proc_sig_t *s = &cg->imported_proc_sigs[i];
            if (strcasecmp(s->name, name) != 0) continue;
            if (s->method_class[0] || s->is_unit_body) continue;
            if (!s->is_external) {
                if (sig_is_fully_resolved(s)) {
                    if (!imp_resolved) imp_resolved = s;
                } else if (!imp_partial) {
                    imp_partial = s;
                }
            } else if (!fallback) {
                fallback = s;
            }
        }
    }
    if (imp_resolved) return imp_resolved;                /* tier 3 */
    if (imp_partial) return imp_partial;                  /* tier 4 */
    if (fallback) return fallback;                        /* tier 5 */

    /* P102b: 8-char-significant fallback, mirroring the linker.
     * STARTUP calls INIT_TWIGGGLOB (3 Gs, 14 chars); the decl is
     * INIT_TWIGGLOB (2 Gs, 13 chars). No exact strcasecmp match —
     * but under Apple's 8-char rule they're the same identifier.
     * Pick the candidate with the longest common prefix (LCP) so
     * INIT_TWIGGGLOB → INIT_TWIGGLOB (LCP 10) beats
     * INIT_TWIGGGLOB → INIT_TWIG_TABLE (LCP 9).
     *
     * P102c: require BOTH the reference and the candidate to be >= 8
     * chars before the prefix match applies. Short names (< 8 chars)
     * are distinct identifiers under Apple's rule and must only match
     * via exact strcasecmp (the tiers above). Without this guard, a
     * WITH-field ident like `Dimcont` (7 chars) LCP-matches
     * `DimContrast` (11 chars) and the compiler treats a field read as
     * a no-arg proc call — emitting a spurious JSR that corrupts the
     * stack and, downstream, the sysglobal free-list fwdlink RELSPACE
     * later walks. */
    size_t rlen = strlen(name);
    if (rlen < 8) return NULL;
    cg_proc_sig_t *best_local = NULL,   *best_imp = NULL,   *best_fb = NULL;
    size_t best_local_lcp = 0,          best_imp_lcp = 0,   best_fb_lcp = 0;
    #define LCP_UPDATE(cand, best, best_lcp) do {                          \
        if (strlen((cand)->name) < 8) break;                              \
        const char *a = (cand)->name; const char *b = name; size_t l = 0; \
        while (a[l] && b[l] &&                                             \
               toupper((unsigned char)a[l]) == toupper((unsigned char)b[l])) \
            l++;                                                           \
        if (!(best) || l > (best_lcp)) { (best) = (cand); (best_lcp) = l; } \
    } while (0)
    if (cg->proc_sigs) {
        for (int i = 0; i < cg->num_proc_sigs; i++) {
            cg_proc_sig_t *s = &cg->proc_sigs[i];
            if (strncasecmp(s->name, name, 8) != 0) continue;
            if (s->method_class[0] || s->is_unit_body) continue;
            if (s->owner_scope) continue;
            if (!s->is_external && sig_is_fully_resolved(s)) {
                LCP_UPDATE(s, best_local, best_local_lcp);
            } else if (s->is_external) {
                LCP_UPDATE(s, best_fb, best_fb_lcp);
            }
        }
    }
    if (best_local) return best_local;
    if (cg->imported_proc_sigs) {
        for (int i = 0; i < cg->imported_proc_sigs_count; i++) {
            cg_proc_sig_t *s = &cg->imported_proc_sigs[i];
            if (strncasecmp(s->name, name, 8) != 0) continue;
            if (s->method_class[0] || s->is_unit_body) continue;
            if (!s->is_external && sig_is_fully_resolved(s)) {
                LCP_UPDATE(s, best_imp, best_imp_lcp);
            } else if (s->is_external) {
                LCP_UPDATE(s, best_fb, best_fb_lcp);
            }
        }
    }
    #undef LCP_UPDATE
    if (best_imp) return best_imp;
    return best_fb;
}

bool codegen_generate(codegen_t *cg, ast_node_t *ast) {
    if (!ast) return false;

    switch (ast->type) {
        case AST_UNIT:
            gen_unit(cg, ast);
            break;
        case AST_PROGRAM:
            gen_program(cg, ast);
            break;
        case AST_FRAGMENT:
            /* Code fragment: treat like a program body */
            gen_program(cg, ast);
            break;
        case AST_EMPTY:
            /* Empty file (e.g., directive-only) */
            break;
        default:
            cg_error(cg, 0, "unexpected AST type at top level: %s", ast_type_name(ast->type));
            return false;
    }

    return cg->num_errors == 0;
}

const uint8_t *codegen_get_code(codegen_t *cg, uint32_t *size) {
    if (size) *size = cg->code_size;
    return cg->code;
}

bool codegen_write_obj(codegen_t *cg, const char *filename) {
    FILE *f = fopen(filename, "wb");
    if (!f) return false;

    /* Write header */
    fwrite("LOBJ", 1, 4, f);
    uint32_t version = 1;
    fwrite(&version, 4, 1, f);
    fwrite(&cg->code_size, 4, 1, f);

    uint32_t num_syms = 0;
    for (int i = 0; i < cg->num_globals; i++) {
        if (cg->globals[i].name[0]) num_syms++;
    }
    fwrite(&num_syms, 4, 1, f);

    /* Write code */
    fwrite(cg->code, 1, cg->code_size, f);

    /* Write symbol table */
    for (int i = 0; i < cg->num_globals; i++) {
        cg_symbol_t *s = &cg->globals[i];
        if (!s->name[0]) continue;
        uint8_t type = s->is_external ? 1 : 0;
        uint8_t flags = 4; /* defined */
        uint8_t namelen = (uint8_t)strlen(s->name);
        int32_t value = s->offset;
        fwrite(&type, 1, 1, f);
        fwrite(&flags, 1, 1, f);
        fwrite(&namelen, 1, 1, f);
        fwrite(s->name, 1, namelen, f);
        fwrite(&value, 4, 1, f);
    }

    /* Write relocations */
    uint32_t num_relocs = cg->num_relocs;
    fwrite(&num_relocs, 4, 1, f);
    for (int i = 0; i < cg->num_relocs; i++) {
        cg_reloc_t *r = &cg->relocs[i];
        uint8_t namelen = (uint8_t)strlen(r->symbol);
        fwrite(&r->offset, 4, 1, f);
        fwrite(&r->size, 4, 1, f);
        fwrite(&namelen, 1, 1, f);
        fwrite(r->symbol, 1, namelen, f);
    }

    fclose(f);
    printf("Wrote: %s (%u bytes code, %d symbols, %d relocs)\n",
           filename, cg->code_size, (int)num_syms, cg->num_relocs);
    return true;
}

int codegen_get_error_count(codegen_t *cg) {
    return cg->num_errors;
}

/* intrinsic_lib.c: intrinsic library files in Apple's object format.
 *
 * Object block header (source-OBJIO.TEXT): 4 bytes holding
 * ((headerByte + 1) << 24) | blockSize, where blockSize counts the header.
 */

#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

/* ========================================================================
 * Intrinsic library files
 * ======================================================================== */

#include <ctype.h>
#include "intrinsic_lib.h"

static void lib_put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void lib_put32(uint8_t *p, uint32_t v) { lib_put16(p, v >> 16); lib_put16(p + 2, v); }

/* Block header: type byte, 24-bit size that includes the header. */
static void lib_block(uint8_t *p, uint8_t type, uint32_t size) {
    lib_put32(p, size);
    p[0] = type;
}

static void lib_name8(uint8_t *p, const char *name) {
    size_t n = strnlen(name, 8);
    memset(p, ' ', 8);
    memcpy(p, name, n);
}

enum {
    LIB_VERSION_SIZE = 4 + 24, LIB_SEGLOC_ENTRY = 28, LIB_UNITIDX_ENTRY = 12,
    LIB_UNITTAB_ENTRY = 12, LIB_SEGTAB_ENTRY = 18, LIB_UNITBLOCK_HDR = 4 + 26,
    LIB_MODNAME_SIZE = 4 + 20, LIB_ENTRY_SIZE = 4 + 20, LIB_CODE_HDR = 8,
    LIB_END_SIZE = 8, LIB_EOF_SIZE = 4
};

static int lib_order_by_number(const void *a, const void *b) {
    return *(const int *)a - *(const int *)b;
}

uint8_t *intrinsic_library_build(const linker_t *lk, int file_number,
                                 const lib_unit_t *units, int num_units, uint32_t *out_size) {
    if (!lk->intrinsic_lib || lk->num_out_segs == 0) {
        fprintf(stderr, "ERROR: intrinsic_library_build: not an intrinsic library link\n");
        return NULL;
    }
    /* Segments left as Apple's are not in the file. */
    int emit[LINK_MAX_SEGMENTS];
    int nsegs = 0;
    for (int s = 0; s < lk->num_out_segs; s++)
        if (!lk->out_seg_external[s]) emit[nsegs++] = s;
    if (nsegs == 0) {
        fprintf(stderr, "ERROR: intrinsic_library_build: no segment of the library is ours\n");
        return NULL;
    }
    int max_unit = 0;
    for (int u = 0; u < num_units; u++) {
        if (units[u].number < 1 || units[u].number > 128 || (units[u].type != 1 && units[u].type != 2) ||
            (units[u].interface_len & 1)) {
            fprintf(stderr, "ERROR: intrinsic_library_build: bad unit '%s' (number %d, type %d)\n",
                    units[u].name, units[u].number, units[u].type);
            return NULL;
        }
        if (units[u].number > max_unit) max_unit = units[u].number;
    }

    /* Tables list segments and units by ascending number, as Apple's do. */
    int seg_by_number[LINK_MAX_SEGMENTS][2];
    for (int k = 0; k < nsegs; k++) { seg_by_number[k][0] = lk->out_seg_number[emit[k]]; seg_by_number[k][1] = emit[k]; }
    qsort(seg_by_number, (size_t)nsegs, sizeof(seg_by_number[0]), lib_order_by_number);
    int (*unit_by_number)[2] = calloc((size_t)num_units + 1, sizeof(*unit_by_number));
    if (!unit_by_number) return NULL;
    for (int u = 0; u < num_units; u++) { unit_by_number[u][0] = units[u].number; unit_by_number[u][1] = u; }
    qsort(unit_by_number, (size_t)num_units, sizeof(unit_by_number[0]), lib_order_by_number);

    uint32_t segloc_size = 4 + 2 + (uint32_t)nsegs * LIB_SEGLOC_ENTRY;
    uint32_t unitidx_size = 4 + 2 + (uint32_t)num_units * LIB_UNITIDX_ENTRY;
    uint32_t unittab_size = 4 + 4 + (uint32_t)num_units * LIB_UNITTAB_ENTRY;
    uint32_t segtab_size = 4 + 2 + (uint32_t)nsegs * LIB_SEGTAB_ENTRY;

    /* File offsets of the unit blocks and of each segment's CodeBlock. */
    uint32_t pos = LIB_VERSION_SIZE + segloc_size + unitidx_size + unittab_size + segtab_size;
    uint32_t *unit_at = calloc((size_t)num_units + 1, sizeof(uint32_t));
    uint32_t code_at[LINK_MAX_SEGMENTS];
    if (!unit_at) { free(unit_by_number); return NULL; }
    for (int u = 0; u < num_units; u++) {
        unit_at[u] = pos;
        pos += LIB_UNITBLOCK_HDR + units[u].interface_len;
    }
    for (int k = 0; k < nsegs; k++) {
        int s = emit[k];
        int entries = 0;
        for (int i = 0; i < lk->num_lib_entries; i++) entries += lk->lib_entries[i].seg == s;
        pos += LIB_MODNAME_SIZE + (uint32_t)entries * LIB_ENTRY_SIZE;
        code_at[s] = pos;
        pos += LIB_CODE_HDR + lk->out_segs[s].size + LIB_END_SIZE;
    }
    uint32_t used = pos + LIB_EOF_SIZE;
    uint32_t total = (used + 511) & ~511u;
    uint8_t *obj = calloc(1, total);
    if (!obj) { free(unit_by_number); free(unit_at); return NULL; }
    uint8_t *p = obj;

    /* VersionCtrl as in Apple's library files (system 4.0, level 4.1). */
    static const uint8_t version[24] = {
        0, 0, 0, 0, 0, 0, 0, 0, 0x00, 0x04, 0x00, 0x00,
        0x00, 0x04, 0x7F, 0xFF, 0x00, 0x04, 0x00, 0x01, 0, 0, 0, 0
    };
    lib_block(p, 0x99, LIB_VERSION_SIZE);
    memcpy(p + 4, version, sizeof(version));
    p += LIB_VERSION_SIZE;

    lib_block(p, 0x9C, segloc_size);                      /* SegLocation */
    lib_put16(p + 4, (uint32_t)nsegs);
    for (int k = 0; k < nsegs; k++) {
        int s = seg_by_number[k][1];
        uint8_t *e = p + 6 + k * LIB_SEGLOC_ENTRY;
        lib_name8(e, lk->out_segs[s].name);
        lib_put16(e + 8, (uint32_t)lk->out_seg_number[s]);
        lib_put16(e + 16, 1);                             /* SysNumber */
        lib_put16(e + 18, (uint32_t)file_number);
        lib_put32(e + 20, code_at[s]);
        lib_put16(e + 24, 0);                             /* not packed */
        lib_put16(e + 26, LIB_CODE_HDR + lk->out_segs[s].size);
    }
    p += segloc_size;

    lib_block(p, 0x93, unitidx_size);                     /* where each UnitBlock is */
    for (int u = 0; u < num_units; u++) {
        uint8_t *e = p + 6 + u * LIB_UNITIDX_ENTRY;
        lib_name8(e, units[u].name);
        lib_put32(e + 8, unit_at[u]);
    }
    p += unitidx_size;

    lib_block(p, 0x9B, unittab_size);                     /* UnitTable */
    lib_put16(p + 4, (uint32_t)num_units);
    lib_put16(p + 6, (uint32_t)max_unit);
    for (int k = 0; k < num_units; k++) {
        const lib_unit_t *un = &units[unit_by_number[k][1]];
        uint8_t *e = p + 8 + k * LIB_UNITTAB_ENTRY;
        lib_name8(e, un->name);
        lib_put16(e + 8, (uint32_t)un->number);
        lib_put16(e + 10, (uint32_t)un->type);
    }
    p += unittab_size;

    lib_block(p, 0x9A, segtab_size);                      /* SegmentTable */
    lib_put16(p + 4, (uint32_t)nsegs);
    for (int k = 0; k < nsegs; k++) {
        int s = seg_by_number[k][1];
        uint8_t *e = p + 6 + k * LIB_SEGTAB_ENTRY;
        lib_name8(e, lk->out_segs[s].name);
        lib_put16(e + 8, (uint32_t)lk->out_seg_number[s]);
    }
    p += segtab_size;

    for (int u = 0; u < num_units; u++) {                 /* UnitBlocks */
        lib_block(p, 0x92, LIB_UNITBLOCK_HDR + units[u].interface_len);
        lib_name8(p + 4, units[u].name);
        lib_put32(p + 24, units[u].data_size);
        lib_put16(p + 28, (uint32_t)units[u].type);
        if (units[u].interface_len) memcpy(p + LIB_UNITBLOCK_HDR, units[u].interface_text, units[u].interface_len);
        p += LIB_UNITBLOCK_HDR + units[u].interface_len;
    }

    for (int k = 0; k < nsegs; k++) {
        int s = emit[k];
        uint32_t base = (uint32_t)lk->out_seg_number[s] * 0x20000u;
        lib_block(p, 0x80, LIB_MODNAME_SIZE);             /* ModuleName */
        memcpy(p + 4, "IntrinSg", 8);
        lib_name8(p + 12, lk->out_segs[s].name);
        p += LIB_MODNAME_SIZE;
        for (int i = 0; i < lk->num_lib_entries; i++) {   /* EntryPoints */
            const link_lib_entry_t *e = &lk->lib_entries[i];
            if (e->seg != s) continue;
            lib_block(p, 0x82, LIB_ENTRY_SIZE);
            lib_name8(p + 4, e->link_name);
            lib_name8(p + 12, e->user_name);
            lib_put32(p + 20, linker_shared_seg_address(lk->out_seg_number[s], e->slot));
            p += LIB_ENTRY_SIZE;
        }
        lib_block(p, 0x85, LIB_CODE_HDR + lk->out_segs[s].size);   /* CodeBlock */
        lib_put32(p + 4, base);
        memcpy(p + LIB_CODE_HDR, lk->out_segs[s].code, lk->out_segs[s].size);
        p += LIB_CODE_HDR + lk->out_segs[s].size;
        lib_block(p, 0x81, LIB_END_SIZE);                 /* EndBlock */
        lib_put32(p + 4, lk->out_segs[s].size);
        p += LIB_END_SIZE;
    }
    lib_put16(p + 2, LIB_EOF_SIZE);                       /* EOFMark */

    free(unit_by_number);
    free(unit_at);
    *out_size = total;
    return obj;
}

/* Append one trimmed source line (if not empty) and a CR. */
static void lib_emit_line(uint8_t *out, uint32_t *n, const char *line, size_t len) {
    while (len > 0 && (line[0] == ' ' || line[0] == '\t')) { line++; len--; }
    while (len > 0 && (line[len - 1] == ' ' || line[len - 1] == '\t')) len--;
    if (len == 0) return;
    memcpy(out + *n, line, len);
    *n += (uint32_t)len;
    out[(*n)++] = '\r';
}

uint8_t *pascal_interface_text(const char *source, uint32_t *out_len) {
    size_t src_len = strlen(source);
    /* Comments out, compiler directives ({$..} and (*$..*)) kept. */
    char *clean = malloc(src_len + 1);
    uint8_t *out = malloc(src_len + 4);
    if (!clean || !out) { free(clean); free(out); return NULL; }
    size_t c = 0;
    for (size_t i = 0; i < src_len; ) {
        if (source[i] == '\'') {
            clean[c++] = source[i++];
            while (i < src_len && source[i] != '\'' && source[i] != '\n') clean[c++] = source[i++];
            if (i < src_len && source[i] == '\'') clean[c++] = source[i++];
            continue;
        }
        bool brace = source[i] == '{';
        bool paren = source[i] == '(' && i + 1 < src_len && source[i + 1] == '*';
        if (!brace && !paren) { clean[c++] = source[i++]; continue; }
        size_t body = i + (brace ? 1 : 2);
        bool directive = body < src_len && source[body] == '$';
        size_t end = body;
        while (end < src_len && !(brace ? source[end] == '}' : (source[end] == '*' && end + 1 < src_len && source[end + 1] == ')')))
            end++;
        size_t stop = end < src_len ? end + (brace ? 1 : 2) : src_len;
        if (directive) {
            memcpy(clean + c, source + i, stop - i);
            c += stop - i;
        } else {
            /* A comment that spans lines must not join them. */
            for (size_t k = i; k < stop; k++)
                if (source[k] == '\n') clean[c++] = '\n';
        }
        i = stop;
    }
    clean[c] = '\0';

    /* Lines after the UNIT header, through IMPLEMENTATION. */
    const char *p = clean;
    bool in_header = false, in_text = false, done = false;
    uint32_t n = 0;
    while (*p && !done) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        const char *q = p;
        while (q < p + len && (*q == ' ' || *q == '\t')) q++;
        if (!in_text) {
            /* The header may run over several lines (UUniversalText's name
             * is chosen by {$IFC}): the text starts after its semicolon. */
            if (in_header || ((size_t)(p + len - q) >= 4 && strncasecmp(q, "UNIT", 4) == 0 &&
                              !isalnum((unsigned char)q[4]))) {
                in_header = true;
                const char *semi = memchr(q, ';', (size_t)(p + len - q));
                if (semi) {
                    in_text = true;
                    lib_emit_line(out, &n, semi + 1, (size_t)(p + len - (semi + 1)));
                }
            }
        } else {
            lib_emit_line(out, &n, p, len);
            if ((size_t)(p + len - q) >= 14 && strncasecmp(q, "IMPLEMENTATION", 14) == 0 &&
                !isalnum((unsigned char)q[14]))
                done = true;
        }
        p += len + (eol ? 1 : 0);
    }
    free(clean);
    if (!done) { free(out); return NULL; }
    out[n++] = 0;
    out[n++] = 0;
    if (n & 1) out[n++] = 0;
    *out_len = n;
    return out;
}

/* Tests for the intrinsic library link and the library file writer. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "linker.h"
#include "pascal_codegen.h"
#include "intrinsic_lib.h"
#include "toolchain_fileset.h"

static int failures = 0;

#define CHECK(cond, ...) do { \
        if (!(cond)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); failures++; } \
    } while (0)

static uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void add_module(linker_t *lk, const char *name, const uint8_t *code, uint32_t size,
                       const char *seg, const char *const *defs, const uint32_t *def_offs, int ndefs,
                       const char *const *refs, const uint32_t *ref_offs, int nrefs) {
    cg_symbol_t syms[8];
    cg_reloc_t rels[8];
    memset(syms, 0, sizeof(syms));
    memset(rels, 0, sizeof(rels));
    for (int i = 0; i < ndefs; i++) {
        snprintf(syms[i].name, sizeof(syms[i].name), "%s", defs[i]);
        syms[i].offset = (int)def_offs[i];
        syms[i].is_global = true;
    }
    for (int i = 0; i < nrefs; i++) {
        snprintf(rels[i].symbol, sizeof(rels[i].symbol), "%s", refs[i]);
        rels[i].offset = ref_offs[i];
        rels[i].size = 2;
        rels[i].pc_relative = true;
    }
    if (!linker_load_codegen(lk, name, code, size, syms, ndefs, rels, nrefs)) { failures++; return; }
    link_piece_t piece;
    memset(&piece, 0, sizeof(piece));
    piece.end = size;
    snprintf(piece.seg, sizeof(piece.seg), "%s", seg);
    if (!linker_set_module_pieces(lk, lk->num_modules - 1, &piece, 1)) failures++;
}

static void test_entry_order(void) {
    /* Pairs that are adjacent, in this order, in Apple's libraries. */
    static const char *const ordered[][2] = {
        {"PT2RECT", "PTINRECT"}, {"%_GOTOXY", "%_GOTO"}, {"SIZEOFCP", "blkioint"},
        {"blockio", "%R_C"}, {"YIELD_CP", "%I_DIV4"}, {"%S_NE", "%_ADJ"},
        {"INFO_PRO", "INFO"}, {"%_NEWL", "%_NEW"}, {"COMP44", "COMPARE"},
    };
    for (size_t i = 0; i < sizeof(ordered) / sizeof(ordered[0]); i++) {
        CHECK(linker_entry_name_cmp(ordered[i][0], ordered[i][1]) < 0, "%s before %s", ordered[i][0], ordered[i][1]);
        CHECK(linker_entry_name_cmp(ordered[i][1], ordered[i][0]) > 0, "%s after %s", ordered[i][1], ordered[i][0]);
    }
    CHECK(linker_entry_name_cmp("INFO", "INFO    ") == 0, "padding does not matter");
    CHECK(linker_entry_name_cmp("ABCDEFGHX", "ABCDEFGHY") == 0, "only 8 characters count");
}

/* Segment ALPHA (number 17): `AAA` calls `bbb` in BETA and `HELP` in ALPHA.
 * Segment BETA (number 96): `bbb` (a unit body, case kept), `%_X` jumps to
 * ALPHA's unexported `AAAHID`, reached by its own address. */
static void test_library_link(void) {
    static const uint8_t alpha[] = {
        0x4E, 0xBA, 0, 0,       /* 0: AAA: JSR bbb */
        0x4E, 0xBA, 0, 0,       /* 4: JSR HELP */
        0x48, 0x7A, 0, 0,       /* 8: PEA %_X */
        0x4E, 0x75,             /* 12: RTS */
        0x4E, 0x71, 0x4E, 0x75, /* 14: HELP */
        0x70, 0x07, 0x4E, 0x75, /* 18: AAAHID */
        0x4E, 0x71, 0x4E, 0x75, /* 22: DEAD (nothing reaches it) */
    };
    static const uint8_t beta[] = {
        0x4E, 0x75,             /* 0: bbb */
        0x4E, 0xFA, 0, 0,       /* 2: %_X: JMP AAAHID */
    };
    static const link_lib_seg_t segs[] = { {"BETA", 96}, {"ALPHA", 17}, {NULL, 0} };
    static const char *const map[] = { "OLDBETA", "BETA", NULL };

    linker_t *lk = calloc(1, sizeof(linker_t));
    linker_init(lk);
    lk->intrinsic_lib = true;
    lk->lib_segments = segs;
    lk->segment_map = map;

    /* ALPHA's module in three pieces so DEAD can be dropped. */
    {
        cg_symbol_t syms[4];
        cg_reloc_t rels[3];
        memset(syms, 0, sizeof(syms));
        memset(rels, 0, sizeof(rels));
        const char *names[] = {"AAA", "HELP", "AAAHID", "DEAD"};
        const int offs[] = {0, 14, 18, 22};
        for (int i = 0; i < 4; i++) { snprintf(syms[i].name, 64, "%s", names[i]); syms[i].offset = offs[i]; syms[i].is_global = true; }
        const char *refs[] = {"bbb", "HELP", "%_X"};
        const uint32_t roffs[] = {2, 6, 10};
        for (int i = 0; i < 3; i++) { snprintf(rels[i].symbol, 64, "%s", refs[i]); rels[i].offset = roffs[i]; rels[i].size = 2; rels[i].pc_relative = true; }
        CHECK(linker_load_codegen(lk, "alpha", alpha, sizeof(alpha), syms, 4, rels, 3), "load alpha");
        link_piece_t pieces[4];
        memset(pieces, 0, sizeof(pieces));
        const uint32_t starts[] = {0, 14, 18, 22, sizeof(alpha)};
        for (int i = 0; i < 4; i++) { pieces[i].start = starts[i]; pieces[i].end = starts[i + 1]; snprintf(pieces[i].seg, 16, "ALPHA"); }
        CHECK(linker_set_module_pieces(lk, 0, pieces, 4), "alpha pieces");
    }
    {
        const char *defs[] = {"bbb", "%_X"};
        const uint32_t doffs[] = {0, 2};
        const char *refs[] = {"AAAHID"};
        const uint32_t roffs[] = {4};
        add_module(lk, "beta", beta, sizeof(beta), "OLDBETA", defs, doffs, 2, refs, roffs, 1);
    }
    CHECK(linker_export_symbol(lk, "AAA", false), "export AAA");
    CHECK(linker_export_symbol(lk, "bbb", true), "export bbb");
    CHECK(linker_export_symbol(lk, "%_X", false), "export %%_X");
    CHECK(!linker_export_symbol(lk, "NOSUCH", false), "exporting an undefined name fails");

    bool ok = linker_link(lk);
    CHECK(ok, "library links (%d errors: %s)", lk->num_errors, lk->num_errors ? lk->errors[0] : "");
    if (ok) {
        CHECK(lk->num_out_segs == 2, "two segments");
        /* BETA: entries bbb (lower case) then %_X; code after the 8-byte table. */
        const uint8_t *b = lk->out_segs[0].code;
        CHECK(lk->out_segs[0].size == 8 + sizeof(beta), "BETA size %u", lk->out_segs[0].size);
        CHECK(be32(b) == 0x4EFA0006 && be32(b + 4) == 0x4EFA0004, "BETA jump table %08X %08X", be32(b), be32(b + 4));
        /* ALPHA: one entry, AAA; AAAHID is not exported and gets none; DEAD and its 4 bytes gone. */
        const uint8_t *a = lk->out_segs[1].code;
        CHECK(lk->out_segs[1].size == 4 + 22, "ALPHA size %u", lk->out_segs[1].size);
        CHECK(be32(a) == 0x4EFA0002, "ALPHA jump table %08X", be32(a));
        /* JSR bbb -> IUJSR to BETA's slot 0: segment 96 at $C00000, +8 header. */
        CHECK(be32(a + 4) == 0xA0C00008, "IUJSR %08X", be32(a + 4));
        /* JSR HELP stays PC-relative: HELP is 14 bytes into the code, the field at 6. */
        CHECK(be32(a + 8) == 0x4EBA0008, "same-segment JSR %08X", be32(a + 8));
        /* PEA %_X -> IUPEA to BETA's slot 1. */
        CHECK(be32(a + 12) == 0xACC0000C, "IUPEA %08X", be32(a + 12));
        /* JMP AAAHID from BETA -> IUJMP to the routine itself: segment 17 at $220000, +8, table 4, code offset 18. */
        CHECK(be32(b + 10) == 0xA422001E, "IUJMP %08X", be32(b + 10));

        lib_unit_t unit;
        memset(&unit, 0, sizeof(unit));
        snprintf(unit.name, sizeof(unit.name), "BBB");
        unit.number = 5; unit.type = 2; unit.data_size = 0x1234;
        uint32_t tlen = 0;
        uint8_t *text = pascal_interface_text("{c}\nUNIT bbb; { x }\n INTRINSIC SHARED;\n\n(* gone *) {$U a} uses a;\n"
                                              "  procedure p; (* multi\nline *)\nIMPLEMENTATION\nend.\n", &tlen);
        CHECK(text != NULL, "interface text");
        if (text) {
            static const char want[] = "INTRINSIC SHARED;\r{$U a} uses a;\rprocedure p;\rIMPLEMENTATION\r\0\0";
            CHECK(tlen == sizeof(want) - 1 + ((sizeof(want) - 1) & 1) && memcmp(text, want, sizeof(want) - 1) == 0,
                  "interface text content (%u bytes)", tlen);
            unit.interface_text = text;
            unit.interface_len = tlen;
        }
        uint32_t size = 0;
        uint8_t *file = intrinsic_library_build(lk, 3, &unit, 1, &size);
        CHECK(file != NULL && size % 512 == 0, "library file");
        if (file) {
            /* Walk the blocks: types in order, sizes consistent, SegLocation points at the CodeBlocks. */
            static const uint8_t want_types[] = {0x99, 0x9C, 0x93, 0x9B, 0x9A, 0x92,
                                                 0x80, 0x82, 0x82, 0x85, 0x81, 0x80, 0x82, 0x85, 0x81};
            uint32_t at = 0, code_at[2] = {0, 0}, unit_at = 0;
            int n = 0, codes = 0;
            while (at + 4 <= size && file[at] != 0) {
                CHECK(n < 15 && file[at] == want_types[n], "block %d is $%02X", n, file[at]);
                if (file[at] == 0x85 && codes < 2) code_at[codes++] = at;
                if (file[at] == 0x92) unit_at = at;
                at += be32(file + at) & 0xFFFFFF;
                n++;
            }
            CHECK(n == 15 && be32(file + at) == 4, "15 blocks then the end mark");
            /* SegLocation lists by number: ALPHA (17) first, then BETA (96). */
            const uint8_t *sl = file + 28 + 6;
            CHECK(memcmp(sl, "ALPHA   ", 8) == 0 && be32(sl + 20) == code_at[1], "ALPHA location");
            CHECK(memcmp(sl + 28, "BETA    ", 8) == 0 && be32(sl + 28 + 20) == code_at[0], "BETA location");
            CHECK(sl[26] * 256 + sl[27] == 8 + 26, "ALPHA unpacked size");
            CHECK(sl[18] * 256 + sl[19] == 3, "file number");
            const uint8_t *ui = file + 28 + 4 + 2 + 2 * 28;
            CHECK(ui[0] == 0x93 && be32(ui + 14) == unit_at, "unit index points at the UnitBlock");
            CHECK(be32(file + unit_at + 24) == 0x1234 && file[unit_at + 29] == 2, "UnitBlock size and type");
            /* BETA's first entry: link name in source case, user name upper case. */
            const uint8_t *ep = file + code_at[0] - 2 * 24;
            CHECK(memcmp(ep + 4, "bbb     BBB     ", 16) == 0 && be32(ep + 20) == 0xC00008, "EntryPoint block");
            CHECK(be32(file + code_at[0] + 4) == 0xC00000, "CodeBlock address");
        }
        free(file);
        free(text);
    }
    linker_free(lk);
    free(lk);
}

static void test_library_link_errors(void) {
    static const uint8_t code[] = { 0x45, 0xFA, 0, 0, 0x30, 0x3A, 0, 0, 0x4E, 0x75 };   /* LEA other(PC),A2; MOVE.W other(PC),D0 */
    static const uint8_t other[] = { 0x4E, 0x75 };
    static const link_lib_seg_t segs[] = { {"ONE", 20}, {"TWO", 21}, {NULL, 0} };
    linker_t *lk = calloc(1, sizeof(linker_t));
    linker_init(lk);
    lk->intrinsic_lib = true;
    lk->lib_segments = segs;
    const char *d1[] = {"FIRST"}, *d2[] = {"OTHER"}, *r2[] = {"OTHER", "OTHER"};
    const uint32_t zero[] = {0}, at2[] = {2, 6};
    /* LEA alone links: it becomes the "load address" word for A2 and OTHER's address ($2A0008). */
    add_module(lk, "m1", code, 4, "ONE", d1, zero, 1, r2, at2, 1);
    add_module(lk, "m2", other, sizeof(other), "TWO", d2, zero, 1, NULL, NULL, 0);
    linker_export_symbol(lk, "FIRST", false);
    CHECK(linker_link(lk), "LEA to another segment links");
    if (lk->num_errors == 0)
        CHECK(be32(lk->out_segs[0].code + 4) == (0xA8000000u | (2u << 23) | (0x2A0008u >> 1)),
              "IULEA %08X", be32(lk->out_segs[0].code + 4));
    linker_free(lk);

    linker_init(lk);
    lk->intrinsic_lib = true;
    lk->lib_segments = segs;
    add_module(lk, "m1", code, sizeof(code), "ONE", d1, zero, 1, r2, at2, 2);
    add_module(lk, "m2", other, sizeof(other), "TWO", d2, zero, 1, NULL, NULL, 0);
    linker_export_symbol(lk, "FIRST", false);
    CHECK(!linker_link(lk), "a data read from another segment is a link error");
    linker_free(lk);

    linker_init(lk);
    lk->intrinsic_lib = true;
    lk->lib_segments = segs;
    add_module(lk, "m2", other, sizeof(other), "one", d2, zero, 1, NULL, NULL, 0);
    linker_export_symbol(lk, "OTHER", false);
    CHECK(!linker_link(lk), "segment names are case-sensitive: 'one' is not 'ONE'");
    linker_free(lk);
    free(lk);
}

/* A one-segment program calling a library entry: the JSR becomes IUJSR. */
static void test_program_imports(void) {
    static const uint8_t prog[] = {
        0x4E, 0xBA, 0, 0,       /* JSR %_BEGIN */
        0x4E, 0xBA, 0, 0,       /* JSR LOCAL */
        0x4E, 0x75,
        0x4E, 0x75,             /* LOCAL */
    };
    static const link_import_t imports[] = { {"%_BEGIN", 0x220204}, {"MAKE_FIL", 0x220100} };
    linker_t *lk = calloc(1, sizeof(linker_t));
    linker_init(lk);
    lk->imports = imports;
    lk->num_imports = 2;
    cg_symbol_t syms[2];
    cg_reloc_t rels[2];
    memset(syms, 0, sizeof(syms));
    memset(rels, 0, sizeof(rels));
    snprintf(syms[0].name, 64, "MAIN"); syms[0].is_global = true;
    snprintf(syms[1].name, 64, "LOCAL"); syms[1].offset = 10; syms[1].is_global = true;
    snprintf(rels[0].symbol, 64, "%%_begin"); rels[0].offset = 2; rels[0].size = 2; rels[0].pc_relative = true;
    snprintf(rels[1].symbol, 64, "LOCAL"); rels[1].offset = 6; rels[1].size = 2; rels[1].pc_relative = true;
    CHECK(linker_load_codegen(lk, "prog", prog, sizeof(prog), syms, 2, rels, 2), "load program");
    lk->modules[0]->is_program = true;
    lk->modules[0]->program_entry_off = 0;
    bool ok = linker_link(lk);
    CHECK(ok, "program links (%s)", lk->num_errors ? lk->errors[0] : "");
    if (ok) {
        uint32_t size = 0;
        const uint8_t *out = linker_get_output(lk, &size);
        CHECK(size == sizeof(prog) && be32(out) == 0xA0220204, "IUJSR %%_BEGIN: %08X", be32(out));
        CHECK(be32(out + 4) == 0x4EBA0004, "local call stays PC-relative: %08X", be32(out + 4));
        CHECK(lk->imports_used == 1, "one import used");
    }
    linker_free(lk);

    /* Without the import the same reference is unresolved. */
    linker_init(lk);
    CHECK(linker_load_codegen(lk, "prog", prog, sizeof(prog), syms, 2, rels, 2), "load program");
    lk->modules[0]->is_program = true;
    lk->modules[0]->program_entry_off = 0;
    CHECK(!linker_link(lk), "an undefined name with no library entry is a link error");
    linker_free(lk);
    free(lk);
}

static void test_source_text_helpers(void) {
    char unit[] = "UNIT u; { IMPLEMENTATION in a comment }\nINTERFACE\n const s = 'implementation';\n"
                  "(* implementation *) x_implementation = 1;\nImplementation\nprocedure p; begin end;\nend.\n";
    tc_truncate_to_interface(unit);
    CHECK(strstr(unit, "x_implementation = 1;\nImplementation END.") != NULL, "cut after the keyword: %s", unit);
    CHECK(strstr(unit, "procedure") == NULL || strstr(unit, "END.") < strstr(unit, "procedure"), "END. precedes the old body");

    static const char text[] = "; File: ONE\nfirst\n; File: TWO\n  jsr gotoxy\nIO: x\n; File: THREE\nlast\n        .END\n";
    static const char *const replace[] = { "gotoxy", "%_FGOTOXY", "IO: x\n", "", NULL };
    char *cut = tc_excerpt_text(text, "; File: TWO", "; File: THREE", " .include defs\n", replace, NULL);
    CHECK(cut && strcmp(cut, " .include defs\n; File: TWO\n  jsr %_FGOTOXY\n\n        .END\n") == 0, "excerpt: %s", cut ? cut : "(null)");
    free(cut);
    cut = tc_excerpt_text(text, NULL, NULL, NULL, NULL, "more\rtext\r .END\r");
    CHECK(cut && strcmp(cut, "; File: ONE\nfirst\n; File: TWO\n  jsr gotoxy\nIO: x\n; File: THREE\nlast\n\nmore\ntext\n .END\n") == 0,
          "whole file with an appended one: %s", cut ? cut : "(null)");
    free(cut);
    CHECK(tc_excerpt_text(text, "; File: TWO", "; File: NONE", NULL, NULL, NULL) == NULL, "a missing end marker fails");
    CHECK(tc_excerpt_text(text, "; File: NONE", "; File: TWO", NULL, NULL, NULL) == NULL, "a missing start marker fails");

    /* A UNIT header that runs over several lines (UUniversalText's): the text starts after its semicolon. */
    uint32_t len = 0;
    uint8_t *itext = pascal_interface_text("UNIT {$IFC x}\n     one\n     {$ELSEC}\n     two\n     {$ENDC};\n"
                                           "{$SETC y := TRUE}\nINTERFACE\nconst k = 1;\nIMPLEMENTATION\nend.\n", &len);
    CHECK(itext && strcmp((const char *)itext, "{$SETC y := TRUE}\rINTERFACE\rconst k = 1;\rIMPLEMENTATION\r") == 0,
          "interface text after a header of several lines: %s", itext ? (const char *)itext : "(null)");
    free(itext);
}

/* A library with a segment that is still Apple's: ONE is ours, TWO is not.
 * ONE's calls into TWO take the addresses Apple's file has (a slot for an
 * entry, the routine itself otherwise); TWO is not written and has no size
 * limit; a routine of TWO that Apple's link map does not name is an error. */
static void test_library_with_apple_segments(void) {
    static const uint8_t one[] = {
        0x4E, 0xBA, 0, 0,       /* 0: FIRST: JSR ENTRY2 */
        0x4E, 0xBA, 0, 0,       /* 4: JSR HIDDEN */
        0x4E, 0xBA, 0, 0,       /* 8: JSR INNER */
        0x4E, 0x75,
        0x4E, 0x75,             /* 14: INNER, not an entry */
    };
    static uint8_t two[40000];  /* past the 32,759-byte limit: nobody writes it */
    static const link_lib_seg_t segs[] = { {"ONE", 20}, {"TWO", 21}, {NULL, 0} };
    static const char *const apple[] = { "TWO", NULL };
    static const link_extern_t located[] = {
        {"TWO", "ENTRY2", 0x2A0010, true},
        {"TWO", "HIDDEN", 0x2A0456, false},
        {"ONE", "HIDDEN", 0x280000, false},     /* another segment's: not this one */
        {"ONE", "INNER", 0x280100, false},      /* where Apple's ONE has INNER */
        {"ONE", "FIRST", 0x280008, true},
    };
    const char *d1[] = {"FIRST", "Inner"}, *d2[] = {"ENTRY2", "HIDDEN"}, *r1[] = {"ENTRY2", "HIDDEN", "Inner"};
    const uint32_t at0[] = {0, 14}, at1[] = {2, 6, 10}, at2[] = {0, 2};
    two[0] = 0x4E; two[1] = 0x75; two[2] = 0x4E; two[3] = 0x75;
    linker_t *lk = calloc(1, sizeof(linker_t));
    for (int pass = 0; pass < 2; pass++) {
        linker_init(lk);
        lk->intrinsic_lib = true;
        lk->lib_segments = segs;
        lk->external_segments = apple;
        lk->externals = located;
        lk->num_externals = pass == 0 ? 5 : 1;  /* second pass: HIDDEN is not in the map */
        add_module(lk, "m1", one, sizeof(one), "ONE", d1, at0, 2, r1, at1, 3);
        add_module(lk, "m2", two, sizeof(two), "TWO", d2, at2, 2, NULL, NULL, 0);
        linker_export_symbol(lk, "FIRST", false);
        linker_export_symbol(lk, "ENTRY2", false);
        bool linked = linker_link(lk);
        if (pass == 0) {
            CHECK(linked, "a library with an Apple segment links (%d errors)", lk->num_errors);
            if (linked) {
                const uint8_t *code = lk->out_segs[0].code;
                CHECK(lk->out_seg_external[1] && !lk->out_seg_external[0], "TWO is marked as Apple's, ONE is not");
                CHECK(be32(code + 4) == 0xA02A0010, "call to an entry of Apple's segment: %08X, want IUJSR $2A0010", be32(code + 4));
                CHECK(be32(code + 8) == 0xA02A0456, "call to a routine of Apple's segment: %08X, want IUJSR $2A0456", be32(code + 8));
                /* Apple's remaining code calls INNER at $280100; ours is 14 bytes after the one slot. */
                const char *table_path = "build/test_relink.txt";
                char text[128] = "";
                CHECK(linker_write_relink_table(lk, table_path), "relink table written");
                FILE *tf = fopen(table_path, "r");
                size_t got = tf ? fread(text, 1, sizeof(text) - 1, tf) : 0;
                if (tf) fclose(tf);
                text[got] = '\0';
                remove(table_path);
                CHECK(strcmp(text, "280100 28001A INNER\n") == 0, "relink table is '%s'", text);
                lib_unit_t unit;
                memset(&unit, 0, sizeof(unit));
                snprintf(unit.name, sizeof(unit.name), "U");
                unit.number = 1;
                unit.type = 1;
                uint32_t size = 0;
                uint8_t *file = intrinsic_library_build(lk, 4, &unit, 1, &size);
                CHECK(file != NULL, "library file with one of two segments");
                int codes = 0;
                for (uint32_t at = 0; file && at + 4 <= size && file[at] != 0; at += be32(file + at) & 0xFFFFFF)
                    if (file[at] == 0x85) { codes++; CHECK(be32(file + at + 4) == 0x280000, "the code block is ONE's"); }
                CHECK(codes == 1, "%d code blocks in the file, want only ONE's", codes);
                free(file);
            }
        } else {
            CHECK(!linked, "a call to a routine Apple's link map does not name must fail the link");
        }
        linker_free(lk);
    }
    free(lk);
}

/* Methods: Apple's link map has several routines of one name in a segment
 * (UT's three FREEs). Ours, named Name.Class.0.unit, and Apple's are
 * paired in address order; a different number of them is an error. */
static void test_apple_segment_same_named_routines(void) {
    static const uint8_t one[] = {
        0x4E, 0xBA, 0, 0,       /* 0: FIRST: JSR Free.TB.0.1 */
        0x4E, 0xBA, 0, 0,       /* 4: JSR Free.TA.0.1 */
        0x4E, 0xBA, 0, 0,       /* 8: JSR Other.TA.0.1 */
        0x4E, 0x75,
    };
    static const uint8_t two[] = { 0x4E, 0x75, 0x4E, 0x75, 0x4E, 0x75, 0x4E, 0x75 };
    static const link_lib_seg_t segs[] = { {"ONE", 20}, {"TWO", 21}, {NULL, 0} };
    static const char *const apple[] = { "TWO", NULL };
    static const link_extern_t located[] = {
        {"TWO", "FREE", 0x2A0300, false},       /* the map's order is not the address order */
        {"TWO", "FREE", 0x2A0100, false},
        {"TWO", "OTHER", 0x2A0200, false},
        {"TWO", "ENTRY2", 0x2A0010, true},
        {"ONE", "FIRST", 0x280008, true},
        {"TWO", "FREE", 0x2A0500, false},       /* a third FREE: only in the second pass */
    };
    const char *d1[] = {"FIRST"}, *d2[] = {"ENTRY2", "Free.TA.0.1", "Other.TA.0.1", "Free.TB.0.1"};
    const char *r1[] = {"Free.TB.0.1", "Free.TA.0.1", "Other.TA.0.1"};
    const uint32_t at0[] = {0}, at1[] = {2, 6, 10}, at2[] = {0, 2, 4, 6};
    linker_t *lk = calloc(1, sizeof(linker_t));
    for (int pass = 0; pass < 2; pass++) {
        linker_init(lk);
        lk->intrinsic_lib = true;
        lk->lib_segments = segs;
        lk->external_segments = apple;
        lk->externals = located;
        lk->num_externals = pass == 0 ? 5 : 6;
        add_module(lk, "m1", one, sizeof(one), "ONE", d1, at0, 1, r1, at1, 3);
        add_module(lk, "m2", two, sizeof(two), "TWO", d2, at2, 4, NULL, NULL, 0);
        linker_export_symbol(lk, "FIRST", false);
        linker_export_symbol(lk, "ENTRY2", false);
        bool linked = linker_link(lk);
        if (pass == 0) {
            CHECK(linked, "two routines of one name in Apple's segment link (%d errors)", lk->num_errors);
            if (linked) {
                const uint8_t *code = lk->out_segs[0].code;
                CHECK(be32(code + 4) == 0xA02A0300, "our second Free: %08X, want Apple's second, IUJSR $2A0300", be32(code + 4));
                CHECK(be32(code + 8) == 0xA02A0100, "our first Free: %08X, want Apple's first, IUJSR $2A0100", be32(code + 8));
                CHECK(be32(code + 12) == 0xA02A0200, "Other, named once: %08X, want IUJSR $2A0200", be32(code + 12));
            }
        } else {
            CHECK(!linked, "three FREEs in Apple's map against two of ours must fail the link");
        }
        linker_free(lk);
    }
    free(lk);
}

static void write_text(const char *path, const char *text) {
    FILE *f = fopen(path, "w");
    CHECK(f != NULL, "cannot write %s", path);
    if (!f) return;
    fputs(text, f);
    fclose(f);
}

/* Which files are assembly, and which file a module or segment list names. */
static void test_source_file_recognition(void) {
    static const struct { const char *text; bool is_asm; const char *what; } files[] = {
        { "DEBUGF  .EQU    1\n        .PROC   X\n", true, "INTRASM starts with NAME .EQU value" },
        { "\n\n; a comment\n", true, "a comment line" },
        { "        .PROC   INIT\n", true, "a directive" },
        { "        PAGE\n        .INCLUDE x\n", true, "PAGE, then a directive" },
        { "{ header }\nUNIT Storage;\n", false, "a Pascal unit" },
        { "PROGRAM Shell;\n", false, "a Pascal program" },
        { "x := 1;\n", false, "a name followed by something that is no directive" },
        { "label 1.5\n", false, "a name followed by a number" },
    };
    const char *path = "build/test_probe.txt";
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        write_text(path, files[i].text);
        CHECK(tc_file_starts_like_assembly(path) == files[i].is_asm, "%s: taken for %s", files[i].what,
              files[i].is_asm ? "Pascal" : "assembly");
    }
    remove(path);
    CHECK(!tc_file_starts_like_assembly("build/no-such-file.txt"), "a missing file is not assembly");

    CHECK(tc_path_names_module("LIBS/LIBQD/libqd-GRAFASM.TEXT.unix.txt", "GRAFASM"), "module in the file name");
    CHECK(tc_path_names_module("LIBS/LIBQD/libqd-grafasm.text.unix.txt", "GRAFASM"), "the match ignores case");
    CHECK(tc_path_names_module("GRAFASM.TEXT", "GRAFASM"), "module at the start of the name");
    CHECK(!tc_path_names_module("LIBS/LIBQD/libqd-GRAFASM2.TEXT.unix.txt", "GRAFASM"), "GRAFASM2 is not GRAFASM");
    CHECK(!tc_path_names_module("LIBS/LIBFM/libfm-FMGRASM.TEXT.unix.txt", "ASM"), "ASM is not a word of FMGRASM");
    CHECK(!tc_path_names_module("LIBS/GRAFASM/libqd-OTHER.TEXT.unix.txt", "GRAFASM"), "folder names do not count");
    CHECK(tc_path_names_module("libhw-DRIVERS.TEXT.unix.txt", "libhw-DRIVERS"), "a key with its library prefix");
    CHECK(!tc_path_names_module("libhw-DRIVERS.TEXT.unix.txt", "libqd-DRIVERS"), "another library's file");
}

/* Routines of Apple's segments are located through Apple's link map, piece
 * by piece: only between entry routines the file moves by the same amount. */
static void test_apple_segment_addresses(void) {
    const char *entries = "build/test_locate.entries", *map = "build/test_locate.map";
    write_text(entries,
        "S ONE 20\n"
        "E FIRST 280008\nE SECOND 28000C\nE THIRD 280010\n"
        "R FIRST 280018\nR SECOND 280078\nR THIRD 2800B8\n");
    /* The file has SECOND and THIRD $10 lower than the map says. */
    const char *good =
        "ONE      : FIRST    at 00000018\n"
        "ONE      : MID      at 00000040\n"
        "ONE      : SECOND   at 00000088\n"
        "ONE      : LATE     at 000000A0\n"
        "ONE      : THIRD    at 000000C8\n"
        "ONE      : TAIL     at 000000E0\n"
        "OTHER    : ELSEWHER at 00000020\n"
        "FIRST - FIRST @ ONE : 00000018 JT: 00280008\n"
        "SECOND - SECOND @ ONE : 00000088 JT: 0028000C\n"
        "THIRD - THIRD @ ONE : 000000C8 JT: 00280010\n";
    write_text(map, good);
    int count = 0, nentries = 0, located = 0, unlocated = 0;
    link_extern_t *rows = tc_apple_segment_addresses(entries, map, "TESTLIB", &count, &nentries, &located, &unlocated);
    CHECK(rows != NULL, "a consistent map and entry table are accepted");
    if (rows) {
        CHECK(nentries == 3 && located == 2 && unlocated == 1,
              "%d entries, %d located, %d not; want 3, 2, 1", nentries, located, unlocated);
        uint32_t late = 0, tail = 0;
        bool mid = false, elsewhere = false;
        for (int i = 0; i < count; i++) {
            if (strcmp(rows[i].name, "LATE") == 0) late = rows[i].address;
            if (strcmp(rows[i].name, "TAIL") == 0) tail = rows[i].address;
            if (strcmp(rows[i].name, "MID") == 0) mid = true;
            if (strcmp(rows[i].name, "ELSEWHER") == 0) elsewhere = true;
            if (i < nentries) CHECK(rows[i].entry && strcmp(rows[i].seg, "ONE") == 0, "row %d is an entry of ONE", i);
            else CHECK(!rows[i].entry, "row %d is not an entry", i);
        }
        CHECK(late == 0x280090, "LATE, between two entries moved by -$10, is at $%X, want $280090", late);
        CHECK(tail == 0x2800D0, "TAIL, after the last entry, is at $%X, want $2800D0", tail);
        CHECK(!mid, "MID lies between entries moved by different amounts: it must not be located");
        CHECK(!elsewhere, "a routine of a segment the file does not have must not be located");
        free(rows);
    }
    /* A map of another build: an entry's jump-table address differs. */
    write_text(map,
        "ONE      : FIRST    at 00000018\n"
        "FIRST - FIRST @ ONE : 00000018 JT: 00280008\n"
        "SECOND - SECOND @ ONE : 00000088 JT: 00280014\n"
        "THIRD - THIRD @ ONE : 000000C8 JT: 00280010\n");
    rows = tc_apple_segment_addresses(entries, map, "TESTLIB", &count, &nentries, &located, &unlocated);
    CHECK(rows == NULL, "a map whose entry is at another address must be refused");
    free(rows);
    /* A map that lacks an entry of the file. */
    write_text(map,
        "ONE      : FIRST    at 00000018\n"
        "FIRST - FIRST @ ONE : 00000018 JT: 00280008\n");
    rows = tc_apple_segment_addresses(entries, map, "TESTLIB", &count, &nentries, &located, &unlocated);
    CHECK(rows == NULL, "a map with fewer entries than the file must be refused");
    free(rows);
    remove(map);
    rows = tc_apple_segment_addresses(entries, map, "TESTLIB", &count, &nentries, &located, &unlocated);
    CHECK(rows == NULL, "a missing map must be refused");
    free(rows);
    remove(entries);
}

int main(void) {
    test_source_file_recognition();
    test_apple_segment_addresses();
    test_source_text_helpers();
    test_program_imports();
    test_entry_order();
    test_library_link();
    test_library_link_errors();
    test_library_with_apple_segments();
    test_apple_segment_same_named_routines();
    if (failures) { printf("test_intrinsic: %d FAILED\n", failures); return 1; }
    printf("test_intrinsic: all passed\n");
    return 0;
}

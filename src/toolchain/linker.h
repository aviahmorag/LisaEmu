/*
 * LisaEm Toolchain — Linker
 *
 * Links multiple .OBJ files into executables.
 * Handles:
 *   - Reading Lisa OBJ files (our LOBJ format)
 *   - Symbol resolution across modules
 *   - Relocation patching
 *   - Segment layout
 *   - Output as linked binary or intrinsic library
 */

#ifndef LINKER_H
#define LINKER_H

#include <stdint.h>
#include <stdbool.h>

/* Limits */
#define LINK_MAX_OBJECTS    2048
#define LINK_MAX_SEGMENTS   128
#define LINK_MAX_SYMBOLS    16384
#define LINK_MAX_RELOCS     65536
#define LINK_MAX_OUTPUT     (2 * 1024 * 1024)  /* 2MB max output */

/* Symbol types in the linker */
typedef enum {
    LSYM_LOCAL,      /* Local symbol (not visible outside module) */
    LSYM_ENTRY,      /* Entry point (exported from module) */
    LSYM_EXTERN,     /* External reference (imported) */
} link_sym_type_t;

/* One contiguous range of a module's code, placed as a unit. */
typedef struct link_piece {
    uint32_t start, end;     /* module offsets, end exclusive */
    char seg[16];            /* segment name ("" = blank segment) */
    int seg_idx;             /* index into linker_t.out_segs once linked */
    uint32_t addr;           /* offset within its segment's code */
    bool live;
} link_piece_t;

/* Symbol in the linker's global table */
typedef struct {
    char name[64];
    link_sym_type_t type;
    int32_t value;           /* Resolved address */
    int module_idx;          /* Which module defines this */
    int segment_idx;         /* Which segment */
    bool resolved;
    /* Intrinsic library link: the symbol gets a jump-table entry under
     * this 8-character link name (linker_export_symbol). */
    bool exported;
    char link_name[9];
    /* P88: symbol is a Pascal CONST — value is the literal constant, not
     * a module-relative offset. Phase-2 must not add base_addr to it.
     * Without this, e.g. `logrealmem = $AA0000` got relocated to
     * $AA0000 + module_base, pushing MAKE_FREE's new_sdb pointer into
     * a realmemmmu alias that clobbered kernel code. */
    bool is_const;
} link_symbol_t;

/* A loaded object module */
typedef struct {
    char filename[256];
    char name[64];           /* Module name (from .PROC/.FUNC or unit name) */
    uint8_t *code;
    uint32_t code_size;
    bool is_kernel;          /* True = include in system.os output */
    bool is_program;         /* Pascal PROGRAM (main program) module */

    /* Symbols from this module */
    struct {
        char name[64];
        uint8_t type;        /* 0=entry, 1=external */
        uint8_t is_const;    /* P88: 1 = Pascal CONST — value is literal, skip base_addr relocation */
        int32_t value;       /* Offset within module's code, or literal value for CONSTs */
    } symbols[16384];
    int num_symbols;

    /* Relocations */
    struct {
        uint32_t offset;     /* Offset in code */
        char symbol[64];     /* Symbol name to resolve */
        int size;            /* 2 or 4 bytes */
        bool pc_relative;    /* value = target - address of the patched field */
    } relocs[16384];
    int num_relocs;

    /* Assigned base address after layout */
    uint32_t base_addr;
    int segment;             /* Which segment this belongs to */

    /* Segmented link: the module's code as contiguous pieces, one per
     * top-level routine (Pascal) or .SEG range (assembly). Set with
     * linker_set_module_pieces(); the gaps become blank-segment pieces. */
    struct link_piece *pieces;
    int num_pieces;
    /* Offset of the PROGRAM's entry point within the module, or -1. */
    int32_t program_entry_off;
} link_module_t;

/* Segment descriptor */
typedef struct {
    char name[64];
    uint32_t base_addr;      /* Start address of segment */
    uint32_t size;           /* Total size */
    int module_start;        /* First module index in this segment */
    int module_count;        /* Number of modules */
} link_segment_t;

/* A shared segment of an intrinsic library and its system-wide number. */
typedef struct { const char *name; int number; } link_lib_seg_t;

/* One jump-table entry of an intrinsic library segment. */
typedef struct {
    int seg;                 /* index into out_segs */
    char link_name[9];       /* as linked: upper case, a unit's body in source case */
    char user_name[9];       /* upper case */
    uint32_t slot;           /* offset of the entry's JMP within the segment's code */
    uint32_t target;         /* offset of the routine within the segment's code */
} link_lib_entry_t;

/* An entry of an already linked intrinsic library: its 8-character link
 * name in upper case and the logical address of its jump-table slot. */
typedef struct { char name[9]; uint32_t address; } link_import_t;

/* A routine of a library segment that is not linked from our code yet:
 * its name as Apple's linkmap has it (8 characters, upper case), its
 * segment, and its address in Apple's file (`entry`: of its jump-table
 * slot, otherwise of the routine itself). */
typedef struct { char seg[9]; char name[9]; uint32_t address; bool entry; } link_extern_t;

/* Linker state */
typedef struct {
    /* Loaded modules */
    link_module_t *modules[LINK_MAX_OBJECTS];
    int num_modules;

    /* Segments */
    link_segment_t segments[LINK_MAX_SEGMENTS];
    int num_segments;

    /* Global symbol table */
    link_symbol_t symbols[LINK_MAX_SYMBOLS];
    int num_symbols;

    /* Output buffer */
    uint8_t *output;
    uint32_t output_size;
    uint32_t output_capacity;

    /* Global data area */
    uint32_t global_data_size;

    /* Every link is position-independent, the way Apple's linker builds a
     * driver: based at 0, only modules reachable from module 0, every
     * reference PC-relative. Absolute references are link errors. */
    /* Offset of the main program's entry. */
    uint32_t program_entry;

    /* Segmented link: place code by segment
     * name, join segments through a jump table addressed off A5, the way
     * Apple's linker builds system.os. `segment_order` is a NULL-terminated
     * list of segment names in output order; a name not on it is an error. */
    bool segmented;
    const char *const *segment_order;
    struct {
        char name[16];
        uint8_t *code;
        uint32_t size;
    } out_segs[LINK_MAX_SEGMENTS];
    int num_out_segs;
    /* Bytes between the kernel's jump-table position ($200 off A5) and
     * this program's: 4 per intrinsic unit number for a user program,
     * whose unit data pointers come first. */
    int32_t jt_a5_extra;
    /* Jump table: entry 0 is the main program. */
    struct { int seg; uint32_t offset; } *jt;
    int num_jt;

    /* Intrinsic library link: every segment
     * starts with a jump table of `JMP d16(PC)` to its exported entries,
     * ordered as Apple's linker orders them; a reference to another
     * segment becomes an intrinsic call word with the absolute address of
     * the target's jump-table slot, or of the routine itself when it is not
 * an entry (JSR, JMP, PEA and LEA can be rewritten). `lib_segments` ends with a NULL name
     * and gives the output order; `segment_map` is NULL-terminated
     * {from, to} pairs applied to piece segment names first. */
    bool intrinsic_lib;
    const link_lib_seg_t *lib_segments;
    const char *const *segment_map;
    int out_seg_number[LINK_MAX_SEGMENTS];
    /* Segments left as Apple's built them (NULL-terminated names, or NULL):
     * their code is laid out but not written, has no size limit, and a
     * reference into one takes the routine's address in Apple's file from
     * `externals`. */
    const char *const *external_segments;
    const link_extern_t *externals;
    int num_externals;
    bool out_seg_external[LINK_MAX_SEGMENTS];
    link_lib_entry_t *lib_entries;
    int num_lib_entries;

    /* Position-independent program link (one segment or segmented): entries
     * of intrinsic libraries the program may call. A reference to a name no module
     * defines becomes an intrinsic call word with the entry's address.
     * `imports_used` counts the references resolved that way. */
    const link_import_t *imports;
    int num_imports;
    int imports_used;

    /* Error tracking */
    int num_errors;
    char errors[100][256];
} linker_t;

/* Public API */
void linker_init(linker_t *lk);
void linker_free(linker_t *lk);

/* Load from codegen output directly (in-memory) */
bool linker_load_codegen(linker_t *lk, const char *name,
                         const uint8_t *code, uint32_t code_size,
                         const void *symbols, int num_symbols,
                         const void *relocs, int num_relocs);

/* Segmented link: describe module `mod_idx` as code ranges by segment.
 * Ranges must be ascending and non-overlapping; uncovered code goes to
 * the blank segment. */
bool linker_set_module_pieces(linker_t *lk, int mod_idx, const link_piece_t *pieces, int num_pieces);

/* Intrinsic library link: give `name` a jump-table entry. `keep_case`
 * keeps the name's case in the link name (a unit's body); other link
 * names are upper case. False if no module defines the symbol. */
bool linker_export_symbol(linker_t *lk, const char *name, bool keep_case);

/* Order of two 8-character link names in a library segment's jump table
 * (<0, 0, >0). Apple's linker: ASCII, except that a space sorts after
 * every other character and '%' after everything but a space. */
int linker_entry_name_cmp(const char *a, const char *b);

/* Logical address of code offset `offset` of shared segment `number`. */
uint32_t linker_shared_seg_address(int number, uint32_t offset);

/* Segmented link: A5 offset of jump-table entry `index` in a program of
 * `num_segments` segments (see LOADER.TEXT BUILD_SYSGLOBAL). */
int32_t linker_jt_a5_offset(int num_segments, int index);

/* Library link with segments left as Apple's: write, for every routine of
 * our segments that is not an entry and that Apple's link map names once
 * in the same segment, `<Apple's address> <our address> <name>` (hex).
 * Apple's remaining segments call some of these by address; whoever joins
 * the two files redirects those calls with this table. */
bool linker_write_relink_table(linker_t *lk, const char *filename);

/* Segmented link: write "seg:offset name" lines for every placed symbol. */
bool linker_write_segment_map(linker_t *lk, const char *filename);

/* Perform linking: resolve symbols and apply relocations */
bool linker_link(linker_t *lk);

/* Write output to a binary file */
bool linker_write_binary(linker_t *lk, const char *filename);

/* Get linked output */
const uint8_t *linker_get_output(linker_t *lk, uint32_t *size);

/* Error count */
int linker_get_error_count(linker_t *lk);

/* Print linkmap (for comparison with reference linkmaps) */
void linker_print_linkmap(linker_t *lk);

#endif /* LINKER_H */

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

    /* Link one position-independent code segment the way Apple's linker
     * builds a driver: based at 0, only modules reachable from module 0,
     * every reference PC-relative. Absolute references are link errors. */
    bool position_independent;
    /* Position-independent link: offset of the main program's entry. */
    uint32_t program_entry;

    /* Segmented link (needs position_independent): place code by segment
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
    /* Jump table: entry 0 is the main program. */
    struct { int seg; uint32_t offset; } *jt;
    int num_jt;

    /* Error tracking */
    int num_errors;
    char errors[100][256];
} linker_t;

/* Public API */
void linker_init(linker_t *lk);
void linker_free(linker_t *lk);

/* Load an OBJ file into the linker */
bool linker_load_obj(linker_t *lk, const char *filename);

/* Load from codegen output directly (in-memory) */
bool linker_load_codegen(linker_t *lk, const char *name,
                         const uint8_t *code, uint32_t code_size,
                         const void *symbols, int num_symbols,
                         const void *relocs, int num_relocs);

/* Segmented link: describe module `mod_idx` as code ranges by segment.
 * Ranges must be ascending and non-overlapping; uncovered code goes to
 * the blank segment. */
bool linker_set_module_pieces(linker_t *lk, int mod_idx, const link_piece_t *pieces, int num_pieces);

/* Segmented link: A5 offset of jump-table entry `index` in a program of
 * `num_segments` segments (see LOADER.TEXT BUILD_SYSGLOBAL). */
int32_t linker_jt_a5_offset(int num_segments, int index);

/* Segmented link: write "seg:offset name" lines for every placed symbol. */
bool linker_write_segment_map(linker_t *lk, const char *filename);

/* Perform linking: resolve symbols and apply relocations */
bool linker_link(linker_t *lk);

/* Write output to a binary file */
bool linker_write_binary(linker_t *lk, const char *filename);

/* Write output as a Lisa intrinsic library (.lib) */
bool linker_write_lib(linker_t *lk, const char *filename);

/* Get linked output */
const uint8_t *linker_get_output(linker_t *lk, uint32_t *size);

/* Error count */
int linker_get_error_count(linker_t *lk);

/* Print linkmap (for comparison with reference linkmaps) */
void linker_print_linkmap(linker_t *lk);

#endif /* LINKER_H */

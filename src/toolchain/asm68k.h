/*
 * LisaEm Toolchain — 68000 Cross-Assembler
 *
 * Assembles Lisa-style 68000 assembly into Lisa object format.
 *
 * Syntax supported (from Lisa_Source analysis):
 *   Directives: .PROC .FUNC .DEF .REF .INCLUDE .EQU .MACRO .ENDM
 *               .IF .ENDC .ELSE .BYTE .WORD .LONG .ASCII .BLOCK
 *   Labels:     name (at start of line) or name: with colon
 *   Comments:   ; to end of line
 *   Instructions: Full MC68000 instruction set, Motorola syntax
 *   Addressing:   Dn, An, (An), (An)+, -(An), d(An), d(An,Xn),
 *                 abs.W, abs.L, d(PC), d(PC,Xn), #imm
 */

#ifndef ASM68K_H
#define ASM68K_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/* Limits */
#define ASM_MAX_SYMBOLS     8192
#define ASM_MAX_LINE        1024
#define ASM_MAX_LABEL       64
#define ASM_MAX_SECTIONS    64
#define ASM_MAX_INCLUDES    16
#define ASM_MAX_MACROS      512
#define ASM_MAX_MACRO_LINES 256
#define ASM_MAX_OUTPUT      (512 * 1024)  /* 512KB max per file */
#define ASM_MAX_RELOCS      4096
#define ASM_MAX_ERRORS      100

/* Symbol types */
typedef enum {
    SYM_LABEL,      /* Code/data label (address) */
    SYM_EQU,        /* Equate (constant value) */
    SYM_DEF,        /* Exported (.DEF) symbol */
    SYM_REF,        /* External (.REF) reference */
    SYM_PROC,       /* Procedure entry (.PROC) */
    SYM_FUNC,       /* Function entry (.FUNC) */
    SYM_MACRO,      /* Macro name */
} sym_type_t;

/* Symbol entry */
typedef struct {
    char name[ASM_MAX_LABEL];
    sym_type_t type;
    int32_t value;
    bool defined;
    bool exported;      /* .DEF */
    bool external;      /* .REF */
    int section;        /* Which section this belongs to */
    int proc_index;     /* .PROC/.FUNC (index into proc_starts) the label is in; -1 before the first */
} asm_symbol_t;

/* Relocation entry */
typedef struct {
    uint32_t offset;    /* Offset in output where relocation applies */
    int symbol_idx;     /* Symbol index for external refs */
    int size;           /* 1=byte, 2=word, 4=long */
    bool pc_relative;
} asm_reloc_t;

/* Section (segment) */
typedef struct {
    char name[ASM_MAX_LABEL];
    uint8_t *data;
    uint32_t size;
    uint32_t capacity;
    uint32_t origin;    /* Base address for section */
} asm_section_t;

/* Macro definition */
typedef struct {
    char name[ASM_MAX_LABEL];
    char *lines[ASM_MAX_MACRO_LINES];
    int line_count;
    int param_count;
} asm_macro_t;

/* Conditional assembly state */
typedef struct {
    bool active;        /* Currently assembling? */
    bool had_true;      /* Has the condition been true? */
    int depth;          /* Nesting depth */
} asm_cond_t;

#define ASM_MAX_COND_DEPTH 16

/* Error entry */
typedef struct {
    int line;
    char filename[256];
    char message[256];
} asm_error_t;

/* Main assembler state */
typedef struct {
    /* Symbol table */
    asm_symbol_t symbols[ASM_MAX_SYMBOLS];
    int num_symbols;

    /* Sections */
    asm_section_t sections[ASM_MAX_SECTIONS];
    int num_sections;
    int current_section;

    /* Relocations */
    asm_reloc_t relocs[ASM_MAX_RELOCS];
    int num_relocs;

    /* Macros */
    asm_macro_t macros[ASM_MAX_MACROS];
    int num_macros;
    bool in_macro_def;
    int current_macro;

    /* Conditional assembly */
    asm_cond_t cond_stack[ASM_MAX_COND_DEPTH];
    int cond_depth;

    /* Assembly state */
    int pass;           /* 1 or 2 */
    uint32_t pc;        /* Current program counter */
    int line_num;
    char current_file[256];
    int local_scope;    /* Scope counter for @-labels (increments at each major label) */

    /* Include path for .INCLUDE resolution */
    char include_paths[ASM_MAX_INCLUDES][256];
    int num_include_paths;
    char base_dir[256]; /* Base directory of source tree */

    /* Errors */
    asm_error_t errors[ASM_MAX_ERRORS];
    int num_errors;

    /* Output */
    uint8_t *output;
    uint32_t output_size;
    uint32_t output_capacity;

    /* Encode JSR/JMP/LEA/PEA references to code symbols as d16(PC), the
     * way Apple's assembler does for relocatable code. Set before
     * assembling; needed for code that is loaded at an arbitrary address. */
    bool pc_relative_refs;

    /* Short-branch relaxation. A `.S` branch whose target turns out to be
     * out of 8-bit range (or is the next instruction, which the 68000
     * cannot encode short) is recorded here by its ordinal and the file is
     * reassembled with that branch in word form, as Apple's assembler
     * does. */
    uint8_t *long_branch;        /* long_branch[ordinal] != 0: use word form */
    int long_branch_capacity;
    int short_branch_seq;        /* ordinal of the next `.S` branch in this pass */
    /* pc_relative_refs: data operands that name a label defined further
     * down. Pass 1 cannot size them, so pass 2 records the ones that turned
     * out to be labels and the assembly restarts (like `.S` branches). */
    /* Code ranges by .SEG name (pass 2), for per-segment accounting. */
    struct { char seg[16]; uint32_t start; } seg_marks[64];
    int num_seg_marks;
    /* Where each .PROC/.FUNC starts (pass 1): a label is local to its
     * procedure, so a name defined in several resolves within the one
     * that references it. */
    uint32_t proc_starts[2048];
    int num_proc_starts;
    /* pc_relative_refs: Apple's assembler writes `0(An)` as `(An)` and
     * `MOVE #0,<ea>` as `CLR <ea>` when the zero is known on first sight.
     * Pass 1 decides per candidate (in order) and pass 2 repeats it, so
     * both passes size the instruction alike. */
    uint8_t *zero_fold;
    int zero_fold_capacity;
    int zero_fold_seq;
    int expr_unknown;            /* lookups of not-yet-defined symbols so far */
    /* pc_relative_refs: PC-relative references the assembler resolved
     * itself (pass 2). One that crosses a .SEG boundary cannot work: the
     * two segments are placed apart by the linker. */
    struct { uint32_t site, target; int line; } *local_refs;
    int num_local_refs, local_refs_capacity;
    int data_ref_seq;            /* ordinal of the next candidate operand in this pass */
    uint8_t *data_ref_is_label;  /* [ordinal] learned in an earlier attempt */
    int data_ref_capacity;
    bool data_ref_retry;
    bool branch_overflow;        /* pass 2 found a new out-of-range `.S` branch */
} asm68k_t;

/* Public API */

/* Initialize assembler state */
void asm68k_init(asm68k_t *as);

/* Free assembler state */
void asm68k_free(asm68k_t *as);

/* Set the base directory for resolving .INCLUDE paths */
void asm68k_set_base_dir(asm68k_t *as, const char *dir);

/* Add an include search path */
void asm68k_add_include_path(asm68k_t *as, const char *path);

/* Assemble a source file. Returns true on success. */
bool asm68k_assemble_file(asm68k_t *as, const char *filename);

/* Assemble from a string buffer. Returns true on success. */
bool asm68k_assemble_string(asm68k_t *as, const char *source, const char *filename);

/* Get assembled output */
const uint8_t *asm68k_get_output(asm68k_t *as, uint32_t *size);

/* Get error count */
int asm68k_get_error_count(asm68k_t *as);

/* Get error message by index */
const char *asm68k_get_error(asm68k_t *as, int index);

/* Write output to Lisa object file format */
bool asm68k_write_obj(asm68k_t *as, const char *filename);

/* Debug: print symbol table */
void asm68k_dump_symbols(asm68k_t *as);

#endif /* ASM68K_H */

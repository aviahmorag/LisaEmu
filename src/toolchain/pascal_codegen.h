/*
 * LisaEm Toolchain — Lisa Pascal Code Generator
 *
 * Takes a parser AST and generates Motorola 68000 machine code
 * in Lisa object format.
 *
 * Calling convention (Lisa Pascal):
 *   - Parameters pushed right-to-left on stack
 *   - Function results: byte/word in D0, long in D0,
 *     real on stack, records/strings via hidden pointer
 *   - A5 = global data pointer
 *   - A6 = frame pointer (LINK/UNLK)
 *   - A7 = stack pointer
 *   - Caller cleans up parameters
 *   - Local variables below frame pointer (negative offsets from A6)
 */

#ifndef PASCAL_CODEGEN_H
#define PASCAL_CODEGEN_H

#include "pascal_parser.h"
#include <stdint.h>
#include <stdbool.h>

/* Code buffer limits */
#define CODEGEN_MAX_OUTPUT   (256 * 1024)
#define CODEGEN_MAX_SYMBOLS  4096
#define CODEGEN_MAX_RELOCS   16384
#define CODEGEN_MAX_STRINGS  1024
#define CODEGEN_MAX_LOCALS   256
#define CODEGEN_MAX_SCOPE    32
#define CODEGEN_MAX_FIELDS   128
#define CODEGEN_MAX_STR_CONST 79
#define CODEGEN_MAX_SEG_EXTENTS 2048
#define CODEGEN_MAX_PROC_LABELS 32
#define CODEGEN_MAX_LOCAL_FIXUPS 512
#define CODEGEN_MAX_VARIANT_DEPTH 4
#define CODEGEN_MAX_CLASSES 8
#define CODEGEN_MAX_METHODS 64
#define CODEGEN_MAX_DATA_MARKS 1024
#define CODEGEN_MAX_BODY_SYMS 64

/* Type kinds */
typedef enum {
    TK_VOID,
    TK_INTEGER,     /* 16-bit signed */
    TK_LONGINT,     /* 32-bit signed */
    TK_BYTE,        /* 8-bit unsigned */
    TK_BOOLEAN,     /* 8-bit */
    TK_CHAR,        /* 8-bit */
    TK_REAL,        /* 32-bit IEEE float */
    TK_STRING,      /* Pascal string[n] */
    TK_POINTER,     /* 32-bit pointer */
    TK_ARRAY,
    TK_RECORD,
    TK_SET,
    TK_FILE,
    TK_ENUM,
    TK_SUBRANGE,
    TK_PROC,        /* procedure type */
    TK_FUNC,        /* function type */
    TK_CLASS,       /* Apple ABI: Clascal object reference (a 4-byte handle) */
} type_kind_t;

/* Type descriptor */
typedef struct type_desc {
    type_kind_t kind;
    int size;               /* Size in bytes */
    char name[64];          /* Type name */

    /* For arrays */
    int array_low, array_high;
    bool bit_packed;        /* Apple ABI: PACKED ARRAY OF BOOLEAN, element i = bit i%8 of byte i/8 */
    struct type_desc *element_type;

    /* For records */
    struct {
        char name[64];
        char type_name[12];  /* Original type name for re-resolution (8-char significant) */
        int offset;          /* byte offset of the containing byte */
        struct type_desc *type;
        /* P82: variant record tracking.
         * variant_arm = 0 for fixed fields, 1..N for fields in variant arm N.
         * Pre-pass Phase-2 layout uses this to reset offset when crossing arm
         * boundaries so variant arms overlap (Pascal CASE-in-record semantics).
         * Without this, recomputed layouts lay arms out sequentially and
         * downstream field offsets in e.g. codesdb.freechain get wrong. */
        signed char variant_arm;
        /* P87d: bit-packed field tracking (only meaningful in packed records).
         * bit_width == 0 means "whole-byte field" — read/write the byte at
         * `offset` normally. bit_width > 0 means a bit-packed field at
         * bits [bit_offset .. bit_offset + bit_width - 1] of the byte at
         * `offset`. Used for Lisa Pascal's Tnibble (0..15, 4 bits) and
         * booleans in packed records — e.g. pmem's BootVol/NormCont share
         * byte 4 (bits 7-4 and 3-0 respectively). */
        unsigned char bit_offset;   /* LSB position within the byte, 0..7 */
        unsigned char bit_width;    /* 0 = whole-byte; 1..15 = bit-packed */
        /* Apple ABI: the variant arms enclosing the field, outermost first
         * (ids unique within the record, 0-terminated; all 0 = fixed part).
         * Arms of one CASE overlap; a nested CASE starts where the fields
         * of its enclosing arm end. */
        unsigned char vpath[CODEGEN_MAX_VARIANT_DEPTH];
    } fields[CODEGEN_MAX_FIELDS];
    int num_fields;
    /* P82: variant layout bookkeeping. variant_start is the offset at which
     * the variant region begins (i.e. first variant arm's first field offset).
     * Used during Phase-2 fixup to correctly overlap arms. 0 when no variants. */
    int variant_start;
    /* P87c: record was declared `packed`. Both the initial resolver and the
     * Phase-2 fixup in toolchain_bridge use this to skip word-alignment and
     * to pack booleans at 1 byte. Without it, pmem's DevConfig lands at
     * offset 22 (booleans word-sized, fields word-aligned) instead of 18,
     * and the DEFAULTPM init loop overruns the 64-byte param_mem backing
     * store, corrupting b_syslocal_ptr. */
    bool is_packed;

    /* For pointers */
    struct type_desc *base_type;
    char base_name[64];         /* Unresolved base type name (for forward refs) */

    /* For strings */
    int max_length;

    /* For subrange */
    int range_low, range_high;

    /* For sets */
    struct type_desc *set_base;
} type_desc_t;

/* Symbol in the code generator */
typedef struct {
    char name[64];
    type_desc_t *type;
    int offset;             /* Stack offset (locals) or global offset */
    bool is_global;
    bool is_param;
    bool is_var_param;      /* VAR parameter (passed by reference) */
    bool is_external;
    bool is_forward;
    bool is_const;          /* CONST declaration — offset holds value, not address */
    char str_const[CODEGEN_MAX_STR_CONST + 1]; /* Apple ABI: value of a string CONST */
    bool is_str_const;
    /* Apple ABI: a unit-level VAR. `var_unit` is the declaring unit's id
     * (0 = not such a variable); `var_private` marks one declared in the
     * IMPLEMENTATION part, invisible to other units. */
    int var_unit;
    bool var_private;
    /* Apple ABI: a by-value aggregate parameter lives in a frame copy at
     * `offset`; the caller's pointer is in the argument slot at this offset. */
    int value_copy_from;
    /* Apple ABI: a variable of intrinsic unit `iu_number` (0 = none).
     * `offset` is then relative to that unit's data pointer, which the
     * system keeps at $200 + 4*(iu_number-1) off A5, not relative to A5. */
    int iu_number;
} cg_symbol_t;

/* Local scope for variables */
typedef struct {
    cg_symbol_t locals[CODEGEN_MAX_LOCALS];
    int num_locals;
    int frame_size;         /* Total size of local variables */
    char proc_name[64];     /* Procedure this scope belongs to (for exit()) */
    /* Apple ABI. `id` identifies this procedure instance (nested signatures
     * name their owner by it). `labels` are the statement labels defined in
     * this procedure's own body; a label or the exit point that a nested
     * procedure jumps to (`nonlocal`) re-bases SP on arrival. */
    int id;
    struct {
        int label;
        int32_t offset;     /* code offset once defined, else -1 */
        int sp_temp;        /* bytes of FOR/CASE temporaries live on the stack there */
        bool nonlocal;
    } labels[CODEGEN_MAX_PROC_LABELS];
    int num_labels;
    bool exit_nonlocal;
    bool nonlocal_target;   /* any label or the exit point is `nonlocal` */
    uint32_t link_patch;    /* offset of the LINK displacement, patched to the final frame size */
    int hidden_off;         /* frame offset of the %_LSTSG marker (nonlocal_target only) */
    /* Types declared inside this procedure start at this index of the
     * type table; they hide outer types of the same name and are
     * forgotten when the procedure ends. */
    int types_base;
} cg_scope_t;

/* Procedure signature — tracks VAR params, sizes, and calling convention */
#define CODEGEN_MAX_PROC_SIGS 4096
#define CODEGEN_MAX_PARAMS 16
typedef struct {
    char name[64];
    int num_params;
    bool param_is_var[CODEGEN_MAX_PARAMS];  /* true = VAR parameter */
    int param_size[CODEGEN_MAX_PARAMS];     /* Parameter size in bytes (2 or 4) */
    char param_name[CODEGEN_MAX_PARAMS][64]; /* Parameter names for forward-decl matching */
    struct type_desc *param_type[CODEGEN_MAX_PARAMS]; /* Parameter types (for IMPL body reconstruction) */
    char param_type_name[CODEGEN_MAX_PARAMS][64]; /* P102: stable type name for call-site re-resolution */
    int  param_type_kind[CODEGEN_MAX_PARAMS]; /* P102: snapshot of type kind at registration */
    bool is_external;                       /* true = assembly/external (callee-clean) */
    bool is_function;                       /* true = function (returns value), false = procedure */
    int result_size;                        /* function result bytes (1, 2 or 4); 0 = unknown/procedure */
    char result_type_name[64];              /* Apple ABI: declared result type, when it is a named type */
    /* P81 static-link ABI. nest_depth = Pascal lexical depth of the proc
     * (1 = top-level proc declared in a unit; 2 = proc nested in a depth-1
     * proc; …). Procs at depth>=2 need a static link pointing to their
     * static parent's frame. The caller passes this in A2 before JSR; the
     * callee copies A2 to -4(A6) in its prologue. takes_static_link is
     * true iff nest_depth>=2. */
    int nest_depth;
    bool takes_static_link;
    /* P128k: name of the enclosing procedure for a nested sig. Empty string
     * for top-level / unit procs. Used by find_proc_sig to disambiguate
     * nested procedures that share a name across different parents (e.g.
     * Pascal `Recover` is a common nested-procedure name — MAKE_DATASEG
     * has its own Recover, Get_Resources has its own Recover; calls inside
     * Get_Resources's body should resolve to Get_Resources's nested
     * Recover, not MAKE_DATASEG's). */
    char parent_proc[64];
    /* Apple ABI, nested procedures only: id of the enclosing procedure's
     * scope (0 = not nested), and the body's code offset (-1 until known).
     * Nested procedures are private to their module: calls are resolved by
     * the code generator, never by the linker. */
    int owner_scope;
    int32_t local_entry;
    /* Apple ABI: the parameter is itself a procedure or function. */
    bool param_is_proc[CODEGEN_MAX_PARAMS];
    /* Apple ABI: this signature describes a procedural PARAMETER of the
     * procedure whose scope is `owner_scope`. Its 8-byte slot holds the
     * static link at `param_frame_off` and the routine address 4 above. */
    bool is_proc_param;
    int param_frame_off;
    /* Apple ABI, Clascal: a method of class `method_class`. Never found as
     * a plain procedure; called through the method table as slice
     * `method_level`, entry `method_number` (1-based). SELF is one more
     * 4-byte argument, pushed last. */
    char method_class[32];
    int method_level;
    int method_number;
    bool method_abstract;
    /* Apple ABI: the initialization entry of a unit (named after it). A
     * unit that USES such a unit gets one too and calls it. */
    bool is_unit_body;
} cg_proc_sig_t;

/* Relocation */
typedef struct {
    uint32_t offset;        /* Offset in code where relocation needed */
    char symbol[64];        /* Symbol name to resolve */
    int size;               /* 2 or 4 bytes */
    bool pc_relative;
} cg_reloc_t;

/* Main code generator state */
typedef struct {
    /* Output buffer */
    uint8_t code[CODEGEN_MAX_OUTPUT];
    uint32_t code_size;

    /* Global symbols */
    cg_symbol_t globals[CODEGEN_MAX_SYMBOLS];
    int num_globals;

    /* Types */
    type_desc_t types[CODEGEN_MAX_SYMBOLS];
    int num_types;

    /* Scope stack */
    cg_scope_t scopes[CODEGEN_MAX_SCOPE];
    int scope_depth;

    /* Relocations */
    cg_reloc_t relocs[CODEGEN_MAX_RELOCS];
    int num_relocs;

    /* String literals */
    struct {
        char value[256];
        uint32_t offset;    /* Offset in code where string data is */
    } strings[CODEGEN_MAX_STRINGS];
    int num_strings;

    /* Current segment name */
    char segment[64];

    /* Global data area size (A5-relative offsets for this module) */
    uint32_t global_data_size;

    /* Label counter for internal labels */
    int label_counter;

    /* Error tracking */
    int num_errors;
    char errors[100][256];
    char current_file[256];

    /* Imported globals from previously compiled units (set by toolchain bridge) */
    cg_symbol_t *imported_globals;
    int imported_globals_count;

    /* Imported types from previously compiled units (set by toolchain bridge) */
    type_desc_t *imported_types;
    int imported_types_count;

    /* Procedure signatures — shared across units for VAR parameter handling */
    cg_proc_sig_t *proc_sigs;
    int num_proc_sigs;

    /* Imported procedure signatures from previously compiled units */
    cg_proc_sig_t *imported_proc_sigs;
    int imported_proc_sigs_count;

    /* WITH statement context stack.
     * Each active WITH pushes the record expression's base address
     * and type so field names can be resolved implicitly. */
    struct {
        type_desc_t *record_type;   /* Record type for field lookup */
        ast_node_t  *record_expr;   /* AST node for the record expression */
        int temp_off;               /* Apple ABI: frame slot holding the record's address, or 0 */
    } with_stack[16];
    int with_depth;

    /* Per-procedure label map: numeric labels declared inside the current
     * procedure body. Reset by gen_proc_or_func at procedure entry.
     * `pending_gotos` stores forward-reference GOTOs that need patching
     * when the matching label is emitted (or at procedure end if unresolved). */
    struct { int label; uint32_t code_offset; } labels[128];
    int num_labels;
    struct { int label; uint32_t patch_offset; } pending_gotos[128];
    int num_pending_gotos;

    /* P48: nesting depth of PACKED record/array construction. When > 0,
     * 0..255 subrange fields pack to 1 byte; otherwise they default to
     * word-sized to match Lisa Pascal's real layout (needed so asm
     * code reading PRIORITY(A1) as CMP.W sees positive word values for
     * priorities 128..255). */
    int in_packed;

    /* Apple ABI, current procedure: bytes of arguments the epilogue pops. */
    int apple_arg_bytes;
    /* Apple ABI: code ranges by the {$S segment} in force where each
     * top-level procedure was declared (the main program body and code
     * before any $S count as the blank segment, as in Apple's linker). */
    struct { char seg[16]; uint32_t start, end; } seg_extents[CODEGEN_MAX_SEG_EXTENTS];
    int num_seg_extents;
    char decl_segment[16];
    /* Apple ABI: unit-level VARs are allocated downward from A5 in
     * declaration order, unit after unit. `apple_global_top` is the
     * target-wide count of bytes allocated so far (owned by the caller);
     * `apple_unit_id` identifies this unit across its two compile passes. */
    int *apple_global_top;
    int apple_unit_id;
    bool apple_decl_private;
    /* Apple ABI: the PROGRAM is really entered (a kernel, not a driver):
     * give it Apple's main-program preamble and record where it starts. */
    bool apple_main_program;
    int32_t program_entry;      /* code offset of the preamble, or -1 */
    /* Apple ABI: temporaries the main program body has taken so far. They
     * are hidden program variables ("%T1", ...) below A5, counted in
     * *apple_global_top like the declared ones. */
    int apple_main_temps;
    /* Apple ABI: source of cg_scope_t.id. */
    int next_scope_id;
    /* Apple ABI: bytes of FOR limits and CASE selectors the current
     * procedure holds on the stack at this point (statement level). */
    int apple_sp_temp;
    /* Apple ABI: PC-relative fields inside the module that wait for their
     * target: a nested procedure's entry, a label, or a procedure's exit
     * point. `lea_patch` is the displacement field of an `LEA d(SP),SP`
     * that drops the FOR/CASE temporaries a local GOTO leaves behind. */
    struct {
        enum { CG_FIX_CALL, CG_FIX_LABEL, CG_FIX_EXIT } kind;
        int target;             /* sig index (CALL) or scope id (LABEL, EXIT) */
        int label;
        uint32_t patch;         /* offset of the 16-bit displacement */
        uint32_t lea_patch;     /* 0 = none */
        int sp_temp;            /* stack temporaries live at the GOTO */
        int line;
    } local_fixups[CODEGEN_MAX_LOCAL_FIXUPS];
    int num_local_fixups;
    /* Apple ABI: `LEA -(frame+extra)(A6),A7` fields waiting for a
     * procedure's final frame size (WITH temporaries grow it mid-body). */
    struct { uint32_t patch; int extra; int scope; } frame_patches[64];
    int num_frame_patches;
    /* Apple ABI size peepholes. Each is the code offset just past a
     * specific instruction pattern; it only applies while it still equals
     * code_size, i.e. nothing (and no branch target) came after it. */
    uint32_t const_load_at;     /* where that load starts */
    uint32_t const_load_end;    /* MOVEQ/MOVE.L #literal,D0 */
    uint32_t ext_l_end;         /* EXT.L D0 */
    uint32_t peep_bytepop_end;  /* MOVEQ #0,D0; MOVE.B (SP)+,D0 (function result) */
    uint32_t peep_adda_end;     /* ADDA.W #off,A0 */
    uint32_t peep_read_end;     /* MOVE.L (A0),D0 / d16(A0),D0 / d16(A6),D0 */
    int peep_read_len;          /* that instruction's length: 2 or 4 bytes */
    uint32_t peep_scc_end;      /* Scc D0; NEG.B D0; EXT.W D0; EXT.L D0 */
    uint16_t peep_scc_opcode;

    /* P128h: char-literal context flag. When set, gen_expression for a
     * single-character AST_STRING_LITERAL emits MOVEQ #ch,D0 (loading the
     * char VALUE) instead of the default LEA/data/MOVE.L pattern (which
     * loads the DATA ADDRESS as a string pointer). Set by callers that
     * know the operand is semantically a CHAR, not a STRING — case
     * labels, char-var assignments, char comparisons. */
    bool char_literal_context;
    bool apple_literal_as_string;   /* Apple ABI: a 1-char literal here is a string, not a CHAR */

    /* ---- Apple ABI: intrinsic units (set by the caller before generating) ----
     * `apple_iu_number_of` returns the system-wide number INTRINSIC.LIB
     * gives the intrinsic unit `name` (first 8 characters significant), or
     * 0 if it has none. NULL = the target has no intrinsic units: a unit
     * declared INTRINSIC keeps its variables below A5 like any other.
     * With it set, the variables of a unit declared INTRINSIC live in the
     * unit's own data area, reached through the pointer at
     * $200 + 4*(number-1) off A5, at negative offsets from it, and
     * routine addresses are taken with `PEA sym(PC)` (which a linker can
     * turn into the intrinsic-call form) instead of LEA. */
    int (*apple_iu_number_of)(const char *name);
    /* Results, valid after codegen_generate(): this unit's intrinsic number
     * (0 = not an intrinsic unit), whether it is SHARED, and the even size
     * in bytes of its data area. */
    int apple_iu_number;
    bool apple_iu_shared;
    int apple_iu_data_size;
    int apple_iu_top;               /* bytes allocated so far (internal) */
    bool apple_in_iu;               /* compiling a unit declared INTRINSIC under apple_iu_number_of (internal) */
    /* Apple ABI: start every procedure with `TST.W -(locals+$1000)(SP)`,
     * as Apple's compiler does for code that runs on a user stack (the OS
     * grows the stack on that access). Set by the caller; off for the
     * kernel and drivers. */
    bool apple_stack_probe;
    /* Result: name of this unit's initialization entry, as written in the
     * source ("" = the unit has none). It is a global symbol of the module. */
    char apple_unit_entry[64];

    /* Apple ABI, Clascal: the classes this unit declares. */
    struct {
        char name[32];
        char super[32];
        int level;                  /* slice number of its own even slice: 0 for SUBCLASS OF NIL */
        int even_methods, odd_methods;
        int object_size;            /* bytes of an object's data, the class pointer included */
        int stp_offset;             /* slice table's offset from the unit's data pointer */
        int stp_iu;                 /* intrinsic unit number that offset is relative to (0 = A5) */
        struct {
            char name[64];
            int level, number;      /* slice and 1-based entry */
            bool abstract;
            int32_t entry;          /* code offset of the body, -1 = none in this unit */
        } methods[CODEGEN_MAX_METHODS];
        int num_methods;
        bool implemented;           /* a METHODS OF block was compiled */
        int32_t init_entry;         /* code offset of the class-init routine, -1 = none */
    } classes[CODEGEN_MAX_CLASSES];
    int num_classes;
    char apple_method_class[32];    /* class whose METHODS block is being compiled, or "" */

    /* Peephole pass over each finished procedure body (peep68k). */
    struct { uint32_t start, end; } data_marks[CODEGEN_MAX_DATA_MARKS];  /* bytes in the open body that are not instructions */
    int num_data_marks;
    int body_syms[CODEGEN_MAX_BODY_SYMS];   /* globals[] defined inside the open body (non-local jump targets) */
    int num_body_syms;
    /* Where the top-level routine just generated starts, after its nested
     * procedures, and the {$S} segment in force there. */
    uint32_t toplevel_body_start;
    char toplevel_body_segment[16];
    uint32_t peephole_disable;      /* P68_RULE_* bits to leave out; P68_RULE_ALL = no pass at all */
} codegen_t;

/* Public API */
void codegen_init(codegen_t *cg);
void codegen_free(codegen_t *cg);

/* Generate code from an AST */
bool codegen_generate(codegen_t *cg, ast_node_t *ast);

/* Get the generated code */
const uint8_t *codegen_get_code(codegen_t *cg, uint32_t *size);

/* Write output as Lisa object file */
bool codegen_write_obj(codegen_t *cg, const char *filename);

/* Error count */
int codegen_get_error_count(codegen_t *cg);

#endif /* PASCAL_CODEGEN_H */

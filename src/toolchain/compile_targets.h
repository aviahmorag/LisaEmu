#ifndef COMPILE_TARGETS_H
#define COMPILE_TARGETS_H

#include <stdbool.h>

/* Build targets: one per file of the Lisa system that we build from
 * Apple's source, following Apple's own make and link scripts
 * (ALEX-MAKE-*.TEXT, ALEX-LINK-*.TEXT). Each target is compiled on its
 * own from exactly the sources it lists and linked into an Apple object
 * file. */

/* A source cut out of a larger file: the lines from the one containing
 * `from` up to (not including) the one containing `to`. `prelude` lines go
 * first; `replace` is NULL-terminated {old, new} pairs applied to the text. */
typedef struct {
    const char *module;
    const char *file;       /* relative to the source root */
    const char *from, *to;  /* both NULL: the whole file up to its .END */
    const char *prelude;
    const char *const *replace;
    const char *append;     /* a file (not in Apple's release) added at the end, or NULL */
} target_excerpt_t;

/* Number of a shared code segment, as the system's INTRINSIC.LIB assigns it. */
typedef struct { const char *name; int number; } target_seg_t;

/* An intrinsic unit: its INTRINSIC.LIB number and type (1 regular, 2 shared). */
typedef struct { const char *name; int number; int type; } target_unit_t;

typedef struct {
    const char *name;       /* e.g. "SYSTEM.OS" */
    const char *out_path;   /* The file's name on the Lisa disk */
    const char *const *modules; /* NULL-terminated module basenames; the
                             * sources are the files in search_dirs whose
                             * names contain one ("STARTUP" matches
                             * source-STARTUP.TEXT.unix.txt) */
    const char *const *search_dirs; /* NULL-terminated, relative to the source root */
    const char *boot_entry; /* The module whose code must come first in
                             * the output: whoever loads the file enters it
                             * at its first byte. It is compiled last and
                             * linked first. NULL for programs and libraries. */
    const char *const *segment_order; /* Link as a multi-segment program
                             * (Apple's system.os layout) with these
                             * segments, NULL-terminated, in output order.
                             * Names are 8 characters at most, as in the
                             * object file. NULL = one segment (a driver). */
    const char *const *asm_segments; /* Segmented targets: NULL-terminated
                             * {module, segment} pairs naming the segment an
                             * assembly module was given with CHANGESEG at
                             * build time. Unlisted modules stay in the blank
                             * segment unless their source says .SEG. */
    const char *const *source_files; /* NULL-terminated explicit source list,
                             * paths relative to the source root (a path may
                             * leave it with "../"). When set, search_dirs
                             * and modules are not used to find sources. */
    const target_excerpt_t *excerpts; /* Assembly sources cut out of larger
                             * files; ends with a NULL module. */
    const char *const *supplied_files; /* NULL-terminated: the entries of
                             * source_files that Apple's release does not
                             * contain (ours are in gapfill/). A missing one
                             * fails the build with a message saying so. */
    const target_seg_t *lib_segments; /* Non-NULL: link as an intrinsic
                             * library with these shared segments (output
                             * order); ends with a NULL name. */
    int lib_file_number;    /* the library's file number in INTRINSIC.LIB */
    const target_unit_t *lib_units; /* The library's intrinsic units; ends
                             * with a NULL name. */
    const char *const *segment_map; /* NULL-terminated {from, to} pairs:
                             * the linker's +m option. */
    const char *const *interface_only; /* NULL-terminated entries of
                             * source_files compiled for their INTERFACE
                             * alone: units whose code is in a library the
                             * program is linked against. */
    const char *const *unexported; /* Library targets: NULL-terminated
                             * assembly names that get no jump-table entry
                             * although a .PROC or .DEF names them. */
    const char *const *asm_renames; /* NULL-terminated {from, to} pairs:
                             * assembly symbols renamed before linking. */
    const char *const *apple_segments; /* Library targets: NULL-terminated
                             * names of segments that stay Apple's for now.
                             * They are linked (for the layout of the rest)
                             * but not written; references into them use the
                             * addresses of Apple's file, taken from its
                             * entry table and from `apple_linkmap`. */
    const char *apple_linkmap; /* Apple's link map of the library, relative
                             * to the source root (non-entry routines). */
    const char *const *link_libraries; /* NULL-terminated names of intrinsic
                             * library targets (built earlier in the
                             * registry) the program is linked against. */
} compile_target_t;

/* The system's intrinsic unit and shared segment numbers (INTRINSIC.LIB). */
const target_unit_t *intrinsic_unit_by_name(const char *name);
const target_seg_t *intrinsic_segment_by_name(const char *name);

/* Get the target by name (case-insensitive). */
const compile_target_t *compile_targets_find(const char *name);

/* Enumerate all defined targets. */
const compile_target_t *const *compile_targets_all(void);

#endif

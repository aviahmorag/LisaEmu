#ifndef TOOLCHAIN_FILESET_H
#define TOOLCHAIN_FILESET_H

#include <stdbool.h>
#include "linker.h"

/*
 * Shared file/directory exclusion rules used by every source-enumeration
 * point in the toolchain (audit_toolchain.c + toolchain_bridge.c).
 *
 * Keeping a single source of truth prevents the two enumerators from
 * drifting — a past bug that caused `make audit` to report phantom
 * "Parser fail" on files the real pipeline was already correctly
 * skipping.
 *
 * Both functions take just the leaf name, not the full path, so they
 * match whether the caller is walking subdirectories recursively or
 * handing a single file.
 */

bool tc_should_skip_dir(const char *name);
bool tc_should_skip_file(const char *name);

/* Cut a unit's source after the word IMPLEMENTATION (found outside
 * comments and strings), leaving an empty implementation: the unit is
 * compiled for its interface only. */
void tc_truncate_to_interface(char *source);

/* A source cut out of `text`: `prelude`, then the lines from the one
 * containing `from` up to (not including) the one containing `to`, with
 * the NULL-terminated {old, new} pairs of `replace` applied, then either
 * `append` (Lisa text: CR line ends become LF; it brings its own .END) or
 * an `.END` line. `from` NULL starts at the top; `to` NULL stops before
 * the text's last `.END`. Returns a malloc'd string, or NULL when a
 * marker is missing. */
char *tc_excerpt_text(const char *text, const char *from, const char *to, const char *prelude,
                      const char *const *replace, const char *append);

/* True if the first non-blank lines of `path` look like assembly source
 * (a comment, a directive, or `NAME .EQU value`). */
bool tc_file_starts_like_assembly(const char *path);

/* Does the file name of `path` contain `module` as a whole word? This is
 * how a target's module and segment lists name source files. */
bool tc_path_names_module(const char *path, const char *module);

/* Addresses in Apple's library file of every routine Apple's link map
 * names: see the definition. Returns a malloc'd array of *count rows
 * (the first *entries_out are the entry points), NULL after printing why. */
link_extern_t *tc_apple_segment_addresses(const char *entries_path, const char *map_path, const char *library,
                                          int *count, int *entries_out, int *located_out, int *unlocated_out);

#endif

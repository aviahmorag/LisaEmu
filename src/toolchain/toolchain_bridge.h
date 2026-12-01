/*
 * LisaEm Toolchain — C Bridge API for Swift
 *
 * The build entry point, callable from Swift through the bridging header.
 */

#ifndef TOOLCHAIN_BRIDGE_H
#define TOOLCHAIN_BRIDGE_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Build progress callback */
typedef void (*build_progress_fn)(const char *message, int current, int total);

/* Build result */
typedef struct {
    bool success;
    char error_message[512];
    int files_compiled;
    int files_assembled;
    int files_linked;
} build_result_t;

/*
 * Build every system file we have a target for from Apple's source.
 *
 * source_dir: the Lisa_Source folder
 * output_dir: each target's object file is written to
 *             <output_dir>/<target name>/<file name on the disk>
 * apple_libraries_dir: folder holding the entry tables (<NAME>.entries,
 *             written by scripts/build_disk.py) of Apple's libraries that
 *             our programs are still linked against; NULL if there is none
 * progress:   callback for progress updates (may be NULL)
 *
 * A target that fails to compile, assemble or link stops the build.
 */
build_result_t toolchain_build(const char *source_dir,
                                const char *output_dir,
                                const char *apple_libraries_dir,
                                build_progress_fn progress);

/* True if the folder looks like Apple's Lisa OS source release. */
bool toolchain_validate_source(const char *source_dir);

#ifdef __cplusplus
}
#endif

#endif /* TOOLCHAIN_BRIDGE_H */

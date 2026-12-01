#ifndef COMPILE_TARGETS_H
#define COMPILE_TARGETS_H

#include <stdbool.h>

/* Compile targets matching Apple's real Lisa OS link structure.
 *
 * Reference: _inspiration/LisaSourceCompilation-main/src/LINK/
 *
 * Each target is a NAMED list of module basenames (e.g. "STARTUP" →
 * source-STARTUP.TEXT.unix.txt). The toolchain uses these lists
 * instead of directory-walk-and-include-everything to build the
 * separate binaries that existed on the real Lisa:
 *
 *   SYSTEM.OS   — kernel (47 modules) — boot target
 *   SYS1LIB     — shared library used by many apps
 *   SYS2LIB     — another shared library
 *   LIBQD       — QuickDraw (graphics)
 *   LIBTK       — Toolkit (windows/menus/events)
 *   LIBPL       — Pascal runtime library (blockio, etc.)
 *   ...
 *   APBG, APDM, APIM, ... — individual applications
 *
 * Files live on the disk image at their proper paths; the OS's
 * Load_Program loads them on demand (currently stubbed; real
 * implementation is a later phase).
 */

typedef struct {
    const char *name;       /* e.g. "SYSTEM.OS" */
    const char *out_path;   /* e.g. "OBJECT/SYSTEM.OS" on target disk */
    const char *const *modules; /* NULL-terminated list of module basenames */
    const char *const *search_dirs; /* NULL-terminated list of source dirs */
    bool strict;            /* true = compile only files matching `modules[]`;
                             * false = walk search_dirs and compile every
                             * source found (LOOSE mode — legacy behavior
                             * for SYSTEM.OS while its module list
                             * stabilizes). New targets should default to
                             * strict so their linked blobs stay minimal. */
    const char *boot_entry; /* Module basename (case-insensitive) whose
                             * compiled code must land at the lowest
                             * address in the linked blob — the ROM/boot
                             * path jumps to this module's entry.
                             * "STARTUP" for SYSTEM.OS (lands at $400);
                             * "LDPROF" for BT_PROFILE (boot-block entry).
                             * The toolchain compiles it last (so it
                             * sees all other units' exports) and moves
                             * its link module to slot 0 so the linker
                             * places it first. */
    bool apple_abi;         /* Build with Apple's real ABI (see codegen_t
                             * apple_abi): hermetic compile of exactly
                             * `modules`, PC-relative references, and a
                             * position-independent single-segment link
                             * wrapped as an Apple object file. The output
                             * runs inside an Apple-built system. Targets
                             * with this flag must come after all legacy-
                             * ABI targets in the registry. */
    const char *opt_in_env; /* If set, the target is built only when this
                             * environment variable is "1". For a target
                             * still being brought up: an Apple-ABI target
                             * that fails aborts the whole build, which
                             * must not take the working targets with it. */
    const char *const *segment_order; /* Apple ABI: link as a multi-segment
                             * program (Apple's system.os layout) with these
                             * segments, NULL-terminated, in output order.
                             * Names are 8 characters at most, as in the
                             * object file. NULL = one segment (a driver). */
    const char *const *asm_segments; /* Segmented targets: NULL-terminated
                             * {module, segment} pairs naming the segment an
                             * assembly module was given with CHANGESEG at
                             * build time. Unlisted modules stay in the blank
                             * segment unless their source says .SEG. */
    const char *const *exclude_modules; /* NULL-terminated list of module
                             * basenames to SKIP in LOOSE mode. Used to
                             * prevent driver-only modules (DRIVERASM,
                             * PROFILEASM) from leaking into the kernel
                             * binary where their thunks shadow the real
                             * OS implementations. Ignored in strict mode.
                             * NULL = no exclusions. */
} compile_target_t;

/* Get the target by name (case-insensitive). */
const compile_target_t *compile_targets_find(const char *name);

/* Enumerate all defined targets. */
const compile_target_t *const *compile_targets_all(void);

#endif

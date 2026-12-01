#include "compile_targets.h"
#include <string.h>
#include <strings.h>

/* ---- SYSTEM.OS kernel modules (from ALEX-LINK-SYSTEMOS.TEXT) ----
 *
 * These 46 modules (plus SYSTEM.OS itself as the output name) form
 * the OS kernel loaded by the boot ROM → boot loader → OS loader.
 * Apple's original link order matters for segment placement, but our
 * compile order is adjusted so INTERFACE/DEFS files come first and
 * STARTUP (the boot entry) compiles last. */
/* Matches _inspiration/LisaSourceCompilation-main/src/COMP/ALEX-COMP-
 * SYSTEMOS.TEXT (source files compiled for SYSTEM.OS) plus LINK-
 * SYSTEMOS.TEXT (link-time ordering). Some modules use $I-include to
 * pull in sub-files (e.g. PROCMGMT includes PMMAKE/PMSPROCS). */
static const char *const SYSTEM_OS_MODULES[] = {
    /* Assembly hardware/runtime */
    "HWINTL",
    /* Global definitions + primitives */
    "DRIVERDEFS",
    "SYSGLOBAL",
    "PASCALDEFS",
    "MMPRIM",
    "PROCPRIMS",
    "EXCEPRIM",
    "FSPRIM",
    /* Assembly implementations */
    "MMASM",
    "PROCASM",
    "EXCEPASM",
    "FSASM",
    "DBGASM",
    "CDCONFIGASM",
    "INITRAP",
    "NMIHANDLER",
    "MOVER",
    /* Pascal bodies (order roughly matches COMP-SYSTEMOS.TEXT) */
    "ASYNCTR",
    "SCHED",
    "GENIO",
    "TWIGGY",
    "HDISK",
    "VMSTUFF",
    "SFILEIO",
    "FSDIR",
    "FSUI",
    "PMEM",
    "CLOCK",
    "OBJIO",
    "MM0",
    "DS0",
    "OSUNITIO",
    "EVENTCHN",
    "EXCEPMGR",
    "LOAD",
    "MEASURE",
    "TIMEMGR",
    "SCAVENGER",
    "VOLCHK",      /* source file is VOLCHK; exports VOLCHECK */
    "FSINIT",
    "CD",
    "DRIVERSUBS",
    "LDUTIL",
    "PROCMGMT",    /* $I-includes PMMAKE, PMCNTRL, PMTERM, PMSPROCS */
    "OSINTPASLIB",
    "PASMATH",
    "STARASM1",
    "STARASM2",
    "STARASM3",
    /* Boot entry — linker places at $400 */
    "STARTUP",
    NULL
};

/* Relative to the source_dir root passed to the toolchain (typically
 * `Lisa_Source`). Do NOT prefix with "Lisa_Source/". */
static const char *const SYSTEM_OS_DIRS[] = {
    "LISA_OS/OS",
    "LISA_OS/LIBHW",
    NULL
};

static const char *const SYSTEM_OS_EXCLUDE[] = {
    "DRIVERASM",
    "PROFILEASM",
    "DRIVERMAIN",
    NULL
};

static const compile_target_t TARGET_SYSTEM_OS = {
    .name = "SYSTEM.OS",
    .out_path = "OBJECT/SYSTEM.OS",
    .modules = SYSTEM_OS_MODULES,
    .search_dirs = SYSTEM_OS_DIRS,
    /* Loose mode: walk search_dirs and compile every source found.
     * The kernel pulls in dozens of $I-included helper files whose
     * names don't appear in SYSTEM_OS_MODULES; flipping to strict
     * regresses the kernel build until the module list + $I audit
     * is finished. Tracked as pre-existing tech debt. */
    .strict = false,
    .boot_entry = "STARTUP",
    .exclude_modules = SYSTEM_OS_EXCLUDE,
};

/* ---- SYSTEM.BT_PROFILE boot-track binary (Phase 2 target) ----
 *
 * Apple's boot-track binary for a ProFile boot device. Source:
 *   _inspiration/LisaSourceCompilation-main/src/MAKE/ALEX-MAKE-BTPROFILE.TEXT
 *
 * The real Lisa ROM reads boot-track blocks from the boot device and
 * jumps to LDPROF's entry. LDPROF + PROF provide ProFile-specific
 * block-read primitives; the seven common modules (LDASM, SERNUM,
 * LDUTIL, LOADER, LDLFS, PASMATH, OSINTPASLIB) implement the real
 * filesystem-walking loader that finds SYSTEM.OS by name and jumps
 * into INITSYS.
 *
 * Apple's link order (from ALEX-MAKE-BTPROFILE.TEXT, output file
 * system.bt_Profile):
 *
 *   LDPROF  (boot entry — assembled from source-LDPROF.TEXT)
 *   LDASM   (shared asm helpers)
 *   PROF    (Pascal unit: lddrivers — ProFile driver)
 *   SERNUM  (serial-number asm)
 *   LDUTIL  (Pascal unit: boot utility)
 *   LOADER  (Pascal PROGRAM: main loader body — calls OPENINPUT etc.)
 *   LDLFS   (Pascal unit: filesystem / catalog walker)
 *   PASMATH (Pascal runtime: math)
 *   OSINTPASLIB (Pascal runtime: I/O + interrupts)
 *
 * LOADER.TEXT imports proc_prims / asynctr / genio / twiggy / vmstuff /
 * sfileio / fs_primitives / driverdefs / sysglobal via $U — these
 * resolve INTERFACE-only at link time (LOADER only uses their TYPE
 * declarations and constants; no kernel bodies are linked into the
 * boot-track blob).
 *
 * Our compile order (analogous to how SYSTEM.OS puts STARTUP last):
 * runtime + utility first, LDPROF's boot-entry asm last. Final link
 * order will match Apple's for segment placement. */
static const char *const BT_PROFILE_MODULES[] = {
    /* Pascal runtime — no kernel deps */
    "PASMATH",
    "OSINTPASLIB",
    /* Boot utilities */
    "LDUTIL",
    "LDLFS",
    /* Device driver (Pascal unit `lddrivers`) */
    "PROF",
    /* Shared asm helpers */
    "LDASM",
    "SERNUM",
    /* Main loader PROGRAM body */
    "LOADER",
    /* Boot entry — assembled last so its entry point lands at the
     * start of the linked blob, matching Apple's link order. */
    "LDPROF",
    NULL
};

static const compile_target_t TARGET_BT_PROFILE = {
    .name = "SYSTEM.BT_PROFILE",
    .out_path = "system.bt_Profile",   /* on-disk filename (lowercase per Apple) */
    .modules = BT_PROFILE_MODULES,
    .search_dirs = SYSTEM_OS_DIRS,     /* all 9 sources live in LISA_OS/OS */
    /* Strict mode: only the 9 modules listed above get compiled +
     * linked into this blob. The boot-track binary must be small and
     * contain exactly the loader chain — Apple's linked boot blob is
     * ~30-50 KB, not the full kernel. Shared type/symbol definitions
     * from the SYSTEM.OS compile pass remain resolvable via the
     * shared_types / shared_globals tables (see toolchain_bridge
     * comment above the ALL_TARGETS loop). */
    .strict = true,
    .boot_entry = "LDPROF",
};

/* ---- SYSTEM.CD_PROFILE driver (Phase 2 step 9+10) ----
 *
 * Apple's ProFile device-driver file, loaded on demand by LOADEM
 * during INIT_BOOT_CDS via `LD_OPENINPUT('SYSTEM.CD_PROFILE')` ->
 * LOADCD. Source:
 *   _inspiration/LisaSourceCompilation-main/src/MAKE/ALEX-MAKE-CDPROFILE.TEXT
 *
 * Apple's link order:
 *   DRIVERASM    (shared driver asm)
 *   PROFILEASM   (ProFile-specific asm)
 *   DRIVERMAIN   (Pascal driver entrypoint)
 *   PROFILE      (Pascal ProFile logic)
 *   OSINTPASLIB  (Pascal runtime bridge)
 *
 * All five sources live in LISA_OS/OS. The driver is POSITION-
 * DEPENDENT on the runtime-allocated base GET_BOOTSPACE returns —
 * Apple's OBJ-format wrapper carries a reloffset that downstream
 * code applies. Our toolchain_bridge wraps the linked.bin in a
 * minimal codeblock+endblock frame before disk_add_file. */
static const char *const CD_PROFILE_MODULES[] = {
    /* Pascal runtime */
    "OSINTPASLIB",
    /* Driver body (Pascal) */
    "PROFILE",
    /* Main driver entrypoint (Pascal) */
    "DRIVERMAIN",
    /* Device-specific asm */
    "PROFILEASM",
    /* Shared driver asm — first module (lowest address) per Apple's
     * link order. DRIVERASM exports the driver dispatch conventions
     * that DRIVERMAIN / PROFILE use. */
    "DRIVERASM",
    NULL
};

static const compile_target_t TARGET_CD_PROFILE = {
    .name = "SYSTEM.CD_PROFILE",
    .out_path = "system.cd_profile",   /* on-disk filename (lowercase) */
    .modules = CD_PROFILE_MODULES,
    .search_dirs = SYSTEM_OS_DIRS,
    /* Strict mode: only the 5 listed modules; sharing type/symbol
     * resolution with SYSTEM.OS happens through the shared_types /
     * shared_globals tables set up in toolchain_bridge. */
    .strict = true,
    /* DRIVERASM's first entry-point ends up at the start of the
     * linked blob. LOADCD reads our OBJ wrapper and copies from
     * offset 8 (past the 4-byte header + 4-byte reloffset). */
    .boot_entry = "DRIVERASM",
};

/* ---- system.cd_Profile for an Apple-built system ----
 *
 * The same driver sources, built with Apple's ABI so the file can replace
 * Apple's system.cd_Profile on a real Lisa OS disk. SYSTEM.CD_PROFILE above
 * stays on the legacy ABI because our from-source kernel (and the HLEs
 * that still prop it up) call it with the legacy convention.
 *
 * DRIVERDEFS and DRIVERSUBS are the interface units PROFILE.TEXT uses;
 * they emit no code. OSINTPASLIB is on Apple's link line as a library;
 * the linker drops it unless something references it. */
static const char *const CD_PROFILE_REAL_MODULES[] = {
    "DRIVERDEFS",
    "DRIVERSUBS",
    "OSINTPASLIB",
    "PROFILE",
    "DRIVERMAIN",
    "PROFILEASM",
    "DRIVERASM",
    NULL
};

static const compile_target_t TARGET_CD_PROFILE_REAL = {
    .name = "SYSTEM.CD_PROFILE.REAL",
    .out_path = "system.cd_Profile",
    .modules = CD_PROFILE_REAL_MODULES,
    .search_dirs = SYSTEM_OS_DIRS,
    .strict = true,
    /* The kernel enters a driver at the first code byte: DRIVERASM's
     * `JMP DRIVER`. */
    .boot_entry = "DRIVERASM",
    .apple_abi = true,
};

/* The other configurable drivers (ALEX-MAKE-CD*.TEXT): each links DRIVERASM,
 * its own assembly (if any), DRIVERMAIN, its Pascal unit and OSINTPASLIB. */
#define CD_REAL_TARGET(ident, target_name, file_name, ...)                 \
    static const char *const ident##_MODULES[] = {                          \
        "DRIVERDEFS", "DRIVERSUBS", "OSINTPASLIB", __VA_ARGS__,             \
        "DRIVERMAIN", "DRIVERASM", NULL                                     \
    };                                                                      \
    static const compile_target_t ident = {                                 \
        .name = target_name,                                                \
        .out_path = file_name,                                              \
        .modules = ident##_MODULES,                                         \
        .search_dirs = SYSTEM_OS_DIRS,                                      \
        .strict = true,                                                     \
        .boot_entry = "DRIVERASM",                                          \
        .apple_abi = true,                                                  \
    }

CD_REAL_TARGET(TARGET_CD_CONSOLE_REAL, "SYSTEM.CD_CONSOLE.REAL", "system.cd_Console",
               "CONSOLE", "CONSOLEASM");
CD_REAL_TARGET(TARGET_CD_SONY_REAL, "SYSTEM.CD_SONY.REAL", "system.cd_Sony",
               "SONY", "SONYASM");
CD_REAL_TARGET(TARGET_CD_2PORT_REAL, "SYSTEM.CD_2PORT.REAL", "system.cd_2 Port Card",
               "2PORTCARD");
CD_REAL_TARGET(TARGET_CD_ARCHIVE_REAL, "SYSTEM.CD_ARCHIVE.REAL", "system.cd_Archive Tape",
               "ARCHIVE", "ARCHIVEASM");
CD_REAL_TARGET(TARGET_CD_MODEMA_REAL, "SYSTEM.CD_MODEMA.REAL", "system.cd_Modem A",
               "MODEMA", "MODEMASM");
CD_REAL_TARGET(TARGET_CD_PARALLEL_REAL, "SYSTEM.CD_PARALLEL.REAL", "system.cd_Parallel Cable",
               "PARALLELCABLE", "PRINTASM");
CD_REAL_TARGET(TARGET_CD_PRIAMCARD_REAL, "SYSTEM.CD_PRIAMCARD.REAL", "system.cd_Priam Card",
               "PRIAMCARD", "PRIAMCARDASM");
CD_REAL_TARGET(TARGET_CD_PRIAMDISK_REAL, "SYSTEM.CD_PRIAMDISK.REAL", "system.cd_Priam Disk",
               "PRIAM", "PRIAMASM");
CD_REAL_TARGET(TARGET_CD_SERIAL_REAL, "SYSTEM.CD_SERIAL.REAL", "system.cd_Serial Cable",
               "RS232", "RSASM");

/* ---- system.bt_Profile: boot block + OS loader (ALEX-MAKE-BTPROFILE.TEXT) ----
 *
 * The kernel units after OSINTPASLIB are on LOADER's and LDLFS's USES lists
 * for their declarations only; nothing in them is referenced, so the
 * linker leaves their code out. */
/* The boot ROM enters block 0 at its first byte: the loader-loader's
 * `jmp over_ldr_data`. The loaders differ only in that assembly file and
 * in the boot device's Pascal unit (`lddrivers`). */
#define BT_REAL_TARGET(ident, target_name, file_name, ldrldr, lddrivers)   \
    static const char *const ident##_MODULES[] = {                          \
        "LDASM", lddrivers, "SERNUM", "LDUTIL", "LOADER", "LDLFS",          \
        "PASMATH", "OSINTPASLIB",                                           \
        "DRIVERDEFS", "SYSGLOBAL", "PROCPRIMS", "ASYNCTR", "GENIO",         \
        "TWIGGY", "VMSTUFF", "SFILEIO", "FSDIR", "FSPRIM", "HWINT",         \
        "MMPRIM", ldrldr, NULL                                              \
    };                                                                      \
    static const compile_target_t ident = {                                 \
        .name = target_name,                                                \
        .out_path = file_name,                                              \
        .modules = ident##_MODULES,                                         \
        .search_dirs = SYSTEM_OS_DIRS,                                      \
        .strict = true,                                                     \
        .boot_entry = ldrldr,                                               \
        .apple_abi = true,                                                  \
    }

BT_REAL_TARGET(TARGET_BT_PROFILE_REAL, "SYSTEM.BT_PROFILE.REAL", "system.bt_Profile", "LDPROF", "PROF");
BT_REAL_TARGET(TARGET_BT_SONY_REAL, "SYSTEM.BT_SONY.REAL", "system.bt_Sony", "LDMICRO", "MICRO");
BT_REAL_TARGET(TARGET_BT_PRIAM_REAL, "SYSTEM.BT_PRIAM.REAL", "system.bt_Priam Disk", "LDPRAM", "PRAM");

/* ---- system.lld: the low-level drivers (ALEX-LINK-LIBHW.TEXT) ----
 *
 * LIBHW/DRIVERS (assembly; the loader enters its first byte) and the dummy
 * program DRVRMAIN. Apple links DRVRMAIN's never-executed body against the
 * intrinsic library IOSPASLIB; until we build intrinsic libraries it gets
 * the same four runtime entries from OSINTPASLIB (docs/SUBSTITUTION.md). */
static const char *const LLD_REAL_MODULES[] = {
    "OSINTPASLIB", "DRVRMAIN", "DRIVERS", NULL
};

static const compile_target_t TARGET_LLD_REAL = {
    .name = "SYSTEM.LLD.REAL",
    .out_path = "system.lld",
    .modules = LLD_REAL_MODULES,
    .search_dirs = SYSTEM_OS_DIRS,
    .strict = true,
    .boot_entry = "DRIVERS",
    .apple_abi = true,
};

/* ---- system.os for an Apple-built system ----
 *
 * The kernel sources on Apple's link line (ALEX-LINK-SYSTEMOS.TEXT), built
 * with Apple's ABI. SYSTEM.OS above stays on the legacy ABI: the
 * from-source boot and its HLEs depend on it. */
static const char *const SYSTEM_OS_REAL_MODULES[] = {
    "CD", "PMEM", "CDCONFIGASM", "HWINTL", "OSUNITIO", "DBGASM", "PROCASM",
    "SCHED", "PROCMGMT", "PROCPRIMS", "LOAD", "MEASURE", "MMPRIM", "DS0",
    "INITRAP", "EXCEPRIM", "EVENTCHN", "EXCEPMGR", "TIMEMGR", "EXCEPASM",
    "MMASM", "NMIHANDLER", "MOVER", "GENIO", "HDISK", "TWIGGY", "CLOCK",
    "ASYNCTR", "FSASM", "VMSTUFF", "SFILEIO", "FSDIR", "FSPRIM", "FSUI",
    "FSINIT", "OBJIO", "MM0", "SYSGLOBAL", "STARASM1", "STARASM2",
    "STARASM3", "STARTUP", "OSINTPASLIB", "PASMATH", "VOLCHK", "SCAVENGER",
    /* Interface-only units the kernel sources use. */
    "DRIVERDEFS", "HWINT",
    NULL
};

/* Segment order of Apple's LOS 3.0 system.os (its Executable block);
 * 'ProcStart' and 'ni_scAvenger' are cut to 8 characters there. */
static const char *const SYSTEM_OS_REAL_SEGMENTS[] = {
    "", "init", "initcd", "fs3", "fs4", "debugRes", "kr_prims", "ProcStar",
    "ProcComm", "kr_spare", "ProcTerm", "fs1", "MeasSeg", "kr_mmgr", "dsegs",
    "EventSeg", "excep_nr", "timemgr", "krgenio", "fs7", "ni_scAve", "kr_fs",
    "fs2", "fs5",
    NULL
};

/* The CHANGESEG argument each kernel assembly got when it was assembled
 * (the OS build's `build/assemb(source, object, segment)` calls). */
static const char *const SYSTEM_OS_REAL_ASM_SEGMENTS[] = {
    "CDCONFIGASM", "fs4",
    "DBGASM", "debugRes",
    "EXCEPASM", "kr_prims",
    "INITRAP", "kr_prims",
    "MMASM", "kr_prims",
    "MOVER", "krgenio",
    "NMIHANDLER", "kr_prims",
    "PROCASM", "kr_prims",
    "STARASM2", "init",
    "STARASM3", "initcd",
    NULL
};

static const compile_target_t TARGET_SYSTEM_OS_REAL = {
    .name = "SYSTEM.OS.REAL",
    .out_path = "system.os",
    .modules = SYSTEM_OS_REAL_MODULES,
    .search_dirs = SYSTEM_OS_DIRS,
    .strict = true,
    .boot_entry = "STARTUP",
    .apple_abi = true,
    .segment_order = SYSTEM_OS_REAL_SEGMENTS,
    .asm_segments = SYSTEM_OS_REAL_ASM_SEGMENTS,
};

/* Registry. New targets (SYS1LIB, LIBQD, Shell, apps...) go here as
 * each ships. */
static const compile_target_t *const ALL_TARGETS[] = {
    &TARGET_SYSTEM_OS,
    &TARGET_BT_PROFILE,
    &TARGET_CD_PROFILE,
    &TARGET_CD_PROFILE_REAL,
    &TARGET_CD_CONSOLE_REAL,
    &TARGET_CD_SONY_REAL,
    &TARGET_CD_2PORT_REAL,
    &TARGET_CD_ARCHIVE_REAL,
    &TARGET_CD_MODEMA_REAL,
    &TARGET_CD_PARALLEL_REAL,
    &TARGET_CD_PRIAMCARD_REAL,
    &TARGET_CD_PRIAMDISK_REAL,
    &TARGET_CD_SERIAL_REAL,
    &TARGET_BT_PROFILE_REAL,
    &TARGET_BT_SONY_REAL,
    &TARGET_BT_PRIAM_REAL,
    &TARGET_LLD_REAL,
    &TARGET_SYSTEM_OS_REAL,
    /* TODO: SYS1LIB, SYS2LIB, LIBQD, LIBTK, LIBPL, LIBHW (as
     * standalone), LIBOS, APBG, APDM, APIM, APLC, APLD, APLL,
     * APLP, APLT, APLW, APPW, Shell, Desktop. */
    NULL
};

const compile_target_t *compile_targets_find(const char *name) {
    if (!name) return NULL;
    for (int i = 0; ALL_TARGETS[i]; i++) {
        if (strcasecmp(ALL_TARGETS[i]->name, name) == 0)
            return ALL_TARGETS[i];
    }
    return NULL;
}

const compile_target_t *const *compile_targets_all(void) {
    return ALL_TARGETS;
}

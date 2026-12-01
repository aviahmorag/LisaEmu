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
 * program DRVRMAIN, whose never-executed body calls the Pascal runtime in
 * the intrinsic library IOSPASLIB, as in Apple's file. */
static const char *const LLD_REAL_MODULES[] = {
    "DRVRMAIN", "DRIVERS", NULL
};

static const char *const LLD_REAL_LIBRARIES[] = { "IOSPASLIB", NULL };

static const compile_target_t TARGET_LLD_REAL = {
    .name = "SYSTEM.LLD.REAL",
    .out_path = "system.lld",
    .modules = LLD_REAL_MODULES,
    .search_dirs = SYSTEM_OS_DIRS,
    .strict = true,
    .boot_entry = "DRIVERS",
    .apple_abi = true,
    .link_libraries = LLD_REAL_LIBRARIES,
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

/* ---- The system's intrinsic directory ----
 *
 * Unit and shared-segment numbers are assigned by hand with IUManager and
 * live only in INTRINSIC.LIB; no source file states them. These are the
 * assignments of the Lisa OS 3.0 INTRINSIC.LIB (its UnitLocation and
 * SegLocation tables). Every program and library compiled for that system
 * has them built in: unit n's data pointer is at $200+4*(n-1)(A5) and
 * segment n is mapped at n*$20000. Segment names are case-sensitive
 * ("OpenClos" and "openclos" are two segments). */
static const target_unit_t INTRINSIC_UNITS[] = {
    {"PASLIB", 1, 1}, {"UNITSTD", 2, 1}, {"GRAFUTIL", 3, 1}, {"UNITHZ", 4, 2},
    {"STORAGE", 5, 1}, {"QUICKDRA", 6, 1}, {"HWINT", 7, 1}, {"FEDEC", 8, 1},
    {"FONTMGR", 9, 2}, {"EVENTS", 10, 2}, {"WINDOWS", 11, 2},
    {"FOLDERS", 12, 2}, {"MENUS", 13, 2}, {"FLDUT", 14, 1}, {"WMLSTD", 15, 1},
    {"WMLCRS", 16, 1}, {"WMLGROW", 17, 1}, {"WMLSB", 18, 1},
    {"INTERNAT", 19, 1}, {"FPLIB", 20, 1}, {"ALERTMGR", 21, 1},
    {"MATHLIB", 22, 1}, {"UNITFF", 23, 2}, {"UNITCS", 24, 2},
    {"UNITFILE", 25, 2}, {"UNITFMT", 26, 2}, {"BGENV", 27, 1},
    {"MATMGR", 28, 1}, {"PARSER", 29, 1}, {"COMPUTE", 30, 1},
    {"STUBS", 31, 1}, {"UUNIVERS", 32, 1}, {"FEGLOBAL", 33, 1},
    {"COMGR", 34, 1}, {"USTDTERM", 35, 1}, {"UQPGRAPH", 36, 1},
    {"TEEXEC", 37, 1}, {"UQPPRINT", 38, 1}, {"LCFEXEC", 39, 1},
    {"TEENV", 40, 1}, {"TM", 41, 1}, {"FMGRUTIL", 42, 1}, {"PMM", 43, 2},
    {"PMDECL", 44, 1}, {"UNITFIGA", 45, 2}, {"SYS1LOCK", 46, 1},
    {"UCLASCAL", 47, 1}, {"UTKUNIVE", 49, 1}, {"UOBJECT", 50, 1},
    {"UTEXT", 51, 1}, {"UDRAW", 52, 1}, {"UABC", 53, 1}, {"UDIALOG", 54, 1},
    {"LCUT", 55, 1}, {"IOPRIMIT", 56, 1}, {"SHELLCOM", 57, 2},
    {"PROGCOMM", 58, 1}, {"RECOVERY", 59, 1}, {"LOWLEVEL", 60, 1},
    {"DBDECL1", 61, 1}, {"POOLER", 62, 1}, {"DBENV", 63, 1}, {"HEAP", 64, 1},
    {"VLTREE", 65, 1}, {"CZCOMPAC", 66, 1}, {"LABSCAN", 68, 1},
    {"SCHEMA", 69, 1}, {"SCAN", 70, 1}, {"FIELDEDI", 71, 1}, {"SCRAP", 73, 2},
    {"FILERCOM", 75, 2}, {"PRPUBLIC", 76, 1}, {"PRSTDINF", 77, 2},
    {"PRSTDPRO", 78, 1}, {"PRFILEPR", 79, 1}, {"PRBUF", 80, 1},
    {"PRSPOOL", 81, 1}, {"QUEUES", 82, 1}, {"PREVENTS", 83, 1},
    {"PRDLGMGR", 84, 1}, {"PRMGR", 85, 1}, {"UVT100", 86, 1},
    {"USOROC", 87, 1}, {"STDUNIT", 88, 1}, {"IUMAN", 90, 1}, {"OBJIO", 91, 1},
    {"FILEIO", 92, 1}, {"GRAPHS", 94, 1}, {"TREES", 95, 1}, {"REFS", 96, 1},
    {"PARTS", 97, 1}, {"LISTS", 98, 1}, {"MEMMAN", 99, 1},
    {"PASDEFS", 100, 1}, {"MPASLIB", 101, 1}, {"BLKIOINT", 102, 1},
    {"BLOCKIO", 103, 2}, {"PASHEAP", 104, 1},
    {NULL, 0, 0}
};

static const target_seg_t INTRINSIC_SEGMENTS[] = {
    {"SgParRes", 1}, {"SgTxtIni", 2}, {"SgTxtRes", 3}, {"SgTxtTwo", 4},
    {"SgDialog", 5}, {"SgDIAdbg", 6}, {"SgLayout", 7}, {"TKUT", 8},
    {"sQPortIn", 10}, {"sQPortRe", 11}, {"sQPortCo", 12}, {"sQPortTE", 13},
    {"PASLIB1", 17}, {"LWWORK", 18}, {"OTHRWORK", 19}, {"ACTIVATE", 20},
    {"OPENSEG1", 21}, {"INcold", 22}, {"NEVER", 23}, {"SgABCdat", 24},
    {"SgABCdbg", 25}, {"SgABCini", 26}, {"SgABCcld", 27}, {"SgABCres", 29},
    {"alert", 30}, {"WMcold", 31}, {"SMcold", 32}, {"SUcold", 34},
    {"NEWSEG1", 35}, {"SgDRWres", 36}, {"TEinit", 37}, {"SCROLL", 38},
    {"TESCROLL", 39}, {"TEwork1", 40}, {"SgCLAini", 41}, {"TEcold", 42},
    {"LCdebug", 44}, {"LPr", 45}, {"matMgrSe", 46}, {"LCxCalcs", 47},
    {"LCBG1res", 48}, {"LCBG2res", 49}, {"LCspecif", 50}, {"UT", 51},
    {"BGspecif", 52}, {"NEWSEG2", 53}, {"debug2", 54}, {"PRdialog", 55},
    {"OpenClos", 56}, {"initial", 57}, {"CutPaste", 58}, {"specialC", 59},
    {"openclos", 60}, {"SgCLAdbg", 61}, {"access", 62}, {"swapaccs", 63},
    {"frecovse", 64}, {"SYSINIT", 65}, {"SgABCpri", 66}, {"PMMSeg", 67},
    {"WORKSET", 68}, {"GRAFSEG", 69}, {"FEcutCop", 70}, {"FEcold", 71},
    {"SBcold", 72}, {"OPENSEG2", 73}, {"PrBtn", 74}, {"MOVERS", 75},
    {"Prwork", 76}, {"PrMgr", 77}, {"ALRTDIAL", 78}, {"OPEN1LW", 79},
    {"Pr", 80}, {"PrInit", 81}, {"fpsane", 83}, {"fpelems", 84},
    {"fpreal", 85}, {"fprealio", 86}, {"fpdecstr", 87}, {"corrbd", 89},
    {"mathlib", 90}, {"finance", 91}, {"matrix", 92}, {"double", 93},
    {"mathsort", 94}, {"solve", 95}, {"PASIOLIB", 96}, {"SgPASini", 98},
    {"SULib", 99}, {"ObjIOLib", 100}, {"MPASLIB", 101},
    {NULL, 0}
};

const target_unit_t *intrinsic_unit_by_name(const char *name) {
    for (const target_unit_t *u = INTRINSIC_UNITS; u->name; u++)
        if (strncasecmp(u->name, name, 8) == 0 && strlen(u->name) == strnlen(name, 8)) return u;
    return NULL;
}

const target_seg_t *intrinsic_segment_by_name(const char *name) {
    for (const target_seg_t *g = INTRINSIC_SEGMENTS; g->name; g++)
        if (strncmp(g->name, name, 8) == 0 && strlen(g->name) == strnlen(name, 8)) return g;
    return NULL;
}

/* ---- iospaslib.obj: the Pascal runtime, an intrinsic library ----
 *
 * Apple's link (LIBPL/PASGEN3): `+i`, `+m SgPASres PASIOLIB`, the units
 * BLKIOINTR, BLOCKIO, PASHEAP, UCLASCAL, then the assembly of LINKPASLIB.
 * The assembly files were given their segment with CHANGESEG
 * (LIBPL/pasgen.ap).
 *
 * Apple's release lacks five of the sources. PASMISC, PASMOVE and PASRANGE
 * are sections of OS/OSINTPASLIB (the same text assembled for the OS; the
 * `libproducing` conditionals select the application variant). PASMEM
 * (%_MEMAV, %_HEAPRES), PWRII (%I_PWRII) and the empty unit PASLIB exist
 * nowhere in the release: ours are in gapfill/LIBPL (see gapfill/README.md). */
#define LIBPL "LISA_OS/LIBS/LIBPL/"
#define GAP_LIBPL "../gapfill/LIBPL/"
static const char *const IOSPASLIB_SOURCES[] = {
    "LISA_OS/LIBS/LIBOS/libos-syscall.text.unix.txt",
    "LISA_OS/LIBS/LIBOS/libos-psyscall.text.unix.txt",
    GAP_LIBPL "LIBPL-PASLIB.TEXT",
    LIBPL "libpl-UCLASCAL.TEXT.unix.txt",
    LIBPL "libpl-BLKIOINTR.TEXT.unix.txt",
    LIBPL "libpl-BLOCKIO.TEXT.unix.txt",
    LIBPL "libpl-PASHEAP.TEXT.unix.txt",
    LIBPL "libpl-INITFP.TEXT.unix.txt",
    LIBPL "libpl-PASTRING.TEXT.unix.txt",
    LIBPL "libpl-PASSCOMP.TEXT.unix.txt",
    LIBPL "libpl-PASSET.TEXT.unix.txt",
    LIBPL "libpl-PASINIT.TEXT.unix.txt",
    LIBPL "libpl-PASTERM.TEXT.unix.txt",
    LIBPL "libpl-poslib.text.unix.txt",
    LIBPL "libpl-oslib.text.unix.txt",
    GAP_LIBPL "LIBPL-PASMEM.TEXT",
    LIBPL "libpl-appastext.text.unix.txt",
    LIBPL "libpl-PASIO.TEXT.unix.txt",
    LIBPL "libpl-CLASLIB.TEXT.unix.txt",
    NULL
};

static const char *const IOSPASLIB_SUPPLIED[] = {
    GAP_LIBPL "LIBPL-PASLIB.TEXT",
    GAP_LIBPL "LIBPL-PASMEM.TEXT",
    NULL
};

/* PASMISC as Apple's library has it, where OSINTPASLIB's text differs:
 * the library calls %_FGOTOXY where the text says gotoxy ("in blkiointr
 * unit"; no unit of the release defines gotoxy). */
static const char *const PASMISC_REPLACE[] = {
    "gotoxy", "%_FGOTOXY",
    /* The OS variant of %_IOERR traps to the monitor; in Apple's library
     * the routine is a lone RTS. */
    "        MOVEM.L D0-D7/A0-A6,-(SP)\n"
    "        PEA     IO.DONE\n"
    "        MOVE.W  #84,-(A7)\n"
    "        TRAP    #$E\n"
    "IO.DONE:MOVEM.L (SP)+,D0-D7/A0-A6\n"
    "", "",
    NULL
};

#define OSINTPASLIB_FILE "LISA_OS/OS/source-osintpaslib.text.unix.txt"
#define PASLIBDEFS_PRELUDE "        .include libpl/paslibdefs.text\n"
static const target_excerpt_t IOSPASLIB_EXCERPTS[] = {
    { "PASMISC", OSINTPASLIB_FILE, "; File: PASMISC.TEXT", "; File: PASMOVE.TEXT",
      PASLIBDEFS_PRELUDE, PASMISC_REPLACE, NULL },
    { "PASMOVE", OSINTPASLIB_FILE, "; File: PASMOVE.TEXT", "; File: PASRANGE.TEXT",
      PASLIBDEFS_PRELUDE, NULL, NULL },
    { "PASRANGE", OSINTPASLIB_FILE, "; File: PASRANGE.TEXT", "; File: PASSCOMP.TEXT",
      PASLIBDEFS_PRELUDE, NULL, NULL },
    /* PASMATH with %I_PWRII inside its .PROC, where it can reach %I_MUL4. */
    { "PASMATH", "LISA_OS/OS/source-pasmath.text.unix.txt", NULL, NULL, NULL, NULL,
      GAP_LIBPL "LIBPL-PWRII.TEXT" },
    { NULL, NULL, NULL, NULL, NULL, NULL, NULL }
};

static const char *const IOSPASLIB_ASM_SEGMENTS[] = {
    "INITFP", "PASLIB1", "PASMATH", "PASLIB1", "PWRII", "PASLIB1",
    "PASMOVE", "PASLIB1", "PASTRING", "PASLIB1", "PASSCOMP", "PASLIB1",
    "PASSET", "PASLIB1", "PASMISC", "PASLIB1", "PASINIT", "PASLIB1",
    "PASRANGE", "PASLIB1", "PASTERM", "PASLIB1", "POSLIB", "PASLIB1",
    "OSLIB", "PASLIB1",
    "PASMEM", "PASIOLIB", "APPASTEXT", "PASIOLIB", "PASIO", "PASIOLIB",
    NULL
};

static const target_seg_t IOSPASLIB_SEGMENTS[] = {
    {"PASIOLIB", 96}, {"PASLIB1", 17}, {"SgPASini", 98}, {NULL, 0}
};

static const target_unit_t IOSPASLIB_UNITS[] = {
    {"PASLIB", 1, 1}, {"UCLASCAL", 47, 1}, {"BLKIOINT", 102, 1},
    {"BLOCKIO", 103, 2}, {"PASHEAP", 104, 1}, {NULL, 0, 0}
};

static const char *const IOSPASLIB_SEGMENT_MAP[] = { "SgPASres", "PASIOLIB", NULL };

/* The .PROC names of the five sources that are not Apple's LIBPL files.
 * Apple's own LIBPL assembly renamed such procedures ("; .PROC %%%TERM ;
 * this introduces another entry point", PASTERM) and Apple's library has
 * no %%% entry, so these are kept out of the jump tables. */
static const char *const IOSPASLIB_UNEXPORTED[] = {
    "%%%MEM", "%%%MISC", "%%%RANGE", "%%%MATH", "%%%MOVE", NULL
};

static const char *const NO_MODULES[] = { NULL };

static const compile_target_t TARGET_IOSPASLIB = {
    .name = "IOSPASLIB",
    .out_path = "iospaslib.obj",
    .modules = NO_MODULES,
    .search_dirs = SYSTEM_OS_DIRS,
    .strict = true,
    .apple_abi = true,
    .source_files = IOSPASLIB_SOURCES,
    .excerpts = IOSPASLIB_EXCERPTS,
    .supplied_files = IOSPASLIB_SUPPLIED,
    .asm_segments = IOSPASLIB_ASM_SEGMENTS,
    .lib_segments = IOSPASLIB_SEGMENTS,
    .lib_file_number = 3,
    .lib_units = IOSPASLIB_UNITS,
    .segment_map = IOSPASLIB_SEGMENT_MAP,
    .unexported = IOSPASLIB_UNEXPORTED,
};

/* ---- system.shell: the Environments window (APPS/APEW) ----
 *
 * One program, linked against SYS1LIB and IOSPASLIB (OS exec files:
 * build-linkshell, ALEX-LINK-OSPROGS). The units it USES are compiled for
 * their interfaces; their code is in the libraries. Apple's file has the
 * blank segment and 'graf'. */
#define LIBS "LISA_OS/LIBS/"
static const char *const SHELL_UNITS[] = {
    LIBS "LIBOS/libos-syscall.text.unix.txt",
    LIBS "LIBOS/libos-psyscall.text.unix.txt",
    LIBS "LIBPL/libpl-paslibcall.text.unix.txt",
    LIBS "LIBPL/libpl-ppaslibc.text.unix.txt",
    LIBS "LIBSM/LIBSM-UNITSTD.TEXT.unix.txt",
    LIBS "LIBSM/LIBSM-UNITHZ.TEXT.unix.txt",
    LIBS "LIBQD/libqd-STORAGE.TEXT.unix.txt",
    LIBS "LIBQD/libqd-QUICKDRAW.TEXT.unix.txt",
    LIBS "LIBFM/libfm-fontmgr.text.unix.txt",
    "LISA_OS/LIBHW/libhw-HWINT.TEXT.unix.txt",
    LIBS "LIBPM/LibPM-PMDECL.TEXT.unix.txt",
    LIBS "LIBPM/LibPM-PMM.TEXT.unix.txt",
    NULL
};

static const char *const SHELL_SOURCES[] = {
    LIBS "LIBOS/libos-syscall.text.unix.txt",
    LIBS "LIBOS/libos-psyscall.text.unix.txt",
    LIBS "LIBPL/libpl-paslibcall.text.unix.txt",
    LIBS "LIBPL/libpl-ppaslibc.text.unix.txt",
    LIBS "LIBSM/LIBSM-UNITSTD.TEXT.unix.txt",
    LIBS "LIBSM/LIBSM-UNITHZ.TEXT.unix.txt",
    LIBS "LIBQD/libqd-STORAGE.TEXT.unix.txt",
    LIBS "LIBQD/libqd-QUICKDRAW.TEXT.unix.txt",
    LIBS "LIBFM/libfm-fontmgr.text.unix.txt",
    "LISA_OS/LIBHW/libhw-HWINT.TEXT.unix.txt",
    LIBS "LIBPM/LibPM-PMDECL.TEXT.unix.txt",
    LIBS "LIBPM/LibPM-PMM.TEXT.unix.txt",
    "APPS/APEW/APEW-SHELL.TEXT.unix.txt",
    NULL
};

static const char *const SHELL_SEGMENTS[] = { "", "graf", NULL };

/* SYS1LIB is not built yet: Apple's, through its entry table. */
static const char *const SHELL_LIBRARIES[] = { "SYS1LIB", "IOSPASLIB", NULL };

static const compile_target_t TARGET_SHELL_REAL = {
    .name = "SYSTEM.SHELL.REAL",
    .out_path = "system.shell",
    .modules = NO_MODULES,
    .search_dirs = SYSTEM_OS_DIRS,
    .strict = true,
    .apple_abi = true,
    .source_files = SHELL_SOURCES,
    .interface_only = SHELL_UNITS,
    .segment_order = SHELL_SEGMENTS,
    .link_libraries = SHELL_LIBRARIES,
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
    &TARGET_SYSTEM_OS_REAL,
    &TARGET_IOSPASLIB,
    &TARGET_LLD_REAL,
    &TARGET_SHELL_REAL,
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

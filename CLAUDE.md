# LisaEmu — Apple Lisa Emulator

## Project Vision

**This is a real emulator, not a toy.** Like Parallels, but for the 1983
Apple Lisa. It has two halves:

1. **Emulator**: Motorola 68000 + Lisa MMU + VIAs + COPS + ProFile + video,
   keyboard and mouse. It runs a Lisa hard disk image exactly the way a real
   Lisa would: boot ROM, boot blocks, loader, kernel, drivers, desktop.
2. **Toolchain**: our own 68000 assembler, Lisa Pascal compiler and linker.
   They turn Apple's officially released Lisa OS 3.1 source (`Lisa_Source/`,
   released via the Computer History Museum in 2018 under an Academic
   License: not redistributable, user-supplied) into the files of a Lisa
   system.

The endgame is a Lisa system made only of files built from `Lisa_Source`
(plus our own work where Apple released no source), booting to a working
desktop with no shortcuts.

## Rules (NON-NEGOTIABLE)

1. **One emulator, accurate hardware.** No high-level emulation of anything
   Apple released source for, no address-keyed bypasses, no symbol maps
   feeding back into the machine. If Apple has source for it, we compile it
   and the emulated CPU runs it.
2. **Real bootloader chain.** `boot ROM → boot blocks → loader → system.os →
   drivers → shell → desktop`. Every link runs as code on the emulated CPU.
3. **Do the real fix, not the workaround.** When a structural bug surfaces
   (codegen, linker, record layout, hardware behavior), fix the structure.
   No write-guards, suppression ranges or placeholder values.
4. **Fail loudly.** No silent fallbacks or defaults. A target that cannot
   be built stops the build; a construct the compiler cannot express is a
   compile error.
5. **One of each.** One emulator mode, one compiler mode (Apple's
   conventions), one boot ROM (generated), one user-facing disk
   (`build/LisaOS.image`).
6. **Do not break what works.** `make check` must pass before and after
   every change. The 17 files the build puts on the disk are compared by
   hash when refactoring the toolchain.
7. The build never reads `_inspiration/` (reference projects; format
   specs only, do not copy code). `Lisa_Source/`, `prebuilt/`,
   `_inspiration/` and `build/` are never committed.

## Layout

```
/
├── Lisa_Source/        Apple's source (NOT in git, user-supplied)
├── prebuilt/           Reference disk image (NOT in git): Apple's Lisa OS 3.0
├── gapfill/            Our replacements for sources missing from Apple's release
├── src/                Emulator (canonical C source)
│   ├── m68k.c/h        68000 CPU
│   ├── lisa_mmu.c/h    Memory controller + MMU
│   ├── via6522.c/h, profile.c/h, floppy.c/h   Devices
│   ├── lisa.c/h        The machine: I/O space, COPS, video, reset
│   ├── lisa_bridge.c/h C API the Swift app calls
│   ├── main_sdl.c      Command-line front end (SDL window or headless)
│   ├── test_*.c        Unit tests (make test)
│   └── toolchain/      asm68k, pascal_lexer/parser/codegen, peep68k
│                       (peephole pass over each procedure), linker,
│                       intrinsic_lib, compile_targets (what gets built),
│                       toolchain_bridge (the build), bootrom (the ROM),
│                       audit_toolchain, test_toolchain.c, test_intrinsic.c
├── scripts/            lisafs.py (disk images), lisaobj.py (object files),
│   │                   build_disk.py, check_boot.py, boot.sh, try_files.sh,
│   │                   trace_kernel.sh, render_screen.py, fetch_m68k_tests.sh
│   ├── compare/        Disassembly and compare-with-Apple tools (need capstone)
│   ├── expected/       Hash of the expected desktop screen
│   └── tests/          Python unit tests
├── App/                macOS app (SwiftUI); App/Emulator and App/Scripts are
│                       SYMLINKS into src/ and scripts/ (never copy)
├── AppTests/, AppUITests/, lisaOS.xcodeproj
├── docs/               SUBSTITUTION.md (scoreboard), TOOLCHAIN.md,
│                       HARDWARE_SPECS.md, LISA_SOURCE_MAP.md
├── .claude-handoffs/   Archived session notes (project history)
└── build/              Output (gitignored)
```

## Key Commands

```bash
make                    # build/lisaemu
make test               # C unit tests
make disk               # build/LisaOS.image: the Lisa OS disk built from source
make check              # everything: tests, the disk, both boots to the desktop
make audit              # toolchain survey over the whole source tree
python3 -m unittest discover -s scripts/tests
sh scripts/fetch_m68k_tests.sh && make test-m68k-suite    # full 68000 suite

./build/lisaemu --image build/LisaOS.image                    # boot in a window
./build/lisaemu --headless --image <image> 6000               # boot, no window
./build/lisaemu --build Lisa_Source build/system build/apple_libraries   # toolchain step alone

scripts/boot.sh <image> <out-prefix>        # headless boot + screenshots
python3 scripts/lisafs.py ls <image>        # also extract | replace | delete | bootwrite | usage
python3 scripts/lisaobj.py dump <file>      # also install | segments | entries

xcodebuild -scheme lisaOS -destination 'generic/platform=macOS' build 2>&1 | grep -E "(error:|BUILD)"
```

`make check` is the regression: it runs the unit tests, builds the disk,
boots the reference image and the built disk headless to the desktop,
compares each screen with `scripts/expected/desktop-screen.sha256`, and
samples RAM to confirm the code in memory is ours on our disk (and Apple's
on the reference image).

## How the disk is built (substitution)

The route to the goal: start from a known-good Apple-built disk and replace
its files with ours, a few at a time, booting to the desktop after each.
`docs/SUBSTITUTION.md` is the scoreboard (every file, whose it is, how it
was verified).

`make disk` does three things:

1. `scripts/build_disk.py libraries`: extracts Apple's libraries our
   programs are still linked against and their entry tables into
   `build/apple_libraries/` (none today: both libraries our programs use
   are ours; the step stays for the libraries to come).
2. `lisaemu --build`: builds every target in
   `src/toolchain/compile_targets.c` into `build/system/<TARGET>/<file>`.
3. `scripts/build_disk.py image`: writes `build/LisaOS.image`, a copy of
   the reference image (`prebuilt/los_compilation_base.image`, never
   modified) with our files in place of Apple's, our loader in the boot
   blocks, `Intrinsic.Lib` updated for our libraries, and LisaBug
   (`system.debug`, `system.debug2`: no source) left out. A library of
   ours is refused unless it has every entry point of Apple's at the same
   address and every unit's data the same size.

The macOS app's Developer > Build from Source runs the same steps.

## The emulator

- One mode. `lisa_init` installs the generated boot ROM
  (`src/toolchain/bootrom.c`); `lisa_mount_profile` loads a ProFile image
  (532-byte blocks); `lisa_reset` powers on.
- The ROM is ours and minimal: vectors, the PROM entry points Lisa OS calls,
  and start-up code that maps 2 MB, sets the low-memory values the loader
  reads, loads boot block 0 to `$20000` and jumps to it. Its ProFile read
  entry (`$FE0090`) is serviced by the machine (`rom_prof_entry` in
  `lisa.c`): the one place the emulator stands in for code, because Apple's
  ROM has no released source.
- Hardware pieces: retrace latch, video page latch, parameter memory,
  signal-level ProFile, MMU register sets with setup-mode decode and
  bus/address errors, Lisa 2/5 machine ID, floppy controller RAM (empty
  drive only), COPS keyboard/mouse.
- The CPU core passes the SingleStepTests 68000 suite.
- Disk writes stay in memory; nothing is written back to the image file.
- Headless hooks (environment): `LISA_KEYS="<frame>:<keycode hex>,..."`,
  `LISA_MOUSE="<frame>:m<dx>/<dy>,<frame>:d,<frame>:u,..."`,
  `LISA_DUMP_RAM`, `LISA_DUMP_SEG`, `LISA_DUMP_DISK`, `LISA_DISKTRACE`
  (blocks read; `lisafs.py usage` maps them to files), `LISA_KMAP` +
  `LISA_KTRACE` + `LISA_KARGS` (trace our kernel by routine, from
  `build/system/SYSTEM.OS/segments.map`), `LISA_LDRTRACE=1`
  (kernel-to-loader calls). All are observers.
- The reference image still has LisaBug: it stops twice during boot; type
  `g` Return (`LISA_KEYS="300:6A,320:48,800:6A,820:48"`). The built disk
  does not stop. `LISA_MOUSE="1700:m118/143,1800:d,1806:u,1850:m321/80,1950:d,1956:u"`
  clicks Start in the Environments window; 6000 frames reach the desktop.

## The toolchain

- One compiler mode: Apple's record layout, arguments pushed left to
  right, callee pops, results in a caller-reserved slot, PC-relative
  position-independent code, Apple object files. Details and every
  convention read out of Apple's binaries: `docs/TOOLCHAIN.md`.
- A target (`compile_target_t`) lists its sources and how it links: single
  segment (drivers, loaders), segmented (`system.os`, `system.shell`), or
  intrinsic library (`iospaslib.obj`, `Sys1Lib.Obj`; a library can be
  taken over segment by segment: `apple_segments` names the ones still
  Apple's, and `build_disk.py` merges ours into Apple's file).
- Clascal (Apple's object-oriented Pascal: UUniversalText in Sys1Lib,
  TTerminal in IOSPASLIB) is compiled for classes used inside the unit
  that declares them; conventions in `docs/TOOLCHAIN.md`.
- Every Apple-built file calls a library by the absolute address of a
  jump-table slot, so a library of ours must keep each entry's address
  (`build_disk.py` checks it).
- Limits: a code segment is at most 32,759 bytes (the largest are
  GRAFSEG at 28,280, which is assembly, and Sys1Lib's OTHRWORK at 27,966;
  IOSPASLIB's PASIOLIB is at 25,584); the boot loader must fit 29 boot
  blocks (14,848 bytes) and is at 12,772. Our Pascal code is 1.2 to 1.7
  times Apple's size (the kernel 1.33, Sys1Lib 1.30 overall).
- Every procedure body goes through a peephole pass (`peep68k.c`: short
  branches, operands straight from memory, dead loads) and IF/WHILE/REPEAT
  conditions are compiled as branches. Nested procedures are placed by
  their own `{$S}`, as Apple's compiler places them.
- Build-time developer aids: `LISAEMU_DUMP_SEGMENTS=1` (each segment's
  code next to `segments.map`), `LISAEMU_DUMP_MODULES=<dir>`,
  `LISAEMU_PEEPHOLE_OFF=<hex mask>` (leave out peephole rules, to bisect
  a miscompile; `FFFFFFFF` = no pass).
- `gapfill/LIBPL/` holds three small pieces of IOSPASLIB missing from
  Apple's release (see `gapfill/README.md`); it must sit next to
  `Lisa_Source/`.

## Current Status (2026-12-01)

- The emulator boots Apple's Lisa OS 3.0 image to the Office System
  desktop (menu bar, Internal Hard Disk window, icons, clock-not-set
  alert).
- **Ours and running:** the boot loader in the boot blocks, `system.os`,
  `system.lld`, the drivers the boot loads (`system.cd_Profile`,
  `_Console`, `_Sony`), the Pascal runtime library `iospaslib.obj`,
  `system.shell` (the Environments window), and `Sys1Lib.Obj` (QuickDraw,
  storage, fonts, windows, alerts, scroll bars, the field editor), which
  the toolchain writes whole: 17 of its 23 segments are loaded by the
  boot. `build/LisaOS.image` boots to the same desktop as Apple's disk,
  with our code in memory.
- **Ours, never run:** the other seven `system.cd_*` drivers,
  `system.bt_Sony`, `system.bt_Priam Disk`, IOSPASLIB's third segment
  (UCLASCAL's class initialization), 6 segments of `Sys1Lib.Obj` the boot
  does not load (`UT`, `NEVER`, `MOVERS`, `FEcold`, `FEcutCop`, `SBcold`)
  and UUniversalText's class initialization in `OPENSEG1`. No Clascal
  code of ours has run in the emulated system; it runs in `make test`.
- **Still Apple's:** 368 files, among them `Sys2Lib.Obj`, the print
  system, the Desktop Manager, applications, fonts.
- The legacy from-source boot (HLE layer, legacy compiler ABI, generated
  disk image) was retired on 2026-12-01; git history has it.

**Next (toolchain):** `Sys2Lib.Obj`, `PRLib.Obj`, `System.Print`,
`shell.Office System` (APPS/APDM), fonts and data files, and building the
disk from scratch instead of from a copy. Run Clascal for real: something
that initializes UClascal and calls UUniversalText (the Toolkit libraries,
or a test program on the disk). Code size, if a later library needs it:
WITH and VAR pointers and the unit data pointer in address registers, as
Apple's compiler keeps them. No source exists for LisaBug or for the trap
handler inside `Intrinsic.Lib`.

**Next (emulator and app):** exercise the desktop (dismiss the alert,
menus, open icons, launch applications); COPS real-time clock; write disk
changes back to the image file; real-time speed; floppy media; common
image formats (DC42).

## On-disk format reference

**Filesystem** (from `source-ldlfs.text.unix.txt`; `scripts/lisafs.py`
implements it):

- **MDDF** (superblock) with `geo.firstblock`, `datasize`, `slist_addr`,
  `slist_packing`, `map_offset`, `smallmap_offset`, `fsversion`,
  `tree_depth`, `root_page`, `rootsnum`.
- **S-file descriptors** (`s_entry`) in the slist: `filesize`, `hintaddr`,
  `fileaddr` per file.
- **Catalog**: `fsversion < 16` flat hashed `centry` records;
  `fsversion >= 16` B-tree.
- **Per-file filemap** at `hintaddr + map_offset`: `(address, cpages)`.
- **ProFile block**: 20-byte tag + 512 data bytes (532 on disk; the driver
  surfaces a 24-byte pagelabel carrying `fwdlink`).

**Tag file IDs:** `0xAAAA` boot block, `0xBBBB` OS loader, `0x0000` free,
`0x0001` MDDF, `0x0002` free-space bitmap, `0x0003` slist, `0x0004`
catalog.

**Object files** (`scripts/lisaobj.py`): a sequence of blocks, each headed
by one type byte and a 3-byte size: `$80` ModuleName, `$81` EndBlock, `$82`
EntryPoint, `$85` CodeBlock (`long reloffset` + code), `$98` Executable,
plus the intrinsic-library tables. A driver file is CodeBlocks up to an
EndBlock (LOADCD in `source-STARTUP.TEXT`).

## Reference

- `docs/SUBSTITUTION.md`: the scoreboard, one row per file on the disk.
- `docs/TOOLCHAIN.md`: conventions, limits, known defects of the toolchain.
- `docs/LISA_SOURCE_MAP.md`: catalog of the ~1,280 `Lisa_Source` files.
- `docs/HARDWARE_SPECS.md`: 68000 @ 5 MHz, 1 MB RAM, 720×364 video, VIAs,
  COPS, ProFile.

## Code Conventions

- **Swift**: `@Observable`, `@State`, modern SwiftUI APIs; standard macOS
  patterns (NSOpenPanel/NSSavePanel with a clear message, alerts for
  errors); plain, friendly copy.
- **C**: C17, `-Wall -Wextra`, zero warnings; no dependencies beyond SDL2
  (command line) or AppKit (app).
- **Python**: standard library only for `scripts/*.py` (the app runs them
  with `/usr/bin/python3`); `scripts/compare/` may use capstone.
- **Target**: Apple Silicon, macOS 15+.
- Comments explain why, in one line. Scratch files only in `./.claude-tmp/`.

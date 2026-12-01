# LisaEmu — Apple Lisa Emulator

## Project Vision

**This is a real emulator, not a toy.** Like Parallels, but for the 1983
Apple Lisa. It takes Apple's officially-released Lisa OS 3.1 source code
(`Lisa_Source/`, released by Apple via the Computer History Museum in 2018
under Academic License — not redistributable, user-supplied) and:

1. Compiles it with our built-from-scratch 68000 cross-assembler + Lisa
   Pascal cross-compiler + linker.
2. Lays out the resulting binaries on real ProFile-format disk images
   (MDDF + slist + catalog + per-file filemap + 24-byte pagelabels).
3. Runs those images on our 68000 + Lisa-hardware emulator **exactly the
   way a real Lisa would** — full bootloader chain, real driver loading
   at runtime, real filesystem access, real process scheduling, real
   desktop UI.

The endgame is booting Apple's compiled code into a working Lisa desktop
with no shortcuts. Every component Apple released source for must end
up running as compiled Pascal/asm, not as a C reimplementation.

## Architectural Invariants (NON-NEGOTIABLE)

These rules constrain every design decision. They exist in durable memory
for a reason — don't ask to relax them.

1. **Real bootloader chain.** `boot ROM → boot-track code (LDPROF / LDTWIG /
   LDSONY) → LOADER → SYSTEM.OS → SYSTEM.CD_PROFILE → ... → APDM (desktop)`.
   Every link must ultimately run as compiled source. Skipping a link is
   scaffolding, not a solution.
2. **No semantic HLEs.** If Apple has source for it, we compile it. Do
   *not* reimplement Pascal/asm subsystems in C when the source is in
   `Lisa_Source/`. Ephemeral HLEs to scaffold past a not-yet-built
   subsystem are fine; keeping one when the source is compilable is
   architectural regression.
3. **HLEs are load-bearing layers, not cruft.** Never remove one "as
   cleanup." Remove only in the same commit that compiles + wires up the
   replacement. See `feedback_hle_layers_load_bearing.md`.
4. **Do the real fix, not the workaround.** MMU write-guards, address-
   based bypasses, suppression ranges, placeholder return values — all
   symptom-masking. When a structural bug surfaces (codegen, linker,
   record-layout mismatch), fix the structure. See
   `feedback_do_the_real_fix.md`.
5. **Acceptable HLEs, total list:** hardware surfaces with no source
   (specific VIA/COPS/ProFile chip behaviors), host-OS interactions
   (timer, IRQ scheduling on macOS), scaffolding to reach a new subsystem
   *while we build its replacement*.

## Architecture

1. **Toolchain** — 68000 cross-assembler + Lisa Pascal cross-compiler +
   linker + disk-image builder + boot-ROM generator. Turns `Lisa_Source/`
   into bootable disk+ROM artifacts.
2. **Emulator** — Motorola 68000 CPU + Lisa MMU + VIAs + COPS + ProFile
   + video + keyboard + mouse. Runs the toolchain's output.

```
/
├── Lisa_Source/           # Apple's source (NOT in git, user-supplied)
├── src/                   # C emulator core + toolchain (canonical source)
│   ├── m68k.h/c           # Motorola 68000 CPU emulator
│   ├── lisa_mmu.h/c       # Memory controller + MMU
│   ├── via6522.h/c        # VIA 6522 chip emulation (x2)
│   ├── lisa.h/c           # Main machine integration + HLE intercepts
│   ├── lisa_bridge.h/c    # C-to-Swift bridge API
│   ├── main_sdl.c         # Standalone SDL2 frontend (headless tests)
│   └── toolchain/         # pascal_lexer/parser/codegen, asm68k, linker,
│                          # bootrom, diskimage, compile_targets,
│                          # toolchain_bridge, audit_toolchain, test_*.c
├── lisaOS.xcodeproj       # Xcode project for the macOS app
├── App/                   # macOS app sources (SwiftUI, Swift 6)
│   └── Emulator/          # SYMLINKS to src/ (never copy!)
├── AppTests/, AppUITests/ # Xcode test targets
├── docs/                  # Reference (source map, hardware specs, HLE inventory)
├── _inspiration/          # Reference projects (LisaSourceCompilation, lisaem-master)
├── .claude-handoffs/      # Archived NEXT_SESSION.md files — full project history
├── build/                 # Build output (gitignored)
└── Makefile               # Standalone SDL2 build + audit targets
```

## Key Commands

```bash
make                    # Build standalone emulator (SDL2)
make audit              # Toolchain audit, all 4 stages (primary diagnostic)
make audit-parser | audit-codegen | audit-asm | audit-linker
make test               # Toolchain unit tests
make substituted-image  # Apple's disk with every file we build put in (docs/SUBSTITUTION.md)
python3 -m unittest discover -s scripts/tests   # Disk-image tool tests
python3 scripts/lisafs.py ls <image>            # List/extract files from a ProFile image
./build/lisaemu --headless Lisa_Source 1000   # Headless boot test (frames)
xcodebuild -scheme lisaOS -destination 'generic/platform=macOS' build 2>&1 | grep -E "(error:|BUILD)"
```

## Bootloader Chain (real target)

```
Boot ROM ($FE0000, 16 KB) — self-test, VIAs, RAM; read boot-track block 0
  ▼
Boot-track code (LDPROF / LDTWIG / LDSONY asm) — read MDDF, walk
  slist/catalog, load LOADER into low RAM, set [$204] = @LOADER.ldrtrap
  ▼
LOADER (LOADER + ldlfs + LDUTIL + LDEQU + LDASM) — read MDDF, find
  SYSTEM.OS, load code segments via codeblock/endblock (see LOADCD),
  jump to INITSYS
  ▼
SYSTEM.OS kernel (27 milestones: PASCALINIT → ... → PR_CLEANUP)
  • Drivers via LD_OPENINPUT('SYSTEM.CD_PROFILE') → ENTER_LOADER →
    LOADER.OPENINPUT; install, init, register in configinfo
  ▼
APDM (Desktop Manager) via LIBQD, LIBTK
  ▼
Apps (LisaWrite, LisaCalc, LisaDraw, LisaProject, ...)
```

Every arrow is a real compile target. The toolchain today produces
SYSTEM.OS (+ BT_PROFILE, CD_PROFILE, SYSTEM.SHELL OBJ); the rest is
Phase 2+ work.

## Phases

HLE removals happen **only** in the same commit as the real replacement.

| # | Phase | Target Real Component | Status |
|---|---|---|---|
| 1 | PMEM + boot-CD selection | Native `FIND_PM_IDS` via PRAM stub | ✅ Done (P90) |
| 2 | Real LOADER + filesystem | source-LOADER.TEXT + ldlfs + real MDDF/slist/catalog/filemap | In progress |
| 3 | First driver file (SYSTEM.CD_PROFILE) | source-PROFILE.TEXT compiled, on disk, dispatched | In progress — driver loads, dispatch armed |
| 4 | MDDF / disk-image full FS | removes 10707 suppression; real FS_INIT / FS_MASTER_INIT | In progress — psio HLE; FS_INIT completes naturally |
| 5 | IRQ-driven I/O completion | removes Block_Process-on-POP deadlock | In progress — IRQ scaffold (P120), VIA1 IER CA1 (P116); PARALLEL→IODONE pending |
| 6 | SYS_PROC_INIT + real processes | removes P89i + CreateProcess HLE pile | In progress — Root runs; CreateShell fails (see status) |
| 7 | Cleanup HLEs (FS/MEM/PR_CLEANUP) | real cleanup bodies | In progress — all four milestones reach naturally |
| 8 | Safety-net HLEs (REG_OPEN_LIST, excep_setup) | remove | Not started |
| 9 | System libraries (SYS1LIB, SYS2LIB) | new compile targets | Not started |
| 10 | Graphics (LIBQD, LIBTK) | new compile targets | Not started |
| 11 | Shell (APDM) | full desktop | Not started |
| 12 | Apps | LisaWrite, LisaCalc, etc. | Not started |

## Current Status (2026-12-01, P117)

**Strategy (agreed 2026-12-01):** (1) prove the emulator by booting a
known-good Apple-built image to the desktop; (2) test the compiler
against Apple's binaries (extracted with `scripts/lisafs.py`) and
linkmaps; (3) only then resume the compile-from-source climb.

**Track 1 — real image** (`--image`, sets `faithful_hw`: accurate
hardware, no symbol map, no HLEs/probes):
- `prebuilt/los_compilation_base.image` boots Apple's loader → kernel →
  LisaBug twice (deliberate `debugmode` stops; type `g` Return each
  time) → real ProFile driver → `system.shell` draws the Environments
  window → click Start → **Office System desktop** (menu bar, Internal
  Hard Disk window, icons, clock-not-set alert) (2026-12-01).
- Next: exercise the desktop (dismiss alert, menus, open icons, launch
  Workshop); COPS real-time clock; disk write-back to the image file;
  real-time speed; macOS app wiring; floppy media.
- Scripted mouse: `LISA_MOUSE="1700:m118/143,1800:d,1806:u,1850:m321/80,1950:d,1956:u"`
  (relative moves; x moves ~1.25 px per unit, y 1:1; d/u = button).
  With the key script below and 6000 frames this reaches the desktop.
- Accurate-mode pieces in place: retrace latch, video page latch,
  PRAM/ProFile driver ID 35, signal-level ProFile (`src/profile.c`),
  MMU contexts + setup decode + bus/address errors, Lisa 2/5 machine ID
  and floppy controller RAM (`src/floppy.c`, empty drive only).
- CPU core passes the SingleStepTests 68000 suite
  (`sh scripts/fetch_m68k_tests.sh && make test-m68k-suite`).
- Headless workflow:
  `LISA_KEYS="300:6A,320:48,800:6A,820:48" LISA_DUMP_RAM=.claude-tmp/ram.bin ./build/lisaemu --headless --image prebuilt/los_compilation_base.image 3000`
  then `python3 -I scripts/render_screen.py .claude-tmp/ram.bin 1F8000 out.png`
  (main screen; `1F0000` = alt/LisaBug). `LISA_DUMP_SEG=<path>` dumps
  the 128 KB segment at PC.
- Apple's kernel has no symbol map: `system.os` is an object file
  ($80 ModuleName + $85 CodeBlock per segment); disassemble with
  capstone and anchor on source constants or write watchpoints.

**Track 2 — substitution (the route to the real goal):** replace
Apple's files on a COPY of the reference disk with ours, one at a time.
The reference disk is a test scaffold only; the deliverable is a system
built entirely from `Lisa_Source`.
- **Scoreboard: `docs/SUBSTITUTION.md`** (every file on the disk, whose
  it is, how it was verified). One step builds it all:
  `make substituted-image` writes `build/substituted.image`.
- **Ours and running (2026-12-01):** the boot loader in the boot blocks
  (`SYSTEM.BT_PROFILE.REAL`), `system.os`, `system.lld`, the drivers the
  boot loads (`system.cd_Profile`, `_Console`, `_Sony`), the Pascal
  runtime library `iospaslib.obj` (`IOSPASLIB`, an intrinsic library) and
  `system.shell` (`SYSTEM.SHELL.REAL`, the Environments window). With all
  of them on the disk the boot reaches the Office System desktop, screen
  byte-identical to Apple's at 6000 and 9000 frames, and our code (not
  Apple's) is what is in RAM. `Intrinsic.Lib` is Apple's with our
  library's rows rewritten.
- **Ours, never run:** the other seven `system.cd_*` drivers,
  `system.bt_Sony` / `system.bt_Priam Disk`, and IOSPASLIB's third segment
  (Clascal class initialization). The boot does not load them.
- **Gap fill:** three small pieces of IOSPASLIB (PASMEM, PWRII, the empty
  unit PASLIB) are missing from Apple's release; ours are in
  `gapfill/LIBPL/` (see `gapfill/README.md`), with tests in `make test`.
- The compiler has two ABIs behind a per-target flag: legacy (the
  from-source kernel and its HLEs) and **Apple ABI** (everything above).
  Whatever Apple-ABI mode cannot express is a compile error. Conventions
  (intrinsic libraries, jump-table slots, intrinsic call words, unit data
  pointers, the Clascal subset, record layout) and the miscompiles found
  so far are in `docs/TOOLCHAIN.md`.
- Intrinsic library facts to keep in mind: every Apple-built file calls a
  library by the absolute address of a jump-table slot, so a substituted
  library must keep each entry's address (`make_substituted_image.py`
  checks it); programs are linked against Apple's libraries where ours do
  not exist yet (entry tables from the reference disk, `make
  substituted-image` extracts them); code is stored unpacked.
- Tools: `scripts/lisafs.py replace | bootwrite | usage`;
  `scripts/lisaobj.py dump | install | segments | entries` (object files,
  the `Intrinsic.Lib` directory, unpacking); `LISA_DISKTRACE=<file>`
  records the blocks a boot reads; `LISA_KMAP`/`LISA_KTRACE`/`LISA_KARGS`
  trace our kernel by routine; `LISA_LDRTRACE=1` logs kernel-to-loader
  calls; `LISAEMU_DUMP_MODULES=<dir>` writes each module's unlinked code.
  Developer scripts in `.claude-tmp/tools` and `.claude-tmp/m5`
  (`moddiff.py`, `libdis.py`, `iudis.py`; capstone in `.claude-tmp/venv`).
- Limits to watch: a code segment is at most 32,759 bytes (kernel, shared
  and program segments alike); IOSPASLIB's PASIOLIB is at 31,126. The boot
  loader must fit 29 boot blocks (14,848 bytes) and is at 14,584. Our
  Pascal code is about 1.5 times Apple's size.
- **Next:** `Sys1Lib.Obj` (34 units, 23 segments, 854 entries that must
  keep Apple's addresses; QuickDraw and friends in assembly), then
  `Sys2Lib.Obj`, `PRLib.Obj`, `System.Print`, `shell.Office System`
  (APPS/APDM). Code size is the likely blocker (GRAFSEG is 27,966 bytes in
  Apple's build). LisaBug (`system.debug*`) and the trap handler inside
  `Intrinsic.Lib` have no source. Also open: range checks (`{$R+}`),
  exercising the desktop beyond the boot.
- No LOS 3.1-vs-3.0 interface mismatch has been found so far.

**Track 3 — from source:**
- **27/27** kernel milestones reached natively.
- P117 fixed two compiler bugs that left 16 nested `Recover` procs linked
  to the $3F0 stub: (1) codegen's 8-char name matching let the parent's
  registration swallow its `Parent.Recover` entry; (2) parameterless
  `Recover` bodies didn't register their own sig, so calls resolved to a
  sibling parent's Recover.
- Boot now halts at **SYSTEM_ERROR(10102)** in CreateShell:
  Make_Process(SYSTEM.SHELL) returns a real error (Get_Resources →
  Make_SysDataseg for syslocal fails, `e_makesysloc`=4) that the stubbed
  Recover used to mask.
- Known size risk: our SYSTEM.OS is ~494 KB vs Apple's 185 KB.
- Full per-session history: `.claude-handoffs/`.

**Remaining layout work:**
- Move `b_syslocal` back to its natural position. The P127 gap is still
  load-bearing (INITSYS reads seg-102 offset $EE00; HINITIT accesses
  $FAE8). Proper fix: move superstack to HIGH memory (per Apple's
  BGETSPACE(hi)), then place syslocal at b_sysglobal+$EE00; adjust
  b_superstack/b_syslocal/b_opustack and verify no seg-102 access hits
  syslocal's physical range.
- Map seg 84 (`mmucodemmu`) in ctx=0 during boot-ROM init so the prebuilt
  loader can JSR through it (only needed once the real LOADER runs before
  the OS programs the MMU — Phase 2 step 4b).

**Deferred:** `lisa_mmu.c mmu_translate()` ignores the SLR limit; the MMU
should eventually fault on limit-exceeded accesses to match Apple's
demand-paging design. See `project_move_seg_needs_full_sdb.md`.

## Active HLEs and scaffolds

Each entry retires when the listed condition lands. Full ledger:
`docs/HLE_INVENTORY.md`.

- **GET_BOOTSPACE** (`lisa.c:lisa_hle_intercept`) — pages in MMU seg 16.
  Retires when MM4.GetFree returns high-memory pages.
- **CALLDRIVER** (`lisa.c:hle_handle_calldriver`) — dinit/hdinit
  pass-through, dcontrol dcode=20 spare-table reply, DATTACH no-op.
- **psio HLE** (`lisa.c:hle_handle_psio`) — replaces MDDF_IO + BitMap_IO;
  honors `nbytes`. Retires when CD_PROFILE handles psio→UltraIO→DiskIO
  natively with IRQ completion.
- **vm HLE** (`lisa.c:hle_handle_vm`) — sub-block reads (HENTRY_IO/
  FMAP_IO/pglblio).
- **slist_io HLE** (`lisa.c:hle_handle_slist_io`) — reads sentry from the
  disk image for paths vm doesn't cover.
- **MakeSGSpace HLE** (P124) — dormant safety-net pool expansion. Retires
  with Phase 6.
- **EXP_SYSGLOBAL HLE** (`lisa.c:hle_handle_exp_sysglobal`, P111/P112b) —
  prevents CLEAR_SPACE infinite loop; expands pool from seg-102 headroom.
  Retires when we match Apple's layout.
- **SEG-ALIAS-GUARD** (`lisa_mmu.c lisa_mem_write8`, P122) — drops writes
  where logical ≥ $20000 aliases to phys < $400. Retires with MMU
  segment-fault demand-paging.
- **ENTER_LOADER smart HLE** (`lisa.c:lisa_hle_enter_loader`) — dispatches
  loader calls against `ldr_fs`. Retires when real LOADER runs at high RAM.
- **Phase-5 IRQ scaffold** (`profile.c`, `lisa.c`, `via6522.c`) — profile
  completion → VIA1 CA1 → INT1V sentinel at $3F4 → Level1 HLE JSRs
  PARALLEL. Retires when LIBHW DriverInit handles IRQ via dinterrupt →
  IODONE.
- **10707 suppression** (`lisa.c`) — masks FS_MASTER_INIT failure; no
  longer fires on boot. Retire after verifying no path needs it.
- **10738/10741 suppression** (`lisa.c`) — dead on the default ProFile path.
- **P27** unmapped segment writes dropped. **P33** REG_OPEN_LIST mounttable
  walk. **P34** excep_setup wild `b_sloc_ptr`. **P35** SYS_PROC_INIT
  scaffolds (mostly retired). **P36/P37/P38** cleanup fire-only HLEs.
  **P78** Signal_sem + RELSPACE guards.
- **GETSPACE post-RTS hook** — zero-fills allocations (skips out-of-pool).
- **INTSON/INTSOFF** IPL management; **Loader TRAP HLE** for `fake_parms`;
  **Setup_IUInfo HLE** skips INTRINSIC.LIB read loop.
- `$234` fetch bypass (IPL=7→RTE, IPL=0→execute); `$4FBC` NOP-skip in
  Workshop init loop.

Diagnostic probes from P128n/o in `src/m68k.c` and `src/lisa_mmu.c` are
gated and budgeted — don't strip them prematurely.

## On-disk format reference

**Filesystem layout** (from `source-ldlfs.text.unix.txt`):

- **MDDF at `firstblock`** with `mddfaddr=0`, `datasize`, `slist_addr`,
  `slist_packing`, `rootmaxentries`, `map_offset`, `smallmap_offset`,
  `fsversion`, `tree_depth`, `root_page`, `rootsnum`.
- **S-file descriptors** (`s_entry`) in the slist — `filesize`,
  `hintaddr`, `fileaddr` per file.
- **Catalog**: `fsversion < 16` flat LDHASH-probed `centry` records
  (`name`/`cetype`/`sfile`); `fsversion >= 16` B-tree (`Make_Key` +
  `Search_Node`).
- **Per-file filemap** at `hintaddr + map_offset`: `(address, cpages)`
  tuples.
- **Each block read** returns 512 data bytes + a 24-byte pagelabel
  carrying `fwdlink` for filemap chaining.

**Driver file format** (from `source-STARTUP.TEXT:1207` LOADCD):

```
  byte:   block type (codeblock=$FF85, endblock=$FF81, others skipped)
  byte:   counter (must be 0)
  word:   blocksize (BE)
  [if codeblock]:
    long:  reloffset
    bytes: blocksize - 8 bytes of code
```
Loop until `header == endblock`.

**Per-block tag file IDs** (from
`_inspiration/lisaem-master/src/tools/src/lisafsh-tool.c:66`):

| Tag ID | Meaning |
|---|---|
| `0xAAAA` | Boot sector — block 0 holds the LDPROF stub |
| `0xBBBB` | OS loader — blocks holding the loader body |
| `0x0000` | Free block |
| `0x0001` | MDDF (superblock) |
| `0x0002` | Free-space bitmap |
| `0x0003` | S-records (slist / file descriptors) |
| `0x0004` | Directory (catalog) |

ProFile blocks: 512 data + 20-byte tag + 4 bytes driver-added padding =
24-byte pagelabel surfaced to FS.

## Phase 2 remaining

- ⏳ Step 4b: relink BT_PROFILE at high RAM and run real compiled LOADER
  (blocked on `compile_target_t.base_addr` linker support).
- ⏳ Step 11: retire 10738/10741/10707 suppressions as the underlying
  subsystems come online (Phase 4/5 work).

## Debug infrastructure

- `DBGSTATIC` macro + `g_emu_generation`: debug statics reset on power
  cycle. Bounded print budgets on all diagnostic output.
- `VEC-FIRST` per-vector first-fire trace; 256-entry PC ring
  (`g_pc_ring`) dumped on illegal instruction with regs/stack/PC window.
- DRV-ENTER/EXIT tracing at driver-range PC transitions (gated).
- `boot_progress_lookup(name)` — linker symbol lookup for HLEs/probes
  (addresses shift with every codegen change; never hardcode).
- Linker map: `build/LisaOS.lisa/linked.map`; binary `linked.bin` file
  offsets equal runtime addresses (layout starts at $400).

## Reference

- `docs/LISA_SOURCE_MAP.md` — catalog of ~1,280 Lisa_Source files (OS 3.1,
  68000 asm + Lisa Pascal; linkmaps in `LISA_OS/Linkmaps 3.0/`).
- `docs/HARDWARE_SPECS.md` — 68000 @ 5 MHz, 1 MB RAM, 720×364 video, VIAs,
  COPS, ProFile.
- `_inspiration/` — LisaSourceCompilation (source patches catalog) and
  lisaem (SCC/VIA/COPS/ProFile reference). Use as format specs, don't
  copy code.

## Code Conventions

- **Swift**: Swift 6, `@Observable` (not ObservableObject), `@State`
  (not @StateObject), modern SwiftUI APIs (`.foregroundStyle`,
  `fileImporter`, etc.)
- **C**: C17, `-Wall -Wextra`, no external dependencies beyond SDL2
  (standalone) or AppKit (Xcode)
- **Target**: Apple Silicon (arm64-apple-darwin), macOS 15+
- **`App/Emulator/` files are SYMLINKS** to `src/`. Edit `src/`.
- `Lisa_Source/` is gitignored (Apple license prohibits redistribution).

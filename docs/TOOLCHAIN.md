# Toolchain — Compiling Lisa OS 3.1 from Source

## The Challenge

Lisa_Source contains everything needed to build Lisa OS: Pascal source, assembly source, build scripts, linkmaps, font files, and a handful of pre-compiled objects. But the original build tools (Lisa Pascal compiler, assembler, linker) ran on the Lisa Workshop — they don't exist for modern systems.

To go from source to a running Lisa, we need to build (or find) cross-compilation tools that produce Lisa-compatible binaries.

## What the Original Build Used

From analysis of BUILD-*.TEXT scripts in `LISA_OS/BUILD/` and `LISA_OS/OS exec files/`:

| Tool | Command | Purpose |
|------|---------|---------|
| Pascal Compiler | `P{ascal Compile}` | Compiles Lisa Pascal → intermediate |
| Code Generator | `G{enerate}` | Intermediate → object code |
| Assembler | `A{ssemble}` | 68000 assembly → object file |
| Linker | `L{ink}` | Objects → executable |
| IUManager | `IUManager` | Manages intrinsic.lib (runtime library container) |
| ChangeSeg | `changeseg` | Reassigns segment names in objects |

## What We Need to Build

### 1. Motorola 68000 Cross-Assembler

**Status**: Largely solved. Several options exist:
- **vasm** (open source, mature) — supports Motorola syntax
- **Easy68K** — educational 68000 assembler
- Custom assembler matching Lisa syntax (`.func`, `.proc`, `.ref`, `equ` directives)

**Complications**: Lisa assembly uses some custom directives and the `.INCLUDE` mechanism references Lisa filesystem paths (`SOURCE/PASCALDEFS.TEXT`).

### 2. Lisa Pascal Cross-Compiler

**Status**: This is the hard part. Lisa Pascal is a custom Apple dialect with:
- `UNIT` / `INTERFACE` / `IMPLEMENTATION` structure
- Compiler directives: `{$U path}` (use unit), `{$IFC}` (conditional), `{$R-}` (range check off), `{$X-}` (stack expansion off)
- `STRING[n]` types
- `PACKED ARRAY` and `PACKED RECORD`
- `SET OF` with large ranges
- 68000-specific calling conventions
- Segment management directives
- The `USES` clause with object file paths

**Options**:
1. **Write a Lisa Pascal → C transpiler** — Parse Lisa Pascal, generate equivalent C, compile with a 68000 C cross-compiler
2. **Write a Lisa Pascal cross-compiler** — Full compiler targeting 68000 object format
3. **Use the Lisa Workshop itself** — Run the Lisa Workshop in the emulator to compile (chicken-and-egg, but possible with a bootstrap ROM)
4. **Adapt an existing Pascal compiler** — Free Pascal or GNU Pascal as a base, add Lisa extensions

### 3. Linker

**Status**: Needs to be written.
- Must understand Lisa object file format (segment tables, module lists, entry points)
- Must handle the intrinsic library format (`.lib` files)
- Must produce the Lisa executable format
- Linkmaps in the source show exactly what the output should look like

### 4. Disk Image Builder

**Status**: Needs to be written.
- Must create a bootable disk image (ProFile or Sony format)
- Must write boot tracks (`system.bt_Profile`, `system.bt_Sony`, etc.)
- Must lay out the file system (Lisa FS format)
- Must install all system files, libraries, applications, fonts, and device configs

## Build Order (from source scripts)

```
Phase 1: Libraries
  1. iospaslib      — I/O and Pascal runtime
  2. iosfplib       — Floating point (IEEE/SANE)
  3. sys1lib        — QuickDraw, Window Manager, Font Manager (1069 modules)
  4. sys2lib        — Additional system support
  5. prlib          — Print system
  6. tklib          — Toolkit

Phase 2: OS Kernel
  7. Compile all OS/*.TEXT sources → object/*.OBJ
  8. Link 46 objects → object/system.os

Phase 3: Applications
  9. Compile each app (APLC, APLD, APLW, etc.)
  10. Link each app against libraries

Phase 4: Packaging
  11. Install libraries into intrinsic.lib
  12. Write boot tracks for target device
  13. Copy system.os, system.shell, configs, apps, fonts to disk
  14. Build APIN installer diskettes (optional)
```

## Pragmatic Bootstrap Strategy

Since building the full toolchain is a major project, here's a phased approach:

### Phase A: Emulator with External Binaries
Use pre-existing Lisa ROM dumps and disk images (from preservation communities) to verify the emulator works. This proves the hardware emulation is correct.

### Phase B: 68000 Assembler Integration
Integrate an existing 68000 cross-assembler (vasm) to compile the assembly source files. This covers ~40% of the codebase (all hardware drivers, startup code, performance-critical routines).

### Phase C: Lisa Pascal Compiler
Build a Lisa Pascal cross-compiler. Start with a subset that can compile the simpler units, then expand. The linkmaps provide exact expected output to validate against.

### Phase D: Full Self-Hosted Build
Once the toolchain can compile all source files, build Lisa OS entirely from `Lisa_Source/` and boot it in the emulator. No external binaries needed.

## Object File Format

From linkmap analysis, Lisa object files contain:
- **Modules**: Named code/data units (typically one per Pascal unit or assembly file)
- **Segments**: Named memory regions (e.g., `graf`, `SMwork`, `FMwork`, `JT`)
- **Entries**: Named symbols (functions/procedures) visible to the linker
- **References**: Cross-module symbol references to resolve at link time
- **Global data**: Statically allocated data with assigned offsets

Example from Filer linkmap:
```
Files read:    12
Segments:      69
Modules:       795 (617 active)
Entries:       1029 (296 visible)
Ref lists:     1752
References:    2891
Global data:   $0006D2 bytes
```

## Apple ABI Mode

Code that must run inside an Apple-built system (first case: `system.cd_Profile`
on a stock Lisa OS 3.0 disk) is built by a compile target with
`apple_abi = true` (`src/toolchain/compile_targets.c`). In this mode:

- **Hermetic compile.** Only the target's own interface units define types,
  constants and signatures.
- **Record layout** follows Apple's compiler: one-byte fields (boolean, small
  enums, subranges within -128..127) take one byte and are not aligned; larger
  fields start on an even offset; strings occupy an even number of bytes;
  `packed` records share bytes between sub-byte fields.
- **Calling convention.** Arguments are pushed left to right, the callee pops
  them, a function result is returned in a stack slot the caller reserves, and
  D3-D7/A2-A6 are preserved.
- **Position independence.** Calls are `JSR d16(PC)`; the assembler encodes
  `JSR/JMP/LEA/PEA symbol` PC-relative; the linker bases the single segment at
  0, links only modules reachable from the entry module and the main program,
  and rejects absolute or unresolved references.
- **Output** is an Apple executable object file (VersionCtrl, Executable,
  ModuleName, CodeBlock, EndBlock, EOFMark blocks), written to
  `build/LisaOS.lisa/<target>/<out_path>`.

Targets without the flag (the from-source kernel and its drivers) still use
this compiler's legacy internal ABI.

`src/toolchain/test_apple_abi.c` runs code built this way on the 68000 core.

### Conventions taken from Apple's binaries

Each of these was read out of Apple's compiled `system.os` (extract it with
`scripts/lisafs.py`) or out of Apple's assembly sources, and is what the
Apple-ABI code generator emits:

- **Nested procedures.** The static link is the last argument pushed, so the
  callee finds it at `8(A6)` with its declared parameters above it. A parent
  calling its child pushes `A6`; a sibling pushes its own `8(A6)`; deeper
  callers walk the chain. Nested procedures are private to their module:
  calls are resolved by the code generator and no linker symbol is made.
- **EXIT of an enclosing procedure and non-local GOTO.** The jumping code
  loads the target's frame into A6 and `JMP`s to the label or exit point,
  which starts with `LEA -frame(A6),A7`, then passes `%_GOTO` the marker
  that the target's prologue got from `%_LSTSG` and keeps in a hidden local.
- **Procedural parameters.** Eight bytes: the routine address is pushed
  first, then its static link (nil for a routine that is not nested). The
  callee pushes the link only when it is not nil, then `JSR (A0)`.
- **Types.** An unpacked `char` is a 16-bit word; a set of up to 8 elements
  is one byte (element i in bit i), larger sets are whole words; a one-byte
  set passed by value travels in the low byte of its word; a `PACKED ARRAY
  OF BOOLEAN` keeps element i in bit i mod 8 of byte i div 8.
- **Runtime calls.** `write`/`writeln`/`read` call `%W_STR`, `%W_I`, `%W_C`,
  `%W_B`, `%W_LN`, `%R_C`, `%R_LN` with the output and input file pointers
  from `12(A5)` and `8(A5)`; `moveleft`, `moveright`, `fillchar`, `insert`,
  `delete`, `pos`, `concat` and `copy` call `%_MOVEL`, `%_MOVER`, `%_FILLC`,
  `%_INS`, `%_DEL`, `%_POS`, `%_CAT`, `%_COPY` (argument formats as
  documented in `source-osintpaslib.text`).
- **Compile-time symbols.** A unit sees the `$SETC` symbols of the units it
  USES (DRIVERDEFS sets `DEBUG` and `OS15` for the whole kernel). Reading an
  undefined symbol in `$IFC` is an error.
- **Assembler.** A source operand that names a label of the same module is
  encoded `d16(PC)`, as Apple's assembler does.

Anything the code generator cannot express in this mode is a compile error.

### Kernel in Apple ABI (`SYSTEM.OS.REAL`)

The kernel's 33 Pascal units and 15 assembly files compile in Apple ABI with
no errors and every reference resolves. The target does not link yet: it is
still laid out as one segment, and a `JSR d16(PC)` cannot span 350 KB. Apple's
kernel is 24 segments joined by a jump table (`JSR d(A5)`); building that
layout and writing it as a multi-segment object file is the next step. Until
then the target is opt-in, because a failed Apple-ABI target aborts the build:

```bash
LISAEMU_BUILD_SYSTEM_OS_REAL=1 ./build/lisaemu --headless Lisa_Source 1
```

The build log prints code size per segment (`CODE BY SEGMENT`). Our code is
about 1.9 times the size of Apple's, segment by segment; the compiler keeps
every value in memory and does no register allocation.

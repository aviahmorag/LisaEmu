# Toolchain: compiling Lisa OS from source

`Lisa_Source` holds Apple's Pascal and assembly source, build scripts and
linkmaps, but the tools that built it ran on the Lisa itself. Ours are in
`src/toolchain/`: a 68000 assembler (`asm68k.c`), a Lisa Pascal compiler
(`pascal_lexer.c`, `pascal_parser.c`, `pascal_codegen.c`) and a linker
(`linker.c`) that writes Apple's object file format. `compile_targets.c`
lists what is built, one target per file of the Lisa system, and
`toolchain_bridge.c` runs the build.

There is one compiler mode: Apple's own conventions (record layout, calling
convention, position-independent code, Apple's object files), so that every
file we build runs inside a system that still has Apple's files next to it.

```bash
make disk                 # build every target, write build/LisaOS.image
./build/lisaemu --build Lisa_Source build/system build/apple_libraries    # the toolchain step alone
make test                 # src/toolchain/test_toolchain.c runs compiled code on the 68000 core
make audit                # parser, code generator and assembler over the whole source tree
```

Each target's object file is written to `build/system/<TARGET>/<file name>`,
with its link map (`segments.map`) for segmented targets.
`docs/SUBSTITUTION.md` is the scoreboard of what is built.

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

## Apple's build order (from the source's build scripts)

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

## What the compiler and linker produce

Our code must run inside an Apple-built system (first case: `system.cd_Profile`
on a stock Lisa OS 3.0 disk), so every target follows Apple's conventions:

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
  `build/system/<target>/<out_path>`.

`src/toolchain/test_toolchain.c` runs code built this way on the 68000 core.

### Conventions taken from Apple's binaries

Each of these was read out of Apple's compiled `system.os` (extract it with
`scripts/lisafs.py`) or out of Apple's assembly sources, and is what the
code generator emits:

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
  undefined symbol in `$IFC` is an error. A symbol is a number (TRUE is 1):
  `$SETC` and `$IFC` take integers, `= <> < <= > >=`, NOT, AND, OR and
  parentheses (UUniversalText: `{$SETC LibraryVersion := 30}`, `{$IFC
  LibraryVersion <= 20}`). A comparison binds tighter than AND and OR,
  which is what `{$IFC LibraryVersion <= 20 AND FALSE}` in the sources
  means; Pascal's own precedence would read it otherwise.
- **Assembler.** A source operand that names a label of the same module is
  encoded `d16(PC)`, as Apple's assembler does.
- **Identifier lists.** The names of one declaration are placed last name
  first: `himem,lomem : absptr` puts lomem at the higher address (Apple's
  INITSYS frame has lomem at -$CA and himem at -$CE). The loader hands its
  parameter block to the kernel byte for byte, so this is ABI.
- **Unit-level variables** go downward from A5 in declaration order, unit
  after unit in USES order; a one-byte variable takes the next byte,
  anything larger starts even. SYSGLOBAL comes out first, at exactly the
  offsets PASCALDEFS.TEXT hard-codes; the build compares 31 equates and
  fails on any disagreement. IMPLEMENTATION variables are private to
  their unit.
- **Sizes.** A string type has an even size (`sizeof(string[32])` = 34, the
  record size in SYSTEM.CDD); a `0..255` field of a PACKED record or array
  is one unsigned byte (the 4-byte `smtent`).
- **Small aggregates by value.** A record or array of at most 4 bytes is
  pushed itself (Apple's CHAIN_FORWARD reads its `linkage` at `8(A6)` and
  pops 4 bytes); larger ones are passed by address.
- **Long arithmetic.** `*`, `div`, `mod` on longints call PASMATH's
  `%I_MUL4`, `%I_DIV4`, `%I_MOD4` (both operands on the stack, left first;
  signed).
- **Main program.** `JSR %_BEGIN; LINK A6,#0; MOVEA.L (SP)+,A6; LINK A5,#0;
  SUBA.L 16(A5),SP; JSR %_INIT; ...; JSR %_TERM; UNLK A5; JSR %_END; RTS;
  UNLK A6; RTS` (documented in source-osintpaslib, present in Apple's
  kernel).
- **Identifiers** are significant to 8 characters (`left_sort_pointer` is
  `left_sort_ptr`).
- **Assembler.** A label belongs to its `.PROC`/`.FUNC`: a name defined in
  several (OSINTPASLIB's `I.LOOP`) resolves inside the referencing one.
  `ANDI/ORI/EORI #n,SR` and `,CCR` are encoded as such.

Anything the code generator cannot express is a compile error.

### Segmented programs (`segment_order` targets)

Apple's `system.os` is 24 code segments joined by a jump table. The object
file (extract Apple's with `scripts/lisafs.py`) and LOADER.TEXT
(BUILD_SYSGLOBAL, LOADCODE, LOADSEG) give the layout the linker and
`build_kernel_object` reproduce:

- **File.** VersionCtrl ($99); Executable ($98: JTLaddr, JTSize, DataSize =
  bytes of unit-level variables, the stack/heap sizes, then the segment
  table {file offset of the CodeBlock, 0, size with header, MemLoc} and the
  jump table of `JMP abs.L`); then per segment ModuleName ($80, "MainProg" +
  8-character segment name), CodeBlock ($85) and EndBlock ($81). Segment 1,
  the blank segment, also carries a $84 block.
- **Memory.** Segment n is MMU segment 16+n (MemLoc = (16+n)*$20000). The
  loader copies the CodeBlock header too, so code offset 0 runs at
  MemLoc+8 (Apple's entry 0 is $220A7C: the main program at code offset
  $A74). A name starting `kr` is kernel-resident, `ni` is not loaded at
  boot, the rest are loaded low and swappable.
- **Jump table.** The loader puts it in sysglobal at A5+$200 (32 bytes of
  A5 links + $1E0 of intrinsic pointers): entry k is at
  `$200 + 2 + 12*segments + 2 + 6*k` (A5). Apple's `JSR $7DA(A5)` is entry
  201 of 24 segments. Entry 0 is the main program.
- **Linking.** Code is placed per routine, nested ones included (`{$S}`),
  per `.SEG` range, or per assembly file's CHANGESEG name
  (`asm_segments`). A
  reference inside a segment stays `d16(PC)`; one to another segment
  becomes `d16(A5)` through a jump-table entry (only JSR, JMP, LEA and
  PEA may). Unreferenced routines are dropped.
- **Limits.** A segment is at most 32,759 bytes of code: the loader keeps
  the size in a 16-bit signed integer, and `d16(PC)` reaches no further.

### Single-segment programs: drivers, low-level drivers, boot loaders

Targets without `segment_order` link as one position-independent segment
and are written as an executable object file with one CodeBlock. What was
taken from Apple's files and build scripts (ALEX-MAKE-CD*, -BT*,
ALEX-LINK-LIBHW):

- **Per-procedure linking.** Apple's linker treats every `.PROC`/`.FUNC`
  of an assembly file as a module and leaves out the ones nothing
  references, so a driver gets only the OSINTPASLIB routines it calls
  (`system.cd_Modem A` could not link otherwise: the unused `%_RCHCK` needs
  the kernel's `rangeerror`). Procedures the assembler joined with a
  reference it resolved itself stay together. A `.PROC` with no code
  (OSINTPASLIB's `%_TERM` in the OS configuration) is an empty module: its
  entry gets an address and brings in nothing.
- **Main program.** Every program has the real preamble (`JSR %_BEGIN;
  LINK A6,#0; ...`), as Apple's drivers do, and the Executable block's
  jump-table entry is MemLoc + 8 + the main program's code offset, MemLoc
  $220000 (Apple's `system.cd_Sony`: main program at $4D0, entry $2204D8).
  DataSize is the size of all unit-level and program variables.
- **Boot loader.** `system.bt_Profile` is LDPROF (the boot block), LDASM,
  PROF, SERNUM, LDUTIL, LOADER, LDLFS, PASMATH and OSINTPASLIB. The kernel
  units on LOADER's USES list are compiled for their declarations; none of
  their code is referenced or linked. `scripts/lisafs.py bootwrite` installs
  it the way the OS's write-boot-tracks call does (PWBT, SOURCE-FSINIT1):
  block 0 plus the blocks after the mount table, tagged $AAAA/$BBBB, with
  the global size, code size, entry offset and first filesystem block
  patched into the boot block header. Given Apple's `system.bt_Profile` it
  reproduces the reference disk's boot blocks byte for byte. The code must
  fit 29 blocks (14,848 bytes); ours is 12,772.
- **`system.lld`.** LIBHW's DRIVERS plus the dummy program DRVRMAIN. Our
  DRIVERS is byte-identical to the code in Apple's file. DRVRMAIN is
  linked against the intrinsic library IOSPASLIB as Apple's is (its four
  runtime calls are intrinsic call words; the file carries the UnitTable
  and SegmentTable; its segment is at $240000). The program is never
  executed.
- **A target names its sources.** A module on a target's list
  is compiled even when the general file filter calls it a utility
  (DRVRMAIN).

`make disk` builds everything and writes `build/LisaOS.image`;
`docs/SUBSTITUTION.md` is the scoreboard.

### Intrinsic libraries (`lib_segments` targets) and programs that use them

Established from Apple's files on the reference disk (`iospaslib.obj`,
`Sys1Lib.Obj`, `Intrinsic.Lib`, `system.shell`, `system.lld`), the kernel's
loader (OS/LOAD, LOAD1, LOAD2, PMMAKE, OBJIO) and LIBPL's link scripts.
`scripts/lisaobj.py` parses and re-emits every block type; its tests round
trip every object file on the disk byte for byte.

- **Shared segments.** An intrinsic library's code is in shared segments
  with system-wide numbers; segment n is mapped at n*$20000 in every
  process and its CodeBlock header is loaded too, so code offset 0 runs at
  n*$20000+8. Unit and segment numbers are assigned with IUManager and
  exist only in `Intrinsic.Lib`; `compile_targets.c` carries the LOS 3.0
  assignments (`INTRINSIC_UNITS`, `INTRINSIC_SEGMENTS`). Segment names are
  case-sensitive.
- **Jump table.** A shared segment starts with one `JMP d16(PC)` per entry
  point: the 4-byte slots are the addresses other code calls. The entries
  are every `.PROC`/`.FUNC`/`.DEF` name of the assembly, every routine
  declared in a unit's INTERFACE, and the unit entries (below). Slots are
  ordered by the 8-character link name: ASCII, except that a space sorts
  after every other character and `%` after everything but a space (2,127
  adjacent pairs in Apple's libraries agree; `%` against a space or `_`
  never occurs there, so that part is our choice). Link names are upper
  case except a unit entry, which keeps the source's case (`blockio`). The
  order is ABI: programs carry the slot addresses. Our `iospaslib.obj` has
  Apple's 269 entries at Apple's addresses.
- **Calls.** Inside a segment, `JSR d16(PC)`. To another shared segment, or
  from a program into a library, a 4-byte line-A word with a 24-bit
  absolute address: `$A0` IUJSR, `$A4` IUJMP, `$AC` IUPEA (push the
  address), and `$A8000000 + n<<23 + address/2` to load the address into An
  (what `@proc` becomes; Apple's files use A0). The address is the target's
  jump-table slot, or the routine itself when it is not an entry (Apple's
  SgPASini calls CLAFail in PASIOLIB with `IUJSR $C044BE`). The handler is
  the CodeBlock inside `Intrinsic.Lib`; the kernel installs it on the
  line-1010 vector (LOAD: Setup_IUInfo). The linker rewrites
  `JSR/JMP/PEA/LEA sym(PC)` in place; any other reference to another
  segment is a link error.
- **Unit data.** Intrinsic unit n has a pointer at `$200+4*(n-1)(A5)` to
  the top of its variables (negative offsets from it). A regular intrinsic
  unit's variables are in the process's stack segment, a shared unit's
  (`INTRINSIC SHARED`) in the shared data segment; the kernel builds the
  pointer table from the sizes in `Intrinsic.Lib` (LOAD1: Build_DPT). The
  program's jump table follows the pointers: `$200+4*maxunit(A5)`.
- **Library file.** VersionCtrl; SegLocation (file offset and size of each
  segment's CodeBlock, by segment number); `$93` (file offset of each
  UnitBlock); UnitTable; SegmentTable; one UnitBlock (`$92`: data size,
  type, interface text) per unit; then per segment ModuleName (`IntrinSg` +
  name), one EntryPoint (`$82`) per slot, CodeBlock, EndBlock. The kernel
  reads only the code, at the location `Intrinsic.Lib` gives.
- **`Intrinsic.Lib`.** VersionCtrl, UnitLocation (unit, number, file, type,
  data size), SegLocation (segment, number, file, location, sizes), the
  library file names, the trap handler. `lisaobj.install_library` rewrites
  one library's rows from the library file (IUManager's install); doing
  that with Apple's own libraries returns Apple's directory unchanged.
- **Packed code.** A segment whose SizePacked is 0 is loaded as is
  (libraries on the disk are stored that way), so we never pack.
  `lisaobj.py` unpacks Apple's `$A0` blocks (OS/UNPACK, `SYSTEM.UNPACK`).
- **Programs.** A target with `link_libraries` resolves names its own
  modules do not define against the libraries' entries (IUJSR etc.), and
  its object file carries the libraries' UnitTable and SegmentTable. A
  library is one linked earlier in the build, or Apple's own through an
  entry table (`scripts/build_disk.py libraries` writes it into the folder
  given to the build). Units
  whose code is in a library are compiled for their INTERFACE only
  (`interface_only`: the source is cut after IMPLEMENTATION). A user
  program's segments are MMU segments 1 up (`system.shell`: $20000,
  $40000), its jump table is at `$200+4*maxunit(A5)` (JTLaddr
  `$F80100+4*maxunit`), entry 0 the main program. Our main program is
  `LINK A5,#0` with every program variable and main-body temporary in the
  file's DataSize (Apple's uses `LINK A5,#-MainSize`); the loader reserves
  both the same way.
- **Built-ins in user programs** (from Apple's shell): `gotoxy(x, y)`
  pushes X, then Y, and calls `%_GOTOXY`; `new(p)` is `PEA p; MOVE.W
  #size,-(SP); %_NEW`; `HALT` calls `%_HALT`.
- **More layout and semantics found with the shell.** A bit field alone
  in its byte of a PACKED record is the whole byte (HWINT's
  `KeyEvent.key`; Apple: `CMPI.B #6,-$C(A6)`). A string assignment copies
  the source's declared size or the target's, whichever is smaller, and a
  literal its length + 1. WITH takes its record's address once when the
  body makes a call that could change what the address depends on.
- **Stack probe.** Code that runs on a user stack starts every routine
  with `TST.W -(n+$1000)(SP)`, n being the frame known at the prologue
  (locals and by-value copies); the OS grows the stack on that access. The
  kernel and drivers have none.
- **Unit entry.** A unit that implements a class, or USES one that has an
  entry, gets a routine named after the unit: `LINK A6,#0; JSR %_UNIT; JSR`
  the used units' entries, then its class-init routines; `UNLK; RTS`
  (`blkiointr`, `blockio`, `uunivers`; UClascal and pasheap have none). The
  class-init routines are called a class first, then its subclasses, the
  one declared last first: UUniversalText's entry calls `%_CR1000`, `5000`,
  `7000`, `6000`, `2000`, `4000`, `3000` (TUTObject, TUnivText,
  TWriteUnivText, TReadUnivText, TUTCollection, TUTString, TUTArray).
- **Clascal.** Read out of Apple's `Sys1Lib.Obj` (UUniversalText: segments
  `UT` and `OPENSEG1`), `iospaslib.obj` (blkiointr's TTerminal) and
  UCLASCAL/CLASLIB, which interpret what the compiler writes. Classes are
  known inside the unit that declares them; using one from another unit
  is a compile error.
  - *Objects.* An object is a handle. Its data starts with the 4-byte
    class pointer (the address of the class's slice table), then the
    fields of its ancestors, eldest first, then its own, laid out like a
    record; the size is rounded up to even. `obj.field` is
    `handle^^.field` (Apple's AddrMember: `MOVEA.L 8(A6),A4; MOVEA.L
    (A4),A0; MOVE.W $A(A0),D0` for `SELF.holeStart`). TUTCollection's five
    fields are at 4 to $E, TUTArray's `recordBytes` at $10, TUnivText's
    `itsOurTString` at $22; `%_CLASS` is told 4, $10, $12, $10, $24, $2C
    and $24 bytes for the seven classes. `WITH obj DO` opens the fields.
    The code generator rewrites `obj.field` into the cast and the two
    dereferences before it generates a statement, so everything after
    sees pointers and records.
  - *Slices.* A class at depth d (0 for SUBCLASS OF NIL) owns slice 2d
    and slice 2d+1. Methods without attribute number the even slice from
    1 in declaration order, ABSTRACT and DEFAULT ones the odd slice;
    OVERRIDE takes the slot of the ancestor's method; CREATE takes none.
    TUTObject: Heap and Class are 0/1 and 0/2, the DEFAULT FreeObject and
    Free 1/1 and 1/2 (`%_CLASS` gets 2 and 2); TUTCollection: seven plain
    methods in slice 2, the ABSTRACT MemberBytes 3/1; TUTArray: three in
    slice 4, four DEFAULT in slice 5. Whether ABSTRACT and DEFAULT
    methods of one class interleave in declaration order is our reading:
    no class of Apple's has both.
  - *Method call.* The arguments (a function's result slot first), then
    the object, then `JSR (A5)` followed by the word `slice<<8 | method`
    (`SELF.MemberBytes`: `CLR.W -(SP); MOVE.L A4,-(SP); JSR (A5); DC.W
    $0301`). 0(A5) holds `JMP %_MethodCall`. In a method SELF is at 8(A6)
    and counts in the callee's pop.
  - *CREATE.* An ordinary function named after its class (entries
    `TUTARRAY`, `TUTCOLLE`, ... of Apple's library; none for TUTObject,
    whose CREATE is ABSTRACT), with no SELF argument. `TFoo.CREATE(...)`
    is a plain call (`JSR TUTCOLLE(PC)` in TUTArray.CREATE). Inside it
    SELF is the function result (`SELF := TUTArray(TUTCollection.CREATE(
    ...))` is `MOVE.L (SP)+,$14(A6)`).
  - *THISCLASS* is the address of the slice table of the class being
    implemented (`MOVEA.L $27C(A5),A0; LEA -$A0(A0),A0`).
  - *SUPERSELF.Method(args)*: the arguments, SELF, then `PEA` this
    class's slice table, `MOVE.W #1,-(SP)` (one class up), `MOVE.W
    #slice<<8|method,-(SP)`, `JSR %_SUPER` (TUnivText.Free: `MOVE.L
    8(A6),-(SP); MOVEA.L $27C(A5),A0; PEA -$1C(A0); MOVE.W #1,-(SP);
    MOVE.W #$0102,-(SP)`). The distance is 1 in both places Apple's code
    has it; we always write 1.
  - *Slice tables.* Unit data after the interface variables: per class
    a long (where `%_CLASS` keeps the two method counts, later the
    superclass link) and one long per slice, the classes in the order of
    the class-init calls. UUniversalText's seven are at -8, -$1C, -$38,
    -$54, -$68, -$84, -$A0 of its $222 bytes; blkiointr's at -$D4.
  - *Class-init routine* (`%_CR1000`, `%_CR2000`, ... in Apple's link
    map, by declaration order): `LINK A6,#0; PEA name; PEA super; PEA
    table; MOVE.W #even; MOVE.W #odd; MOVE.W #size; JSR %_CLASS;` one
    `JSR` per method body; `JSR %_CLASS;` the statements of the creation
    block; `UNLK; RTS`; the two `STRING[8]` names, the superclass's
    first. `%_CLASS` reads the JSRs after its call instead of running
    them (UCLASCAL's FillArraysFrom, CLASLIB's `%_NextMethod`): each is
    the next method of the class's even slice unless a `MOVE.W
    #slice<<8|method,-(SP)` precedes it. Apple lists the overrides, then
    the even slice, then the odd one, each in declaration order (TUTArray:
    `#$301` MemberBytes; `#$401` InsLast, DelAll, PutAt; `#$501` At,
    InsAt, DelAt, DelManyAt). Each JSR is a relocation: a method has a
    linker name private to its unit (`Name.Class.0.unit`), is placed by
    its own `{$S}`, and the linker turns the JSR into an intrinsic call
    when the method is in another segment (Apple's `%_CR` routines in
    OPENSEG1 have `IUJSR` to the methods in UT; `%_NextMethod` reads
    both forms). The routine is not run through the peephole pass.
  - *Not done.* A class cast is the value unchanged (Apple's code calls
    `%_CkObCP` under `{$R+}`, in two of UUniversalText's CREATEs);
    `InClass` does not compile. Inside a method a field or method of SELF
    must be written `SELF.name` or stand inside `WITH SELF`, as Apple's
    sources do; a bare name is not looked up in SELF.
- **A function result seen as a record.** `TTabDescriptor(tabTable.At(i))
  .tabType` takes the last byte of the 4-byte result (Apple: `MOVE.L
  (SP)+,D0; MOVE.B D0,(A0)`); we store the result in a temporary and read
  the field there.
- **SIZEOF** takes a type, a variable, or any field, element or
  dereference (`sizeOf(myMenus^[x].enableFlags)` is 4: Apple's initMP
  passes `MOVEQ #4`). Anything else is a compile error.
- **Records** (from Apple's InitIOFile and the 578-byte FIB): variant arms
  start right after the tag with no word alignment; nested CASEs nest and
  their tag is a field; PACKED bit fields fill 16-bit words from the high
  end and may cross a byte boundary; an empty record field is word
  aligned; an untyped `FILE` variable is 80 bytes.
- **Sets over 32 elements** are stored with element e in bit e mod 8 of
  the byte e div 8 back from the last byte; a constant constructor is
  copied from code and IN of a variable is a range check plus `BTST`.
  Everything else goes through LIBPL's PASSET on the stack, as in Apple's
  code (Events' `expandSet := expandSet + [opAB[i]]`): a set is pushed as
  its memory image under a word holding its size (`MOVE.W -(A0),-(SP)`
  from its end, then `MOVE.W #size,-(SP)`); `%_SING` and `%_RANGE` build
  constructor elements; `%_UNION`, `%_DIFF`, `%_INTER` combine;
  `MOVE.W #size,-(SP); %_ADJ` then pops of `(SP)+` store; `%_SETEQ`,
  `%_SETNE`, `%_SETLE`, `%_SETGE` leave a byte; IN on a stacked set is
  Apple's inline test (`BTST D1,1(SP,D0.W)` ... `ADDA.W (SP)+,SP`). A
  constructor with a run-time element, or an operand of more than 32
  elements, makes the whole expression take this path. The test runs it
  on Apple's PASSET.
- **Constant conditions.** `IF` with a compile-time constant condition
  compiles only the branch taken (Apple's HLockN has no trace of `IF
  fTstHz THEN WRITELN(...)`). A field of an open WITH is not a constant
  even when a constant has its name.
- **A routine's segment** is the `{$S}` in force at its body, not at its
  heading (Menus' ReadMenu: `{$S WMcold}` above, `{$S WMopen1}` before
  BEGIN, and Apple has it in OPENSEG1).
- **A procedure's own types** hide outer types of the same name while the
  procedure is compiled and are forgotten after it (FmgrUtil has a local
  `TRgb`; it must not replace UnitStd's).
- **Text and file I/O** (Apple's ReadMenu, UnitFile, journal code): READ
  and WRITE take a file as first argument (its address is pushed in place
  of the standard files at 8(A5)/12(A5)); `READ(n)` is `%R_I` and a long
  popped into the variable; `READ(s)` is `PEA s; MOVE.W #max,-(SP);
  %R_STR`; a boolean is written with width 5; `REWRITE`/`RESET(f, name)`
  push the file, the name and a kind word (-1 untyped, -2 text);
  `CLOSE(f[, LOCK])` pushes the mode (NORMAL 0, LOCK 1, PURGE 2, CRUNCH
  3); `BLOCKREAD`/`BLOCKWRITE(f, buf, n[, block])` and `IORESULT` leave a
  word; `SCANEQ`/`SCANNE(len, ch, var)` are `%_SCANE`/`%_SCANN`. `{$I+}`
  and `{$I-}` change nothing (Apple's code shows no check either way). A
  `Text` variable is 602 bytes (PRSTDINFO's data size in Apple's file).
- **A library that is ours segment by segment** (`apple_segments`,
  `apple_linkmap`; how `Sys1Lib.Obj` was taken over, used by no target
  today). Every source is compiled and linked, so the layout of our
  segments is final, but the segments named as Apple's are not written
  and have no size limit. A reference from our code into one of them
  takes the address the routine has in Apple's file: its jump-table slot
  if it is an entry (`<LIB>.entries`), else the routine itself, located
  through Apple's link map of the library. The map is checked against the
  file (every jump-table address) and, because it is not exactly the
  disk's build, a routine that is not an entry is used only when the
  entry routines before and after it are displaced by the same amount in
  the file. Where the map has several routines of one name in a segment
  (methods: `UT` has three FREEs), ours and Apple's are paired in address
  order and must be as many. The linker also writes `<file>.relink`: for
  each routine of our segments that is not an entry, where Apple's file
  has it and where ours does. `scripts/build_disk.py` joins the two files
  (`lisaobj.merge_library`, mode SEGMENTS): our segments' code replaces
  Apple's, and calls from Apple's remaining segments into ours that
  bypass the jump table are redirected with that table. Programs link
  against Apple's entry table until the library is whole. `asm_renames`
  renames assembly symbols before linking (QuickDraw's `MQVE` is `MOVE`:
  Apple's build patched the object file with libqd/fixmove).
- **A library that is wholly ours** (`iospaslib.obj`, `Sys1Lib.Obj`) is
  written by the toolchain alone and built before the programs that use
  it. `scripts/build_disk.py` refuses it unless every entry point of
  Apple's file is in it at the same address and every unit of Apple's
  file has data of the same size in it.
- **Nested procedures and their segment.** A nested procedure is in the
  segment of the `{$S}` in force at its own body, like any routine
  (FontMgr's SpokeName is in another segment than FMSwapNIn, which
  declares it). So the linker places it and resolves what reaches it: a
  call of a nested procedure, a non-local GOTO and an EXIT of an enclosing
  procedure are relocations, which stay `d16(PC)` inside a segment and
  cross segments like any other call or jump. Their targets have linker
  names no other module can match (`Name.Parent.<scope>.<unit>`,
  `%L<label>.Proc...`, `%exit.Proc...`: a dotted name is only ever matched
  exactly). With this every routine Apple's link map of Sys1Lib names is
  in the segment Apple has it in (930 of 930 that both have).
- **Not like Apple's.** Code size: see "Code size" below. Apple's compiler keeps
  locals, WITH and VAR pointers and the unit's data pointer in registers;
  ours does not. The right operand of a boolean AND/OR in a condition is
  skipped when the left one decides (see below); Apple always evaluates
  both.
- **Not reproduced.** No `{$R+}` range checks (Apple's CHK instructions).
  The UnitBlock's interface text (what the Workshop
  compiler reads when a program USES the unit: the source from the
  semicolon that ends the UNIT header, which may be lines down, through
  IMPLEMENTATION) has our comment stripping
  but not the source-page padding of Apple's files, and the `{$D+}` routine
  names after each routine are not emitted. Neither is read by the OS.

### Apple's assembler, as observed

With these rules our LIBHW DRIVERS (9,454 bytes) equals the code in
Apple's `system.lld` byte for byte.

- Expressions are evaluated left to right with no precedence; `|`, `&`
  and `^` are operators and `<...>` groups (`AlarmSetting+<Alarms+1*4>`,
  `ToggleCode|1+1`). LIBHW's data area ends at $CC0868 in Apple's file and
  in ours.
- `0(An)` is `(An)` (not for MOVEP); `MOVE #0,<ea>` is `CLR <ea>`;
  `MOVE.L #n,Dn` with a byte-sized n is MOVEQ; `ADD`/`SUB #1..8` are
  ADDQ/SUBQ; an absolute address that fits 16 bits is the short form;
  `ADD/SUB/CMP/AND/OR #imm,Dn` use the immediate opcodes. Each holds only
  when the value is known where it is used (a symbol defined further down
  keeps the long form); pass 1 decides and pass 2 repeats the decision.
- `label+n` and `label-n` operands of JSR/JMP/LEA/PEA are `d16(PC)`
  (`LEA DKDTable-3,A0`).
- `BNE.S *+6` branches relative to the instruction.
- A `.IF` or `.ELSE` inside a skipped region assembles nothing (LIBHW's
  TAIL macro nests them).
- `BLO.S` gets the word form (one observation, KEYBD's `BLO.S @3`).
- `EOR #imm,<ea>` is EORI, like the other ALU names (QuickDraw's
  `EOR #4,D5`).
- A name may be a label in one `.PROC` and an equate in others (INTRASM's
  `VERYWEAK`); each procedure sees its own.
- A source file that starts `NAME .EQU value` is assembly (INTRASM).

### The kernel (`SYSTEM.OS`)

```bash
make disk
scripts/trace_kernel.sh build/LisaOS.image build/check/kernel     # boot with a trace of kernel routines
```

The target is part of the default build. It links (24 segments, same names
and order as Apple's, 302 KB of code against Apple's 181 KB), Apple's LOS
3.0 loader and ours both load it, and it **boots the reference disk copy to
the Office System desktop**: with the scripted keys and mouse the main
screen at 6000 frames is byte-identical to the one Apple's kernel gives
(also at 9000 frames, and with our ProFile driver on the same disk). That
run covers startup, driver load, mount, the intrinsic library directory,
process creation, code-segment swap-in with unpacking, the shell and the
Desktop Manager; it does not prove paths the boot never takes.

Debugging aids (developer-only, observers; `src/main_sdl.c`):

- `LISA_KMAP=<segments.map>` names PCs; `LISA_KTRACE=<file>` saves the last
  routine entries and exceptions (it freezes shortly after a fatal
  exception or SYSTEM_ERROR; `LISA_KTRACE_ALL=1` keeps everything);
  `LISA_KARGS=name,name` adds the stacked arguments of those routines.
- `LISA_LDRTRACE=1` logs every call a kernel makes back into the boot
  loader, with file names. The loader is the same binary under Apple's
  kernel and ours, so the two logs can be diffed without symbols.
- `LISAEMU_DUMP_SEGMENTS=1 make disk` writes each segment's code next to
  `segments.map` for disassembly (also for a library, and for one whose
  link failed on size: the map and the dumps say what fills the segment);
  `LISAEMU_DUMP_MODULES=<dir>` writes each compiled module's code.
- `LISA_KTRACE_ROUTINES=1` (with `LISA_KMAP` and `LISA_KTRACE`) records
  routine entries only, in user mode only, with no exceptions, so the ring
  holds a whole boot. It follows one library segment: the tracer takes map
  segment n to be MMU segment 16+n, so the lines of a library's
  `segments.map` for shared segment s go in as segment s-16 (OPENSEG1,
  shared segment 21: `grep '^5 ' build/system/SYS1LIB/segments.map`, which
  happens to number it 5 already; Apple's link map gives the same for
  Apple's file). Entries of other code mapped at the same addresses show
  up too. This found the SIZEOF miscompile below: with our OPENSEG1 the
  trace stopped inside initMP where Apple's went on to InitAlerts.
- `scripts/compare/callseq.py` pairs the routines of one library segment
  of ours with Apple's and compares what each calls, in order (method
  dispatches with slice and method number, calls by name), and how many
  bytes of arguments it pops: structure, not arithmetic. `UT`: 56 of 58
  the same; `OPENSEG1`: 31 of 34.
- `LISA_DISKTRACE=<file>` lists the ProFile blocks the guest read;
  `python3 scripts/lisafs.py usage <image> <file>` says which files those
  were. This is how "the boot uses this file" is established.

- `LISA_KARGS` records, for each named routine, the 16 bytes above the
  return address and what each of those four longs points at (hex and text).
- `scripts/compare/kdis.py NAME` disassembles one routine of our kernel
  with call targets named; `scripts/compare/asmdiff.py` finds every
  routine of ours whose opening instructions also occur in Apple's
  `system.os` and reports the first instruction that differs (equivalent
  encodings ignored). Assembly routines should match to their end, so this
  catches assembler bugs without booting: it found the `a7_field(sp)` and
  `MOVEM.L (SP)+,A0` errors below.

Miscompiles found by booting (each has a test in `test_toolchain.c`):

- `SIZEOF` of a field or an element (`sizeOf(myMenus^[x].enableFlags)`,
  `sizeof(SetParms.newPassword)`) was 2 whatever its type: AlertMgr's
  initMP read half of each menu's enable flags and the Desktop Manager
  came up with an empty menu bar. Four places in what we build had it
  (initMP, two in UnitCS's InitCs, the kernel's trans_psw).
- A one-character literal is a CHAR (`c <> '-'` compared string addresses;
  Gobble never saw a delimiter: SYSTEM ERROR 10100). It is a string only
  where a string is wanted (string assignment, comparison with a string,
  string argument).
- Array indexes are signed (`ptrInvar^[-index]` in FSDIR was scaled with
  MULU). Element sizes that are powers of two are shifted.
- A string of 4 bytes or less (`string[2]`) is copied, not moved as a scalar.
- `=`/`<>` between PACKED ARRAYs OF CHAR or records compares the bytes; a
  literal assigned to or compared with such an array has no length byte.
  Ordering comparisons of strings and aggregates are compile errors.
- Signed bytes read through a pointer, an array element or a function
  result are sign-extended (`checkByte^ <> -123`), and so is a bit field
  of a signed subrange (`cellSize : -16..15`).
- **By-value aggregates.** A string, or a record/array over 4 bytes, passed
  by value arrives as a pointer and the callee copies it into its frame in
  the prologue (Apple: `MOVEA.L 8(A6),A0; LEA -34(A6),A1; MOVEQ #8,D0;
  MOVE.L (A0)+,(A1)+; SUBQ.W #1,D0; BGT; MOVE.W (A0),(A1)`).
- A FOR loop over a local leaves on overflow (BVC) instead of wrapping at
  the type's limit.
- An enum constant hides a different meaning of its name imported from a
  USED unit; a clash inside one unit is an error.
- Assembler: `CMP/ADD/SUB/AND/OR #imm,<memory>`
  is the immediate form (UNPACKCODE's `CMP.L #1,24(A6)` was an EOR that
  destroyed its argument, so every packed code segment failed to load);
  only a whole operand made of register names is a register (`a7_field(sp)`
  was read as A7); `MOVEM` accepts a single register.

Code size: constant operands, operands read straight from memory, the
PASMATH calls and shifted array indexes keep the `init` segment inside its
32,759-byte limit. Further size rules, each as Apple's compiler writes it
and each with a test (`test_size_peepholes`): an argument that is one load
is pushed straight from memory (`MOVE.L d(A6),-(SP)`), a zero argument is
`CLR -(SP)`, a VAR argument is `PEA`; `x := 0` is `CLR`; A0 is not saved
around an index that is one frame or global load; a constant is loaded
after the address it is stored to instead of being saved on the stack; no
`EXT.L` after a constant or after another `EXT.L`; long `*`, `div`, `mod`
push D2 and D0 straight into PASMATH's argument slots; a boolean function
result is tested by its pop (`MOVE.B (SP)+,D0; BEQ`); a longint index into
elements whose size is not a power of two multiplies the low word (`MULS`,
as in Apple's loader).

The constant rules look at the last instruction emitted. They assume no
branch lands between a literal load and the instruction that uses it; no
construct of the code generator does that today, and the boot and the
execution tests pass with them, but it is an assumption, not a proof.

### Code size: conditions as branches and the peephole pass

The code generator computes every value through D0 with word branches.
Two things after it bring the size down (2026-12-01); both are on for
every target, so every file we build changed with them.

**Conditions as branches.** The condition of IF, WHILE and REPEAT is
compiled as compare-and-branch: NOT swaps the sense, AND and OR become
branch chains, and no boolean value is built (`gen_cond_jump`). The right
operand of AND/OR is then not evaluated when the left one decides. That
is only done when evaluating the right operand can do nothing but read
memory; if it calls anything that is not a pure built-in, both operands
are evaluated and combined as before, as Apple's compiler always does.
Boolean expressions outside conditions (assignments, arguments) are
unchanged.

**Peephole pass** (`peep68k.c`, run on each procedure body when it is
complete). It decodes the body, computes which of D0-D2, A0, A1 and the
flags are read later along every path (liveness over the body's
branches), and applies rewrites until nothing changes. A rewrite is
justified by the instructions alone, never by what the code generator
meant. Its assumptions, which hold for code this compiler writes: a
called routine takes nothing in D0-D2/A0-A1 or the flags (a call is
treated as reading and writing none of them), nothing is returned in them
at RTS or the epilogue's `JMP (A0)`, and control enters a body only at
its start, at branch targets inside it, and at the places nested
procedures jump to. Constants inside a body (strings, set constants, the
word after a method call) are marked by the code generator and stepped
over; an instruction the decoder does not know stops the compile.

| Rule (`P68_RULE_*`) | What it does | OTHRWORK bytes it is worth |
|---|---|---|
| RELAX | `Bcc.W` to `Bcc.S`; a branch to the next instruction goes | 1,112 |
| TST | `TST Dn` after an instruction that set the same flags; a value loaded only to be tested is tested in memory | 358 |
| EXT | `EXT` whose result nobody reads | 750 |
| DEAD | a register load nobody reads | 234 |
| FORWARD | `MOVE x,Dn; MOVE Dn,y` is `MOVE x,y`; `MOVEQ #0` then a store is `CLR` | 1,388 |
| RMW | `MOVE x,D0; ADDQ #1,D0; MOVE D0,x` is `ADDQ #1,x` (also SUB, AND, OR, a variable operand) | 258 |
| CMPMEM | `MOVE x,D0; CMPI #c,D0` is `CMPI #c,x` | 24 |
| RETARGET | the left operand waits in D2 or on the stack while the right one goes through D0 into D1: the right one is computed straight into D1 | 1,638 |
| OPMEM | `MOVE x,D1; CMP D1,D0` is `CMP x,D0` (also ADD, SUB, AND, OR, MULS, DIVS); `MOVEQ #0,D1; CMP D1,D0` is `TST D0` | 626 |
| ADDR | `ADDA.W #n,A0` / `LEA d(A6),A0` / `MOVEA.L An,A0` folded into the one operand that uses A0 | 1,198 |
| PUSHPOP | a register pushed and popped around code that leaves it alone | 158 |

The last column is how much bigger Sys1Lib's OTHRWORK gets with that one
rule left out (the rules feed each other, so the numbers do not add up).
`LISAEMU_PEEPHOLE_OFF=<hex mask>` leaves rules out of a build
(`FFFFFFFF`: no pass), to find which one a miscompile comes from.

Evidence: `test_peephole_rules` runs each rule's pattern, and patterns a
rule must refuse (a register still read, a jump into the middle), on the
68000 core before and after and compares memory;
`test_peephole_preserves_results` compiles one Pascal unit with and
without the pass and compares what it computes; every other execution
test and `make check` run optimized code. Paths the boot and the tests
never take are covered only by the pass's own reasoning.

Sizes in bytes of code, before (commit 0711ff7) and after:

| | Before | After | Apple's |
|---|---|---|---|
| Boot loader (`system.bt_Profile`; limit 14,848) | 14,584 | 12,772 | 11,512 |
| Kernel `system.os`, all 24 segments | 297,386 | 240,314 | 181 K |
| Kernel's largest segment (`ni_scAve`) | | 20,818 | |
| `iospaslib.obj` PASIOLIB | 31,120 | 25,584 | |
| `iospaslib.obj` PASLIB1 / SgPASini | 5,890 / 7,226 | 5,696 / 6,070 | |
| `iospaslib.obj`, all | 44,236 | 37,350 | 30,488 |
| `system.shell` | 11,106 | 9,674 | 7,338 |
| `system.cd_Profile` / `_Console` / `_Sony` | 6,606 / 5,866 / 4,784 | 6,106 / 5,284 / 4,134 | 5,422 / 4,646 / 3,314 |
| `Sys1Lib.Obj`, the 22 segments compiled then | 241,970 | 200,578 | 156,010 |
| `Sys1Lib.Obj`, all 23 segments (with UUniversalText: `UT` 12,102, `OPENSEG1` 9,006) | | 213,600 | 164,826 |
| Sys1Lib `OTHRWORK` (limit 32,759) | 36,520 | 27,966 | 20,610 |
| Sys1Lib `WORKSET` | 31,126 | 24,252 | 18,674 |

The per-segment sizes of Sys1Lib are in `docs/SUBSTITUTION.md`. The
kernel's segments after: blank 8,332, init 14,892, initcd 16,884, fs3
11,380, fs4 13,642, debugRes 2,130, kr_prims 17,418, ProcStar 15,062,
ProcComm 1,532, kr_spare 1,052, ProcTerm 3,104, fs1 14,388, MeasSeg
1,968, kr_mmgr 17,630, dsegs 12,402, EventSeg 3,458, excep_nr 1,878,
timemgr 1,654, krgenio 6,856, fs7 18,442, ni_scAve 20,818, kr_fs 18,838,
fs2 16,388, fs5 166. With only the conditions change and no peephole
pass, OTHRWORK is 35,220.

Known defects (not fixed): an absolute reference to a `.DEF`'d
code label in a destination operand is assembled as a plain absolute
address with no relocation; no driver source does this. A FOR loop whose variable is a global, a byte
or a variable of an enclosing procedure takes the general path, which is
correct at the type's limit but larger. Two enum constants of one name and
the same ordinal in one unit are accepted. A by-value aggregate is copied
even when the callee never writes it (Apple does the same).

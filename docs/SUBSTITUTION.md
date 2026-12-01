# Substitution scoreboard

The goal is a Lisa system built entirely from `Lisa_Source` with our own
toolchain. The route is to replace Apple's binaries on a copy of the
reference disk (`prebuilt/los_compilation_base.image`, Apple's Lisa OS 3.0,
never modified) one file at a time, booting to the Office System desktop
after each. This file is the scoreboard. Keep it accurate and plain.

## Build it

```bash
make disk       # builds every target, writes build/LisaOS.image
make check      # the whole regression, including both boots to the desktop
```

`make disk` extracts Apple's libraries that our programs are still linked
against from the reference image (none today: the two libraries our
programs use are ours), runs the toolchain over `Lisa_Source`
(output in `build/system/<TARGET>/`), and then `scripts/build_disk.py`
puts each file we build onto a copy of the reference image, writes our
boot loader into the boot blocks, leaves out LisaBug (`system.debug`,
`system.debug2`: no source was released, and the system runs without it),
and prints what is ours and what is still Apple's. A target that fails to
build stops the whole thing.

Boot it headless and look at the screen:

```bash
scripts/boot.sh build/LisaOS.image build/check/try    # writes try.main.png, try.ram, ...
python3 scripts/check_boot.py screen build/check/try.ram
```

`make check` boots the reference image and the built disk, compares each
screen with the stored hash (`scripts/expected/desktop-screen.sha256`) and
samples memory to confirm that the code running is ours on our disk and
Apple's on the reference image.

## Totals (2026-12-01)

The reference disk has 389 files (3,871,068 bytes) plus the boot blocks.

| | Files | Bytes (Apple's versions) |
|---|---|---|
| Ours | 18 + the boot blocks | 604,672 + 11,512 |
| Updated (directory rows rewritten for our libraries) | 1 (`Intrinsic.Lib`) | 5,120 |
| Apple's | 368 | 3,212,124 |
| Left out (LisaBug) | 2 | 49,152 |

A boot to the desktop reads 31 files and the boot blocks. Of those, 8 files
and the boot blocks are ours: the loader, the kernel, the low-level
drivers, the three configurable drivers the boot loads, the Pascal runtime
library `iospaslib.obj`, `Sys1Lib.Obj` (QuickDraw, fonts, windows, storage,
alerts: all 23 segments) and `system.shell` (the Environments window). The
other libraries, the Desktop Manager, fonts and data are still Apple's.

Which files a boot reads is measured, not guessed: `LISA_DISKTRACE=<file>`
records every block the guest reads and `scripts/lisafs.py usage <image>
<file>` maps the blocks to files.

## What is ours

"Boot runs it" means the file is read during the boot to the desktop.
"RAM" evidence: 32-byte windows of our linked code are found in the RAM dump
at the end of the run and Apple's are not (windows the two share, mostly
identical assembly, show up for both). "Screen" means the main screen at
6000 frames is byte-identical to the one Apple's file gives, and also at
9000 frames. A matching screen proves nothing for a file the boot never
reads; for those the evidence is the comparison with Apple's binary only.

| File | Target | Our bytes of code (Apple's) | Boot runs it | Evidence |
|---|---|---|---|---|
| boot blocks (loader) | `SYSTEM.BT_PROFILE` | 12,772 (11,512) | yes | Screen. RAM at frame 150: 132/134 windows of ours. `lisafs.py bootwrite` given Apple's `system.bt_Profile` reproduces Apple's boot blocks byte for byte. |
| `system.os` | `SYSTEM.OS` | 240,314 (181 K) | yes | Screen. RAM: 2529/2548 windows of ours; with Apple's kernel running, 106/2548 of ours are found (identical assembly). |
| `system.lld` | `SYSTEM.LLD` | 9,496 (9,506) | yes | Screen. The 9,454 bytes of LIBHW DRIVERS are byte-identical to Apple's file, so RAM cannot tell them apart. The dummy program DRVRMAIN is linked against our IOSPASLIB as Apple's is against theirs: same block sequence (VersionCtrl, UnitTable, Executable, SegmentTable, ...), same segment address ($240000) and jump-table entry ($2424F6), four intrinsic call words. The program is never executed, by Apple's file or ours. |
| `iospaslib.obj` | `IOSPASLIB` | 37,350 (30,488) | yes | Screen (6000 and 9000 frames), both on the full substituted image and with this file as the only change to Apple's disk. RAM: 61/61 windows of our PASLIB1 and 324/324 of our PASIOLIB; Apple's 35/56 and 15/211 (the shared windows are assembly that is identical). All 269 entry points have the names and addresses of Apple's file (`build_disk.py` refuses a library that moves one). Unit data sizes equal Apple's ($4E, $D8, $5C4, $22). The assembly modules match Apple's code instruction for instruction (2,178 of 2,182 instructions lie in a run of four that also occurs in Apple's file; the other four are at the edges of such runs). The third segment, SgPASini (Clascal class initialization), is not loaded by the boot: not run. See the notes on its sources. |
| `system.shell` | `SYSTEM.SHELL` | 9,674 (7,338) | yes | Screen: the Environments window at frame 1800 is byte-identical to the one Apple's shell draws, and the scripted click on Start reaches the byte-identical desktop at 6000 and 9000 frames. RAM at frame 1800: 43/43 and 72/72 windows of our two segments, 3/31 and 4/44 of Apple's. Calls into the libraries were compared with Apple's unpacked shell routine by routine (same sequence, same argument sizes). It is linked against our IOSPASLIB and our `Sys1Lib.Obj` (the file is byte for byte the one linked against the entry addresses of Apple's `Sys1Lib.Obj`: ours has every entry there), stored unpacked. The alert, set-default, power-off and restart paths are not exercised by the boot. |
| `Sys1Lib.Obj` | `SYS1LIB` | 213,600 in 23 segments (164,826) | yes | The whole file is written by the toolchain: see "Sys1Lib.Obj, segment by segment" below. Screen (6000 and 9000 frames). RAM: 17 segments are loaded by the boot and every sampled window of each is ours; 6 are never loaded. All 854 entry points are at Apple's addresses and all 34 units have Apple's data sizes (`build_disk.py` refuses the file otherwise). |
| `Intrinsic.Lib` | (updated) | n/a | yes | Not built from source: Apple's directory with the rows of `iospaslib.obj` and `Sys1Lib.Obj` (segment locations and sizes, unit data sizes) rewritten from our files by `lisaobj.install_library`. The same operation on Apple's own libraries returns Apple's directory byte for byte. The trap handler code in it is Apple's. |
| `system.cd_Profile` | `SYSTEM.CD_PROFILE` | 6,106 (5,422) | yes | Screen. RAM: 64/65 ours. |
| `system.cd_Console` | `SYSTEM.CD_CONSOLE` | 5,284 (4,646) | yes | Screen. RAM: 52/53 ours. |
| `system.cd_Sony` | `SYSTEM.CD_SONY` | 4,134 (3,314) | yes | Screen. RAM: 43/44 ours. |
| `system.bt_Profile` (file) | `SYSTEM.BT_PROFILE` | as the boot blocks | no | The file is what the OS copies into the boot blocks; the boot blocks themselves are verified above. |
| `system.bt_Sony` | `SYSTEM.BT_SONY` | 12,666 (11,442) | no | Not run. Assembly matches Apple's: LDMICRO 248/249 instructions, LDASM 651/652, OSINTPASLIB 244/244, PASMATH 89/90, SERNUM 161/162. The Pascal (LOADER, LDLFS) is the same code that boots from the ProFile. |
| `system.bt_Priam Disk` | `SYSTEM.BT_PRIAM` | 12,148 (10,954) | no | Not run. LDPRAM 120/120, LDASM 652/652, the rest as above. |
| `system.cd_2 Port Card` | `SYSTEM.CD_2PORT` | 1,092 (834) | no | Not run. DRIVERASM 76/76; the Pascal unit is not comparable instruction by instruction. |
| `system.cd_Archive Tape` | `SYSTEM.CD_ARCHIVE` | 4,556 (3,558) | no | Not run. ARCHIVEASM 311/352 (see the note on versions). |
| `system.cd_Modem A` | `SYSTEM.CD_MODEMA` | 11,470 (7,684) | no | Not run. MODEMASM 453/453, OSINTPASLIB 103/104. |
| `system.cd_Parallel Cable` | `SYSTEM.CD_PARALLEL` | 2,788 (2,286) | no | Not run. PRINTASM 90/90. |
| `system.cd_Priam Card` | `SYSTEM.CD_PRIAMCARD` | 1,596 (1,380) | no | Not run. PRIAMCARDASM 159/159. |
| `system.cd_Priam Disk` | `SYSTEM.CD_PRIAMDISK` | 3,620 (3,154) | no | Not run. PRIAMASM 414/446 (see the note on versions). |
| `system.cd_Serial Cable` | `SYSTEM.CD_SERIAL` | 10,228 (7,008) | no | Not run. RSASM 463/463, OSINTPASLIB 103/104. |

Notes:

- **Counts.** The sizes and RAM window counts in the table are those of
  the build of 2026-12-01 with the peephole pass and conditions compiled
  as branches (docs/TOOLCHAIN.md, "Code size"), which changed the code of
  every file with Pascal in it. The comparisons with Apple's files quoted
  for single files (the shell's frame-1800 window, IOSPASLIB alone on
  Apple's disk, instruction matches of assembly modules) were made on
  earlier builds and were not repeated; `make check` measures the RAM
  counts and both screens on every run.
- **Not run means not proven.** The seven drivers and two loaders the boot
  does not read have never executed. Their assembly agrees with Apple's and
  their Pascal comes from the compiler that builds the kernel and the
  drivers that do run, but nothing has exercised their logic.
- **Versions.** The disk is Lisa OS 3.0, the source is 3.1. Where an
  assembly file matches less than fully (ARCHIVEASM, PRIAMASM, PROFILEASM's
  tables) the unmatched instructions are data tables or lines that differ
  between the two releases, as far as was checked; this was read, not
  proven line by line.
- **Sources of `iospaslib.obj` that Apple's release lacks.** LIBPL's link
  list names PASMISC, PASMOVE, PASRANGE, PASMEM and the unit PASLIB, and
  Apple's library has `%I_PWRII`; none of these files is in `Lisa_Source`.
  PASMISC, PASMOVE and PASRANGE are built from the sections of
  OS/OSINTPASLIB that carry those names (the same text, with its
  `libproducing` conditionals selecting the application variant), with two
  edits taken from Apple's binary: `gotoxy` is `%_FGOTOXY`, and `%_IOERR`
  is a lone RTS. PASMEM (`%_MEMAV`, `%_HEAPRES`: 62 bytes), PWRII
  (`%I_PWRII`: 98 bytes) and the empty unit PASLIB are missing from
  Apple's release: ours are in `gapfill/LIBPL/` (see `gapfill/README.md`),
  tested in `make test`. PASMATH is OS/PASMATH (LIBPL's own copy
  is also missing).
- **Differences from Apple's `iospaslib.obj`.** No `{$D+}` routine names
  and no `{$R+}` range checks in the Pascal code; the unit data pointer is
  reloaded at each use instead of being kept in A4; the UnitBlocks'
  interface text is the 3.1 source's, without Apple's page padding. The
  largest segment, PASIOLIB, is 25,584 bytes of the 32,759 a segment
  holds. Until 2026-12-01 it was 208 bytes smaller and wrong: the two
  methods of blkiointr's TTerminal had no linker name, were dropped as
  unreferenced, and the class-init routine's JSRs to them pointed at
  whatever came to stand there. The class is never initialized during the
  boot, so nothing showed. The JSRs are relocations now.
- **Programs against Apple's libraries.** None today: `system.shell` is
  linked against our SYS1LIB and IOSPASLIB, which are built before it. The
  mechanism stays for the libraries to come: `scripts/build_disk.py
  libraries` (which `make disk` runs) writes the entry table of each of
  Apple's libraries named in its `APPLE_LIBRARIES` into the folder the
  toolchain is given, and a program whose library is neither built nor
  there stops the build with an error naming the library.
- **Packed code.** We store code unpacked; the loader takes a segment
  whose packed size is 0 as is (Apple's own shell, unpacked and put back,
  boots to the same desktop). `SYSTEM.UNPACK` is therefore only needed by
  Apple's remaining files.
- **Range checks.** Apple compiled the shell's main program with `{$R+}`
  (CHK instructions, `%_SRCHK` calls); our code has no range checks.
- **Slots are ABI.** Every Apple-built program and library on the disk
  calls IOSPASLIB by the absolute address of a jump-table slot, so a
  substituted library must give each entry Apple's address. That holds
  because the source's interface routines and assembly names are the same
  269 and the linker orders them as Apple's does; it would not survive a
  change to that set.
- **Size.** Our Pascal code is about 1.2 to 1.7 times Apple's (kernel
  1.33). The boot loader must fit 29 boot blocks (14,848 bytes) and has
  2,076 bytes to spare.
- **Globals.** Our loader asks for 12,122 bytes of globals where Apple's
  asks for 8,778: we allocate the variables of every unit on the USES
  lists, Apple only those of linked units.

## Sys1Lib.Obj, segment by segment

Apple's file has 34 units, 23 code segments and 854 entry points. The
toolchain compiles all 34 units (72 source files and the interface of UClascal, in the order of Apple's
own link: `Linkmaps and Misc. 3.0/linkmap-sys1lib`), links them and writes
the whole file; nothing of Apple's file is in it. `scripts/build_disk.py`
puts it on the disk only if every entry point of Apple's file is in ours at
the same address and every unit has the data size of Apple's unit (all 854
and all 34 do, which is the evidence that both sides see the same routines
and the same variables at the same places). `system.shell`, linked against
our entry table, is byte for byte what it was when linked against Apple's.

Sizes are bytes of code. "Loaded" is what a boot to the desktop has in
memory at 6000 frames (windows of our code found / sampled); a loaded
segment has run at least in part, an unloaded one has never run.

| Segment | Ours | Apple's | Loaded by the boot | What is in it |
|---|---|---|---|---|
| `GRAFSEG` | 28,280 | 27,958 | 294/294 | QuickDraw and the hardware interface (assembly), a little Pascal |
| `OTHRWORK` | 27,966 | 20,610 | 291/291 | field editor and others |
| `WORKSET` | 24,252 | 18,674 | 251/251 | storage, font and window managers' working set |
| `SYSINIT` | 21,086 | 12,630 | 218/218 | initialization of every manager |
| `UT` | 12,102 | 8,816 | not loaded | UUniversalText (Clascal): 7 classes, their methods |
| `alert` | 12,046 | 8,504 | 125/125 | Alert Manager |
| `SUcold` | 11,122 | 8,210 | 115/115 | scrap and file utilities |
| `LWWORK` | 10,476 | 7,794 | 109/109 | storage and format utilities |
| `WMcold` | 10,360 | 8,488 | 107/107 | window and font managers, filer communication |
| `OPENSEG1` | 9,006 | 6,632 | 93/93 | what an application opens first: fonts, menus, alerts, phrase file; UUniversalText's class initialization |
| `NEVER` | 8,178 | 6,684 | not loaded | debugging and journal code |
| `FEcold` | 5,374 | 3,552 | not loaded | field editor |
| `SCROLL` | 5,174 | 3,654 | 53/53 | scroll bars |
| `FEcutCop` | 4,762 | 3,604 | not loaded | field editor cut and paste |
| `ALRTDIAL` | 4,588 | 3,736 | 47/47 | windows under alerts and dialogs |
| `OPEN1LW` | 4,574 | 3,342 | 47/47 | file opening |
| `OPENSEG2` | 2,780 | 2,188 | 27/27 | |
| `INcold` | 2,434 | 2,366 | 23/23 | international comparison (assembly) |
| `ACTIVATE` | 2,326 | 1,988 | 24/24 | |
| `SBcold` | 2,002 | 1,558 | not loaded | scroll bars |
| `PMMSeg` | 1,756 | 1,506 | 18/18 | parameter memory |
| `MOVERS` | 1,526 | 1,270 | 2/15: not counted as loaded | |
| `SMcold` | 1,430 | 1,062 | 14/14 | |
| all 23 | 213,600 | 164,826 | | |

- **How it was proven.** In steps, each booting to the byte-identical
  desktop: first `GRAFSEG`, `OPENSEG2`, `ACTIVATE`, `SCROLL`, `PMMSeg`,
  `INcold`, `FEcold`, `FEcutCop` and `SBcold` together (the nine no other
  segment calls past the jump table); then `SUcold` + `LWWORK` added;
  then, each added alone to those eleven, `SMcold`, `OPEN1LW`, `MOVERS`,
  `ALRTDIAL`, `NEVER`, `SYSINIT` and `alert`; then `WORKSET` + `WMcold`;
  then all 20, at 6000 and 9000 frames. Then the compiler changed (the
  peephole pass, conditions as branches, nested procedures in their own
  segment): the 20 were booted again as rebuilt, and `OTHRWORK`, which
  now fits a segment, was added: 21, at 6000 and 9000 frames. Then
  UUniversalText compiled (Clascal): `OPENSEG1` was added with `UT` still
  Apple's (22; identical desktop at 6000 frames), then `UT` (23, merged
  into Apple's file), then the file written whole by the toolchain: the
  identical desktop at 6000 and 9000 frames. Until then a segment of ours
  sat inside Apple's file (`lisaobj.merge_library`), with calls between
  ours and Apple's that bypass the jump table redirected; that machinery
  is still in the toolchain for the libraries to come.
  That is what "ours" means here. It does not prove the code paths the
  boot never takes, and proves nothing at all for the six segments the
  boot does not load.
- **`OPENSEG1` found a miscompile.** With it ours the first boot had an
  empty menu bar: AlertMgr's initMP read 2 bytes where
  `sizeOf(myMenus^[x].enableFlags)` is 4. `SIZEOF` of anything but a plain
  name was silently 2. It is the argument's real size now and an error
  when it has none; the same defect was in two places of UnitCS's InitCs
  (`SYSINIT`, which the boot runs: the screen was the same with the wrong
  size and is the same with the right one) and in one of the kernel
  (`sizeof(SetParms.newPassword)` in FSINIT2's trans_psw: 34, was 2; the
  boot does not write a password).
- **UUniversalText (`UT` and 916 bytes of `OPENSEG1`) has never run.**
  The boot loads `OPENSEG1` but never calls the unit's entry (a trace of
  every routine of the segment entered during the boot shows it), and
  nothing loads `UT`. The evidence is therefore indirect:
  the interface is Apple's (the unit's entries at Apple's addresses: the
  six CREATE functions, NewUTObject and the unit's own entry; $222 bytes
  of unit data like Apple's; the seven slice tables
  at the offsets Apple's code uses, the same object sizes and the same
  slice and method numbers in every class-init routine: all read out of
  Apple's code, see docs/TOOLCHAIN.md); in `UT`, 56 of 58 routines call
  the same things in the same order with the same argument sizes as
  Apple's (the two others lack Apple's `%_CkObCP` range check of a class
  cast, which we do not emit), in `OPENSEG1` 31 of 34 (the three others
  compare strings inline where Apple calls `%S_EQ`, or call a routine the
  link map places a few bytes off): `scripts/compare/callseq.py`; and
  `make test` runs classes of the same shape (fields at two levels of
  subclass, OVERRIDE, DEFAULT, ABSTRACT, CREATE chains, SUPERSELF, WITH on
  an object) on the 68000 core against a runtime that follows UCLASCAL
  and CLASLIB. What is not shown: UUniversalText's own logic, and the
  real runtime (our `iospaslib.obj`'s UCLASCAL, which has not run either)
  under it.
- **Apple's link map is not exactly the disk's build.** Every entry is
  where the map says, but in the file `GRAFSEG` is 16 bytes shorter from
  some point on and `alert` drifts by 0 to 16 bytes. (This mattered while
  the file was partly Apple's: a routine that is not an entry was located
  only between two entry routines that the file moves by the same
  amount.)
- **Nested procedures.** A nested procedure is placed by its own `{$S}`,
  as Apple's compiler places it (FontMgr's FMSwapNIn is in one segment,
  its nested SpokeName in another). Of the routines Apple's link map
  names, the ones we also have are each in the segment Apple has them in
  (930 before UUniversalText; the 58 routines of `UT` and the 34 of
  `OPENSEG1` are paired by `callseq.py` with none left over); 12
  debugging routines of `NEVER` (PXN, HEAPERR, CHECKPTR, ...) and
  `WMcold`'s CHECKSUM are in Apple's file and not in ours. Nothing in our
  link references those 13; why Apple's link kept them was not looked
  into.
- **Code size.** `OTHRWORK` was 36,520 bytes, 3,761 over what a segment
  holds; it is 27,966 with the peephole pass and conditions compiled as
  branches (docs/TOOLCHAIN.md). Our Pascal in these segments is 1.2 to
  1.7 times Apple's, whose compiler keeps locals and pointers in
  registers.
- **Sources.** No source of Sys1Lib is missing from Apple's release
  (the link map's `libin/intrlibp` is LIBIN/INTRLIB). The sources are
  3.1, the disk is 3.0; the entry points and unit data sizes of all 34
  units agree with the 3.0 file. Apple's build renames QuickDraw's `MQVE`
  to `MOVE` in the object file (libqd/fixmove); the target does the same.
  UUniversalText USES UClascal, whose code is in `iospaslib.obj`: it is
  compiled here for its interface only.
- **A `Text` variable** is taken to be 602 bytes: that makes PRSTDINFO's
  data the $5D0 bytes of Apple's file. Nothing else in the release shows it.

How the "instructions matched" numbers are made: both files are
disassembled, encodings that mean the same are normalized, and an
instruction counts as matched when it lies in a run of four or more that
also occurs in Apple's file (`scripts/compare/drvdiff.py`, developer
tool, needs capstone).

## What is still Apple's on the boot path, in the order to take it

| File | Bytes | What it is | Source | What it needs |
|---|---|---|---|---|
| `Intrinsic.Lib` | 5,120 | Directory of the intrinsic libraries, and the intrinsic-call trap handler | generated by IUManager; no source for the handler found | Rows are rewritten per substituted library. Writing it from nothing needs the handler's source. |
| `Sys2Lib.Obj` | 134,656 | More system units | LIBS (LIBPM, LIBTE, LIBFE, ...) | Compile and link it like Sys1Lib (segment by segment inside Apple's file first: `apple_segments`); code size is the likely obstacle. |
| `PRLib.Obj`, `System.Print` | 52,224 | Printing | LIBS/LIBPR | As above. |
| `shell.Office System` | 120,832 | Desktop Manager | APPS/APDM | Links against the libraries. |
| `SYSTEM.UNPACK` | 1,024 | Word table for packed code | generated by the packing tool | Not needed by our files (stored unpacked); needed while any packed Apple file remains. |
| `system.cdd` | 1,536 | Device configuration | generated | Data, not code. |
| `system.debug`, `system.debug2` | 49,152 | LisaBug | not in `Lisa_Source` | No source: `make disk` leaves both files off the disk. It boots to the identical desktop, with no debugger stops (2026-12-01). |
| `font.lib`, `font.heur`, phrase and button files | about 320,000 | Fonts and resources | data | Data; origin of each not determined yet. |
| `{!DmHeap}`, `{!CATALOG}`, `{!DBBUFFER}`, `{!SaveDesktop}`, `UTDSeg`, `ScrapOne`, `ScrapTwo`, `System.PrData` | about 51,000 | State the running system wrote | none | Written by the system itself. |

## Every file on the reference disk

Columns: file ID, name, bytes, format, pages a boot to the desktop reads,
whether `Lisa_Source` has its source, whose it is on `build/LisaOS.image`.
"not determined" means nobody has checked yet. The `ALEX/`, `BUILD/`, `LIBFP/`,
`LIBPL/` and `tmp/` text files are build scripts someone added to this disk;
they are not part of Apple's system.

The boot blocks are outside the filesystem: block 0 and the 28 blocks after
the mount table hold the boot loader (ours on the built disk).

| ID | File | Bytes | Format | Boot reads | Source | Status |
|---|---|---|---|---|---|---|
| 5 | `system.bt_Priam Disk` | 11264 | executable object file | no | yes (LISA_OS/OS, LIBHW) | **ours** |
| 6 | `system.bt_Profile` | 11776 | executable object file | no | yes (LISA_OS/OS, LIBHW) | **ours** |
| 7 | `system.cdd` | 1536 | data | 3/3 pages | generated (configuration data) | Apple's |
| 8 | `system.cd_2 Port Card` | 1024 | executable object file | no | yes (LISA_OS/OS, LIBHW) | **ours** |
| 9 | `system.cd_Archive Tape` | 4096 | executable object file | no | yes (LISA_OS/OS, LIBHW) | **ours** |
| 10 | `system.cd_Console` | 5120 | executable object file | 10/10 pages | yes (LISA_OS/OS, LIBHW) | **ours** |
| 11 | `system.cd_Priam Card` | 2048 | executable object file | no | yes (LISA_OS/OS, LIBHW) | **ours** |
| 12 | `system.cd_Priam Disk` | 3584 | executable object file | no | yes (LISA_OS/OS, LIBHW) | **ours** |
| 13 | `system.cd_Profile` | 5632 | executable object file | 11/11 pages | yes (LISA_OS/OS, LIBHW) | **ours** |
| 14 | `system.cd_Sony` | 3584 | executable object file | 7/7 pages | yes (LISA_OS/OS, LIBHW) | **ours** |
| 15 | `system.IUDirectory` | 0 | data | no | generated at run time | Apple's |
| 16 | `system.lld` | 10240 | executable, intrinsic references | 20/20 pages | yes (LISA_OS/OS, LIBHW) | **ours** |
| 17 | `system.os` | 185344 | executable object file | 333/362 pages | yes (LISA_OS/OS, LIBHW) | **ours** |
| 18 | `SYSTEM.UNPACK` | 1024 | unpacking table | 2/2 pages | generated (PACKSEG word table) | Apple's |
| 19 | `iospaslib.obj` | 47616 | library / intrinsic library | 52/93 pages | mostly (LISA_OS/LIBS/LIBPL, OS; three small files are not in the release) | **ours** |
| 20 | `IOSFPLIB.Obj` | 66048 | library / intrinsic library | no | yes (LISA_OS/LIBS/LIBFP) | Apple's |
| 21 | `LCORBGLIB.OBJ` | 123392 | library / intrinsic library | no | not determined | Apple's |
| 22 | `ObjIOLib.Obj` | 59392 | library / intrinsic library | no | not determined | Apple's |
| 23 | `PRLib.Obj` | 43520 | library / intrinsic library | 48/85 pages | yes (LISA_OS/LIBS/LIBPR) | Apple's |
| 24 | `StartUpdate.TEXT` | 3072 | text | no | no (Workshop support file) | Apple's |
| 25 | `Sys1Lib.Obj` | 275968 | library / intrinsic library | 288/539 pages | yes (LIBS: LIBSM, LIBQD, LIBFM, LIBWM, LIBAM, LIBSB, LIBUT, ...) | **ours** |
| 26 | `System.PR_Daisy Wheel Printer` | 15872 | executable, packed code, intrinsic references | no | yes (LISA_OS/LIBS/LIBPR) | Apple's |
| 27 | `tmp/ContinueOrAbort.text` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 28 | `tmp/DoUpdate.text` | 5120 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 29 | `tmp/GetDisk.text` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 30 | `tmp/yesnofunc.text` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 31 | `QPLIB.OBJ` | 60416 | library / intrinsic library | no | yes (LISA_OS/LIBS/LIBQP) | Apple's |
| 32 | `SUlib.Obj` | 27648 | library / intrinsic library | no | yes (LISA_OS/LIBS/LIBSU) | Apple's |
| 33 | `Sys2Lib.Obj` | 134656 | library / intrinsic library | 69/263 pages | yes (LIBS: LIBPM, LIBTE, LIBFE, LIBDB, ...) | Apple's |
| 34 | `TK2LIB.OBJ` | 155136 | library / intrinsic library | no | yes (Lisa_Toolkit, LIBS/LIBTK) | Apple's |
| 35 | `TKLIB.OBJ` | 174592 | library / intrinsic library | no | yes (Lisa_Toolkit, LIBS/LIBTK) | Apple's |
| 36 | `CIBTNDATA` | 3072 | data | no | data (resources; not determined) | Apple's |
| 37 | `CNBTNDATA` | 2560 | data | no | data (resources; not determined) | Apple's |
| 38 | `DWBTNDATA` | 3072 | data | no | data (resources; not determined) | Apple's |
| 39 | `Intrinsic.Lib` | 5120 | object file | 10/10 pages | generated (IUManager directory of the libraries) | Apple's, rows of our libraries rewritten |
| 40 | `PARBTNDATA` | 2560 | data | 5/5 pages | data (resources; not determined) | Apple's |
| 41 | `shell.Office System` | 120832 | executable, packed code, intrinsic references | 146/236 pages | yes (APPS/APDM) | Apple's |
| 42 | `SYSTEM.BADPAGEMSG.LOTUS` | 1024 | data | no | data (resources; not determined) | Apple's |
| 43 | `system.bt_Sony` | 11776 | executable object file | no | yes (LISA_OS/OS, LIBHW) | **ours** |
| 44 | `system.cd_Parallel Cable` | 2560 | executable object file | no | yes (LISA_OS/OS, LIBHW) | **ours** |
| 45 | `system.cd_Serial Cable` | 7168 | executable object file | no | yes (LISA_OS/OS, LIBHW) | **ours** |
| 46 | `SYSTEM.CIALERTS.PHRASE` | 2346 | data | no | data (resources; not determined) | Apple's |
| 47 | `SYSTEM.CNALERTS.PHRASE` | 2114 | data | no | data (resources; not determined) | Apple's |
| 48 | `SYSTEM.DMALERTSPHRASE` | 47012 | data | 14/92 pages | data (resources; not determined) | Apple's |
| 49 | `SYSTEM.DW.PHRASE` | 2531 | data | no | data (resources; not determined) | Apple's |
| 50 | `SYSTEM.PARENT.PHRASE` | 3483 | data | 2/7 pages | data (resources; not determined) | Apple's |
| 51 | `SYSTEM.PR.PHRASE` | 2459 | data | 1/5 pages | data (resources; not determined) | Apple's |
| 52 | `SYSTEM.PRD` | 402 | data | no | data (resources; not determined) | Apple's |
| 53 | `System.Print` | 8704 | executable, packed code, intrinsic references | 15/17 pages | yes (LISA_OS/LIBS/LIBPR) | Apple's |
| 54 | `system.PR_Imagewriter / \|\| DMP` | 17408 | executable, packed code, intrinsic references | no | yes (LISA_OS/LIBS/LIBPR) | Apple's |
| 55 | `System.PR_Ink Jet Printer` | 14336 | executable, packed code, intrinsic references | no | yes (LISA_OS/LIBS/LIBPR) | Apple's |
| 56 | `font.heur` | 1536 | data | 3/3 pages | data (LISA_OS/FONTS has font files) | Apple's |
| 57 | `{T11}BUTTONS` | 47616 | data | no | data (resources; not determined) | Apple's |
| 58 | `{T11}PHRASE` | 11215 | data | no | data (resources; not determined) | Apple's |
| 59 | `{T12}PHRASE` | 4617 | data | no | data (resources; not determined) | Apple's |
| 60 | `{T13}obj` | 11264 | executable, packed code, intrinsic references | no | application tool file (not determined) | Apple's |
| 61 | `{T13}obj1` | 2048 | executable, packed code, intrinsic references | no | application tool file (not determined) | Apple's |
| 62 | `{T13}PHRASE` | 2142 | data | no | data (resources; not determined) | Apple's |
| 63 | `font.lib` | 264070 | data | 34/516 pages | data (LISA_OS/FONTS has font files) | Apple's |
| 64 | `system.cd_Modem A` | 8192 | executable object file | no | yes (LISA_OS/OS, LIBHW) | **ours** |
| 65 | `system.shell` | 7680 | executable, packed code, intrinsic references | 15/15 pages | yes (APPS/APEW) | **ours** (unpacked) |
| 66 | `{T11}obj` | 31232 | executable, packed code, intrinsic references | no | application tool file (not determined) | Apple's |
| 67 | `{T12}obj` | 23552 | executable, packed code, intrinsic references | no | application tool file (not determined) | Apple's |
| 68 | `System.PrData` | 2048 | data | 4/4 pages | data (resources; not determined) | Apple's |
| 69 | `{!DmHeap}` | 20480 | data | 40/40 pages | run-time state | Apple's |
| 70 | `ScrapTwo` | 1024 | data | 2/4 pages | run-time state | Apple's |
| 71 | `ScrapOne` | 1024 | data | 2/4 pages | run-time state | Apple's |
| 72 | `UTDSeg` | 10240 | data | 20/20 pages | run-time state | Apple's |
| 73 | `SCRAP1.LOTUS` | 0 | data | no | run-time state | Apple's |
| 74 | `SCRAP1.FIGURES` | 0 | data | no | run-time state | Apple's |
| 75 | `SCRAP2.LOTUS` | 0 | data | no | run-time state | Apple's |
| 76 | `SCRAP2.FIGURES` | 0 | data | no | run-time state | Apple's |
| 77 | `{!DBBUFFER}` | 15360 | data | 30/30 pages | run-time state | Apple's |
| 78 | `{!CATALOG}$R` | 512 | data | no | run-time state | Apple's |
| 79 | `{!CATALOG}` | 2560 | data | 5/5 pages | run-time state | Apple's |
| 80 | `{!SaveDesktop}` | 42 | data | 1/1 pages | run-time state | Apple's |
| 81 | `{F7}` | 0 | data | no | run-time state | Apple's |
| 82 | `IUManager.Obj` | 14336 | executable, packed code, intrinsic references | no | no (Workshop program) | Apple's |
| 83 | `system.debug` | 32768 | executable (physical link) | 64/64 pages | no (LisaBug) | left out |
| 84 | `system.debug2` | 16384 | executable (physical link) | 32/32 pages | no (LisaBug) | left out |
| 85 | `PortConfig.Obj` | 6144 | executable, packed code, intrinsic references | no | no (Workshop program) | Apple's |
| 86 | `Assembler.Obj` | 42496 | executable, packed code, intrinsic references | no | no (Workshop program) | Apple's |
| 87 | `Code.Obj` | 51712 | executable, packed code, intrinsic references | no | no (Workshop program) | Apple's |
| 88 | `Edit.Menus.Text` | 3072 | text | no | no (Workshop support file) | Apple's |
| 89 | `EDITOR.OBJ` | 40960 | executable, packed code, intrinsic references | no | no (Workshop program) | Apple's |
| 90 | `N68K.ERR` | 3072 | data | no | no (Workshop support file) | Apple's |
| 91 | `N68K.OPCODES` | 4096 | data | no | no (Workshop support file) | Apple's |
| 92 | `OSErrs.Err` | 22528 | data | no | no (Workshop support file) | Apple's |
| 93 | `paper.text` | 2048 | text | no | no (Workshop support file) | Apple's |
| 94 | `Pascal.Obj` | 116736 | executable, packed code, intrinsic references | no | no (Workshop program) | Apple's |
| 95 | `PasErrs.Err` | 7680 | data | no | no (Workshop support file) | Apple's |
| 96 | `shell.Workshop` | 77312 | executable, packed code, intrinsic references | no | no (Workshop program) | Apple's |
| 97 | `Workshop.Step.Help.Text` | 2048 | text | no | no (Workshop support file) | Apple's |
| 98 | `WORKSHOPERRS.ERR` | 2048 | data | no | no (Workshop support file) | Apple's |
| 99 | `Linker.Obj` | 37888 | executable, packed code, intrinsic references | no | no (Workshop program) | Apple's |
| 100 | `OEMSyscall.Obj` | 4608 | library / intrinsic library | no | no (Workshop program) | Apple's |
| 101 | `PasLibCall.Obj` | 2560 | library / intrinsic library | no | no (Workshop program) | Apple's |
| 102 | `SysCall.Obj` | 22016 | library / intrinsic library | no | no (Workshop program) | Apple's |
| 103 | `Transfer.Menus.Text` | 2048 | text | no | no (Workshop support file) | Apple's |
| 104 | `Transfer.Obj` | 14848 | executable, packed code, intrinsic references | no | no (Workshop program) | Apple's |
| 105 | `Transfer.config` | 12 | data | no | no (Workshop support file) | Apple's |
| 106 | `Archiver.Obj` | 12288 | executable, packed code, intrinsic references | no | no (Workshop program) | Apple's |
| 107 | `ByteDiff.Obj` | 2560 | executable, packed code, intrinsic references | no | no (Workshop program) | Apple's |
| 108 | `ChangeSeg.Obj` | 2560 | executable, packed code, intrinsic references | no | no (Workshop program) | Apple's |
| 109 | `CharCount.Obj` | 5120 | executable, packed code, intrinsic references | no | no (Workshop program) | Apple's |
| 110 | `CodeSize.Obj` | 8704 | executable, packed code, intrinsic references | no | no (Workshop program) | Apple's |
| 111 | `Comp.Text` | 2048 | text | no | no (Workshop support file) | Apple's |
| 112 | `Compare.Help.Text` | 7168 | text | no | no (Workshop support file) | Apple's |
| 113 | `Compare.Obj` | 12800 | executable, packed code, intrinsic references | no | no (Workshop program) | Apple's |
| 114 | `Concat.Obj` | 5120 | executable, packed code, intrinsic references | no | no (Workshop program) | Apple's |
| 115 | `Copy.Obj` | 6144 | executable, packed code, intrinsic references | no | no (Workshop program) | Apple's |
| 116 | `Diff.Obj` | 9216 | executable, packed code, intrinsic references | no | no (Workshop program) | Apple's |
| 117 | `DumpObj.Obj` | 22016 | executable, packed code, intrinsic references | no | no (Workshop program) | Apple's |
| 118 | `DumpPatch.Obj` | 8192 | executable, packed code, intrinsic references | no | no (Workshop program) | Apple's |
| 119 | `ErrTool.Obj` | 3072 | executable, packed code, intrinsic references | no | no (Workshop program) | Apple's |
| 120 | `FileDiv.Obj` | 4608 | executable, packed code, intrinsic references | no | no (Workshop program) | Apple's |
| 121 | `FileJoin.Obj` | 3584 | executable, packed code, intrinsic references | no | no (Workshop program) | Apple's |
| 122 | `Find.Obj` | 8192 | executable, packed code, intrinsic references | no | no (Workshop program) | Apple's |
| 123 | `FindID.Obj` | 2560 | executable, packed code, intrinsic references | no | no (Workshop program) | Apple's |
| 124 | `FindWord.Obj` | 1536 | executable, packed code, intrinsic references | no | no (Workshop program) | Apple's |
| 125 | `gxref.Obj` | 14848 | executable, packed code, intrinsic references | no | no (Workshop program) | Apple's |
| 126 | `LineCount.Obj` | 5120 | executable, packed code, intrinsic references | no | no (Workshop program) | Apple's |
| 127 | `LWCcount.Obj` | 5120 | executable, packed code, intrinsic references | no | no (Workshop program) | Apple's |
| 128 | `PasMat.Help.Text` | 11264 | text | no | no (Workshop support file) | Apple's |
| 129 | `PasMat.Obj` | 37376 | executable, packed code, intrinsic references | no | no (Workshop program) | Apple's |
| 130 | `ProcNames.Help.Text` | 5120 | text | no | no (Workshop support file) | Apple's |
| 131 | `ProcNames.Obj` | 19968 | executable, packed code, intrinsic references | no | no (Workshop program) | Apple's |
| 132 | `Search.Obj` | 8192 | executable, packed code, intrinsic references | no | no (Workshop program) | Apple's |
| 133 | `SegMap.Obj` | 2560 | executable, packed code, intrinsic references | no | no (Workshop program) | Apple's |
| 134 | `ShowInterface.Help.Text` | 4096 | text | no | no (Workshop support file) | Apple's |
| 135 | `ShowInterface.Obj` | 29696 | executable, packed code, intrinsic references | no | no (Workshop program) | Apple's |
| 136 | `SXref.Assembly.Text` | 3072 | text | no | no (Workshop support file) | Apple's |
| 137 | `SXref.Basic.Text` | 3072 | text | no | no (Workshop support file) | Apple's |
| 138 | `SXref.Obj` | 15360 | executable, packed code, intrinsic references | no | no (Workshop program) | Apple's |
| 139 | `SXref.Pascal.Text` | 2048 | text | no | no (Workshop support file) | Apple's |
| 140 | `Tools.Help.Text` | 8192 | text | no | no (Workshop support file) | Apple's |
| 141 | `Translit.Obj` | 7168 | executable, packed code, intrinsic references | no | no (Workshop program) | Apple's |
| 142 | `UXref.Obj` | 14336 | executable, packed code, intrinsic references | no | no (Workshop program) | Apple's |
| 143 | `WordCount.Obj` | 5120 | executable, packed code, intrinsic references | no | no (Workshop program) | Apple's |
| 144 | `xref.help.text` | 5120 | text | no | no (Workshop support file) | Apple's |
| 145 | `xref.Obj` | 25600 | executable, packed code, intrinsic references | no | no (Workshop program) | Apple's |
| 146 | `InstallTool.Obj` | 14336 | executable, packed code, intrinsic references | no | no (Workshop program) | Apple's |
| 147 | `ALERT` | 18432 | executable object file | no | not determined | Apple's |
| 148 | `MAC/Mac.Boot` | 2560 | object file | no | no (Macintosh tools) | Apple's |
| 149 | `MAC/MacCom.Obj` | 20992 | executable, packed code, intrinsic references | no | no (Macintosh tools) | Apple's |
| 150 | `MAC/RMaker.Obj` | 24576 | executable, packed code, intrinsic references | no | no (Macintosh tools) | Apple's |
| 151 | `ALEX/ASM/APDM.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 152 | `ALEX/ASM/APLC.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 153 | `ALEX/ASM/APLD.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 154 | `ALEX/ASM/APLL.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 155 | `ALEX/ASM/APLP.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 156 | `ALEX/ASM/APLT.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 157 | `ALEX/ASM/APLW.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 158 | `ALEX/ASM/APPW.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 159 | `ALEX/ASM/LIBAM.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 160 | `ALEX/ASM/LIBDB.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 161 | `ALEX/ASM/LIBFM.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 162 | `ALEX/ASM/LIBFP.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 163 | `ALEX/MAKE/DISK4.TEXT` | 5120 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 164 | `ALEX/ASM/LIBIN.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 165 | `ALEX/PACK/OFFICE.TEXT` | 3072 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 166 | `ALEX/ASM/LIBPR_CANON.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 167 | `ALEX/ASM/LIBPR_CITOH.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 168 | `ALEX/ASM/LIBPR_DAISY.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 169 | `ALEX/ASM/LIBPR_PRLIB.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 170 | `ALEX/ASM/LIBQD.TEXT` | 4096 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 171 | `ALEX/ASM/LIBQP.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 172 | `{T100}ICON` | 814 | data | no | data (resources; not determined) | Apple's |
| 173 | `ALEX/ASM/LIBTE.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 174 | `ALEX/ASM/LIBTK.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 175 | `ALEX/ASM/LIBUT.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 176 | `ALEX/ASM/LIBWM.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 177 | `ALEX/ASM/PREDRIVER.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 178 | `ALEX/ASM/SYSTEMOS.TEXT` | 3072 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 179 | `ALEX/COMP/APBG.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 180 | `ALEX/COMP/APDM.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 181 | `ALEX/COMP/APIM.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 182 | `ALEX/COMP/APLC.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 183 | `ALEX/COMP/APLD.TEXT` | 3072 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 184 | `ALEX/COMP/APLL.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 185 | `ALEX/COMP/APLP.TEXT` | 3072 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 186 | `ALEX/COMP/APLT.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 187 | `ALEX/COMP/APLW.TEXT` | 4096 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 188 | `ALEX/COMP/APPW.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 189 | `ALEX/COMP/LIBAM.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 190 | `ALEX/COMP/LIBDB.TEXT` | 3072 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 191 | `ALEX/COMP/LIBFC.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 193 | `ALEX/COMP/LIBFM.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 194 | `ALEX/COMP/LIBFP.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 195 | `ALEX/COMP/LIBHW.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 196 | `ALEX/COMP/LIBIN.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 197 | `ALEX/RECEIVE.TEXT` | 5120 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 198 | `ALEX/COMP/LIBPL.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 199 | `ALEX/COMP/LIBPM.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 200 | `ALEX/COMP/LIBPR_CANON.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 201 | `ALEX/COMP/LIBPR_CITOH.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 202 | `ALEX/COMP/LIBPR_DAISY.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 203 | `ALEX/COMP/LIBPR_PRLIB.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 204 | `ALEX/COMP/LIBQD.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 205 | `ALEX/COMP/LIBQP.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 206 | `ALEX/COMP/LIBSB.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 207 | `ALEX/COMP/LIBSM.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 208 | `ALEX/COMP/LIBSU.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 209 | `ALEX/COMP/LIBTE.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 210 | `ALEX/COMP/LIBTK.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 211 | `ALEX/COMP/LIBUT.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 212 | `ALEX/COMP/LIBWM.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 213 | `ALEX/COMP/OSPROGS.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 214 | `ALEX/COMP/PREDRIVER.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 215 | `ALEX/COMP/SYSTEMOS.TEXT` | 5120 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 216 | `ALEX/LINK/SYS1LIB.TEXT` | 4096 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 217 | `ALEX/LINK/APDM.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 218 | `ALEX/LINK/APIM.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 219 | `ALEX/LINK/APLC.TEXT` | 5120 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 220 | `ALEX/LINK/APLD.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 221 | `ALEX/LINK/APLL.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 222 | `ALEX/LINK/APLP.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 223 | `ALEX/LINK/APLT.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 224 | `ALEX/LINK/APLW.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 225 | `ALEX/LINK/APPW.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 226 | `ALEX/LINK/APPWEXTRA.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 227 | `ALEX/LINK/LIBAM.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 228 | `ALEX/LINK/LIBFM.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 229 | `ALEX/LINK/LIBFP.TEXT` | 3072 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 230 | `ALEX/LINK/LIBHW.TEXT` | 3072 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 231 | `ALEX/LINK/LIBOS.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 232 | `ALEX/LINK/LIBPL.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 233 | `ALEX/LINK/LIBPR_CANON.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 234 | `ALEX/LINK/LIBPR_CITOH.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 235 | `ALEX/LINK/LIBPR_DAISY.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 236 | `ALEX/LINK/LIBPR_PRLIB.TEXT` | 3072 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 237 | `ALEX/LINK/LIBQP.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 238 | `ALEX/LINK/LIBTK.TEXT` | 3072 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 239 | `ALEX/LINK/OSPROGS.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 240 | `ALEX/MAKE/APPS.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 241 | `ALEX/LINK/SYS2LIB.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 242 | `ALEX/LINK/SYSTEMOS.TEXT` | 3072 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 243 | `ALEX/PACKSEG.TEXT` | 55296 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 244 | `ALEX/LINK/APBG.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 245 | `ALEX/MAKE/APBG.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 246 | `ALEX/MAKE/APIM.TEXT` | 3072 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 247 | `ALEX/MAKE/APDM.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 248 | `ALEX/MAKE/APEW.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 249 | `ALEX/MAKE/DISK1.TEXT` | 4096 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 250 | `ALEX/MAKE/APIMDISK.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 251 | `ALEX/MAKE/ALL_NODISKS.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 252 | `ALEX/MAKE/APIN.TEXT` | 9216 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 253 | `ALEX/MAKE/APLC.TEXT` | 3072 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 254 | `ALEX/MAKE/APLD.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 255 | `ALEX/MAKE/APLL.TEXT` | 3072 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 256 | `ALEX/MAKE/APLP.TEXT` | 3072 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 257 | `ALEX/MAKE/APLT.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 258 | `ALEX/MAKE/APLW.TEXT` | 3072 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 259 | `ALEX/MAKE/OSPROGS.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 260 | `ALEX/MAKE/DISK5.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 261 | `ALEX/MAKE/BTDRIVERS.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 262 | `ALEX/MAKE/BTPRIAM.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 263 | `ALEX/MAKE/BTPROFILE.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 264 | `ALEX/MAKE/BTSONY.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 265 | `ALEX/MAKE/BTTWIG.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 266 | `ALEX/MAKE/CD2PORT.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 267 | `ALEX/MAKE/CDARCHIVE.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 268 | `ALEX/MAKE/CDCONSOLE.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 269 | `ALEX/MAKE/CDDRIVERS.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 270 | `ALEX/MAKE/CDMODEMA.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 271 | `ALEX/MAKE/CDPARALLEL.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 272 | `ALEX/MAKE/CDPRIAMCARD.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 273 | `ALEX/MAKE/CDPRIAMDISK.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 274 | `ALEX/MAKE/CDPROFILE.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 275 | `ALEX/MAKE/CDSERIAL.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 276 | `ALEX/MAKE/CDSONY.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 277 | `ALEX/MAKE/CDTWIG.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 279 | `ALEX/ASM/LIBHW.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 280 | `ALEX/MAKE/PACKSEG.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 281 | `ALEX/MAKE/ALL.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 282 | `BUILD/PACKSEG.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 283 | `ALEX/PACKSEG.OBJ` | 8192 | executable object file | no | no (build tool added to this disk) | Apple's |
| 284 | `ALEX/MAKE/FULLOS.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 285 | `ALEX/MAKE/INSTALLER.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 286 | `ALEX/MAKE/LIBAM.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 287 | `ALEX/MAKE/LIBDB.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 288 | `ALEX/MAKE/LIBFC.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 289 | `ALEX/MAKE/LIBFE.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 290 | `ALEX/MAKE/LIBFM.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 291 | `ALEX/MAKE/LIBFP.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 292 | `ALEX/MAKE/LIBHW.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 293 | `ALEX/MAKE/LIBIN.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 294 | `ALEX/MAKE/LIBOS.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 295 | `ALEX/MAKE/LIBPL.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 296 | `ALEX/MAKE/LIBPM.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 297 | `ALEX/MAKE/LIBPR.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 298 | `ALEX/MAKE/LIBPR_CANON.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 299 | `ALEX/MAKE/LIBPR_CITOH.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 300 | `ALEX/MAKE/LIBPR_DAISY.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 301 | `ALEX/MAKE/LIBPR_PRLIB.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 302 | `ALEX/MAKE/LIBQD.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 303 | `ALEX/MAKE/LIBQP.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 304 | `ALEX/MAKE/LIBS.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 305 | `ALEX/MAKE/LIBSB.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 306 | `ALEX/MAKE/LIBSM.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 307 | `ALEX/MAKE/LIBSU.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 308 | `ALEX/MAKE/LIBTE.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 309 | `ALEX/MAKE/LIBTK.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 310 | `ALEX/MAKE/LIBUT.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 311 | `ALEX/MAKE/LIBWM.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 312 | `ALEX/MAKE/LISAOS.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 313 | `{T101}ICON` | 814 | data | no | data (resources; not determined) | Apple's |
| 314 | `ALEX/MAKE/PREDRIVER.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 315 | `ALEX/MAKE/SYSTEMOS.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 316 | `ALEX/MAKE/TKALERT.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 317 | `ALEX/MAKE/TKIN.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 318 | `ALLCHARS.TEXT` | 2048 | text | no | no (Workshop support file) | Apple's |
| 319 | `APLC/CIRCLEBOX` | 512 | data | no | application data (not determined) | Apple's |
| 320 | `APLC/FINDBOX` | 512 | data | no | application data (not determined) | Apple's |
| 321 | `APLC/FUNCHINTS` | 10240 | data | no | application data (not determined) | Apple's |
| 322 | `APLC/PRINTBOX` | 512 | data | no | application data (not determined) | Apple's |
| 323 | `APLC/STATUSBOX` | 512 | data | no | application data (not determined) | Apple's |
| 324 | `APLC/TABLES` | 18432 | data | no | application data (not determined) | Apple's |
| 325 | `APLW/SEARCH.LOTUS` | 1024 | data | no | application data (not determined) | Apple's |
| 326 | `ICONEDIT.OBJ` | 10752 | executable object file | no | data (resources; not determined) | Apple's |
| 327 | `LIBFP/STR2DEC.TEXT` | 3072 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 328 | `LIBPL/PASLIB.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 329 | `LIBPL/PASMEM.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 330 | `LIBPL/PWRII.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 331 | `ALEX/TRANSFER.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 332 | `ALEX/MAKE/RECEIVE.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 333 | `ALEX/MAKE/LIBS_PARTIAL.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 334 | `ALEX/RECEIVE.OBJ` | 2560 | executable object file | no | no (build tool added to this disk) | Apple's |
| 335 | `ALEX/COMP/LIBOS.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 336 | `ALEX/ASM/LIBSM.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 337 | `TEXT.TEXT` | 1024 | text | no | no (Workshop support file) | Apple's |
| 338 | `ALEX/COMP/LIBFE.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 339 | `{T102}ICON` | 814 | data | no | data (resources; not determined) | Apple's |
| 340 | `{T103}ICON` | 814 | data | no | data (resources; not determined) | Apple's |
| 341 | `{T104}ICON` | 814 | data | no | data (resources; not determined) | Apple's |
| 342 | `{T105}ICON` | 814 | data | no | data (resources; not determined) | Apple's |
| 343 | `{T106}ICON` | 814 | data | no | data (resources; not determined) | Apple's |
| 344 | `{T107}ICON` | 814 | data | no | data (resources; not determined) | Apple's |
| 345 | `{T108}ICON` | 814 | data | no | data (resources; not determined) | Apple's |
| 346 | `{T109}ICON` | 814 | data | no | data (resources; not determined) | Apple's |
| 347 | `ALEX/MAKE/DISK3.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 348 | `ALEX/MAKE/APHP.TEXT` | 3072 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 349 | `ALEX/MAKE/APCL.TEXT` | 3072 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 350 | `ALEX/ASM/LIBPL.TEXT` | 4096 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 351 | `ALEX/MAKE/DISK2.TEXT` | 3072 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 352 | `ALEX/MAKE/DISKS.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |
| 353 | `APIN/FONT.HEUR` | 1536 | data | no | data (LISA_OS/FONTS has font files) | Apple's |
| 354 | `APIN/FONT.LIB` | 5746 | data | no | data (LISA_OS/FONTS has font files) | Apple's |
| 355 | `APIM/{T7}LDIR.TEXT` | 2048 | text | no | data (LisaGuide scripts) | Apple's |
| 356 | `APIM/{T7}LGCSCRIPT.TEXT` | 115712 | text | no | data (LisaGuide scripts) | Apple's |
| 357 | `APIM/{T7}LGCSCRIPTMAP` | 12044 | data | no | data (LisaGuide scripts) | Apple's |
| 358 | `APIM/{T7}LGCSCRIPTWORDS` | 9793 | data | no | data (LisaGuide scripts) | Apple's |
| 359 | `APIM/{T7}SimArrow.jrnl` | 1536 | data | no | data (LisaGuide scripts) | Apple's |
| 360 | `APIM/{T7}SimButt.jrnl` | 2048 | data | no | data (LisaGuide scripts) | Apple's |
| 361 | `APIM/{T7}SimClip.jrnl` | 512 | data | no | data (LisaGuide scripts) | Apple's |
| 362 | `APIM/{T7}SimCopy.jrnl` | 2048 | data | no | data (LisaGuide scripts) | Apple's |
| 363 | `APIM/{T7}SimCut.jrnl` | 1536 | data | no | data (LisaGuide scripts) | Apple's |
| 364 | `APIM/{T7}SimDoc.jrnl` | 1024 | data | no | data (LisaGuide scripts) | Apple's |
| 365 | `APIM/{T7}SimDupD.jrnl` | 1536 | data | no | data (LisaGuide scripts) | Apple's |
| 366 | `APIM/{T7}SimElev.jrnl` | 1024 | data | no | data (LisaGuide scripts) | Apple's |
| 367 | `APIM/{T7}SimFile.jrnl` | 1024 | data | no | data (LisaGuide scripts) | Apple's |
| 368 | `APIM/{T7}SimFold.jrnl` | 1536 | data | no | data (LisaGuide scripts) | Apple's |
| 369 | `APIM/{T7}SIMINS1.jrnl` | 2560 | data | no | data (LisaGuide scripts) | Apple's |
| 370 | `APIM/{T7}SimIns2.jrnl` | 1536 | data | no | data (LisaGuide scripts) | Apple's |
| 371 | `APIM/{T7}SimM1.jrnl` | 1024 | data | no | data (LisaGuide scripts) | Apple's |
| 372 | `APIM/{T7}SimM2.jrnl` | 1024 | data | no | data (LisaGuide scripts) | Apple's |
| 373 | `APIM/{T7}SimM3.jrnl` | 1024 | data | no | data (LisaGuide scripts) | Apple's |
| 374 | `APIM/{T7}SimM4.jrnl` | 1024 | data | no | data (LisaGuide scripts) | Apple's |
| 375 | `APIM/{T7}SimMenu.jrnl` | 1024 | data | no | data (LisaGuide scripts) | Apple's |
| 376 | `APIM/{T7}SIMMOVE.jrnl` | 548 | data | no | data (LisaGuide scripts) | Apple's |
| 377 | `APIM/{T7}SimMoveT.jrnl` | 2560 | data | no | data (LisaGuide scripts) | Apple's |
| 378 | `APIM/{T7}SimMovSiz.jrnl` | 1536 | data | no | data (LisaGuide scripts) | Apple's |
| 379 | `APIM/{T7}SimO1.jrnl` | 1024 | data | no | data (LisaGuide scripts) | Apple's |
| 380 | `APIM/{T7}SimO2.jrnl` | 1024 | data | no | data (LisaGuide scripts) | Apple's |
| 381 | `APIM/{T7}SimO3.jrnl` | 1024 | data | no | data (LisaGuide scripts) | Apple's |
| 382 | `APIM/{T7}SimOpe.jrnl` | 1024 | data | no | data (LisaGuide scripts) | Apple's |
| 383 | `APIM/{T7}SimPad.jrnl` | 1536 | data | no | data (LisaGuide scripts) | Apple's |
| 384 | `APIM/{T7}SimPut.jrnl` | 512 | data | no | data (LisaGuide scripts) | Apple's |
| 385 | `APIM/{T7}SimRen.jrnl` | 1024 | data | no | data (LisaGuide scripts) | Apple's |
| 386 | `APIM/{T7}SimRen2.jrnl` | 2048 | data | no | data (LisaGuide scripts) | Apple's |
| 387 | `APIM/{T7}SimRep.jrnl` | 1536 | data | no | data (LisaGuide scripts) | Apple's |
| 388 | `APIM/{T7}SimShad.jrnl` | 1024 | data | no | data (LisaGuide scripts) | Apple's |
| 389 | `APIM/{T7}SimSize.jrnl` | 1536 | data | no | data (LisaGuide scripts) | Apple's |
| 390 | `APIM/{T7}SimSpa.jrnl` | 1024 | data | no | data (LisaGuide scripts) | Apple's |
| 391 | `APIM/{T7}SimSpa2.jrnl` | 1536 | data | no | data (LisaGuide scripts) | Apple's |
| 392 | `APIM/{T7}SimWB1.jrnl` | 1024 | data | no | data (LisaGuide scripts) | Apple's |
| 393 | `APIM/{T7}SimWB2.jrnl` | 1024 | data | no | data (LisaGuide scripts) | Apple's |
| 394 | `APIM/{T7}SimWord.jrnl` | 1024 | data | no | data (LisaGuide scripts) | Apple's |
| 395 | `ALEX/MAKE/APPW.TEXT` | 2048 | text | no | no (build scripts added to this disk, not Apple's) | Apple's |

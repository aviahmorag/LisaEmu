# LisaEmu

An Apple Lisa emulator for macOS.

It does two things:

1. **Runs a real Lisa.** Open a Lisa hard disk image and it boots Apple's
   original software to the desktop, with keyboard and mouse.
2. **Builds Lisa OS from source** (work in progress). A cross-assembler,
   Lisa Pascal compiler, and linker turn Apple's released Lisa OS 3.1 source
   code into the files of a Lisa system. Today everything that runs from
   power-on until the kernel is up (boot blocks, loader, kernel, drivers),
   the Pascal runtime library, the first shell and most of the graphics and
   window library (QuickDraw, fonts, windows, alerts: 20 of its 23 code
   segments) are built from source and boot a real disk to the desktop. The
   rest of that library, the other libraries, the desktop and the
   applications are next. `docs/SUBSTITUTION.md` lists every file and
   whether it is ours yet.

No Apple ROM is needed. The emulator generates its own boot ROM.

## What you need

- macOS 15 or later on Apple Silicon, with Xcode.
- A Lisa ProFile hard disk image (to run a real Lisa), or Apple's Lisa OS
  source in a folder named `Lisa_Source/` (to build from source). Neither is
  included: Apple's license does not allow redistributing them.

## Run it

### In the app

```bash
xcodebuild -scheme lisaOS -destination 'generic/platform=macOS' build
```

Or open `lisaOS.xcodeproj` in Xcode and press Run. In the app, click
**Open Disk Image**, choose your image, then click **Power On**.

Apple's developer disk images stop in the LisaBug debugger during startup.
Type `g` and press Return to continue (some images stop twice). The disk
built from source has no LisaBug and does not stop.

### From the command line

```bash
make
./build/lisaemu --image path/to/disk.image
```

## Build the Lisa OS disk from source

Start from a working Apple-built Lisa OS 3.0 disk image and replace its
files with the ones compiled from Apple's source. The original image is
never modified.

```bash
make disk REFERENCE_IMAGE=path/to/disk.image LISA_SOURCE=path/to/Lisa_Source
./build/lisaemu --image build/LisaOS.image
```

`build/LisaOS.image` is the one disk to boot. The command prints which
files on it are ours and which are still Apple's. Without the two
variables it uses `prebuilt/los_compilation_base.image` and `Lisa_Source/`.
The project's `gapfill/` folder must sit next to the source folder.

In the app, **Developer > Build from Source…** does the same: it asks for
the source folder, the disk image to start from and where to save the new
disk, then offers to start the Lisa from it.

## Develop

```bash
make test       # unit tests
make check      # everything: unit tests, the disk, and both boots to the desktop
make audit      # toolchain report over the whole source tree
sh scripts/fetch_m68k_tests.sh && make test-m68k-suite   # full 68000 CPU test suite
```

`make check` needs `Lisa_Source/` and the reference image. It boots both
disks without a window, compares the screen with the expected desktop and
confirms that the code in memory is ours.

`scripts/lisafs.py` lists, extracts, replaces and deletes single files on a
disk image. `scripts/boot.sh` boots an image without a window and saves
screenshots.

## Layout

| Folder | Contents |
|---|---|
| `src/` | Emulator core (CPU, memory, disk, video, input) and the boot ROM generator |
| `src/toolchain/` | Assembler, Pascal compiler, linker, build targets |
| `gapfill/` | Our replacements for the few sources missing from Apple's release |
| `lisaOS.xcodeproj` | The Xcode project for the macOS app |
| `App/` | The macOS app (SwiftUI); it uses the code in `src/` and `scripts/` |
| `scripts/` | Disk-image and object-file tools, the disk build, boot checks |
| `docs/` | The scoreboard (`SUBSTITUTION.md`), toolchain notes, hardware and source reference |
| `build/` | Everything the build writes; `build/LisaOS.image` is the disk |

`PLAN.md` has the roadmap. `CLAUDE.md` has the detailed engineering status.

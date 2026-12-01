# LisaEmu

An Apple Lisa emulator for macOS.

It does two things:

1. **Runs a real Lisa.** Open a Lisa hard disk image and it boots Apple's
   original software to the desktop, with keyboard and mouse.
2. **Builds Lisa OS from source** (work in progress). A cross-assembler,
   Lisa Pascal compiler, and linker turn Apple's released Lisa OS 3.1 source
   code into the files of a Lisa system. Today everything that runs from
   power-on until the kernel is up (boot blocks, loader, kernel, drivers) is
   built from source and boots a real disk to the desktop. The shell,
   libraries and applications are next. `docs/SUBSTITUTION.md` lists every
   file and whether it is ours yet.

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

Or open `lisaOS.xcodeproj` in Xcode and press Run. In the app, click **Open Disk Image**, choose your image,
then click **Power On**.

Developer disk images stop in the LisaBug debugger during startup. Type `g`
and press Return to continue (some images stop twice).

### From the command line

```bash
make
./build/lisaemu --image path/to/disk.image
```

## Develop

```bash
make test                                        # unit tests
python3 -m unittest discover -s scripts/tests    # disk-image tool tests
sh scripts/fetch_m68k_tests.sh && make test-m68k-suite   # full 68000 CPU test suite
make audit                                       # toolchain report (needs Lisa_Source/)
./build/lisaemu --headless Lisa_Source 3000      # build from source and boot it
```

### Build the disk with our compiled files

Start from a working Apple-built disk and replace its files with the ones
compiled from source. The original image is never modified:

```bash
make substituted-image REFERENCE_IMAGE=path/to/disk.image   # writes build/substituted.image
./build/lisaemu --image build/substituted.image
```

The command prints which files are ours and which are still Apple's.
`scripts/lisafs.py` lists, extracts, replaces and deletes single files on a
disk image.

## Layout

| Folder | Contents |
|---|---|
| `src/` | Emulator core (CPU, memory, disk, video, input) |
| `src/toolchain/` | Assembler, Pascal compiler, linker, disk-image builder |
| `lisaOS.xcodeproj` | The Xcode project for the macOS app |
| `App/` | The macOS app (SwiftUI); it uses the code in `src/` |
| `scripts/` | Tools: read files from disk images, render screenshots, make the icon |
| `docs/` | Reference notes on the Lisa hardware and Apple's source |

`PLAN.md` has the roadmap. `CLAUDE.md` has the detailed engineering status.

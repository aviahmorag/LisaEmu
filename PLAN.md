# LisaEmu Plan

## Goal

A macOS app that runs a real Apple Lisa, and that can build the Lisa's
system software from Apple's released source code and run that too.

## Stage 1: Run Apple's software — done

Boot a known-good Apple-built disk image to the desktop on accurately
emulated hardware.

- Boots to the Lisa Office System desktop with keyboard and mouse
  (December 2026).
- The CPU core passes the public SingleStepTests 68000 suite.

## Stage 2: Make it a product — current

- [x] Open a disk image from the macOS app
- [ ] Save disk changes back to the image file
- [ ] Real-time clock (removes the "clock not set" alert)
- [ ] Run at real Lisa speed
- [ ] Floppy disk images
- [ ] Support common Lisa image formats (DC42 and others)
- [x] Automated boot test that compares the screen (`make check`)
- [ ] Exercise the desktop: menus, windows, Workshop, applications

## Stage 3: Build it from source — current focus

The end result is a Lisa system made only of files built from Apple's
released source, plus our own work wherever Apple released no source. No
file from a downloaded disk stays in it.

How we get there: take the working disk and replace Apple's files with our
compiled ones, a few at a time, booting to the desktop after each step.
`docs/SUBSTITUTION.md` is the scoreboard, one row per file.

- [x] Hard-disk driver
- [x] Kernel (`system.os`)
- [x] Boot blocks and loader
- [x] Low-level drivers and the other device drivers
- [x] LisaBug (no source released): left out; the system boots without it
- [x] First shared ("intrinsic") library (the Pascal runtime) and the start-up shell
- [x] One emulator, one compiler mode, one disk: the old shortcut-based boot path is retired
- [x] The graphics and window library (`Sys1Lib`: QuickDraw, fonts, windows, alerts)
- [ ] The other shared libraries (`Sys2Lib` and the rest)
- [ ] System libraries, print system
- [ ] Office System desktop and applications
- [ ] Fonts and data files: find the source or generator for each, or
      make our own
- [ ] Build the final disk from scratch instead of from a copy

Known issue: our compiled code is about 1.5 times the size of Apple's, and
some size limits are close (the boot loader fits with 2,076 bytes to spare).

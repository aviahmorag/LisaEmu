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
- [ ] Automated boot test that compares a screenshot
- [ ] Exercise the desktop: menus, windows, Workshop, applications

## Stage 3: Build it from source

Replace Apple's files on the working disk with our compiled versions, one
file at a time, comparing each against Apple's original:

1. ProFile driver
2. Kernel (`SYSTEM.OS`)
3. System libraries
4. Desktop shell
5. Applications

Known issues going in: our compiled kernel is about 2.7 times the size of
Apple's, and our from-source boot currently stops with system error 10102
while starting the shell.

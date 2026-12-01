#!/usr/bin/env python3
"""Boot disk images headless and check what ends up on the screen and in memory.

Usage:
  check_boot.py screen <ram-dump>
      Print the hash of the main screen in a RAM dump (LISA_DUMP_RAM) and whether it is
      the expected Office System desktop.
  check_boot.py run <lisaemu> <reference-image> <built-disk> <system-dir> <work-dir>
      The boot part of `make check`:
        1. the reference image boots to the expected desktop, and the code in memory is
           Apple's (our kernel's code is not there);
        2. the built disk boots to the same desktop with no debugger stops, and the code
           of every file of ours that the boot loads is in memory, as is each segment of
           ours in a library that is only partly ours.
      Prints one line per check; exits 1 if any fails.

"In memory" is measured by sampling: 32-byte windows of a file, taken every 96 bytes,
are searched for in the RAM dump. <system-dir> is the toolchain's output (build/system).
The expected screen is stored as a hash in scripts/expected/desktop-screen.sha256.
"""
import hashlib
import os
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import lisaobj  # noqa: E402

MAIN_SCREEN = 0x1F8000
SCREEN_BYTES = 90 * 364

# Clicks Start in the Environments window.
MOUSE_SCRIPT = "1700:m118/143,1800:d,1806:u,1850:m321/80,1950:d,1956:u"
# LisaBug stops the reference image twice; these type `g` Return each time.
LISABUG_KEYS = "300:6A,320:48,800:6A,820:48"
FRAMES = 6000

WINDOW = 32
STRIDE = 96
FIRST_WINDOW = 64

# (target, file, least share of its windows that must be in memory after our disk boots).
# IOSPASLIB's segments are loaded on demand, so only part of it is there.
LOADED_FILES = [
    ("SYSTEM.BT_PROFILE", "system.bt_Profile", 0.90),
    ("SYSTEM.OS", "system.os", 0.90),
    ("SYSTEM.LLD", "system.lld", 0.90),
    ("SYSTEM.CD_PROFILE", "system.cd_Profile", 0.90),
    ("SYSTEM.CD_CONSOLE", "system.cd_Console", 0.90),
    ("SYSTEM.CD_SONY", "system.cd_Sony", 0.90),
    ("SYSTEM.SHELL", "system.shell", 0.90),
    ("IOSPASLIB", "iospaslib.obj", 0.50),
]
# (target, file, segments a boot to the desktop loads, least share of each one's windows).
# The file the toolchain writes holds only the segments of the library that are ours; each
# is sampled on its own, since a segment is loaded only when something calls into it. A
# listed segment that is missing from our file fails; one of ours that is not listed is
# reported without a verdict (the boot does not need it).
LOADED_LIBRARY_SEGMENTS = [
    ("SYS1LIB", "Sys1Lib.Obj", ["SYSINIT", "WORKSET", "GRAFSEG", "OPENSEG2", "LWWORK", "ACTIVATE", "ALRTDIAL",
                                "SUcold", "WMcold", "SCROLL", "OPEN1LW", "PMMSeg", "alert", "SMcold", "INcold", "OTHRWORK"], 0.90),
]
# With Apple's kernel running, at most this share of ours may be found (the assembly
# routines that assemble to the same bytes).
APPLE_KERNEL_MAX = 0.10

EXPECTED_SCREEN = os.path.join(os.path.dirname(os.path.abspath(__file__)), "expected", "desktop-screen.sha256")


class CheckError(Exception):
    pass


def screen_hash(ram: bytes, addr: int = MAIN_SCREEN) -> str:
    if addr + SCREEN_BYTES > len(ram):
        raise CheckError(f"the screen at ${addr:X} is outside the {len(ram)}-byte RAM dump")
    return hashlib.sha256(ram[addr:addr + SCREEN_BYTES]).hexdigest()


def expected_screen_hash(path: str = EXPECTED_SCREEN) -> str:
    with open(path) as f:
        for line in f:
            line = line.strip()
            if line and not line.startswith("#"):
                if len(line) != 64 or any(c not in "0123456789abcdef" for c in line):
                    raise CheckError(f"{path}: not a sha256 hash: {line!r}")
                return line
    raise CheckError(f"{path}: no hash in it")


def sample_windows(data: bytes) -> list:
    """The file's sample windows, without the ones too uniform to be told apart (padding, tables)."""
    windows = [data[o:o + WINDOW] for o in range(FIRST_WINDOW, len(data) - WINDOW, STRIDE)]
    return [w for w in windows if len(set(w)) > 8]


def share_in_ram(ram: bytes, data: bytes) -> tuple:
    """(windows found in ram, windows sampled)."""
    windows = sample_windows(data)
    if not windows:
        raise CheckError("the file is too small or too uniform to sample")
    return sum(1 for w in windows if w in ram), len(windows)


def boot(lisaemu: str, image: str, ram_path: str, keys: str) -> bytes:
    env = dict(os.environ, LISA_MOUSE=MOUSE_SCRIPT, LISA_DUMP_RAM=ram_path)
    env.pop("LISA_KEYS", None)
    if keys:
        env["LISA_KEYS"] = keys
    if os.path.exists(ram_path):
        os.remove(ram_path)
    log_path = ram_path + ".log"
    with open(log_path, "w") as log:
        result = subprocess.run([lisaemu, "--headless", "--image", image, str(FRAMES)],
                                stdout=log, stderr=subprocess.STDOUT, env=env)
    if result.returncode != 0:
        raise CheckError(f"{lisaemu} exited with status {result.returncode} booting {image}; see {log_path}")
    with open(ram_path, "rb") as f:
        return f.read()


class Report:
    def __init__(self):
        self.failures = 0

    def check(self, ok: bool, text: str) -> None:
        print(f"{'ok  ' if ok else 'FAIL'}  {text}")
        if not ok:
            self.failures += 1


def check_files_in_ram(report: Report, ram: bytes, system_dir: str, files=None) -> None:
    for target, name, least in (LOADED_FILES if files is None else files):
        path = os.path.join(system_dir, target, name)
        with open(path, "rb") as f:
            found, total = share_in_ram(ram, f.read())
        report.check(found >= least * total,
                     f"{name}: {found}/{total} sampled windows of our file are in memory "
                     f"(at least {least:.0%} required)")


def library_segments(data: bytes) -> dict:
    """Segment name -> code, for each code block of an intrinsic library file."""
    try:
        obj = lisaobj.parse(data)
    except lisaobj.LisaObjError as err:
        raise CheckError(f"not an object file: {err}") from err
    out, current = {}, None
    for block in obj.blocks:
        if isinstance(block, lisaobj.ModuleName):
            current = lisaobj.name_text(block.segment_name).rstrip()
        elif isinstance(block, lisaobj.CodeBlock):
            out[current] = block.code
    return out


def check_library_segments_in_ram(report: Report, ram: bytes, system_dir: str, libraries=None) -> None:
    for target, name, loaded, least in (LOADED_LIBRARY_SEGMENTS if libraries is None else libraries):
        with open(os.path.join(system_dir, target, name), "rb") as f:
            segments = library_segments(f.read())
        for segment in loaded:
            if segment not in segments:
                report.check(False, f"{name}: segment {segment} is not in the file we built")
                continue
            found, total = share_in_ram(ram, segments[segment])
            report.check(found >= least * total,
                         f"{name} segment {segment}: {found}/{total} sampled windows of our code are in "
                         f"memory (at least {least:.0%} required)")
        for segment, code in segments.items():
            if segment not in loaded:
                found, total = share_in_ram(ram, code)
                print(f"--    {name} segment {segment}: ours, {found}/{total} windows in memory "
                      f"(this boot does not load it)")


def cmd_screen(ram_path: str) -> int:
    with open(ram_path, "rb") as f:
        got = screen_hash(f.read())
    want = expected_screen_hash()
    print(got)
    print("the expected desktop" if got == want else f"NOT the expected desktop ({want})")
    return 0 if got == want else 1


def cmd_run(lisaemu: str, reference: str, disk: str, system_dir: str, work_dir: str) -> int:
    os.makedirs(work_dir, exist_ok=True)
    want = expected_screen_hash()
    report = Report()

    ram = boot(lisaemu, reference, os.path.join(work_dir, "reference.ram"), LISABUG_KEYS)
    report.check(screen_hash(ram) == want, f"reference image boots to the expected desktop ({reference})")
    with open(os.path.join(system_dir, "SYSTEM.OS", "system.os"), "rb") as f:
        found, total = share_in_ram(ram, f.read())
    report.check(found <= APPLE_KERNEL_MAX * total,
                 f"with the reference image, the kernel in memory is Apple's "
                 f"({found}/{total} windows of ours found; at most {APPLE_KERNEL_MAX:.0%} allowed)")

    ram = boot(lisaemu, disk, os.path.join(work_dir, "disk.ram"), "")
    report.check(screen_hash(ram) == want, f"built disk boots to the expected desktop, no debugger stops ({disk})")
    check_files_in_ram(report, ram, system_dir)
    check_library_segments_in_ram(report, ram, system_dir)

    print("boot checks passed" if report.failures == 0 else f"{report.failures} boot checks FAILED")
    return 0 if report.failures == 0 else 1


def main(argv: list) -> int:
    commands = {"screen": (cmd_screen, 1), "run": (cmd_run, 5)}
    if len(argv) < 2 or argv[1] not in commands or len(argv) - 2 != commands[argv[1]][1]:
        print(__doc__, file=sys.stderr)
        return 2
    try:
        return commands[argv[1]][0](*argv[2:])
    except (CheckError, OSError) as err:
        print(f"check_boot: error: {err}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))

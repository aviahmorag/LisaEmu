#!/usr/bin/env python3
"""Write a copy of an Apple-built Lisa OS disk with every file we build from source put in.

Usage:
  make_substituted_image.py <reference-image> <build-dir> <out-image>

<build-dir> is the toolchain's output (build/LisaOS.lisa): each target's object file is at
<build-dir>/<target>/<file name>. Prints which files on the disk are ours and which are
still Apple's. A target that was not built is an error, not a skip.
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import lisafs  # noqa: E402

# (file on the disk, build target). The boot blocks are written from BOOT_TARGET's file.
SUBSTITUTIONS = [
    ("system.os", "SYSTEM.OS.REAL"),
    ("system.lld", "SYSTEM.LLD.REAL"),
    ("system.bt_Profile", "SYSTEM.BT_PROFILE.REAL"),
    ("system.bt_Sony", "SYSTEM.BT_SONY.REAL"),
    ("system.bt_Priam Disk", "SYSTEM.BT_PRIAM.REAL"),
    ("system.cd_Profile", "SYSTEM.CD_PROFILE.REAL"),
    ("system.cd_Console", "SYSTEM.CD_CONSOLE.REAL"),
    ("system.cd_Sony", "SYSTEM.CD_SONY.REAL"),
    ("system.cd_2 Port Card", "SYSTEM.CD_2PORT.REAL"),
    ("system.cd_Archive Tape", "SYSTEM.CD_ARCHIVE.REAL"),
    ("system.cd_Modem A", "SYSTEM.CD_MODEMA.REAL"),
    ("system.cd_Parallel Cable", "SYSTEM.CD_PARALLEL.REAL"),
    ("system.cd_Priam Card", "SYSTEM.CD_PRIAMCARD.REAL"),
    ("system.cd_Priam Disk", "SYSTEM.CD_PRIAMDISK.REAL"),
    ("system.cd_Serial Cable", "SYSTEM.CD_SERIAL.REAL"),
]
BOOT_TARGET = ("system.bt_Profile", "SYSTEM.BT_PROFILE.REAL")


def built_path(build_dir: str, name: str, target: str) -> str:
    return os.path.join(build_dir, target, name)


def substitute(image: bytes, build_dir: str, substitutions=None, boot_target=BOOT_TARGET):
    """Return (new image bytes, report rows). A row is (name, owner, old size, new size)."""
    substitutions = SUBSTITUTIONS if substitutions is None else substitutions
    volume = lisafs.Volume(image)
    ours = {}
    for name, target in substitutions:
        path = built_path(build_dir, name, target)
        if not os.path.isfile(path):
            raise lisafs.LisaFSError(f"{target} was not built: {path} is missing")
        with open(path, "rb") as f:
            contents = f.read()
        old = volume.find(name)
        new = volume.replace_file(old, contents)
        ours[old.fileid] = (old.size, new.size)

    boot_path = built_path(build_dir, *boot_target)
    if not os.path.isfile(boot_path):
        raise lisafs.LisaFSError(f"{boot_target[1]} was not built: {boot_path} is missing")
    with open(boot_path, "rb") as f:
        program = lisafs.parse_boot_object(f.read())
    volume.write_boot_blocks(program)

    rows = [("(boot blocks)", "ours", None, len(program.code))]
    for entry in volume.files():
        if entry.fileid in ours:
            rows.append((entry.name, "ours", ours[entry.fileid][0], ours[entry.fileid][1]))
        else:
            rows.append((entry.name, "Apple's", entry.size, entry.size))
    return bytes(volume.image), rows


def format_report(rows) -> str:
    lines = []
    for owner in ("ours", "Apple's"):
        group = [r for r in rows if r[1] == owner]
        files = [r for r in group if r[2] is not None]   # the boot blocks are not a file
        lines.append(f"{owner}: {len(files)} files, {sum(r[3] for r in files)} bytes"
                     + (" (plus the boot blocks)" if len(files) != len(group) else ""))
        if owner == "ours":
            for name, _owner, old, new in group:
                was = "" if old is None else f" (Apple's was {old})"
                lines.append(f"  {new:8d}  {name}{was}")
    return "\n".join(lines)


def main(argv: list) -> int:
    if len(argv) != 4:
        print(__doc__, file=sys.stderr)
        return 2
    reference, build_dir, out_path = argv[1:]
    try:
        if os.path.exists(out_path) and os.path.samefile(reference, out_path):
            raise lisafs.LisaFSError("refusing to overwrite the reference image")
        with open(reference, "rb") as f:
            image, rows = substitute(f.read(), build_dir)
        with open(out_path, "wb") as f:
            f.write(image)
    except (lisafs.LisaFSError, OSError) as err:
        print(f"make_substituted_image: error: {err}", file=sys.stderr)
        return 1
    print(format_report(rows))
    print(f"wrote {out_path}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))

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
import lisaobj  # noqa: E402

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
    ("system.shell", "SYSTEM.SHELL.REAL"),
]
BOOT_TARGET = ("system.bt_Profile", "SYSTEM.BT_PROFILE.REAL")

# (file on the disk, build target, the library's name in the Intrinsic.Lib directory).
# After a library is replaced, its segment locations and sizes and its units' data sizes
# in Intrinsic.Lib are rewritten from the new file (what IUManager's install does).
LIBRARIES = [
    ("iospaslib.obj", "IOSPASLIB", "IOSPASLIB.OBJ"),
]
DIRECTORY = "Intrinsic.Lib"


def built_path(build_dir: str, name: str, target: str) -> str:
    return os.path.join(build_dir, target, name)


def check_entries_kept(name: str, old: bytes, new: bytes) -> None:
    """Every entry point of the library being replaced must keep its address.

    The programs and libraries still on the disk were linked against the old file and call
    its jump-table slots by absolute address.
    """
    try:
        was = {e.user_name: e.loc for e in lisaobj.parse(old).of_type(lisaobj.EntryPoint)}
        now = {e.user_name: e.loc for e in lisaobj.parse(new).of_type(lisaobj.EntryPoint)}
    except lisaobj.LisaObjError as err:
        raise lisafs.LisaFSError(f"{name}: {err}") from err
    moved = sorted(lisaobj.name_text(n).rstrip() for n, loc in was.items() if now.get(n) != loc)
    if moved:
        raise lisafs.LisaFSError(f"{name}: {len(moved)} entry points of the file on the disk are missing "
                                 f"or at another address in the new one: {' '.join(moved[:8])}")


def substitute(image: bytes, build_dir: str, substitutions=None, boot_target=BOOT_TARGET,
               libraries=None, directory=DIRECTORY):
    """Return (new image bytes, report rows). A row is (name, owner, old size, new size)."""
    substitutions = SUBSTITUTIONS if substitutions is None else substitutions
    libraries = LIBRARIES if libraries is None else libraries
    volume = lisafs.Volume(image)
    ours = {}
    updated = {}
    for name, target, directory_name in libraries:
        path = built_path(build_dir, name, target)
        if not os.path.isfile(path):
            raise lisafs.LisaFSError(f"{target} was not built: {path} is missing")
        with open(path, "rb") as f:
            contents = f.read()
        old_dir = volume.find(directory)
        try:
            new_dir = lisaobj.install_library(volume.read_file(old_dir), contents, directory_name)
        except lisaobj.LisaObjError as err:
            raise lisafs.LisaFSError(f"cannot install {name} in {directory}: {err}") from err
        old = volume.find(name)
        check_entries_kept(name, volume.read_file(old), contents)
        new = volume.replace_file(old, contents)
        ours[old.fileid] = (old.size, new.size)
        replaced = volume.replace_file(volume.find(directory), new_dir)
        updated[replaced.fileid] = (old_dir.size, replaced.size)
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
        elif entry.fileid in updated:
            rows.append((entry.name, "updated", updated[entry.fileid][0], updated[entry.fileid][1]))
        else:
            rows.append((entry.name, "Apple's", entry.size, entry.size))
    return bytes(volume.image), rows


def format_report(rows) -> str:
    lines = []
    for owner in ("ours", "updated", "Apple's"):
        group = [r for r in rows if r[1] == owner]
        files = [r for r in group if r[2] is not None]   # the boot blocks are not a file
        lines.append(f"{owner}: {len(files)} files, {sum(r[3] for r in files)} bytes"
                     + (" (plus the boot blocks)" if len(files) != len(group) else ""))
        if owner != "Apple's":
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

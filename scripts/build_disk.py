#!/usr/bin/env python3
"""Build the Lisa OS disk: an Apple-built disk with every file we build from source put in.

Usage:
  build_disk.py libraries <reference-image> <out-dir>
      Extract Apple's libraries that our programs are still linked against, and their
      entry tables, into <out-dir> (the toolchain reads them from there). Today there
      are none, and the folder is left empty.
  build_disk.py image <reference-image> <system-dir> <out-image>
      Write <out-image>: the reference disk with our files in place of Apple's and
      without LisaBug (no source was released for it; the system runs without it).

<system-dir> is the toolchain's output (build/system): each target's object file is at
<system-dir>/<target>/<file name>. Prints which files on the disk are ours and which are
still Apple's. A target that was not built is an error, not a skip. The reference image
is never modified.
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import lisafs  # noqa: E402
import lisaobj  # noqa: E402

# (file on the disk, build target). The boot blocks are written from BOOT_TARGET's file.
SUBSTITUTIONS = [
    ("system.os", "SYSTEM.OS"),
    ("system.lld", "SYSTEM.LLD"),
    ("system.bt_Profile", "SYSTEM.BT_PROFILE"),
    ("system.bt_Sony", "SYSTEM.BT_SONY"),
    ("system.bt_Priam Disk", "SYSTEM.BT_PRIAM"),
    ("system.cd_Profile", "SYSTEM.CD_PROFILE"),
    ("system.cd_Console", "SYSTEM.CD_CONSOLE"),
    ("system.cd_Sony", "SYSTEM.CD_SONY"),
    ("system.cd_2 Port Card", "SYSTEM.CD_2PORT"),
    ("system.cd_Archive Tape", "SYSTEM.CD_ARCHIVE"),
    ("system.cd_Modem A", "SYSTEM.CD_MODEMA"),
    ("system.cd_Parallel Cable", "SYSTEM.CD_PARALLEL"),
    ("system.cd_Priam Card", "SYSTEM.CD_PRIAMCARD"),
    ("system.cd_Priam Disk", "SYSTEM.CD_PRIAMDISK"),
    ("system.cd_Serial Cable", "SYSTEM.CD_SERIAL"),
    ("system.shell", "SYSTEM.SHELL"),
]
BOOT_TARGET = ("system.bt_Profile", "SYSTEM.BT_PROFILE")

# (file on the disk, build target, the library's name in the Intrinsic.Lib directory, mode).
# After a library is replaced, its segment locations and sizes and its units' data sizes
# in Intrinsic.Lib are rewritten from the new file (what IUManager's install does).
# WHOLE: the file we built replaces Apple's; it must have every entry point of Apple's file
# at the same address and every unit's data the same size. SEGMENTS: the file we built
# holds only the segments that are ours so far; their code replaces Apple's inside Apple's
# file (lisaobj.merge_library checks that the two are interchangeable). No library is in
# that state today.
WHOLE, SEGMENTS = "whole", "segments"
LIBRARIES = [
    ("iospaslib.obj", "IOSPASLIB", "IOSPASLIB.OBJ", WHOLE),
    ("Sys1Lib.Obj", "SYS1LIB", "SYS1LIB.OBJ", WHOLE),
]
DIRECTORY = "Intrinsic.Lib"

# Files left off the disk: LisaBug, for which Apple released no source.
LEFT_OUT = ["system.debug", "system.debug2"]

# (file on the disk, library name): Apple's libraries our programs are linked against
# until we build them ourselves; the toolchain needs each one's entry table. None today:
# the two libraries our programs use are ours.
APPLE_LIBRARIES = []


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


def check_unit_data_kept(name: str, old: bytes, new: bytes) -> None:
    """Every unit of the library being replaced must keep the size of its data.

    Code linked against the old file reaches a unit's variables by their offset from the
    top of that unit's data; a unit whose data has another size has them somewhere else.
    """
    try:
        was = {u.unit_name: u.global_size for u in lisaobj.parse(old).of_type(lisaobj.UnitBlock)}
        now = {u.unit_name: u.global_size for u in lisaobj.parse(new).of_type(lisaobj.UnitBlock)}
    except lisaobj.LisaObjError as err:
        raise lisafs.LisaFSError(f"{name}: {err}") from err
    differ = sorted(f"{lisaobj.name_text(n).rstrip()} ({'missing' if n not in now else now[n]}, was {size})"
                    for n, size in was.items() if now.get(n) != size)
    if differ:
        raise lisafs.LisaFSError(f"{name}: {len(differ)} units of the file on the disk are missing or have "
                                 f"data of another size in the new one: {' '.join(differ[:8])}")


def extract_libraries(image: bytes, out_dir: str, libraries=None) -> list:
    """Write each library and its entry table (<name>.entries) to out_dir; return the paths."""
    libraries = APPLE_LIBRARIES if libraries is None else libraries
    volume = lisafs.Volume(image)
    os.makedirs(out_dir, exist_ok=True)
    written = []
    for file_name, library in libraries:
        contents = volume.read_file(volume.find(file_name))
        try:
            table = lisaobj.link_table(lisaobj.parse(contents))
        except lisaobj.LisaObjError as err:
            raise lisafs.LisaFSError(f"{file_name}: {err}") from err
        obj_path = os.path.join(out_dir, file_name)
        table_path = os.path.join(out_dir, library + ".entries")
        with open(obj_path, "wb") as f:
            f.write(contents)
        with open(table_path, "w") as f:
            f.write(table)
        written += [obj_path, table_path]
    return written


def substitute(image: bytes, build_dir: str, substitutions=None, boot_target=BOOT_TARGET,
               libraries=None, directory=DIRECTORY, left_out=None):
    """Return (new image bytes, report rows). A row is (name, owner, old size, new size)."""
    substitutions = SUBSTITUTIONS if substitutions is None else substitutions
    libraries = LIBRARIES if libraries is None else libraries
    left_out = LEFT_OUT if left_out is None else left_out
    volume = lisafs.Volume(image)
    removed = []
    for name in left_out:
        entry = volume.find(name)
        volume.delete_file(entry)
        removed.append((entry.name, "left out", entry.size, 0))
    ours = {}
    updated = {}
    partly = {}
    for name, target, directory_name, mode in libraries:
        path = built_path(build_dir, name, target)
        if not os.path.isfile(path):
            raise lisafs.LisaFSError(f"{target} was not built: {path} is missing")
        with open(path, "rb") as f:
            contents = f.read()
        segments = None
        if mode == SEGMENTS:
            # The toolchain's table of the routines of our segments that are not entries:
            # where Apple's file has each one and where ours does.
            relink_path = path + ".relink"
            if not os.path.isfile(relink_path):
                raise lisafs.LisaFSError(f"{target} was not built: {relink_path} is missing")
            try:
                with open(relink_path) as f:
                    moved = lisaobj.parse_relink_table(f.read())
                contents, segments, relinked = lisaobj.merge_library(volume.read_file(volume.find(name)),
                                                                     contents, moved)
            except lisaobj.LisaObjError as err:
                raise lisafs.LisaFSError(f"cannot put our segments into {name}: {err}") from err
            segments = segments + [f"; {relinked} calls from Apple's segments relinked"] if relinked else segments
        old_dir = volume.find(directory)
        try:
            new_dir = lisaobj.install_library(volume.read_file(old_dir), contents, directory_name)
        except lisaobj.LisaObjError as err:
            raise lisafs.LisaFSError(f"cannot install {name} in {directory}: {err}") from err
        old = volume.find(name)
        check_entries_kept(name, volume.read_file(old), contents)
        check_unit_data_kept(name, volume.read_file(old), contents)
        new = volume.replace_file(old, contents)
        if segments is None:
            ours[old.fileid] = (old.size, new.size)
        else:
            partly[old.fileid] = (old.size, new.size, segments)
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
        elif entry.fileid in partly:
            old_size, new_size, segments = partly[entry.fileid]
            rows.append((f"{entry.name} (segments {' '.join(segments).replace(' ;', ';')})", "partly ours",
                         old_size, new_size))
        elif entry.fileid in updated:
            rows.append((entry.name, "updated", updated[entry.fileid][0], updated[entry.fileid][1]))
        else:
            rows.append((entry.name, "Apple's", entry.size, entry.size))
    return bytes(volume.image), rows + removed


def format_report(rows) -> str:
    lines = []
    for owner in ("ours", "partly ours", "updated", "left out", "Apple's"):
        group = [r for r in rows if r[1] == owner]
        if owner in ("left out", "partly ours") and not group:
            continue
        files = [r for r in group if r[2] is not None]   # the boot blocks are not a file
        size = sum(r[2] if owner == "left out" else r[3] for r in files)
        lines.append(f"{owner}: {len(files)} files, {size} bytes"
                     + (" (plus the boot blocks)" if len(files) != len(group) else ""))
        if owner == "left out":
            lines += [f"  {old:8d}  {name}" for name, _owner, old, _new in group]
        elif owner != "Apple's":
            for name, _owner, old, new in group:
                was = "" if old is None else f" (Apple's was {old})"
                lines.append(f"  {new:8d}  {name}{was}")
    return "\n".join(lines)


def cmd_libraries(reference: str, out_dir: str) -> None:
    with open(reference, "rb") as f:
        for path in extract_libraries(f.read(), out_dir):
            print(f"wrote {path}")


def cmd_image(reference: str, build_dir: str, out_path: str) -> None:
    if os.path.exists(out_path) and os.path.samefile(reference, out_path):
        raise lisafs.LisaFSError("refusing to overwrite the reference image")
    with open(reference, "rb") as f:
        image, rows = substitute(f.read(), build_dir)
    with open(out_path, "wb") as f:
        f.write(image)
    print(format_report(rows))
    print(f"wrote {out_path}")


def main(argv: list) -> int:
    commands = {"libraries": (cmd_libraries, 2), "image": (cmd_image, 3)}
    if len(argv) < 2 or argv[1] not in commands or len(argv) - 2 != commands[argv[1]][1]:
        print(__doc__, file=sys.stderr)
        return 2
    try:
        commands[argv[1]][0](*argv[2:])
    except (lisafs.LisaFSError, OSError) as err:
        print(f"build_disk: error: {err}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))

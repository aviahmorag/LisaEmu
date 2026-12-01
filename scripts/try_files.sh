#!/bin/sh
# Boot a copy of a disk with some files replaced, to find which file breaks a boot.
#
# usage: scripts/try_files.sh <image> <out-prefix> <name>=<path> ...
#
# <name> is the file's name on the disk, <path> the file to put there. Writes
# <out-prefix>.image and what scripts/boot.sh writes, then says whether the
# screen is the expected desktop. LISA_KEYS and the frame count (FRAMES) pass
# through to scripts/boot.sh.
[ $# -ge 3 ] || { sed -n '2,9p' "$0" >&2; exit 2; }
root=$(cd "$(dirname "$0")/.." && pwd)
img="$1"; out="$2"; shift 2
cp "$img" "$out.image" || exit 1
for kv in "$@"; do
  python3 "$root/scripts/lisafs.py" replace "$out.image" "${kv%%=*}" "${kv#*=}" "$out.tmp" || exit 1
  mv "$out.tmp" "$out.image" || exit 1
done
sh "$root/scripts/boot.sh" "$out.image" "$out" "${FRAMES:-6000}" || exit 1
python3 "$root/scripts/check_boot.py" screen "$out.ram"

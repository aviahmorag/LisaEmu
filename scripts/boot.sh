#!/bin/sh
# Boot a disk image headless to the Office System desktop and save screenshots.
#
# usage: scripts/boot.sh <image> <out-prefix> [frames]
#
# Writes <out-prefix>.ram (all of RAM), <out-prefix>.main.png and
# <out-prefix>.alt.png (the two screen pages), <out-prefix>.out/.log (the
# emulator's output) and <out-prefix>.blocks (disk blocks read, in order).
# The mouse script clicks Start in the Environments window. A disk that still
# has LisaBug stops in it twice; pass the keys that type `g` Return:
#   LISA_KEYS="300:6A,320:48,800:6A,820:48" scripts/boot.sh <image> <out-prefix>
[ $# -ge 2 ] || { sed -n '2,11p' "$0" >&2; exit 2; }
root=$(cd "$(dirname "$0")/.." && pwd)
img="$1"; out="$2"; frames="${3:-6000}"
LISA_DISKTRACE="$out.blocks" \
LISA_MOUSE="${LISA_MOUSE-1700:m118/143,1800:d,1806:u,1850:m321/80,1950:d,1956:u}" \
LISA_DUMP_RAM="$out.ram" \
"$root/build/lisaemu" --headless --image "$img" "$frames" > "$out.out" 2> "$out.log" || exit 1
python3 -I "$root/scripts/render_screen.py" "$out.ram" 1F8000 "$out.main.png" || exit 1
python3 -I "$root/scripts/render_screen.py" "$out.ram" 1F0000 "$out.alt.png" || exit 1

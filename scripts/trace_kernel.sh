#!/bin/sh
# Boot a disk that carries our kernel with a trace of the kernel routines it enters.
#
# usage: scripts/trace_kernel.sh <image> <out-prefix> [frames]
#
# Writes what scripts/boot.sh writes plus <out-prefix>.trace: the last routine
# entries and exceptions of the run, named from build/system/SYSTEM.OS/segments.map.
# KARGS=name,name records the stacked arguments of those routines (default
# SYSTEM_ERROR); LISA_LDRTRACE=1 also logs calls back into the boot loader.
[ $# -ge 2 ] || { sed -n '2,9p' "$0" >&2; exit 2; }
root=$(cd "$(dirname "$0")/.." && pwd)
LISA_KARGS="${KARGS:-SYSTEM_ERROR}" \
LISA_KMAP="$root/build/system/SYSTEM.OS/segments.map" \
LISA_KTRACE="$2.trace" \
sh "$root/scripts/boot.sh" "$1" "$2" "${3:-6000}" || exit 1
grep -n "final:\|PC is" "$2.out"
tail -40 "$2.trace"

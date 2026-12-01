#!/usr/bin/env python3
"""Compare the routines of one segment of an intrinsic library we built with Apple's,
by what they call.

usage: callseq.py <apple-library> <our-library> <apple-linkmap> <our-segments.map>
                  <segment> [-v] [<other-library> ...]

For every routine both link maps name in <segment> (routines of one name are paired in
address order), lists the calls it makes in order (a method dispatch `JSR (A5)` with its
slice and method number, a call by name, an intrinsic call by address when nothing names
it) and the bytes of arguments its return pops, and reports the routines where the two
differ. Entry names of <other-library> files (ones we built, such as iospaslib.obj) name
calls into them. Code that calls the same things in the same order with the same
argument size has the same structure; it says nothing about the arithmetic in between.

Example (after `LISAEMU_DUMP_SEGMENTS=1 make disk`, with Apple's Sys1Lib.Obj extracted
by scripts/lisafs.py):
  callseq.py Sys1Lib.apple build/system/SYS1LIB/Sys1Lib.Obj \\
      "Lisa_Source/LISA_OS/Linkmaps and Misc. 3.0/linkmap-sys1lib.TEXT.unix.txt" \\
      build/system/SYS1LIB/segments.map UT build/system/IOSPASLIB/iospaslib.obj
"""
import os
import re
import struct
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
import lisaobj  # noqa: E402

try:
    from capstone import Cs, CS_ARCH_M68K, CS_MODE_M68K_000
except ImportError:
    sys.exit("this tool needs the capstone disassembler: python3 -m pip install capstone")


def library(path):
    """(segment name -> (base address, code), segment name -> number, slot address -> entry name)."""
    with open(path, "rb") as f:
        obj = lisaobj.parse(f.read())
    code, current = {}, None
    for block in obj.blocks:
        if isinstance(block, lisaobj.ModuleName):
            current = lisaobj.name_text(block.segment_name).rstrip()
        elif isinstance(block, lisaobj.CodeBlock):
            code[current] = (block.addr, block.code)
    numbers = {lisaobj.name_text(s.seg_name).rstrip(): s.seg_number for s in obj.only(lisaobj.SegLocation).entries}
    slots = {e.loc: lisaobj.name_text(e.user_name).rstrip() for e in obj.of_type(lisaobj.EntryPoint)}
    return code, numbers, slots


def map_name(name):
    """Our linker name as Apple's link map would have it."""
    return name[:8] if name.startswith("%_CR") else name.split(".")[0].upper()[:8]


def calls(code, base, start, end, names, md):
    out, pops = [], None
    at = start
    while at < end:
        off = at - base - 8
        word = struct.unpack(">H", code[off:off + 2])[0]
        if (word & 0xF000) == 0xA000:           # intrinsic call word
            target = struct.unpack(">I", code[off:off + 4])[0] & 0xFFFFFF
            out.append(("call", names.get(target, f"${target:06X}").upper()[:8]))
            at += 4
            continue
        if word == 0x4E95:                      # JSR (A5): slice, method
            out.append(("method", code[off + 2], code[off + 3]))
            at += 4
            continue
        insns = list(md.disasm(code[off:off + 12], at, 1))
        if not insns:
            at += 2
            continue
        insn = insns[0]
        if insn.mnemonic == "jsr":
            m = re.search(r"\$([0-9a-f]+)\(pc\)", insn.op_str)
            if m:
                out.append(("call", names.get(int(m.group(1), 16), "$" + m.group(1)).upper()[:8]))
        if word == 0x4E5E:                      # UNLK A6: what follows pops the arguments
            w1, w2, w3 = struct.unpack(">HHH", code[off + 2:off + 8].ljust(6, b"\0"))
            if w1 == 0x4E75:
                pops = 0
            elif w1 == 0x2E9F:
                pops = 4
            elif w1 == 0x205F and w2 == 0xDEFC:
                pops = w3
            elif w1 == 0x205F and (w2 & 0xF1FF) == 0x504F:
                pops = ((w2 >> 9) & 7) or 8
            elif w1 == 0x205F and w2 == 0x4ED0:
                pops = 0
        at += insn.size
    return out, pops


def main(argv):
    args = [a for a in argv[1:] if a != "-v"]
    verbose = "-v" in argv
    if len(args) < 5:
        sys.exit(__doc__)
    apple_path, our_path, linkmap, our_map, segment = args[:5]
    apple_code, numbers, apple_slots = library(apple_path)
    our_code, our_numbers, our_slots = library(our_path)
    if segment not in apple_code or segment not in our_code:
        sys.exit(f"segment {segment} is not in both libraries")
    names_apple, names_ours = dict(apple_slots), dict(our_slots)
    for other in args[5:]:
        slots = library(other)[2]
        names_apple.update(slots)
        names_ours.update(slots)
    apple_routines, our_routines = [], []
    with open(linkmap, errors="replace") as f:
        for line in f:
            m = re.match(r"^(\S+)\s*: (\S+)\s+at ([0-9A-F]{8})", line)
            if m and m.group(1) in numbers:
                addr = numbers[m.group(1)] * 0x20000 + 8 + int(m.group(3), 16)
                names_apple.setdefault(addr, m.group(2))
                if m.group(1) == segment:
                    apple_routines.append((addr, m.group(2)))
    seg_of = {}
    with open(our_map) as f:
        for line in f:
            p = line.split()
            if p and p[0] == "SEG":
                seg_of[p[1]] = p[2]
            elif len(p) == 3 and p[0].isdigit():
                addr = our_numbers[seg_of[p[0]]] * 0x20000 + 8 + int(p[1], 16)
                names_ours.setdefault(addr, map_name(p[2]))
                if seg_of[p[0]] == segment:
                    our_routines.append((addr, map_name(p[2])))

    def paired(routines, end):
        routines.sort()
        seen, out = {}, {}
        for i, (addr, name) in enumerate(routines):
            k = seen.get(name, 0)
            seen[name] = k + 1
            out[(name, k)] = (addr, routines[i + 1][0] if i + 1 < len(routines) else end)
        return out

    apple_base, apple_bytes = apple_code[segment]
    our_base, our_bytes = our_code[segment]
    pa = paired(apple_routines, apple_base + 8 + len(apple_bytes))
    po = paired(our_routines, our_base + 8 + len(our_bytes))
    md = Cs(CS_ARCH_M68K, CS_MODE_M68K_000)
    same = different = 0
    unpaired = [f"{k[0]} ({'Apple only' if k in pa else 'ours only'})" for k in sorted(set(pa) ^ set(po))]
    for k in sorted(set(pa) & set(po), key=lambda k: pa[k][0]):
        ea = calls(apple_bytes, apple_base, *pa[k], names_apple, md)
        eo = calls(our_bytes, our_base, *po[k], names_ours, md)
        if ea == eo:
            same += 1
        else:
            different += 1
        if ea != eo or verbose:
            print(f"{k[0]:<9}#{k[1]} Apple {pa[k][1] - pa[k][0]:5d} bytes, ours {po[k][1] - po[k][0]:5d}: "
                  f"{'same calls, same pop' if ea == eo else 'DIFFERENT'}")
            if ea != eo:
                print(f"   Apple pops {ea[1]}: {ea[0]}")
                print(f"   ours  pops {eo[1]}: {eo[0]}")
    print(f"{segment}: {same} routines call the same things in the same order and pop the same arguments, "
          f"{different} differ, {len(unpaired)} unpaired {' '.join(unpaired)}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))

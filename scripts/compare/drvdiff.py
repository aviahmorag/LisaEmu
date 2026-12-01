#!/usr/bin/env python3
"""Per module of one of our single-segment targets (a driver, a loader): how many of
its instructions lie in a run of >= K normalized instructions that also occurs in
Apple's file. Assembly modules should be ~100%.

usage: drvdiff.py <build-log> <target> <our-object-file> <apple-object-file> [-v]

<build-log> is build/toolchain.log from `make disk`; <target> is the target's name in
it (e.g. SYSTEM.CD_PROFILE). Apple's file comes off the reference disk with
`scripts/lisafs.py extract`.
"""
import sys, struct, re
try:
    from capstone import *
except ImportError:
    sys.exit("this tool needs the capstone disassembler: python3 -m pip install capstone")
if len(sys.argv) < 5: sys.exit(__doc__)
md = Cs(CS_ARCH_M68K, CS_MODE_M68K_000); md.skipdata = True
ROOT = {'adda':'add','addq':'add','addi':'add','suba':'sub','subq':'sub','subi':'sub','cmpi':'cmp','cmpa':'cmp',
        'andi':'and','ori':'or','eori':'eor','moveq':'move.l','movea':'move'}
K = 4
def norm(i):
    m = i.mnemonic; o = i.op_str; tgt = None
    base, _, suf = m.partition('.')
    if (base.startswith('b') and base not in ('bset','bclr','btst','bchg')) or base.startswith('db'):
        mm = re.search(r'\$([0-9a-f]+)$', o)
        if mm: tgt = int(mm.group(1), 16); o = o[:mm.start()] + '@'
        if not base.startswith('db'): m = base
    else:
        if base == 'moveq': m = 'move.l'
        elif base in ROOT: m = ROOT[base] + ('.' + suf if suf else '')
    o = re.sub(r'\$[0-9a-f]+\(pc', 'T(pc', o)
    o = re.sub(r'\$0\((a[0-7])\)', r'(\1)', o)
    o = re.sub(r'(\$[0-9a-f]+)\.[wl]\b', r'\1', o)
    if base in ('jsr','jmp','lea','pea'): o = re.sub(r'\$[0-9a-f]+\(a5\)', 'T(a5)', o); o = re.sub(r'^\$[0-9a-f]+$', 'T(pc)', o)
    return m + ' ' + o, tgt
def stream(code, base):
    ins = list(md.disasm(code, base))
    at = {i.address: n for n, i in enumerate(ins)}
    out = []
    for n, i in enumerate(ins):
        t, tgt = norm(i)
        if tgt is not None: t = t.replace('@', '%+d' % (at[tgt] - n) if tgt in at else 'EXT')
        out.append((i.address, t, i.mnemonic + ' ' + i.op_str))
    return out
def apple_code(path):
    """(load offset, bytes) of each CodeBlock of an object file."""
    d = open(path, 'rb').read(); out = []; i = 0
    while i + 4 <= len(d):
        t = d[i]; sz = struct.unpack('>I', d[i:i+4])[0] & 0xFFFFFF
        if sz == 0: break
        if t == 0x85: out.append((struct.unpack('>I', d[i+4:i+8])[0], d[i+8:i+sz]))
        i += sz
    return out
log, target, ours_path, apple_path = sys.argv[1:5]; verbose = '-v' in sys.argv
mods = []; grab = False
for l in open(log, errors='replace'):
    if l.startswith('=== COMPILE TARGET') : grab = l.rstrip().endswith(': ' + target + ' ===')
    m = re.match(r'\s+\$([0-9A-F]+)-\$([0-9A-F]+) \(.*\) (\S+)$', l)
    if grab and m: mods.append((int(m.group(1), 16), int(m.group(2), 16) + 1, m.group(3).split('/')[-1].split('.')[0]))
ours = b''.join(code for _, code in apple_code(ours_path))
apple = []
for base, code in apple_code(apple_path): apple += stream(code, base)
index = set(tuple(x[1] for x in apple[n:n+K]) for n in range(len(apple) - K + 1))
alen = sum(len(c) for _, c in apple_code(apple_path))
print(f"{target}: ours {len(ours)} bytes, Apple's {alen} bytes")
for lo, hi, name in mods:
    s = stream(ours[lo:hi], lo); cov = [False] * len(s)
    for n in range(len(s) - K + 1):
        if tuple(x[1] for x in s[n:n+K]) in index:
            for k in range(K): cov[n+k] = True
    pct = 100.0 * sum(cov) / max(1, len(s))
    print(f"  {name:28s} ${lo:04X}-${hi:04X} {sum(cov):5d}/{len(s):5d} instructions matched ({pct:.0f}%)")
    if verbose:
        for n, c in enumerate(cov):
            if not c: print(f"      {s[n][0]:04X}: {s[n][2]}")

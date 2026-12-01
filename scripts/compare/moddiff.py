#!/usr/bin/env python3
"""Per compiled module: how many of its instructions lie in a run of K normalized
instructions that one of Apple's object files also has.

usage: moddiff.py <apple-object-file> <module.bin>... [-v]

The module files are written by the toolchain when LISAEMU_DUMP_MODULES=<dir> is set
(`LISAEMU_DUMP_MODULES=<dir> make disk`).
"""
import sys, struct, re
try:
    from capstone import *
except ImportError:
    sys.exit("this tool needs the capstone disassembler: python3 -m pip install capstone")
if len(sys.argv) < 3: sys.exit(__doc__)
md = Cs(CS_ARCH_M68K, CS_MODE_M68K_000); md.skipdata = True
K=4
def norm(i):
    m=i.mnemonic; o=i.op_str
    o=re.sub(r'\$[0-9a-f]+\(pc','T(pc',o)
    if m.startswith(('jsr','jmp','pea','lea')): o=re.sub(r'^\$[0-9a-f]+(\.l)?','T(pc)',o)
    if m.startswith('b') and m[:4] not in ('bset','bclr','btst','bchg') or m.startswith('db'):
        o=re.sub(r'\$[0-9a-f]+$','@',o); m=m.split('.')[0]
    return m+' '+o
def stream(code):
    out=[]; off=0
    while off+2<=len(code):
        w=struct.unpack(">H",code[off:off+2])[0]
        if (w&0xF000)==0xA000 and (w>>8)&0xF in (0,4,0xC):
            out.append((off,{0:'jsr',4:'jmp',0xC:'pea.l'}[(w>>8)&0xF]+' T(pc)')); off+=4; continue
        ins=list(md.disasm(code[off:off+12],off,1))
        if not ins: out.append((off,'dc')); off+=2; continue
        out.append((off,norm(ins[0]))); off+=ins[0].size
    return out
d=open(sys.argv[1],'rb').read(); apple=[]; i=0
while i+4<=len(d):
    t=d[i]; sz=struct.unpack('>I',d[i:i+4])[0]&0xFFFFFF
    if sz==0: break
    if t==0x85: apple+=stream(d[i+8:i+sz])
    i+=sz
index=set(tuple(x[1] for x in apple[n:n+K]) for n in range(len(apple)-K+1))
verbose='-v' in sys.argv
for p in sys.argv[2:]:
    if p=='-v': continue
    s=stream(open(p,'rb').read()); cov=[False]*len(s)
    for n in range(len(s)-K+1):
        if tuple(x[1] for x in s[n:n+K]) in index:
            for k in range(K): cov[n+k]=True
    print(f"{p.split('/')[-1]:60s} {sum(cov):5d}/{len(s):5d}")
    if verbose:
        for n,c in enumerate(cov):
            if not c: print(f"      {s[n][0]:04X}: {s[n][1]}")

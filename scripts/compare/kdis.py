#!/usr/bin/env python3
"""Disassemble one routine of our kernel by its name in the link map.

usage: kdis.py NAME [maxbytes]

Reads build/system/SYSTEM.OS/segments.map and segNN.bin; the segment dumps
are written when the disk is built with LISAEMU_DUMP_SEGMENTS=1 (`LISAEMU_DUMP_SEGMENTS=1 make disk`).
"""
import os, sys
try:
    from capstone import *
except ImportError:
    sys.exit("this tool needs the capstone disassembler: python3 -m pip install capstone")
if len(sys.argv) < 2: sys.exit(__doc__)
name=sys.argv[1].lower()
D=os.path.join(os.path.dirname(os.path.abspath(__file__)),'..','..','build','system','SYSTEM.OS','')
syms=[]
for l in open(D+'segments.map'):
    p=l.split()
    if len(p)==3 and p[0].isdigit():
        try: syms.append((int(p[0]),int(p[1],16),p[2]))
        except ValueError: pass
jt={}
for l in open(D+'segments.map'):
    p=l.split()
    if p and p[0]=='JT' : jt[int(p[1])]=(int(p[2]),int(p[3],16))
allby={(s_,o):n for s_,o,n in syms}
hit=[s for s in syms if s[2].lower()==name]
if not hit: sys.exit('no symbol '+name)
md=Cs(CS_ARCH_M68K,CS_MODE_M68K_000); md.skipdata=True
for seg,off,nm in hit:
    nxt=min([o for s,o,n in syms if s==seg and o>off],default=None)
    d=open(D+'seg%02d.bin'%seg,'rb').read()
    end=nxt if nxt else len(d)
    if len(sys.argv)>2: end=min(end,off+int(sys.argv[2],0))
    by={o:n for s,o,n in syms if s==seg}
    print(f'== {nm} seg {seg} ${off:X}..${end:X} runtime ${(16+seg)*0x20000+8+off:X}')
    for i in md.disasm(d[off:end],off):
        t=''
        if i.mnemonic in('jsr','bsr','jmp','lea','pea') and '(pc)' in i.op_str:
            try:
                a=int(i.op_str.split('(')[0].replace('$','0x'),16)
                t='  ; '+by.get(a,'')
            except: pass
        if '(a5)' in i.op_str and i.mnemonic in('jsr','jmp','lea','pea'):
            try:
                a=int(i.op_str.split('(')[0].replace('$','0x'),16)
                if a>=0x324 and (a-0x324)%6==0: t='  ; '+allby.get(jt.get((a-0x324)//6),'?')
            except: pass
        print(f'{i.address:04X} {i.bytes.hex():<16} {i.mnemonic} {i.op_str}{t}')

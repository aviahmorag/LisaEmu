#!/usr/bin/env python3
"""Disassemble a segment of an intrinsic library (object file), from an entry point
or a code offset.

usage: libdis.py <library> [<segment> [entry|hexoffset] [count]]

With only the library, lists its segments. Addresses are code offsets; in memory the
code is at the segment's base + 8 + offset.
"""
import sys,struct
try:
    from capstone import *
except ImportError:
    sys.exit("this tool needs the capstone disassembler: python3 -m pip install capstone")
if len(sys.argv) < 2: sys.exit(__doc__)
def blocks(d):
    o=0
    while o+4<=len(d):
        w=struct.unpack(">I",d[o:o+4])[0]
        t=w>>24; n=w&0xFFFFFF
        if t==0: yield o,0,b''; return
        if n<4: yield o,t,None; return
        yield o,t,d[o+4:o+n]
        o+=n
d=open(sys.argv[1],'rb').read()
segs={}; ents={}; seg=None
for o,t,b in blocks(d):
    if t==0x80: seg=b[8:16].decode().strip()
    elif t==0x82: ents.setdefault(seg,{})[b[0:8].decode().strip()]=struct.unpack(">I",b[16:20])[0]
    elif t in(0x85,): segs[seg]=(struct.unpack(">I",b[:4])[0],b[4:])
def load(): return segs,ents
if __name__=="__main__":
    if len(sys.argv)<3 or sys.argv[2] not in segs:
        sys.exit("segments: "+", ".join(repr(n) for n in segs))
    name=sys.argv[2]; base,code=segs[name]
    md=Cs(CS_ARCH_M68K,CS_MODE_M68K_000)
    allents={a:n for s in ents.values() for n,a in s.items()}
    start=0
    if len(sys.argv)>3:
        a=sys.argv[3]
        if a in ents[name]:
            slot=ents[name][a]-base-8
            start=slot+2+struct.unpack(">h",code[slot+2:slot+4])[0]
        else: start=int(a,16)
    n=int(sys.argv[4]) if len(sys.argv)>4 else 60
    off=start
    for _ in range(n):
        w=struct.unpack(">H",code[off:off+2])[0]
        if (w&0xF000)==0xA000:
            tgt=struct.unpack(">I",code[off:off+4])[0]&0xFFFFFF
            print(f"{off:05x}: {code[off:off+4].hex():<20} IU{ {0:'JSR',4:'JMP',0xC:'PEA'}.get((w>>8)&0xF,'?%x'%((w>>8)&0xF))} ${tgt:06x} {allents.get(tgt,'')}"); off+=4; continue
        ins=list(md.disasm(code[off:off+12],off,1))
        if not ins: print(f"{off:05x}: dc.w ${w:04x}"); off+=2; continue
        i=ins[0]; print(f"{off:05x}: {code[off:off+i.size].hex():<20} {i.mnemonic} {i.op_str}"); off+=i.size

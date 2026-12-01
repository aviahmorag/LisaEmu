#!/usr/bin/env python3
"""Disassemble code that calls intrinsic units: the $Axxx words the loader patches
are shown as such instead of as invalid instructions.

usage: iudis.py <file> <start> <end>     (hex offsets)
"""
import sys,struct
try:
    from capstone import *
except ImportError:
    sys.exit("this tool needs the capstone disassembler: python3 -m pip install capstone")
if len(sys.argv) != 4: sys.exit(__doc__)
code=open(sys.argv[1],'rb').read(); off=int(sys.argv[2],16); end=int(sys.argv[3],16)
md=Cs(CS_ARCH_M68K,CS_MODE_M68K_000)
while off<end:
    w=struct.unpack(">H",code[off:off+2])[0]
    if (w&0xF000)==0xA000:
        tgt=struct.unpack(">I",code[off:off+4])[0]&0xFFFFFF
        print(f"{off:05x}: {code[off:off+4].hex():<20} IU{ {0:'JSR',4:'JMP',0xC:'PEA'}.get((w>>8)&0xF,'?%x'%((w>>8)&0xF))} ${tgt:06x}"); off+=4; continue
    ins=list(md.disasm(code[off:off+12],off,1))
    if not ins: print(f"{off:05x}: dc.w ${w:04x}"); off+=2; continue
    i=ins[0]; print(f"{off:05x}: {code[off:off+i.size].hex():<20} {i.mnemonic} {i.op_str}"); off+=i.size

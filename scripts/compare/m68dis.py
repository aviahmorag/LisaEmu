#!/usr/bin/env python3
"""Disassemble 68000 code from a binary file.

usage: m68dis.py <file> <start> [end] [base]     (offsets as 0x... or decimal; base = address of offset 0)
"""
import sys
try:
    from capstone import *
except ImportError:
    sys.exit("this tool needs the capstone disassembler: python3 -m pip install capstone")
if len(sys.argv) < 3: sys.exit(__doc__)
data=open(sys.argv[1],'rb').read()
start=int(sys.argv[2],0); end=int(sys.argv[3],0) if len(sys.argv)>3 else len(data)
base=int(sys.argv[4],0) if len(sys.argv)>4 else 0
md=Cs(CS_ARCH_M68K,CS_MODE_M68K_000)
off=start
while off<end:
    ins=list(md.disasm(data[off:off+12],off+base,1))
    if not ins:
        print(f"{off+base:06x}: dc.w ${data[off]:02x}{data[off+1]:02x}"); off+=2; continue
    i=ins[0]
    print(f"{i.address:06x}: {data[off:off+i.size].hex():<20} {i.mnemonic} {i.op_str}")
    off+=i.size

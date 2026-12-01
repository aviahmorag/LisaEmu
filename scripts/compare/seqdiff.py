#!/usr/bin/env python3
"""Aligned diff of two instruction streams: a range of our code against all the code
in one of Apple's object files.

usage: seqdiff.py <our-code.bin> <lo> <hi> <apple-object-file>     (lo, hi in hex)
"""
import sys, struct, re, difflib
try:
    from capstone import *
except ImportError:
    sys.exit("this tool needs the capstone disassembler: python3 -m pip install capstone")
if len(sys.argv) != 5: sys.exit(__doc__)
md = Cs(CS_ARCH_M68K, CS_MODE_M68K_000); md.skipdata = True
def text(i):
    s = i.mnemonic + ' ' + i.op_str
    s = re.sub(r'\$[0-9a-f]+\(pc', 'T(pc', s)
    if i.mnemonic.split('.')[0] in ('bra','bsr','beq','bne','bcs','bcc','bgt','blt','bge','ble','bhi','bls','bpl','bmi','bvc','bvs','jsr','jmp','dbra','dbf') or i.mnemonic.startswith('db'):
        s = re.sub(r'\$[0-9a-f]+$', 'L', s)
    return s
ours = open(sys.argv[1], 'rb').read()[int(sys.argv[2], 16):int(sys.argv[3], 16)]
d = open(sys.argv[4], 'rb').read(); i = 0; apple = b''
while i + 4 <= len(d):
    sz = struct.unpack('>I', d[i:i+4])[0] & 0xFFFFFF
    if sz == 0: break
    if d[i] == 0x85: apple += d[i+8:i+sz]
    i += sz
a = list(md.disasm(ours, 0)); b = list(md.disasm(apple, 0))
ta = [text(x) for x in a]; tb = [text(x) for x in b]
sm = difflib.SequenceMatcher(None, ta, tb, autojunk=False)
for tag, i1, i2, j1, j2 in sm.get_opcodes():
    if tag == 'equal': continue
    sa = sum(len(x.bytes) for x in a[i1:i2]); sb = sum(len(x.bytes) for x in b[j1:j2])
    print(f"@ours ${a[i1].address if i1 < len(a) else 0:04X} ({sa} bytes) vs Apple ${b[j1].address if j1 < len(b) else 0:04X} ({sb} bytes)")
    for x in ta[i1:i2][:6]: print("   - " + x)
    for x in tb[j1:j2][:6]: print("   + " + x)

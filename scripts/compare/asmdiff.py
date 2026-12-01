#!/usr/bin/env python3
"""Compare each routine of our kernel with Apple's system.os: find where Apple has
the same instruction prefix and report the first instruction that differs.
Assembly routines should match to their end.

usage: asmdiff.py <Apple's system.os> [min_prefix]

Apple's file comes off the reference disk: `scripts/lisafs.py extract <image> system.os <out>`.
Ours is read from build/system/SYSTEM.OS (segments.map and segNN.bin, written by
`LISAEMU_DUMP_SEGMENTS=1 make disk`).
"""
import os, sys, struct, re
try:
    from capstone import *
except ImportError:
    sys.exit("this tool needs the capstone disassembler: python3 -m pip install capstone")
if len(sys.argv) < 2: sys.exit(__doc__)
D=os.path.join(os.path.dirname(os.path.abspath(__file__)),'..','..','build','system','SYSTEM.OS','')
md=Cs(CS_ARCH_M68K,CS_MODE_M68K_000); md.skipdata=True
ROOT={'adda':'add','addq':'add','addi':'add','suba':'sub','subq':'sub','subi':'sub','cmpi':'cmp','cmpa':'cmp',
      'andi':'and','ori':'or','eori':'eor','moveq':'move.l','movea':'move'}
def norm(i):
    """(text, branch target or None): encodings that mean the same compare equal."""
    m=i.mnemonic; o=i.op_str; tgt=None
    base,_,suf=m.partition('.')
    if (base.startswith('b') and base not in('bset','bclr','btst','bchg')) or base.startswith('db'):
        mm=re.search(r'\$([0-9a-f]+)$',o)
        if mm: tgt=int(mm.group(1),16); o=o[:mm.start()]+'@'
        if not base.startswith('db'): m=base
    else:
        if base=='moveq': m='move.l'
        elif base in ROOT: m=ROOT[base]+('.'+suf if suf else '')
    o=re.sub(r'\$[0-9a-f]+\(pc','T(pc',o)
    o=re.sub(r'\$0\((a[0-7])\)',r'(\1)',o)
    if base=='move' and o.startswith('#$0, '): m='clr'+('.'+suf if suf else ''); o=o[5:]
    o=re.sub(r'(\$[0-9a-f]+)\.[wl]\b',r'\1',o)
    if base in('jsr','jmp','lea','pea'): o=re.sub(r'\$[0-9a-f]+\(a5\)','T(a5)',o)
    return m+' '+o, tgt
def stream(code,base):
    ins=list(md.disasm(code,base))
    at={i.address:n for n,i in enumerate(ins)}
    out=[]
    for n,i in enumerate(ins):
        t,tgt=norm(i)
        if tgt is not None: t=t.replace('@','%+d'%(at[tgt]-n) if tgt in at else 'EXT')
        if t=='bra +1': t='nop '
        out.append((i.address,t,i.mnemonic+' '+i.op_str))
    return out
d=open(sys.argv[1],'rb').read()
apple=[]; i=0
while i<len(d):
    t=d[i]; sz=struct.unpack('>I',d[i:i+4])[0]&0xFFFFFF
    if sz==0: break
    if t==0x85: apple+=stream(d[i+8:i+sz],struct.unpack('>I',d[i+4:i+8])[0])
    i+=sz
index={}
K=4
for n in range(len(apple)-K):
    index.setdefault(tuple(x[1] for x in apple[n:n+K]),[]).append(n)
def same(a,b):
    if a==b: return True
    # a branch out of our routine: Apple's target cannot be named, accept any
    return a.endswith(' EXT') and a.split(' ')[0]==b.split(' ')[0]
syms=[]
for l in open(D+'segments.map'):
    p=l.split()
    if len(p)==3 and p[0].isdigit(): syms.append((int(p[0]),int(p[1],16),p[2]))
minp=int(sys.argv[2]) if len(sys.argv)>2 else 6
segs={}
for seg,off,nm in sorted(syms):
    if seg not in segs: segs[seg]=open(D+'seg%02d.bin'%seg,'rb').read()
    nxt=min([o for s,o,n in syms if s==seg and o>off],default=len(segs[seg]))
    ours=stream(segs[seg][off:nxt],off)
    if len(ours)<K:
        if not ours or not ours[0][1].startswith('link'): print(f'SHORT {nm} seg {seg}: '+' ; '.join(x[2] for x in ours))
        continue
    best=(-1,None)
    cands=index.get(tuple(x[1] for x in ours[:K]),[])
    if not cands and any(x[1].endswith(' EXT') for x in ours[:K]):
        cands=[n for n in range(len(apple)-K) if all(same(ours[j][1],apple[n+j][1]) for j in range(K))]
    for n in cands:
        k=0
        while k<len(ours) and n+k<len(apple) and same(ours[k][1],apple[n+k][1]): k+=1
        if k>best[0]: best=(k,n)
    k,n=best
    if k<minp:
        if not ours[0][1].startswith('link'):
            print(f'NONE {nm} seg {seg} ({len(ours)} insns, best prefix {k}): '+' ; '.join(x[2] for x in ours[:max(k,0)+2]))
        continue
    if k==len(ours): print(f'OK   {nm} ({k} insns)'); continue
    print(f'DIFF {nm} seg {seg}: {k}/{len(ours)} match; ours ${ours[k][0]:X}: {ours[k][2]}   apple ${apple[n+k][0]:X}: {apple[n+k][2]}')

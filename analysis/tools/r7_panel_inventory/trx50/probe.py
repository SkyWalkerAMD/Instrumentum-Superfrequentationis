import hashlib
import re
import struct
import sys
import zipfile
from pathlib import Path

import capstone as cs
import pefile

ROOT = Path(__file__).resolve().parents[4]
Z = zipfile.ZipFile(ROOT / 'dist/octool-linux.zip')
ELF = Z.read('octool-linux/octool')
PE = (ROOT.parent / 'octool-windows/Tool.exe').read_bytes()
syms, sym_by_va, segs = {}, {}, []
ph, sh = struct.unpack_from('<QQ', ELF, 32)
phs, phn, shs, shn, shstr = struct.unpack_from('<HHHHH', ELF, 54)
def astr(data, offset):
    return data[offset:data.index(0,offset)].decode('utf-8', errors='replace')
secs = [struct.unpack_from('<IIQQQQIIQQ', ELF, sh+shs*i) for i in range(shn)]
for s in secs:
    if s[1] != 2: continue
    strings = secs[s[6]][4]
    for i in range(s[5]//s[9]):
        name_off, inf, _, _, addr, size = struct.unpack_from('<IBBHQQ', ELF, s[4]+s[9]*i)
        if not addr: continue
        name = astr(ELF, strings+name_off)
        if (inf & 15) != 2 and 'tr5_mb' not in name: continue
        syms[name] = (addr, size)
        if name: sym_by_va[addr] = name
for i in range(phn):
    kind, _, off, va, _, size, _, _ = struct.unpack_from('<II6Q',ELF,ph+phs*i)
    if kind == 1: segs.append((va, size, off))
pe = pefile.PE(data=PE, fast_load=True)
pe.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY['IMAGE_DIRECTORY_ENTRY_IMPORT'],pefile.DIRECTORY_ENTRY['IMAGE_DIRECTORY_ENTRY_EXCEPTION']])
pe_base = pe.OPTIONAL_HEADER.ImageBase
pe_segs = [(s.VirtualAddress,s.SizeOfRawData,s.PointerToRawData) for s in pe.sections]
pefuncs = {x.struct.BeginAddress: x.struct.EndAddress for x in pe.DIRECTORY_ENTRY_EXCEPTION}
dllimports = {i.address-pe_base:i.name.decode() for d in pe.DIRECTORY_ENTRY_IMPORT for i in d.imports if i.name}
def read(kind,addr,n):
    table,data = (segs,ELF) if kind=='elf' else (pe_segs,PE)
    for va, sz, of in table:
        if va<=addr and addr+n<=va+sz:
            return data[of+addr-va:of+addr-va+n]
    raise ValueError(f'{kind} {addr:x} {n}')
def literal(kind,addr):
    try:
        buf = read(kind,addr,128).split(b'\0',1)[0]
        return buf.decode() if buf and all(32<=x<127 for x in buf) else None
    except ValueError: return None
D = cs.Cs(cs.CS_ARCH_X86, cs.CS_MODE_64)
D.detail=True
def decode(kind, addr, size=None):
    if size is None: size=pefuncs[addr]-addr if kind=='pe' else syms[sym_by_va[addr]][1]
    op=list(D.disasm(read(kind,addr,size),addr))
    assert sum(x.size for x in op)==size, (kind,hex(addr),size)
    return op
def rip(i):
    return next((i.address+i.size+o.mem.disp for o in i.operands if o.type==cs.x86.X86_OP_MEM and o.mem.base==cs.x86.X86_REG_RIP),None)
def dest(i):
    if i.operands[0].type==cs.x86.X86_OP_IMM: return i.operands[0].imm
def annotate(kind,i):
    ref=rip(i)
    s=literal(kind,ref) if ref and i.mnemonic=='lea' else None
    if i.mnemonic in ('call','jmp'):
        target=dest(i)
        if kind=='elf' and target in sym_by_va:s=sym_by_va[target]
        if kind=='pe' and ref in dllimports:s=dllimports[ref]
    return f'{i.address:x}  {i.mnemonic} {i.op_str}'+(f'  {s}' if s else '')
if __name__=='__main__':
    if len(sys.argv)==1:
        for name,(a,s) in sorted(syms.items(), key=lambda c:c[1]):
            if 'tr5_mb' in name and '.cold' not in name:print(hex(a),hex(s),name)
    else:
        kind=sys.argv[1]
        addr=int(sys.argv[2],16)
        size = int(sys.argv[3],16) if len(sys.argv)>3 and sys.argv[3]!='auto' else None
        for i in decode(kind,addr,size):
            print(annotate(kind,i))

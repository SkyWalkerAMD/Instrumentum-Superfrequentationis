from pathlib import Path
import pefile
from capstone import Cs,CS_ARCH_X86,CS_MODE_64
from capstone.x86 import X86_OP_MEM,X86_REG_RIP
from functools import cached_property
import struct
class PEFile:
    def __init__(self):
        self.path=Path('../octool-windows/Tool.exe')
        self.raw=self.path.read_bytes()
        self.pe=pefile.PE(data=self.raw,fast_load=True)
        self.pe.parse_data_directories(directories=[1,3])
        self.base=self.pe.OPTIONAL_HEADER.ImageBase
        self.spans={s.struct.BeginAddress:s.struct.EndAddress-s.struct.BeginAddress for s in self.pe.DIRECTORY_ENTRY_EXCEPTION}
        self.iat={x.address-self.base:x.name.decode() for m in self.pe.DIRECTORY_ENTRY_IMPORT for x in m.imports if x.name}
        self.md=Cs(CS_ARCH_X86,CS_MODE_64);self.md.detail=True
    def read(self,rva,size):
        return self.pe.get_data(rva,size)
    def ins(self,rva,size=None):
        return list(self.md.disasm(self.read(rva,size or self.spans[rva]),rva))
    def calls(self,rva):
        ids={}
        for i in self.ins(rva):
            if i.mnemonic not in ('call','jmp') or i.operands[0].type!=X86_OP_MEM:continue
            o=i.operands[0].mem
            if o.base==X86_REG_RIP:
                a=i.address+i.size+o.disp;ids[a]=self.iat.get(a,'?')
        return ids
if __name__=='__main__':
    p=PEFile()
    for s in (0xd5c8e0,0xd5bec0,0xd62230,0xd61890):
        print(hex(s),p.calls(s))
    for needle in (b'w790_mb\0refresh',b'w790_vrm_module\0refresh',b'w790_mb\0',b'w790_vrm_module\0'):
        start=0;ts=[]
        while (k:=p.raw.find(needle,start))>=0:
            start=k+len(needle);ts.append((hex(p.pe.get_rva_from_offset(k)),p.raw[k:k+90]))
        print(needle,ts)

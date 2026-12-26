"""Read the two fixed OEM images without loading either executable."""
import hashlib
from pathlib import Path
import struct
import zipfile

from capstone import Cs, CS_ARCH_X86, CS_MODE_64
from capstone.x86 import X86_OP_IMM, X86_OP_MEM, X86_REG_RIP


ROOT = Path(__file__).resolve().parents[4]
SHA = {"elf": "44598dc8177050599afcc46f6355504161f942330d7917d1aaa010d864aaff10",
       "pe": "04a6a6043b9b653737a3e7030ded0cd3f67289575f6959ef8096b0b1a2a1c609"}


def digest(blob):
    return hashlib.sha256(blob).hexdigest()


class Image:
    def __init__(self, kind):
        self.kind = kind
        self.ranges = []
        self.symbols = {}
        self.names = {}
        self.decoder = Cs(CS_ARCH_X86, CS_MODE_64)
        self.decoder.detail = True
        if kind == "elf":
            with zipfile.ZipFile(ROOT / "dist/octool-linux.zip") as archive:
                self.blob = archive.read("octool-linux/octool")
            self.parse_elf()
        elif kind == "pe":
            self.blob = (ROOT.parent / "octool-windows/Tool.exe").read_bytes()
            self.parse_pe()
        else:
            raise ValueError(kind)
        assert digest(self.blob) == SHA[kind], f"Different {kind} input"

    def parse_elf(self):
        blob = self.blob
        assert blob[:6] == b'\x7fELF\x02\x01'
        self.base = 0
        phoff = struct.unpack_from('<Q', blob, 32)[0]
        phlen, phnum = struct.unpack_from('<HH', blob, 54)
        for i in range(phnum):
            kind, _, offset, start, _, size, _, _ = struct.unpack_from('<II6Q',blob, phoff+i*phlen)
            if kind == 1:
                self.ranges.append((start, offset, size))
        shoff = struct.unpack_from('<Q', blob, 40)[0]
        shlen, shnum = struct.unpack_from('<HH', blob, 58)
        sections = [struct.unpack_from('<IIQQQQIIQQ', blob, shoff+i*shlen) for i in range(shnum)]
        symtab, = [s for s in sections if s[1] == 2]
        names = sections[symtab[6]][4]
        for entry in range(symtab[4], symtab[4]+symtab[5], symtab[9]):
            name, _, _, _, address, size = struct.unpack_from('<IBBHQQ',blob,entry)
            if address and name:
                pos = names+name
                text = blob[pos:blob.index(0,pos)].decode('utf-8','replace')
                self.symbols[text] = (address, size)
                self.names.setdefault(address, []).append(text)

    def parse_pe(self):
        blob = self.blob
        offset = struct.unpack_from('<I',blob,60)[0]
        machine, count = struct.unpack_from('<HH',blob,offset+4)
        assert blob[offset:offset+4] == b'PE\x00\x00' and machine == 0x8664
        optlen = struct.unpack_from('<H',blob,offset+20)[0]
        opt = offset+24
        self.base = struct.unpack_from('<Q',blob,opt+24)[0]
        for i in range(count):
            _, addr, size, ptr = struct.unpack_from('<4I',blob,opt+optlen+40*i+8)
            self.ranges.append((addr,ptr,size))
        pdata, length=struct.unpack_from('<II',blob,opt+112+3*8)
        self.runtime_funcs={a:(b-a) for a,b,_ in struct.iter_unpack('<3I',self.read(pdata,length))}

    def ptr(self, rva, size=1):
        for start, offset, length in self.ranges:
            delta = rva-start
            if 0 <= delta and delta+size <= length:
                return offset+delta
        raise ValueError(f'{self.kind} RVA {rva:#x}/{size} is outside file-backed sections')

    def rva(self, offset):
        for start, begin, length in self.ranges:
            if begin <= offset < begin+length:
                return start+offset-begin
        raise ValueError(f'{self.kind} file offset {offset:#x} outside sections')

    def read(self, rva, size):
        p = self.ptr(rva,size)
        return self.blob[p:p+size]

    def dis(self, rva, size):
        return list(self.decoder.disasm(self.read(rva,size), rva))

    def literal(self, rva):
        try:
            pos=self.ptr(rva)
            end=self.blob.index(0,pos,pos+1024)
            value=self.blob[pos:end].decode('utf-8')
            if value and all(c.isprintable() or c in '\t\r\n' for c in value):
                return value
        except (ValueError,UnicodeError):
            pass
        return None

    def notes(self, ins):
        if ins.mnemonic in ('call','jmp') and ins.operands[0].type == X86_OP_IMM:
            return self.names.get(ins.operands[0].imm, [''])[0]
        if ins.mnemonic == 'lea' and ins.operands[-1].type == X86_OP_MEM and ins.operands[-1].mem.base == X86_REG_RIP:
            rva = ins.address+ins.size+ins.operands[-1].mem.disp
            return self.literal(rva) or ''
        return ''


if __name__ == '__main__':
    import sys
    image=Image(sys.argv[1]); start,end=map(lambda x:int(x,16),sys.argv[2:4]); mode=sys.argv[4:] or ['all']
    for ins in image.dis(start,end-start):
        note=image.notes(ins)
        if mode[0]=='all' or (mode[0]=='calls' and ins.mnemonic in ('call','jmp')) or (mode[0]=='lits' and ins.mnemonic=='lea' and note):
            print(f'{ins.address:#x} {ins.mnemonic} {ins.op_str} {note}')

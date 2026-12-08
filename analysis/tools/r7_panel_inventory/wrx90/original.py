"""Read-only helpers for the pinned original ELF and PE; all addresses are RVAs."""
from collections import defaultdict
import hashlib
import struct
from pathlib import Path
from zipfile import ZipFile

from capstone import Cs, CS_ARCH_X86, CS_MODE_64
from capstone.x86_const import X86_OP_IMM, X86_OP_MEM, X86_REG_RIP

ROOT = Path(__file__).resolve().parents[4]
SCRATCH = Path(__file__).resolve().parent
LINUX_MEMBER = "octool-linux/octool"
LINUX_SHA = "44598dc8177050599afcc46f6355504161f942330d7917d1aaa010d864aaff10"
PE_SHA = "04a6a6043b9b653737a3e7030ded0cd3f67289575f6959ef8096b0b1a2a1c609"


def digest(data):
    return hashlib.sha256(data).hexdigest()


class Image:
    def __init__(self, windows=False):
        self.windows = windows
        self.symbols = defaultdict(list)
        self.imports = {}
        self.sections = []
        self.base = 0
        if windows:
            import pefile
            self.data = (ROOT.parent / "octool-windows/Tool.exe").read_bytes()
            self.pe = pefile.PE(data=self.data, fast_load=True)
            self.base = self.pe.OPTIONAL_HEADER.ImageBase
            for section in self.pe.sections:
                self.sections.append((section.VirtualAddress, section.PointerToRawData, section.SizeOfRawData))
            self.pe.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_IMPORT"]])
            for desc in self.pe.DIRECTORY_ENTRY_IMPORT:
                for imp in desc.imports:
                    if imp.name:
                        self.imports[imp.address - self.base] = imp.name.decode()
        else:
            with ZipFile(ROOT / "dist/octool-linux.zip") as zip_file:
                self.data = zip_file.read(LINUX_MEMBER)
            phoff = self.unpack("<Q", 32)[0]
            phlen, phnum = self.unpack("<HH", 54)
            for i in range(phnum):
                kind, flags, ptr, va, _, count, _, _ = self.unpack("<II6Q", phoff + phlen * i)
                if kind == 1:
                    self.sections.append((va, ptr, count))
            base = self.unpack("<Q", 40)[0]
            stride, count = self.unpack("<HH", 58)
            sections = [self.unpack("<IIQQQQIIQQ", base + stride * i) for i in range(count)]
            for hdr in sections:
                if hdr[1] != 2:
                    continue
                string_off = sections[hdr[6]][4]
                for pos in range(hdr[4], hdr[4] + hdr[5], hdr[9]):
                    name, typ, _, _, addr, length = self.unpack("<IBBHQQ", pos)
                    if addr and typ & 15 in (1, 2):
                        start = string_off + name
                        name = self.data[start:self.data.index(b"\0", start)].decode()
                        self.symbols[addr].append((name, length))
        assert digest(self.data) == (PE_SHA if windows else LINUX_SHA)
        self.cap = Cs(CS_ARCH_X86, CS_MODE_64)
        self.cap.detail = True

    def unpack(self, form, offset):
        return struct.unpack_from(form, self.data, offset)

    def offset(self, addr, length=1):
        for va, ptr, count in self.sections:
            if va <= addr and addr + length <= va + count:
                return ptr + addr - va
        raise ValueError(f"No backed range at {addr:#x} (+{length:#x})")

    def get(self, addr, length):
        offset = self.offset(addr, length)
        return self.data[offset:offset + length]

    def cstr(self, addr, length=160):
        try:
            off = self.offset(addr)
        except ValueError:
            return ""
        raw = self.data[off:off + length].split(b"\0", 1)[0]
        return raw.decode("ascii") if raw and all(0x20 <= char < 0x7f for char in raw) else ""

    def instructions(self, addr, count=None):
        if count is None:
            count = self.symbols[addr][0][1]
        return list(self.cap.disasm(self.get(addr, count), addr))

    def symbol(self, addr):
        return "|".join(name for name, _ in self.symbols.get(addr, []))

    @staticmethod
    def rip(ins):
        return [ins.address + ins.size + op.mem.disp for op in ins.operands
                if op.type == X86_OP_MEM and op.mem.base == X86_REG_RIP]

    def annotation(self, ins):
        out = []
        for ref in self.rip(ins):
            name = self.cstr(ref) or self.symbol(ref)
            if ref in self.imports:
                name = self.imports[ref]
            out.append(f"{ref:#x} {name}")
        if ins.mnemonic in ("call", "jmp") and ins.operands[0].type == X86_OP_IMM:
            out.append(self.symbol(ins.operands[0].imm))
        return " | ".join(x for x in out if x)

    def dump(self, addr, count):
        for ins in self.instructions(addr, count):
            print(hex(ins.address), ins.mnemonic, ins.op_str, self.annotation(ins))


if __name__ == "__main__":
    import sys
    image = Image(sys.argv[1] == "pe")
    image.dump(int(sys.argv[2], 0), int(sys.argv[3], 0))

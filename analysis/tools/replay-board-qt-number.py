#!/usr/bin/env python3
"""Run the reference ELF's QString::number(double, 'g', 6) on offline values."""
import argparse
import hashlib
import json
import math
from pathlib import Path
import struct
import sys

from unicorn import Uc, UC_ARCH_X86, UC_MODE_64, UC_HOOK_CODE
from unicorn.x86_const import (UC_X86_REG_RAX, UC_X86_REG_RDI, UC_X86_REG_RSI,
                               UC_X86_REG_RDX, UC_X86_REG_RSP, UC_X86_REG_RIP,
                               UC_X86_REG_FS_BASE, UC_X86_REG_XMM0)

SOURCE = "44598dc8177050599afcc46f6355504161f942330d7917d1aaa010d864aaff10"
FUNCTION = 0x1431e90
# ELF .rela.plt/.rela.dyn destinations for the five libc imports exercised.
MEMORY_IMPORTS = {
    0x1c705e8: "malloc", 0x1c6e848: "realloc", 0x1c70d80: "free",
    0x1c6fa08: "memcpy", 0x1c6e930: "memmove",
}
STUBS, HEAP, TLS, STACK, RESULT, STOP = (0x60000000, 0x61000000, 0x62000000,
                                        0x63000000, 0x64000000, 0x65000000)


class QtGeneralNumber:
    def __init__(self, elf_path):
        data = Path(elf_path).read_bytes()
        if hashlib.sha256(data).hexdigest() != SOURCE:
            raise ValueError("Reference OCTool ELF SHA256 differs")
        self.uc = Uc(UC_ARCH_X86, UC_MODE_64)
        self.uc.mem_map(0, 0x2000000)
        phoff = struct.unpack_from("<Q", data, 32)[0]
        stride, count = struct.unpack_from("<HH", data, 54)
        for i in range(count):
            kind, _, offset, address, _, size, _, _ = struct.unpack_from("<II6Q", data, phoff + i * stride)
            if kind == 1 and size:  # file-backed PT_LOAD
                self.uc.mem_write(address, data[offset:offset + size])
        self.uc.mem_map(HEAP, 0x100000)
        self.uc.mem_map(STACK, 0x10000)
        for page in (STUBS, TLS, RESULT, STOP):
            self.uc.mem_map(page, 4096)
        self.uc.reg_write(UC_X86_REG_FS_BASE, TLS)
        self.put64(TLS + 0x28, 0xaabbccddeeff0000)
        self.heap = HEAP
        self.allocations = {}
        self.imports = {}
        for i, (got, name) in enumerate(MEMORY_IMPORTS.items()):
            target = STUBS + 16 * i
            self.put64(got, target)
            self.uc.mem_write(target, b"\xc3")  # ret from the simulated memory call
            self.imports[target] = name
        self.uc.hook_add(UC_HOOK_CODE, self.memory_call, begin=STUBS, end=STUBS + 4095)

    def put64(self, ptr, value):
        self.uc.mem_write(ptr, struct.pack("<Q", value))

    def u64(self, ptr):
        return struct.unpack("<Q", self.uc.mem_read(ptr, 8))[0]

    def memory_call(self, uc, address, _size, _data):
        name = self.imports[address]
        dest = uc.reg_read(UC_X86_REG_RDI)
        source = uc.reg_read(UC_X86_REG_RSI)
        if name in ("malloc", "realloc"):
            size = dest if name == "malloc" else source
            out = self.heap
            self.heap += (size + 31) & ~15
            if self.heap >= HEAP + 0x100000:
                raise ValueError("Offline Qt replay heap exhausted")
            if name == "realloc" and dest:
                uc.mem_write(out, bytes(uc.mem_read(dest, min(size, self.allocations.pop(dest)))))
            self.allocations[out] = size
        elif name == "free":
            if dest:
                del self.allocations[dest]
            out = 0
        else:  # memcpy / memmove
            size = uc.reg_read(UC_X86_REG_RDX)
            uc.mem_write(dest, bytes(uc.mem_read(source, size)))
            out = dest
        uc.reg_write(UC_X86_REG_RAX, out)

    def __call__(self, value):
        # x86-64 SysV ABI: QString return storage in rdi, double in xmm0.
        rsp = STACK + 0xffe8
        self.put64(rsp, STOP)
        self.uc.reg_write(UC_X86_REG_RSP, rsp)
        self.uc.reg_write(UC_X86_REG_RDI, RESULT)
        self.uc.reg_write(UC_X86_REG_RSI, ord("g"))
        self.uc.reg_write(UC_X86_REG_RDX, 6)
        self.uc.reg_write(UC_X86_REG_XMM0, struct.unpack("<Q", struct.pack("<d", value))[0])
        self.uc.emu_start(FUNCTION, STOP, count=2000000)
        if self.uc.reg_read(UC_X86_REG_RIP) != STOP:
            raise ValueError("QString::number did not return within its instruction limit")
        descriptor = self.u64(RESULT)
        length = struct.unpack("<I", self.uc.mem_read(descriptor + 4, 4))[0]
        if length > 64:
            raise ValueError("Unexpected length returned by QString::number")
        ptr = descriptor + self.u64(descriptor + 16)
        return bytes(self.uc.mem_read(ptr, 2 * length)).decode("utf-16-le")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", type=Path)
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--output", type=Path)
    group.add_argument("--check", type=Path)
    args = parser.parse_args()
    fmt = QtGeneralNumber(args.elf)
    inputs = [123456.5, -123456.5, math.nextafter(123456.5, 0), math.nextafter(123456.5, math.inf),
              1.015625, -1.015625, 1234565, 999999.4, 999999.5, 1000000,
              9.999995, -9.999995, 0.00009999994, 0.00009999995, 0.00001,
              0., -0., math.ulp(0.), sys.float_info.min, sys.float_info.max,
              math.inf, -math.inf, math.nan]
    report = {
        "module": "octool (original Linux x86-64 ELF)", "sha256": SOURCE,
        "function": "QString::number(double, char, int)", "rva": hex(FUNCTION),
        "function_sha256": hashlib.sha256(fmt.uc.mem_read(FUNCTION, 0xa7)).hexdigest(),
        "scope": "Original Qt g/6 formatter and QLocale instructions with five simulated libc memory imports.",
        "cases": [{"binary64": struct.pack(">d", n).hex(), "display": fmt(n)} for n in inputs],
    }
    output = json.dumps(report, indent=2) + "\n"
    if args.check and args.check.read_text(encoding="utf-8") != output:
        raise SystemExit("Qt numeric replay differs from the checked report")
    if args.output:
        args.output.write_bytes(output.encode("utf-8"))
    if not args.check and not args.output:
        print(output, end="")
    else:
        print(f"{len(inputs)} original Qt number outputs verified")


if __name__ == "__main__":
    main()

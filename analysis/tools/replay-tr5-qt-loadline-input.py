#!/usr/bin/env python3
"""Replay the original TR5 load-line edit's QString::toUInt(nullptr, 10) conversion."""

import argparse
import hashlib
import json
import struct
from pathlib import Path

from unicorn import Uc, UC_ARCH_X86, UC_MODE_64
from unicorn.x86_const import (UC_X86_REG_FS_BASE, UC_X86_REG_RAX, UC_X86_REG_RDI,
                               UC_X86_REG_RDX, UC_X86_REG_RIP, UC_X86_REG_RSI, UC_X86_REG_RSP)


SOURCE_SHA = "44598dc8177050599afcc46f6355504161f942330d7917d1aaa010d864aaff10"
FUNCTIONS = {
    "QString::toUInt": (0x14317a0, 0x6d),
    "QLocaleData::c": (0x140dac0, 0x0c),
    "QLocaleData::stringToUnsLongLong": (0x1410820, 0xb5),
    "QLocaleData::numberToCLocale": (0x140fbd0, 0x7cc),
    "QLocaleData::bytearrayToUnsLongLong": (0x1410760, 0xb2),
    "qstrtoull": (0x1419480, 0xdc),
    "qt_strtoull": (0x1418b10, 0x2a3),
}
SCRATCH = 0x4000000
STRING, STOP, ERRNO, ERRNO_STUB, DESCRIPTOR, STACK = (
    SCRATCH + offset for offset in (0x10000, 0x20000, 0x30000, 0x30100, 0x50000, 0xffdf8)
)


class OriginalQt:
    def __init__(self, path):
        image = path.read_bytes()
        if hashlib.sha256(image).hexdigest() != SOURCE_SHA:
            raise ValueError("expected the pinned OCTool x86-64 Linux ELF")
        self.uc = Uc(UC_ARCH_X86, UC_MODE_64)
        phoff = struct.unpack_from("<Q", image, 32)[0]
        stride, count = struct.unpack_from("<HH", image, 54)
        segments = [struct.unpack_from("<II6Q", image, phoff + i * stride) for i in range(count)]
        end = max(va + mem_size for kind, _, _, va, _, _, mem_size, _ in segments if kind == 1)
        self.uc.mem_map(0, (end + 4095) & ~4095)
        for kind, _, offset, va, _, size, _, _ in segments:
            if kind == 1:
                self.uc.mem_write(va, image[offset:offset + size])
        self.uc.mem_map(SCRATCH, 0x100000)
        self.uc.reg_write(UC_X86_REG_FS_BASE, SCRATCH)
        # Resolve only .rela.plt's __errno_location GOT entry against synthetic
        # thread storage. The locale, UTF-16 normalization, integer parser and
        # unsigned 32-bit narrowing all execute their original instructions.
        self.uc.mem_write(0x1c70830, struct.pack("<Q", ERRNO_STUB))
        self.uc.mem_write(ERRNO_STUB, b"\x48\xb8" + struct.pack("<Q", ERRNO) + b"\xc3")
        self.uc.mem_write(DESCRIPTOR, struct.pack("<Q", STRING))

    def convert(self, text):
        raw = text.encode("utf-16-le")
        units = len(raw) // 2
        if units >= 240:
            raise ValueError("fixtures use Qt's inline QVarLengthArray storage")
        self.uc.mem_write(STRING, struct.pack("<iiQQ", -1, units, 0, 24) + raw + bytes(2))
        self.uc.mem_write(STACK, struct.pack("<Q", STOP))
        for register, value in ((UC_X86_REG_RSP, STACK), (UC_X86_REG_RDI, DESCRIPTOR),
                                (UC_X86_REG_RSI, 0), (UC_X86_REG_RDX, 10)):
            self.uc.reg_write(register, value)
        self.uc.emu_start(FUNCTIONS["QString::toUInt"][0], STOP, count=100000)
        if self.uc.reg_read(UC_X86_REG_RIP) != STOP:
            raise AssertionError("original conversion did not return within the instruction budget")
        return self.uc.reg_read(UC_X86_REG_RAX)


def replay(path):
    qt = OriginalQt(path)
    witnesses = [
        ("", 0), ("8", 8), ("0007", 7), ("+02", 2), ("\t+0007\r", 7),
        ("4\u202f", 4), ("\u00a08\u3000", 8), ("-2", 0), ("\u22128", 0),
        ("\uff0b8", 0), ("\uff18", 0), ("\u0668", 0), ("\U0001d7e0", 0),
        ("2.0", 0), ("2,0", 0), ("6 2", 0), ("8\0", 0), ("7\0x", 0),
        ("0x8", 0), ("4294967295", 4294967295), ("4294967296", 0),
        ("18446744073709551615", 0), ("18446744073709551616", 0),
    ]
    cases = []
    for text, expected in witnesses:
        value = qt.convert(text)
        if value != expected:
            raise AssertionError((repr(text), value, expected))
        cases.append({"text": text, "returned_uint32": value})
    # Each valid BMP scalar appears on both sides of "7". Only native returns
    # of 7 pass this test, including Qt's treatment of the non-ASCII spaces.
    space = []
    count = 0
    for cp in range(0x10000):
        if 0xd800 <= cp <= 0xdfff:
            continue
        count += 1
        if qt.convert(chr(cp) + "7" + chr(cp)) == 7:
            space.append(cp)
    expected_space = [*range(9, 14), 0x20, 0x85, 0xa0, 0x1680, *range(0x2000, 0x200b),
                      0x2028, 0x2029, 0x202f, 0x205f, 0x3000]
    if space != expected_space:
        raise AssertionError(("BMP edge whitespace", space, expected_space))
    functions = [{"symbol": name, "address": hex(addr), "size": size,
                  "sha256": hashlib.sha256(qt.uc.mem_read(addr, size)).hexdigest()}
                 for name, (addr, size) in FUNCTIONS.items()]
    return {
        "source": "octool-linux/octool", "sha256": SOURCE_SHA,
        "slot": "tr5_mb2::on_pushButton_2_clicked at 0x9cf6d0",
        "calls": ["0x9cf7a1", "0x9cf83a"], "arguments": "QString::toUInt(nullptr, 10)",
        "functions": functions,
        "simulation": "Original code and locale data with synthetic QString, stack, TLS and __errno_location.",
        "coverage": "Inputs shorter than Qt's inline buffer. The panel separately skips an empty QLineEdit.",
        "cases_passed": len(cases), "cases": cases,
        "bmp_scalar_pairs_checked": count, "accepted_edge_code_points": [f"U+{cp:04X}" for cp in space],
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", type=Path)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    report = json.dumps(replay(args.elf), indent=2) + "\n"
    if args.output:
        args.output.write_text(report, encoding="utf-8")
    else:
        print(report, end="")


if __name__ == "__main__":
    main()

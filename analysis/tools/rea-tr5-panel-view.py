#!/usr/bin/env python3
"""Build a static PE analysis view of pinned x86-64 ELF ranges at their original addresses."""
import argparse
import hashlib
import json
from pathlib import Path
import struct

SOURCE_SHA = '44598dc8177050599afcc46f6355504161f942330d7917d1aaa010d864aaff10'
IMAGE_BASE = 0x100000
FUNCTIONS = {
    'rd_cg_bclk_fd0': (0x3a51e0, 0xc8), 'rd_cg_bclk_fd1': (0x3a52b0, 0xc8),
    'rd_ecsmb_byte': (0x3a4180, 0xcf), 'vrm192c_rd_ll_tr5': (0x3ad020, 0xab),
    'vrm192c_wr_ll_tr5': (0x3ad6f0, 0x62), 'tr5_mb2_refresh': (0x9cd670, 0xbe9),
    'tr5_mb2_constructor': (0x9ce260, 0x17d), 'tr5_mb2_button1': (0x9ce3e0, 0x12e9),
    'tr5_mb2_button2': (0x9cf6d0, 0x38b), 'tr5_mb2_metacall': (0xa79950, 0x56),
}
DATA = {'other_ec_scale': (0x1620910, 8), 'clock_numerator': (0x1622478, 4),
        'clock_fraction': (0x16239c4, 4), 'll_table': (0x1625ff0, 14)}


def align(size, step):
    return (size + step - 1) & -step


def build(binary):
    raw = binary.read_bytes()
    if hashlib.sha256(raw).hexdigest() != SOURCE_SHA:
        raise ValueError('unexpected original ELF identity')
    phoff = struct.unpack_from('<Q', raw, 32)[0]
    step, count = struct.unpack_from('<HH', raw, 54)
    segments = [struct.unpack_from('<II6Q', raw, phoff + i * step) for i in range(count)]

    def elf_slice(va, size):
        for kind, _, offset, start, _, filesz, _, _ in segments:
            if kind == 1 and start <= va and va + size <= start + filesz:
                first = offset + va - start
                return raw[first:first + size]
        raise ValueError(f'unmapped source virtual address {va:#x}')

    # Entire source pages are copied, including the original padding. The PE
    # export names identify existing ELF entries. They do not alter code or ABI.
    pages = {}
    for name, (start, size) in {**FUNCTIONS, **DATA}.items():
        flags = 0x60000020 if name in FUNCTIONS else 0x40000040
        for va in range(start & -4096, align(start + size, 4096), 4096):
            pages[va] = flags
    sections = []
    for va, flags in sorted(pages.items()):
        if sections and sections[-1][1] + len(sections[-1][2]) == va and sections[-1][3] == flags:
            sections[-1][2].extend(elf_slice(va, 4096))
        else:
            sections.append([f'.s{len(sections)}'.encode(), va, bytearray(elf_slice(va, 4096)), flags])
    export_va = sections[-1][1] + len(sections[-1][2])
    export_rva = export_va - IMAGE_BASE
    names = sorted(FUNCTIONS)
    n = len(names)
    exports = bytearray(40 + 10 * n)
    dll_name = export_rva + len(exports)
    exports.extend(b'original-elf-view\0')
    for index, name in enumerate(names):
        struct.pack_into('<I', exports, 40 + index * 4, FUNCTIONS[name][0] - IMAGE_BASE)
        struct.pack_into('<I', exports, 40 + 4 * n + index * 4, export_rva + len(exports))
        struct.pack_into('<H', exports, 40 + 8 * n + index * 2, index)
        exports.extend(name.encode('ascii') + b'\0')
    struct.pack_into('<IIHH7I', exports, 0, 0, 0, 0, 0, dll_name, 1, n, n,
                     export_rva + 40, export_rva + 40 + 4 * n, export_rva + 40 + 8 * n)
    sections.append([b'.edata', export_va, exports, 0x40000040])
    header_size = align(0x80 + 24 + 240 + 40 * len(sections), 512)
    out = bytearray(header_size)
    out[:2] = b'MZ'
    struct.pack_into('<I', out, 0x3c, 0x80)
    out[0x80:0x84] = b'PE\0\0'
    struct.pack_into('<HHIIIHH', out, 0x84, 0x8664, len(sections), 0, 0, 0, 240, 0x2022)
    op = 0x98
    struct.pack_into('<H', out, op, 0x20b)
    struct.pack_into('<III', out, op + 4, sum(len(data) for _, _, data, flags in sections if flags & 0x20),
                     sum(len(data) for _, _, data, flags in sections if flags & 0x40), 0)
    struct.pack_into('<IIQII', out, op + 16, FUNCTIONS['tr5_mb2_refresh'][0] - IMAGE_BASE,
                     sections[0][1] - IMAGE_BASE, IMAGE_BASE, 4096, 512)
    struct.pack_into('<H', out, op + 40, 6)
    struct.pack_into('<H', out, op + 48, 6)
    struct.pack_into('<II', out, op + 56, align(export_rva + len(exports), 4096), header_size)
    struct.pack_into('<HH4QII', out, op + 68, 3, 0x100, 0x100000, 0x1000, 0x100000, 0x1000, 0, 16)
    struct.pack_into('<II', out, op + 112, export_rva, len(exports))
    source_sections = []
    for i, (name, va, data, flags) in enumerate(sections):
        data_size = align(len(data), 512)
        offset = len(out)
        struct.pack_into('<8sIIIIIIHHI', out, op + 240 + i * 40, name, len(data), va - IMAGE_BASE,
                         data_size, offset, 0, 0, 0, 0, flags)
        out.extend(data)
        out.extend(bytes(data_size - len(data)))
        if name != b'.edata':
            source_sections.append(dict(original_va=hex(va), bytes=len(data), view_file_offset=hex(offset),
                                        sha256=hashlib.sha256(data).hexdigest()))
    manifest = {
        'source_elf_sha256': SOURCE_SHA, 'view_sha256': hashlib.sha256(out).hexdigest(),
        'scope': 'Original ELF bytes in a sparse, static PE view at identical VAs. PE headers and exports are synthetic. '
                 'Calling convention and signatures must be assessed against the original ELF.',
        'view_image_base': hex(IMAGE_BASE), 'sections': source_sections,
        'functions': {name: hex(value[0]) for name, value in FUNCTIONS.items()},
    }
    return out, manifest


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--elf', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True, help='path under a project-local temporary directory')
    parser.add_argument('--manifest', type=Path)
    args = parser.parse_args()
    view, manifest = build(args.elf)
    args.output.write_bytes(view)
    if args.manifest:
        args.manifest.write_bytes((json.dumps(manifest, indent=2) + '\n').encode())
    print(f"{len(view)} bytes, SHA256 {manifest['view_sha256']}")

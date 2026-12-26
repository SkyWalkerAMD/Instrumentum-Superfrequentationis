"""Read normal PM or board UI evidence from the archived applications."""
from pathlib import Path
import hashlib
import re
import runpy
import struct
import sys
import zipfile

ROOT = Path(__file__).resolve().parents[4]
CHECK = runpy.run_path(str(ROOT / "analysis/tools/check-r4-evidence.py"))
Source = CHECK["Source"]


def inputs():
    with zipfile.ZipFile(ROOT / "dist/octool-linux.zip") as archive:
        elf = Source("elf", archive.read("octool-linux/octool"))
    pe = Source("windows", (ROOT.parent / "octool-windows/Tool.exe").read_bytes())
    return elf, pe


def symbols(elf):
    data = elf.data
    off, = struct.unpack_from("<Q", data, 40)
    entry_size, count = struct.unpack_from("<HH", data, 58)
    sections = [struct.unpack_from("<IIQQQQIIQQ", data, off + entry_size * i) for i in range(count)]
    result = {}
    for section in sections:
        if section[1] not in (2, 11):
            continue
        strings = sections[section[6]]
        table_end = section[4] + section[5]
        for pos in range(section[4], table_end, section[9]):
            st_name, info, _, _, address, length = struct.unpack_from("<IBBHQQ", data, pos)
            if info & 15 != 2 or not address or not length:
                continue
            start = strings[4] + st_name
            end = data.index(b"\0", start, strings[4] + strings[5])
            name = data[start:end].decode("ascii", "replace")
            result[name] = (address, length)
    return result


def text_runs(source, needles):
    needles = [n.lower() for n in needles]
    for enc, pat in (("ascii", rb"[\x20-\x7e]{4,}"), ("utf-16le", rb"(?:[\x20-\x7e]\x00){4,}")):
        for match in re.finditer(pat, source.data):
            if match.end() - match.start() > 360:
                continue
            s = match.group().decode(enc)
            if not any(n in s.lower() for n in needles):
                continue
            pos = match.start()
            for rva, size, offset in source.ranges:
                if offset <= pos < offset + size:
                    yield rva + pos - offset, enc, s
                    break


def runtime_entries(pe):
    from struct import unpack_from as u
    binary = pe.data
    off, = u("<I", binary, 60)
    optional = off + 24
    directory, size = u("<II", binary, optional + 112 + 3*8)
    return list(struct.iter_unpack("<III", pe.read(directory, size)))


def references(source, symbols_or_pdata, labels):
    for start, size, off in source.ranges:
        if source.name == "windows" and start != 0x1000:
            continue
        data = source.data[off:off+size]
        for hit in re.finditer(rb"[\x48\x4c]\x8d[\x05\x0d\x15\x1d\x25\x2d\x35\x3d](....)", data, re.S):
            address = start + hit.start()
            target = address + 7 + struct.unpack("<i", hit[1])[0]
            if target not in labels:
                continue
            if source.name == "windows":
                functions = [hex(entry) for entry, end, _ in symbols_or_pdata if entry <= address < end]
            else:
                functions = [sym for sym, (entry, length) in symbols_or_pdata.items() if entry <= address < entry+length]
            if functions:
                yield target, address, hit.group().hex(), functions


if __name__ == "__main__":
    elf, pe = inputs()
    names = symbols(elf)
    mode = sys.argv[1]
    if mode == "symbols":
        for name, (address, length) in sorted(names.items(), key=lambda x: x[1]):
            if any(term.lower() in name.lower() for term in sys.argv[2:]):
                print(f"{address:08x} {length:05x} {name}")
    elif mode in ("elf", "pe"):
        src = {"elf": elf, "pe": pe}[mode]
        for pos, enc, s in text_runs(src, sys.argv[2:]):
            print(f"{pos:08x} {enc} {s}")
    elif mode.startswith("refs"):
        src = elf if mode == "refself" else pe
        labels = {r: s for r, enc, s in text_runs(src, sys.argv[2:]) if s in sys.argv[2:]}
        for target, pc, raw, fn in references(src, names if src is elf else runtime_entries(pe), labels):
            print(f"{target:08x} {labels[target]} <- {pc:08x} {raw} {fn}")
    elif mode == "dasm":
        sys.path.insert(0, str(ROOT / "build/firmware-tools/python"))
        import capstone
        cap = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
        source = elf if sys.argv[2]=="elf" else pe
        start = int(sys.argv[3], 16)
        size = int(sys.argv[4], 16)
        for i in cap.disasm(source.read(start,size),start):
            if len(sys.argv)<6 or any(s in (i.mnemonic+' '+i.op_str) for s in sys.argv[5:]):
                print(f"{i.address:08x} {i.bytes.hex()} {i.mnemonic} {i.op_str}")
    elif mode == "oplabels":
        source = elf if sys.argv[2] == "elf" else pe
        for address in (int(s,16) for s in sys.argv[3:]):
            raw=source.read(address, 7)
            dest = address + 7 + struct.unpack_from("<i", raw, 3)[0]
            print(hex(address), hex(dest), source.read(dest, 100).split(b"\0")[0])

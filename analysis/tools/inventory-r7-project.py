#!/usr/bin/env python3
"""Count original Qt methods by class and edition, independently of functional recovery."""

import argparse
from collections import Counter
import hashlib
import io
import json
from pathlib import Path
import runpy
import struct
from tempfile import TemporaryDirectory
from zipfile import ZipFile

from elftools.elf.elffile import ELFFile
import pefile


ROOT = Path(__file__).resolve().parents[2]
TOOLS = ROOT / "analysis/tools"
SOURCES = {
    "elf": "44598dc8177050599afcc46f6355504161f942330d7917d1aaa010d864aaff10",
    "windows": "04a6a6043b9b653737a3e7030ded0cd3f67289575f6959ef8096b0b1a2a1c609",
}


def methods(data, offset):
    header = struct.unpack_from("<14I", data, offset)
    if header[0] not in (7, 8) or header[1] != 0:
        return None
    count, start = header[4], offset + 4 * header[5]
    table = data[start:start + 20 * count]
    if len(table) != 20 * count:
        raise ValueError("Qt method descriptors exceed the source")
    kinds = Counter((flags >> 2) & 3 for _, _, _, _, flags in struct.iter_unpack("<5I", table))
    return [count, kinds[2], kinds[1], kinds[0], kinds[3]]


def census():
    with ZipFile(ROOT / "dist/octool-linux.zip") as archive:
        elf_bytes = archive.read("octool-linux/octool")
    pe_path = ROOT.parent / "octool-windows/Tool.exe"
    pe_bytes = pe_path.read_bytes()
    if (hashlib.sha256(elf_bytes).hexdigest() != SOURCES["elf"]
            or hashlib.sha256(pe_bytes).hexdigest() != SOURCES["windows"]):
        raise ValueError("Unexpected original application")
    inspect = runpy.run_path(str(TOOLS / "qt-meta-inventory.py"))["inspect"]
    with TemporaryDirectory() as tmp:
        elf_path = Path(tmp) / "octool.elf"
        elf_path.write_bytes(elf_bytes)
        elf_meta = inspect(elf_path)["classes"]
    windows_meta = inspect(pe_path)["classes"]
    elf = ELFFile(io.BytesIO(elf_bytes))
    by_suffix = {}
    functions = set()
    for sym in elf.get_section_by_name(".symtab").iter_symbols():
        if not isinstance(sym["st_shndx"], int):
            continue
        if sym["st_info"]["type"] == "STT_FUNC" and sym["st_value"]:
            functions.add(sym["st_value"])
        prefix = "qt_meta_data_"
        if prefix in sym.name:
            section = elf.get_section(sym["st_shndx"])
            by_suffix[sym.name.split(prefix, 1)[1]] = section["sh_offset"] + sym["st_value"] - section["sh_addr"]
    elf_classes = {}
    for row in elf_meta:
        offset = by_suffix.get(row["symbol"].split("qt_meta_stringdata_", 1)[1])
        elf_classes[row["class"]] = methods(elf_bytes, offset) if offset is not None else None
    pe_classes = {row["class"]: methods(pe_bytes, row["meta_offset"]) for row in windows_meta}
    if len(elf_classes) != len(elf_meta) or len(pe_classes) != len(windows_meta):
        raise ValueError("Duplicate Qt class names require edition-local disambiguation")
    pe = pefile.PE(data=pe_bytes, fast_load=True)
    pdata = next(section for section in pe.sections if section.Name.rstrip(b"\0") == b".pdata")
    runtime_entries = {start for start, end, _ in struct.iter_unpack("<III", pdata.get_data()[:pdata.Misc_VirtualSize])
                       if 0 < start < end}
    names = sorted(elf_classes.keys() | pe_classes.keys())
    counts = {}
    for edition, entries in (("elf", elf_classes), ("windows", pe_classes)):
        decoded = [record for record in entries.values() if record is not None]
        counts[edition] = {"classes": len(entries), "decoded_method_tables": len(decoded),
                           "declared_methods": sum(record[0] for record in decoded),
                           "declared_slots": sum(record[1] for record in decoded)}
    return {
        "schema": "octool.r7.original-qt-census.v1",
        "source_sha256": SOURCES,
        "scope": "All classes enumerated by the repository's Qt5 metadata extractor for the pinned originals. "
                 "This includes framework classes, worker threads and application panels. Windows enumeration "
                 "requires a recognizable referenced metadata record. A missing row is an unobserved class in "
                 "that edition. Functional recovery is recorded separately in the platform coverage ledger.",
        "counts": counts, "union_class_names": len(names),
        "class_names_in_both_editions": len(elf_classes.keys() & pe_classes.keys()),
        "native_inventory": {
            "elf_distinct_defined_function_symbol_addresses": len(functions),
            "windows_distinct_pdata_begin_rvas": len(runtime_entries),
            "scope": "The ELF count coalesces symbol aliases. Windows unwind entries can include function fragments.",
        },
        "columns": ["class", "elf", "windows"],
        "edition_record": ["declared_methods", "slots", "signals", "ordinary_methods", "constructors"],
        "classes": [[name, elf_classes.get(name), pe_classes.get(name)] for name in names],
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    args = parser.parse_args()
    result = census()
    data = json.dumps({key: val for key, val in result.items() if key != "classes"},
                      indent=2, ensure_ascii=False)[:-2]
    rows = [json.dumps(row, ensure_ascii=False) for row in result["classes"]]
    data = (data + ',\n  "classes": [\n    ' + ',\n    '.join(rows) + '\n  ]\n}\n').encode("utf-8")
    if args.output:
        args.output.write_bytes(data)
    elif args.check.read_bytes() != data:
        raise ValueError("Project census differs from the originals")
    print(json.dumps(result["counts"]))


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Build or check the R5 REA disassembly view against the original OCTool ELF."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import struct


# Interior exports let the provider list instructions that are reached through Qt,
# indirect calls, or branches outside these byte-preserving source pages.
ANCHORS = {
    "w790_vcore_ocp": 0x3B75F3,
    "w790_apply_faon_loadline": 0xA2DD57,
    "w890_mc0_dvid": 0xA4BD23,
    "w890_mc1_dvid": 0xA4C5C3,
    "w890_base_address": 0x3C714A,
    "w890_board_ocp_page1": 0xA3E210,
    "tr5_enable_ec_wait": 0xA7D8D4,
    "tr5_manual_clock": 0x9C6140,
    "tr5_loadline_word": 0x3AD739,
    "tr5_restore_ec": 0x3ACD7A,
    "z790_group_read": 0x8AD94A,
    "z790_group_value": 0x8ADA4F,
    "z790_adl3_trefsbrd": 0x305C5F,
    "z790_tvb_voltage_opt": 0x852470,
    "z790_tvb_vmax": 0x37FF10,
}

WINDOWS_ANCHORS = {
    "tr5_mb2_apply_bclk": 0xCE5A30,
    "tr5_mb2_clock_meta": 0xD9DCF2,
    "tr5_mb_manual": 0xCE09A0,
    "tr5_mb2_setup_clock_text": 0xCE7C29,
    "w790_vcore_ocp_apply": 0xD5B012,
    "w790_ec_bank_zero": 0x28DF58,
    "tr5_mb_manual_refresh": 0xCE1390,
}


def windows_view(path):
    raw = path.read_bytes()
    source = runpy.run_path(str(Path(__file__).with_name("check-r4-evidence.py")))["Source"]("windows", raw)
    pages = sorted({rva & ~0xfff for rva in WINDOWS_ANCHORS.values()})
    pe_offset = struct.unpack_from("<I", raw, 0x3c)[0]
    optional = pe_offset + 24
    table = optional + struct.unpack_from("<H", raw, pe_offset + 20)[0]
    section_alignment, file_alignment = struct.unpack_from("<II", raw, optional + 32)
    if section_alignment != 4096 or file_alignment != 512:
        raise ValueError("unexpected original PE layout")
    header_size = (table + 40 * len(pages) + 511) & ~511
    view = bytearray(raw[:table]) + bytearray(header_size - table)
    # Keep the original image base. Loader directories and relocations point outside this view.
    struct.pack_into("<H", view, pe_offset + 6, len(pages))
    struct.pack_into("<II", view, pe_offset + 12, 0, 0)
    struct.pack_into("<III", view, optional + 4, 4096 * len(pages), 0, 0)
    struct.pack_into("<II", view, optional + 16, WINDOWS_ANCHORS["tr5_mb2_apply_bclk"], pages[0])
    struct.pack_into("<III", view, optional + 56, pages[-1] + 4096, header_size, 0)
    view[optional + 112:table] = bytes(table - optional - 112)
    sections = []
    for i, rva in enumerate(pages):
        block = source.read(rva, 4096)
        offset = len(view)
        struct.pack_into("<8sIIIIIIHHI", view, table + 40 * i, f".r5{i}".encode(),
                         4096, rva, 4096, offset, 0, 0, 0, 0, 0x60000020)
        view.extend(block)
        sections.append({"pe_rva": hex(rva), "view_file_offset": hex(offset),
                         "bytes": len(block), "sha256": hashlib.sha256(block).hexdigest()})
    return view, {"source_pe_sha256": hashlib.sha256(raw).hexdigest(),
                  "view_sha256": hashlib.sha256(view).hexdigest(), "image_base": hex(source.base),
                  "sections": sections}, source


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", type=Path, required=True)
    parser.add_argument("--view", type=Path, help="write the temporary PE listing view here")
    parser.add_argument("--manifest", type=Path)
    parser.add_argument("--windows", type=Path, help="original Tool.exe")
    parser.add_argument("--windows-view", type=Path, help="write selected native PE pages for REA")
    parser.add_argument("--windows-manifest", type=Path)
    parser.add_argument("--check", type=Path, help="verify the archived provider byte evidence")
    args = parser.parse_args()
    builder = runpy.run_path(str(Path(__file__).with_name("rea-tr5-panel-view.py")))
    builder["FUNCTIONS"].clear()
    builder["FUNCTIONS"]["tr5_mb2_refresh"] = (0x9CD670, 1)
    builder["FUNCTIONS"].update({name: (va, 16) for name, va in ANCHORS.items()})
    builder["DATA"].clear()
    image, manifest = builder["build"](args.elf)
    if args.view:
        args.view.write_bytes(image)
    if args.manifest:
        args.manifest.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    if args.windows:
        windows_image, windows_manifest, source = windows_view(args.windows)
        if args.windows_view:
            args.windows_view.write_bytes(windows_image)
        if args.windows_manifest:
            args.windows_manifest.write_text(json.dumps(windows_manifest, indent=2) + "\n", encoding="utf-8")
    if args.check:
        evidence = json.loads(args.check.read_bytes())
        if evidence["view"] != manifest:
            raise ValueError("archive refers to another view or ELF")
        observed = {anchor["name"]: anchor for anchor in evidence["anchors"]}
        if set(observed) != set(ANCHORS) or len(evidence["anchors"]) != len(ANCHORS):
            raise ValueError("unexpected, missing, or duplicated instruction anchor")
        for name, va in ANCHORS.items():
            anchor = observed[name]
            observed_bytes = bytes.fromhex(anchor["bytes"])
            if int(anchor["elf_rva"], 16) != va or len(observed_bytes) != 12:
                raise ValueError("incomplete evidence for " + name)
            for section in manifest["sections"]:
                delta = va - int(section["original_va"], 16)
                if 0 <= delta <= section["bytes"] - len(observed_bytes):
                    pos = int(section["view_file_offset"], 16) + delta
                    if image[pos:pos + len(observed_bytes)] != observed_bytes:
                        raise ValueError("REA and original bytes differ at " + hex(va))
                    break
            else:
                raise ValueError("unmapped original address " + hex(va))
        if args.windows:
            if evidence["windows_view"] != windows_manifest:
                raise ValueError("archive refers to another native PE or view")
            windows = evidence["windows_anchors"]
            if len(windows) != len(WINDOWS_ANCHORS) or {a["name"] for a in windows} != set(WINDOWS_ANCHORS):
                raise ValueError("unexpected Windows anchor set")
            for anchor in windows:
                rva = WINDOWS_ANCHORS[anchor["name"]]
                if (int(anchor["pe_rva"], 16) != rva or int(anchor["va"], 16) != source.base + rva or
                        bytes.fromhex(anchor["bytes"]) != source.read(rva, 12)):
                    raise ValueError("Windows REA bytes differ at " + hex(rva))
    print(manifest["view_sha256"])


if __name__ == "__main__":
    main()

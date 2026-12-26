#!/usr/bin/env python3
"""Build R6 disassembly views and compare REA observations with the original OCTool files."""

import argparse
import json
from pathlib import Path
import re
import runpy


HERE = Path(__file__).resolve().parent
ELF = {
    "w790_dialog_vcore_apply": 0xA37160,
    "w790_dialog_fivra_apply": 0xA375C0,
    "w790_board_first_apply": 0xA2D180,
    "w790_mc_vccd_read": 0x3B9440,
    "w890_board_vcore2_call": 0xA3E192,
    "w890_b0_vcore2": 0x3CC0E0,
    "w890_b0_throw_short": 0x3CC3EF,
    "w890_dialog_vcore_apply": 0xA4ADE0,
    "w890_dialog_fivra_apply": 0xA4BF60,
    "tr5_fallback_first_power": 0x9C64B3,
    "tr5_fallback_ll2_check": 0x9C888E,
    "tr5_fallback_ll2_source": 0x9C88E2,
    "z790_timing_pair_offsets": 0x8AD348,
    "z790_refresh_interval_adl3": 0x3050AB,
    "z790_ocmb_select": 0x8478A0,
    "z790_ocmb_ratio_per_core": 0x852500,
    "z790_ocmb_masked_writer": 0x37B620,
}
WINDOWS = {
    "tr5_mb2_apply_bclk": 0xCE5A30,
    "tr5_mb2_clk1_fch_reader": 0x1E2DB0,
    "tr5_mb2_clk1_fch_index": 0x1E2DE1,
    "tr5_mb2_clk1_fch_fraction": 0x1E2E12,
    "tr5_mb2_first_clock_refresh": 0xCE67EE,
    "w790_board_first_apply": 0xD5B490,
    "w790_mc_vccd_read": 0x43DA90,
    "w790_mc_vccd_write": 0x44E640,
    "w790_mc_vccd_step": 0xD5B69C,
    "w790_mc_vccd_encode": 0x44E707,
    "w790_dialog_fivra_apply": 0xD60520,
    "w890_dialog_vcore_apply": 0xD6D280,
    "w890_dialog_ehv_apply": 0xD6C6C0,
}


def verify(report, image, manifest, anchors):
    if report["view"] != manifest:
        raise ValueError(f"{image.name} disassembly view differs from the archived view")
    observed = report["anchors"]
    if len(observed) != len(anchors) or {row["name"] for row in observed} != set(anchors):
        raise ValueError(f"missing or duplicate {image.name} instruction anchors")
    for row in observed:
        rva = anchors[row["name"]]
        raw = image.read(rva, 16)
        if (int(row["rva"], 16) != rva or int(row["va"], 16) != image.base + rva
                or bytes.fromhex(row["bytes"]) != raw):
            raise ValueError(f"{image.name} original bytes differ at {rva:#x}")
        if not re.fullmatch(r"ev_[0-9a-f]{64}", row["read_evidence"]):
            raise ValueError(f"missing REA byte receipt at {rva:#x}")
        listing = row.get("instruction")
        if listing:
            ins = bytes.fromhex(listing["bytes"])
            if (not ins or not raw.startswith(ins) or not listing["text"]
                    or not re.fullmatch(r"ev_[0-9a-f]{64}", listing["evidence"])):
                raise ValueError(f"invalid REA instruction at {rva:#x}")
    procedure = report["procedure"]
    rva = anchors[procedure["name"]]
    full_bytes = bytes.fromhex(procedure["bytes"])
    start = image.base + rva
    if (int(procedure["rva"], 16) != rva or int(procedure["va"], 16) != start
            or image.read(rva, len(full_bytes)) != full_bytes or not full_bytes):
        raise ValueError(f"invalid {image.name} function body at {rva:#x}")
    offsets = [int(line.split(":", 1)[0], 16) for line in procedure["disassembly"]]
    if (not offsets or offsets[0] != start or offsets[-1] >= start + len(full_bytes)
            or offsets != sorted(set(offsets))):
        raise ValueError(f"invalid {image.name} instruction addresses at {rva:#x}")
    for field in ("read_evidence", "listing_evidence"):
        if not re.fullmatch(r"ev_[0-9a-f]{64}", procedure[field]):
            raise ValueError(f"missing {field} for {image.name} function body")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", required=True, type=Path)
    parser.add_argument("--windows", required=True, type=Path)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--output-dir", type=Path, help="write two temporary views and their manifests")
    mode.add_argument("--check", type=Path, help="verify the archived provider observations")
    args = parser.parse_args()
    source = runpy.run_path(str(HERE / "check-r4-evidence.py"))["Source"]
    builder = runpy.run_path(str(HERE / "rea-tr5-panel-view.py"))
    # The existing ELF exporter uses the original TR5 refresh entry as its PE entry point.
    builder["FUNCTIONS"].clear()
    builder["FUNCTIONS"]["tr5_mb2_refresh"] = (0x9CD670, 1)
    builder["FUNCTIONS"].update({name: (rva, 16) for name, rva in ELF.items()})
    builder["DATA"].clear()
    elf_view, elf_manifest = builder["build"](args.elf)
    pe_builder = runpy.run_path(str(HERE / "rea-r5-panel-view.py"))
    pe_builder["WINDOWS_ANCHORS"].clear()
    pe_builder["WINDOWS_ANCHORS"].update(WINDOWS)
    pe_view, pe_manifest, original_pe = pe_builder["windows_view"](args.windows)
    if args.check:
        record = json.loads(args.check.read_bytes())
        if record["schema"] != "octool.r6.shared-rea.v1" or record["hardware_accessed"] is not False:
            raise ValueError("unexpected REA evidence schema or source")
        verify(record["elf"], source("elf", args.elf.read_bytes()), elf_manifest, ELF)
        verify(record["windows"], original_pe, pe_manifest, WINDOWS)
        print(f"Verified {len(ELF)} ELF and {len(WINDOWS)} PE anchor windows against original files.")
    else:
        args.output_dir.mkdir(parents=True, exist_ok=True)
        for name, ext, view, manifest in (("elf", "dll", elf_view, elf_manifest),
                                          ("windows", "exe", pe_view, pe_manifest)):
            (args.output_dir / f"r6-{name}.{ext}").write_bytes(view)
            (args.output_dir / f"r6-{name}.json").write_text(
                json.dumps(manifest, indent=2) + "\n", encoding="utf-8", newline="\n")


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Make sparse Ghidra views and verify R7's observed read-only instruction windows."""

import argparse
import hashlib
import json
from pathlib import Path
import re
import runpy
from tempfile import TemporaryDirectory
from zipfile import ZipFile


TOOLS = Path(__file__).resolve().parent
ROOT = TOOLS.parents[1]
ELF = {
    "tr5_mb2_refresh": 0x9CD670,
    "tr5_soc_refresh": 0x9C64E7,
    "tr5_fallback_enable_readback": 0x9C6C8D,
    "tr5_primary_publication": 0x9C7C38,
    "rw_ecram_timer_connect": 0x698595,
    "rw_ecram_first_value": 0x6995A3,
    "rw_ecram_grid_publish": 0x69981D,
    "w790_faon_conversion": 0x3C80E6,
    "w790_ehv_conversion": 0x3C8429,
    "w790_vcore_mask": 0x3C8286,
    "w790_fivra_label": 0xA2C5EA,
    "w890_board_vcore_read": 0xA3E160,
    "w890_loadline_publication": 0xA3E450,
    "z790_ocmb_control_visibility": 0x8478A0,
    "z790_report_index": 0x381E80,
    "z790_vf_table": 0x393BE0,
}
WINDOWS = {
    "tr5_mb2_apply_bclk": 0xCE5A30,
    "tr5_mb2_refresh": 0xCE67A0,
    "tr5_fallback_metacall": 0xD9DB77,
    "rw_ecram_first_cell": 0xCB4BFE,
    "rw_ecram_grid_publish": 0xCB4E54,
    "rw_ecram_timer": 0xCB4127,
    "rw_ecram_meta_refresh": 0xD9C20B,
    "w790_faon_reader": 0x43DF90,
    "w790_ehv_reader": 0x43CB70,
    "w790_vcore_mask": 0x43E1B7,
    "w890_vrm_refresh": 0xD6D570,
}
GLOBAL_ELF = {
    "linux_initial_token_read": 0x36E0DC,
    "ec_word_status": 0x3A42E1,
    "smbus_read_status": 0x3A5680,
    "thermal_report_temperature": 0x3712F0,
    "board_identity": 0x378B30,
    "x870_vrm_dialog": 0x8EA009,
    "startup_action_visibility": 0x8E43AB,
    "profile_load": 0x765670,
    "profile_save": 0x765F00,
    "w790_dialog_mode": 0x3B717F,
    "w790_board_clock_read": 0xA2CEFA,
    "w890_board_loadline_label": 0xA3E418,
    "w890_rail_slope": 0x3CE010,
    "board_timer_ui_conversion": 0x9CEB5C,
    "tr5_dialog_timer": 0x6984CB,
    "z790_memory_report_publish": 0x6A85A2,
}
GLOBAL_WINDOWS = {
    "ec_word_status": 0x28DFB5,
    "smbus_read_status": 0x28D879,
    "thermal_report_temperature": 0x25F290,
    "board_identity": 0x2780A0,
    "board_router_fallback": 0xBDC618,
    "x870_vrm_dialog": 0xBE4C97,
    "startup_action_visibility": 0xBD9768,
    "profile_load": 0x648E50,
    "profile_save": 0x654250,
    "w790_dialog_mode": 0x3F4B53,
    "w790_board_clock_read": 0xD5B34B,
    "w890_board_first_publication": 0xD66814,
    "w890_rail_slope": 0x43E2B2,
    "board_timer_ui_conversion": 0xCE6241,
    "tr5_board_edit_gate": 0xCE68C8,
    "z790_memory_report_publish": 0x50D2E8,
}


def original_sources():
    with ZipFile(ROOT / "dist/octool-linux.zip") as archive:
        elf = archive.read("octool-linux/octool")
    windows_path = ROOT.parent / "octool-windows/Tool.exe"
    source = runpy.run_path(str(TOOLS / "check-r4-evidence.py"))["Source"]
    return elf, windows_path, {
        "elf": source("elf", elf),
        "windows": source("windows", windows_path.read_bytes()),
    }


def make_views(directory, elf, windows_path, elf_anchors, windows_anchors):
    directory.mkdir(parents=True, exist_ok=True)
    builder = runpy.run_path(str(TOOLS / "rea-tr5-panel-view.py"))
    builder["FUNCTIONS"].clear()
    builder["FUNCTIONS"]["tr5_mb2_refresh"] = (ELF["tr5_mb2_refresh"], 16)
    builder["FUNCTIONS"].update({name: (address, 16) for name, address in elf_anchors.items()})
    builder["DATA"].clear()
    with TemporaryDirectory(dir=directory) as tmp:
        original = Path(tmp) / "octool.elf"
        original.write_bytes(elf)
        elf_view, _ = builder["build"](original)
    pe = runpy.run_path(str(TOOLS / "rea-r5-panel-view.py"))
    pe["WINDOWS_ANCHORS"].clear()
    pe["WINDOWS_ANCHORS"]["tr5_mb2_apply_bclk"] = WINDOWS["tr5_mb2_apply_bclk"]
    pe["WINDOWS_ANCHORS"].update(windows_anchors)
    pe_view, _, _ = pe["windows_view"](windows_path)
    views = {"elf": elf_view, "windows": pe_view}
    for name, data in views.items():
        (directory / f"{name}.exe").write_bytes(data)
    return {name: hashlib.sha256(data).hexdigest() for name, data in views.items()}


def check_firmware(path):
    report = json.loads(path.read_bytes())
    expected = {
        "pei_consumer": "uefi-granite-core-status-consumer.bin",
        "dxe_a": "uefi-granite-topology-provider-a.bin",
        "dxe_b": "uefi-granite-topology-provider-b.bin",
    }
    if (report["schema"] != "octool.r7.x870e.uefi-rea.v1" or report["hardware_accessed"] is not False
            or report["same_boot_verified"] is not False or report["mp5_commit_verified"] is not False
            or sorted(row["role"] for row in report["windows"]) != sorted(expected)):
        raise ValueError("Unexpected firmware observations")
    directory = ROOT / "build/firmware-input"
    for row in report["windows"]:
        name = expected[row["role"]]
        source = (directory / name).read_bytes()
        view = source
        if row["role"] == "pei_consumer":
            header_view = bytearray((directory / "uefi-granite-core-status-consumer.analysis-pe.bin").read_bytes())
            if header_view[0x96] != 0:
                raise ValueError("Unexpected PEI view characteristics")
            header_view[0x96] = 2
            view = bytes(header_view)
        source_offset = int(row["source_file_offset"], 16)
        view_offset = int(row["view_file_offset"], 16)
        raw = bytes.fromhex(row["bytes"])
        if (row["source"] != name or len(raw) != 16
                or hashlib.sha256(source).hexdigest() != row["source_sha256"]
                or hashlib.sha256(view).hexdigest() != row["view_sha256"]
                or source[source_offset:source_offset + 16] != raw
                or view[view_offset:view_offset + 16] != raw
                or int(row["view_base"], 16) + int(row["rva"], 16) != int(row["view_address"], 16)
                or not re.fullmatch(r"ev_[0-9a-f]{64}", row["read_evidence"])
                or row["instruction_status"] != "decoded" or not row["instruction"]
                or not re.fullmatch(r"ev_[0-9a-f]{64}", row["instruction_evidence"])):
            raise ValueError(f"{name}: firmware evidence mismatch")
    print("Verified the three decoded firmware windows against the BIOS module bodies and views.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--views", type=Path)
    mode.add_argument("--check", type=Path)
    mode.add_argument("--check-firmware", type=Path)
    parser.add_argument("--batch", choices=("panels", "routes"), default="panels")
    parser.add_argument("--scratch", type=Path, default=ROOT / ".tmp-codex",
                        help="parent directory for temporary native views during --check")
    args = parser.parse_args()
    if args.check_firmware:
        check_firmware(args.check_firmware)
        return
    elf_anchors, windows_anchors = ((ELF, WINDOWS) if args.batch == "panels"
                                   else (GLOBAL_ELF, GLOBAL_WINDOWS))
    elf, windows_path, sources = original_sources()
    if args.views:
        print(json.dumps(make_views(args.views, elf, windows_path, elf_anchors, windows_anchors), indent=2))
        return
    report = json.loads(args.check.read_bytes())
    if report["schema"] != "octool.r7.shared-rea.v1" or report["hardware_accessed"] is not False:
        raise ValueError("unexpected REA report")
    scratch = args.scratch
    scratch.mkdir(parents=True, exist_ok=True)
    with TemporaryDirectory(prefix="r7-rea-view-", dir=scratch) as tmp:
        digests = make_views(Path(tmp), elf, windows_path, elf_anchors, windows_anchors)
    original_digests = {"elf": hashlib.sha256(elf).hexdigest(),
                        "windows": hashlib.sha256(windows_path.read_bytes()).hexdigest()}
    for key, anchors in (("elf", elf_anchors), ("windows", windows_anchors)):
        group = report[key]
        observations = {row["name"]: row for row in group["observations"]}
        if (len(observations) != len(group["observations"]) or observations.keys() != anchors.keys()
                or digests[key] != group["view_sha256"] or original_digests[key] != group["original_sha256"]):
            raise ValueError(f"{key}: invalid view or anchor set")
        for name, address in anchors.items():
            row = observations[name]
            image = sources[key]
            if (int(row["address"], 16) != image.base + address
                    or bytes.fromhex(row["bytes"]) != image.read(address, 16)
                    or not re.fullmatch(r"ev_[0-9a-f]{64}", row["evidence"])):
                raise ValueError(f"{key}: invalid observation at {address:#x}")
    print(f"Verified {len(elf_anchors)} ELF and {len(windows_anchors)} PE windows at original coordinates.")


if __name__ == "__main__":
    main()

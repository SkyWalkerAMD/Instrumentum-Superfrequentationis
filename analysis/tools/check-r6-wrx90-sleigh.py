#!/usr/bin/env python3
"""Cross-check WRX90E 1405 common and bank-7 instructions with the Ghidra 8051 decoder."""

import argparse
import hashlib
import json
from pathlib import Path
import re
import runpy


HERE = Path(__file__).resolve().parent
R4 = runpy.run_path(str(HERE / "replay-r4-wrx90-tmc-firmware.py"))
SITES = {
    "common": (0x99F7, 0x9A21, 0xE034, 0xAE5B, 0xD01D, 0xD047, 0xD04F, 0xA7A8),
    "bank7": (0x69B3, 0x69B7, 0x668F, 0x66B7, 0x5CA8, 0x5CB1, 0x5CB5, 0x5CD5),
}
LOG_LINE = re.compile(r"\bMBEC ([0-9a-f]{4}) ([0-9a-f]+) (.+?)(?: \(GhidraScript\).*|$)")


def digest(data):
    return hashlib.sha256(data).hexdigest()


def bank_image(mbec, name):
    if name == "common":
        return mbec[:0x10000]
    return mbec[:0x4000] + mbec[0x1C000:0x20000] + mbec[0x8000:0x10000]


def prepare(mbec, directory):
    template = (HERE / "ghidra/Wrx90MbecTmc.java").read_text(encoding="utf-8")
    for name, sites in SITES.items():
        view = bank_image(mbec, name)
        child = directory / name
        child.mkdir(parents=True, exist_ok=True)
        (child / f"{name}.bin").write_bytes(view)
        script = template.replace(R4["COMMON_SHA"], digest(view))
        addresses = ", ".join(f"0x{site:04x}" for site in sites)
        script, count = re.subn(r"int\[\] addresses = \{[^}]+\};",
                                "int[] addresses = {" + addresses + "};", script)
        if count != 1 or digest(view) not in script:
            raise ValueError("8051 Ghidra template changed")
        (child / "Wrx90MbecTmc.java").write_text(script, encoding="utf-8", newline="\n")


def observations(log):
    rows = {}
    for line in log.read_text(encoding="utf-8", errors="strict").splitlines():
        match = LOG_LINE.search(line)
        if match:
            site = int(match[1], 16)
            if site in rows:
                raise ValueError(f"duplicate decoder line at {site:#x}")
            rows[site] = (match[2], match[3].strip())
    return rows


def check_rows(mbec, capsule, captures):
    reports = {}
    for name, sites in SITES.items():
        view = bank_image(mbec, name)
        data = captures[name]
        if set(data) != set(sites):
            raise ValueError(f"unexpected {name} Ghidra sites")
        rows = []
        for site in sites:
            raw, instruction = data[site]
            octets = bytes.fromhex(raw)
            offset = site if name == "common" else site - 0x4000 + 0x1C000
            if (not instruction or not 1 <= len(octets) <= 3 or view[site:site + len(octets)] != octets
                    or mbec[offset:offset + len(octets)] != octets):
                raise ValueError(f"invalid 8051 decoder output for {name} at {site:#x}")
            rows.append(dict(code=hex(site), mbec_offset=hex(offset), bytes=raw, instruction=instruction))
        reports[name] = dict(view_sha256=digest(view), rows=rows)
    return dict(schema="octool.r6.wrx90.sleigh.v1", hardware_accessed=False,
                provider="Ghidra 12.2, 8051:BE:16:default, BinaryLoader at CODE:0",
                capsule_sha256=digest(capsule.read_bytes()), mbec_sha256=digest(mbec), views=reports,
                scope="Each window uses unchanged original CODE bytes. In bank 7, CODE 0x4000..0x7fff maps "
                      "to MBEC file 0x1c000..0x1ffff. SFR and XDATA peripheral semantics are outside the decoder.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cap", type=Path, required=True)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--prepare", type=Path, help="write pinned view files and Ghidra scripts in scratch")
    mode.add_argument("--output", type=Path, help="record two freshly generated script logs")
    mode.add_argument("--check", type=Path, help="check archived sites against the capsule and any supplied logs")
    parser.add_argument("--common-log", type=Path)
    parser.add_argument("--bank7-log", type=Path)
    args = parser.parse_args()
    mbec, _, _, _ = R4["firmware"](args.cap)
    if args.prepare:
        prepare(mbec, args.prepare)
        return
    previous = json.loads(args.check.read_bytes()) if args.check else None
    if args.common_log and args.bank7_log:
        captures = dict(common=observations(args.common_log), bank7=observations(args.bank7_log))
    elif previous and not (args.common_log or args.bank7_log):
        captures = {name: {int(row["code"], 16): (row["bytes"], row["instruction"])
                           for row in previous["views"][name]["rows"]} for name in SITES}
    else:
        parser.error("supply --common-log and --bank7-log together to collect independent decoder output")
    result = check_rows(mbec, args.cap, captures)
    if args.output:
        args.output.write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8", newline="\n")
    if previous is not None and result != previous:
        raise ValueError("decoder output differs from archive")
    print("Verified 8 common and 8 bank-7 CODE instructions in the WRX90E 1405 MBEC image.")


if __name__ == "__main__":
    main()

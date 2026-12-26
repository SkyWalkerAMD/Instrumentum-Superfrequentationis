#!/usr/bin/env python3
"""Check the four successful ADL Times channel captures and the two native text publication sites."""

import argparse
import hashlib
import json
from pathlib import Path
import runpy


ROOT = Path(__file__).resolve().parents[2]
REPORTS = ROOT / "docs/validation"


def collect():
    reference = REPORTS / "r6-z790-a-rea.json"
    layouts = json.loads(reference.read_bytes())["mailbox_layouts"]
    route = json.loads((REPORTS / "r7-route-rea.json").read_bytes())
    _, _, images = runpy.run_path(str(ROOT / "analysis/tools/check-r7-shared-rea.py"))["original_sources"]()
    publication = {}
    for edition in ("elf", "windows"):
        record, = [row for row in route[edition]["observations"] if row["name"] == "z790_memory_report_publish"]
        address = int(record["address"], 16) - images[edition].base
        if images[edition].read(address, 16) != bytes.fromhex(record["bytes"]):
            raise ValueError(f"{edition} text publication window differs")
        publication[edition] = {"rva": hex(address), "bytes": record["bytes"], "rea_evidence": record["evidence"]}
    pages = []
    for layout in layouts:
        rows = []
        for tx in layout["transactions"]:
            low, high = tx["low"], tx["high"]
            if not 0 <= low <= high < 32:
                raise ValueError("Invalid bit range in reference capture")
            reply = int(tx["last_reply"], 16)
            value = (reply >> low) & ((1 << (high - low + 1)) - 1)
            if tx["field"] == "CMD Rate":
                value += 1
            if value != tx["formatted"]:
                raise ValueError(f"Channel {layout['target']}, {tx['field']}: display value differs")
            rows.append({"label": tx["field"], "value": value})
        if len(rows) != layout["formatted_rows"] or len(rows) != 44:
            raise ValueError("Incomplete successful channel capture")
        pages.append({"target": layout["target"], "rows": rows})
    if [page["target"] for page in pages] != [1, 2, 3, 4]:
        raise ValueError("Unexpected channel identities or display order")
    return {"schema": "octool.r7.z790.channel-presentation.v1", "hardware_accessed": False,
            "scope": "Successful Linux channel outputs recovered in R6, independently checked against fixed "
                     "reply words. R7 additionally verifies the Linux and Windows text publication sites. "
                     "Only Linux captured row values are established here.",
            "reference": reference.relative_to(ROOT).as_posix(),
            "reference_sha256_lf": hashlib.sha256(reference.read_bytes().replace(b"\r\n", b"\n")).hexdigest(),
            "publication_sites": publication, "new_original_executions": 0,
            "archived_successful_channel_captures": len(pages),
            "verified_rows": sum(len(page["rows"]) for page in pages), "pages": pages,
            "outstanding": ["Independent Windows row-level formatter parity",
                            "Numeric editor and downstream metadata associations"]}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    args = parser.parse_args()
    result = collect()
    data = (json.dumps(result, indent=2) + "\n").encode("utf-8")
    if args.output:
        args.output.write_bytes(data)
    elif args.check.read_bytes() != data:
        raise ValueError("Archived presentation evidence differs")
    print(f"Verified {result['verified_rows']} displayed values from four successful channel captures.")


if __name__ == "__main__":
    main()

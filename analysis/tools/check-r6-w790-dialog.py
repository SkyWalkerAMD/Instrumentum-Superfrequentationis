#!/usr/bin/env python3
"""Compare W790 standalone VRM captures with both original applications' ordered transactions."""

import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[2]
ORIGINAL = "docs/validation/r6-w790-a-rea.json"
FIXTURES = ["analysis/fixtures/r6-w790-vrm-loadline-apply.json",
            "analysis/fixtures/r6-w790-vrm-loadline-short.json"]
BUILDS = ("linux-1506", "windows-1506")


def sha(data):
    return hashlib.sha256(data).hexdigest()


def capture(case, build, controls):
    """Translate an original scenario's input only. Expected outputs stay in the comparison."""
    rows, devices = [], []
    for row in controls:
        rows.append(["old-" + item["name"] for item in row[:3]] + list(case["combos"]))
    if case["row"] >= 0:
        rows[case["row"]][:3] = [case["vmin"], case["vmax"], case["loadline"]]
    for chip, address in enumerate((0xbe, 0xbc)):
        pages = []
        for page in range(2):
            index = 2 * chip + page
            words = case["initial_words"].get(str(index), {})
            block = case["initial_registers"].get(str(index), {})
            values = [words.get(str(cmd), (31 + index) * cmd) for cmd in (0x2b, 0x24)]
            defaults = ((17, 81, 178, 529)[index], index, index & 1, 0x12 + index)
            values.extend(block.get(str(key), initial) for key, initial in zip((7, 1, 2, 5), defaults))
            pages.append(values)
        devices.append({"address": address, "selected_page": 1 - chip, "selector": 2,
                        "exponent": case["exponents"][chip], "pages": pages})
    transfers = {key: case[key] for key in ("reject_select", "reject_block", "reject_word") if case[key]}
    if case["at_reply"] >= 0:
        transfers["reply_length"] = {"index": case["at_reply"], "length": case["return_length"]}
    if case["missing_word"] >= 0:
        transfers["missing_word"] = case["missing_word"]
    inputs = {"source_build": build, "rows": rows, "devices": devices}
    if transfers:
        inputs["transfers"] = transfers
    action = "vrm-loadline-refresh"
    if case["row"] >= 0:
        inputs["row"] = case["row"]
        action = "vrm-loadline-apply"
    return {"schema": 1, "pci_vendor": 0x8086, "gnr_sp": False, "board": "w790", "action": action, "inputs": inputs}


def original_events(trace, names):
    """Re-encode product events in the original runner's event format for its complete digest."""
    events = []
    for line in trace.splitlines():
        kind, *args = line.split()
        if kind in ("set_index", "set_text"):
            args = [names[args[0]], int(args[1]) if kind == "set_index" else args[1]]
        elif kind == "reply":
            dev, page, selector, size, word = map(int, args)
            # The original memory-backed transport supplies these inert header/trailer bytes.
            data = bytes([0x55, 0xaa, word & 255, word >> 8, 0xed, 0xfe])[:size]
            args = [dev, page, selector, data.hex()]
        elif kind != "notice":
            args = list(map(int, args))
            if kind == "page":
                args[2] = bool(args[2])
            elif kind in ("cd", "write_word"):
                args[-1] = bool(args[-1])
        events.append([kind, *args])
    return events


def compare(case, given, fields, panel):
    expected = case["observation"]
    label = case["input"]["name"]

    def equals(a, b, field):
        if a != b:
            raise ValueError(f"{label} {field}: product {a!r}, original {b!r}")

    equals(fields["vrm_refresh_state"][0], expected["outcome"], "refresh outcome")
    equals(int(fields["vrm_gate"][0]), expected["gate"], "EC gate")
    equals(int(fields["vrm_reply_count"][0]), expected["returned_blocks"], "returned blocks")
    equals(any(k.startswith("pushButton") and f[1] == "Applied!" for k, f in fields.items()),
           expected["applied"], "notice")
    names = {}
    for index, row in enumerate(panel["controls"]):
        device_words = [int(word) for word in fields[f"device_row_{index}"][0].split(",")]
        equals(device_words[2], expected["device_raw"][index], "physical load-line word")
        for j, item in enumerate(row):
            name = item["name"]
            names[name] = int(item["ui_offset"], 16)
            before = given["inputs"]["rows"][index][j]
            setter = expected["qt_rows"][index][j]
            value = before if setter is None else setter
            raw, display = fields[name]
            equals(raw, str(value), name + " setter or retained input")
            if j < 3:
                equals(display, value, name + " text")
            else:
                options = panel["combos_per_row"][j - 3]
                equals(display, options[value] if 0 <= value < len(options) else "", name + " model")
        equals(fields[row[2]["name"]][1], expected["loadline_text"][index], "load-line display")
    events = original_events(fields["vrm_trace"][0], names)
    equals(len(events), expected["total_events"], "event count")
    equals(sha(json.dumps(events, separators=(",", ":")).encode()), expected["event_sha256"], "ordered event SHA-256")
    return len(events)


def core_fields(binary, captures):
    inputs = b"".join((json.dumps(c, separators=(",", ":")) + "\n").encode() for c in captures)
    proc = subprocess.run([str(binary), "--batch"], input=inputs, capture_output=True, timeout=90, check=True)
    if proc.stderr:
        raise RuntimeError(proc.stderr.decode(errors="replace"))
    text = proc.stdout.decode().replace("\r\n", "\n")
    for block in text.rstrip("\n").split("\n\n"):
        fields = {}
        for line in block.splitlines():
            name, raw, display = line.split("\t")
            fields[name] = (bytes.fromhex(raw).decode(), bytes.fromhex(display).decode())
        yield fields


def cli_fields(binary, captures, scratch):
    scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=scratch) as temp:
        path = Path(temp) / "w790-dialog.json"
        for c in captures:
            path.write_text(json.dumps(c), encoding="utf-8")
            proc = subprocess.run([str(binary), "board-panel-decode", "--file", str(path)], capture_output=True,
                                  timeout=30, check=True)
            result = json.loads(proc.stdout)
            if proc.stderr or not result["ok"] or result["data"]["hardware_accessed"] or not result["data"]["offline"]:
                raise RuntimeError("Expected an offline W790 decoder result", result)
            yield {field["control"]: (field["raw"], field["display"]) for field in result["data"]["fields"]}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--core-test", type=Path)
    mode.add_argument("--cli", type=Path)
    parser.add_argument("--scratch", type=Path, help="required for CLI input files")
    dest = parser.add_mutually_exclusive_group()
    dest.add_argument("--output", type=Path, help="write core simulation evidence")
    dest.add_argument("--check", type=Path, help="compare core simulation evidence byte for byte")
    args = parser.parse_args()
    if args.cli and (not args.scratch or args.output or args.check):
        parser.error("--cli requires --scratch and prints its own process count")
    original = json.loads((ROOT / ORIGINAL).read_bytes())
    cases = original["cases"]
    panel = original["panel"]
    ordered = ([(case, build) for case in cases for build in BUILDS] if args.core_test else
               [(case, BUILDS[i % 2]) for i, case in enumerate(cases)])
    captures = [capture(case["input"], build, panel["controls"]) for case, build in ordered]
    results = (core_fields(args.core_test.resolve(), captures) if args.core_test else
               cli_fields(args.cli.resolve(), captures, args.scratch))
    calls, event_count = 0, 0
    for (case, _), given, fields in zip(ordered, captures, results, strict=True):
        event_count += compare(case, given, fields, panel)
        calls += 1
    if args.cli:
        print(f"W790 standalone dialog: {calls} CLI processes matched {event_count} ordered original events")
        return
    proc = subprocess.run([str(args.core_test.resolve())], capture_output=True, timeout=30, check=True)
    match = re.fullmatch(rb"(\d+) successful W790 VRM captures and (\d+) expected rejections\s*", proc.stdout)
    if not match or proc.stderr:
        raise RuntimeError("W790 standalone core tests missing their count", proc.stdout, proc.stderr)
    passed, rejected = map(int, match.groups())
    report = {"schema": "octool.r6.w790-a.sim.v1", "platform": "W790", "hardware_accessed": False,
              "original_report": ORIGINAL, "panel": "w790_vrm_module",
              "public_actions": ["vrm-loadline-apply", "vrm-loadline-refresh"],
              "independent_simulated_cases": passed + rejected, "accepted_cases": passed, "rejected_cases": rejected,
              "paired_build_cases": calls, "distinct_original_inputs": len(cases), "ordered_events": event_count,
              "compared_fields": ["all 28 requested Qt setters or retained controls", "original option text",
                                  "actual words for all four load lines", "EC gate", "CD reply count", "modal",
                                  "byte prefix and full ordered event digest"],
              "legacy_quirk": original["legacy_quirk"],
              "fixtures": {path: sha((ROOT / path).read_bytes().replace(b"\r\n", b"\n")) for path in FIXTURES},
              "limits": ["The independent read/write selectors stop at the simulated EC helper boundary.",
                         "A missing word retains the pre-return state. A returned short vector reaches the original bounds check.",
                         "A captured controller exponent is a signed member; deliberately injected values can exceed constructor values."],
              "test_source": "gui/tests/r6_w790_a_core_test.cpp"}
    data = (json.dumps(report, indent=2) + "\n").encode()
    if args.check and args.check.read_bytes().replace(b"\r\n", b"\n") != data:
        raise ValueError("Archived W790 dialog simulation differs")
    if args.output:
        args.output.write_bytes(data)
    print(f"{passed + rejected} independent W790 inputs; {calls} paired captures matched {event_count} ordered events")


if __name__ == "__main__":
    main()

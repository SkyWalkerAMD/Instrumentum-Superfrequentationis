#!/usr/bin/env python3
"""Compare the public fallback VRM Apply with every archived original eight-edit execution."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[2]
EVIDENCE = ROOT / "docs/validation/r6-trx50-b-rea.json"
FIXTURE = ROOT / "analysis/fixtures/r6-trx50-fallback-vrm-apply.json"
WAIT_FIXTURE = ROOT / "analysis/fixtures/r6-trx50-fallback-vrm-wait.json"
EDITS = (8, 9, 10, 11, 13, 14, 15, 18)


def control(value):
    return f"lineEdit_{value}" if isinstance(value, int) else value


def capture(case):
    data = json.loads(FIXTURE.read_bytes())
    inputs = data["inputs"]
    inputs.update(zip(("probe_6c", "probe_88", "probe_a0"), case["probes"]))
    inputs["edits"] = dict(zip(map(control, EDITS), case["edits"]))
    for key in ("initial_page", "wait_before", "refused"):
        if key in case:
            inputs[key] = case[key]
    return data


def same(actual, expected, label):
    if actual != expected:
        raise ValueError(f"{label}: got {actual!r}; expected {expected!r}")


def check_click(case, fields, catalog):
    by = {row[0]: row for row in fields}
    name = case["case"]
    same(len(by), len(fields), (name, "duplicate IDs"))
    transfers = []
    for n, event in enumerate(case["event_ids"]):
        field, bus, op, addr, cmd, value, accepted, page = catalog[event]
        state = "Accepted" if accepted else "Rejected"
        if page is not None:
            state += f", page {page}"
        transfers.append([f"transfer_{n}", f"{control(field)} {bus} {op}",
                          f"0x{addr:02x} 0x{cmd:02x} 0x{value:04x}", state])
    same([row for row in fields if row[0].startswith("transfer_")], transfers, (name, "transfers"))
    same(by["gate_order"][2].split(), list(map(control, case["gate_order"])), (name, "gates"))
    sources = [[row[0][len("value_"):], row[2]] for row in fields if row[0].startswith("value_")]
    same(sources, [[control(gate), control(src)] for gate, src in case["value_sources"]], (name, "sources"))
    words = {f"word_{bus}_{addr:02x}_{page}_{cmd:02x}": value for bus, addr, page, cmd, value in case["words"]}
    same({row[0]: int(row[2], 16) for row in fields if row[0].startswith("word_")}, words, (name, "words"))
    same(int(by["ec_mode"][3]), case["final_ec_mode"], (name, "EC RAM"))
    same([row[1::2] for row in fields if row[0] == "messageBox"], case["message"], (name, "notice"))
    same(int(by["refresh_dispatch"][2]), case["refresh_calls"], (name, "refresh"))
    if case["wait"]:
        field, bus, op, addr, cmd = case["wait"]
        same(by["wait"][1:], [f"{control(field)} {bus} {op}", f"0x{addr:02x} 0x{cmd:02x}", "Waiting"], name)
    else:
        same("wait" in by, False, name)
    return len(transfers)


def core_results(tool, path, captures):
    path.write_text("".join(json.dumps(data) + "\n" for data in captures), encoding="ascii")
    raw = subprocess.check_output([tool, "--capture-lines", path], timeout=120).decode("utf-8")
    data = []
    fields = None
    for line in raw.splitlines():
        if line.startswith("BEGIN\t"):
            same(fields, None, "nested response")
            same(line.split("\t"), ["BEGIN", "0", "tr5_mb"], "public decoder")
            fields = []
        elif line == "END":
            if fields is None:
                raise ValueError("unexpected end of response")
            data.append(fields)
            fields = None
        else:
            fields.append(line.split("\t"))
    same(fields, None, "unterminated core response")
    same(len(data), len(captures), "core response count")
    return data


def public_cli(tool, path, captures):
    for item in captures:
        path.write_text(json.dumps(item), encoding="ascii")
        output = json.loads(subprocess.check_output([tool, "board-panel-decode", "--file", path], timeout=30))
        data = output["data"]
        same((output["ok"], data["panel"], data["offline"], data["hardware_accessed"]),
             (True, "tr5_mb", True, False), "Linux CLI route")
        yield [[f[k] for k in ("control", "label", "raw", "display")] for f in data["fields"]]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--cli", type=Path)
    mode.add_argument("--core", type=Path)
    parser.add_argument("--scratch", required=True, type=Path)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    args.scratch.mkdir(parents=True, exist_ok=True)
    oracle = json.loads(EVIDENCE.read_bytes())
    cases = oracle["cases"]
    captures = [capture(case["input"]) for case in cases]
    with tempfile.TemporaryDirectory(dir=args.scratch) as work:
        path = Path(work) / "captures.json"
        product = (core_results(args.core.resolve(), path, captures) if args.core else
                   public_cli(args.cli.resolve(), path, captures))
        counts = [check_click(case, fields, oracle["event_catalog"]) for case, fields in zip(cases, product)]
    same(len(counts), len(cases), "checked responses")
    result = {"original_button_comparisons": len(counts), "ordered_transfers": sum(counts),
              "waiting_cases": sum(row["wait"] is not None for row in cases),
              "refusal_cases": sum(bool(row["input"].get("refused")) for row in cases),
              "source_elf_sha256": oracle["source_elf_sha256"],
              "original_report_sha256": hashlib.sha256(EVIDENCE.read_bytes()).hexdigest()}
    if args.output:
        args.output.write_bytes((json.dumps(result, indent=2) + "\n").encode())
    print(json.dumps(result))


if __name__ == "__main__":
    main()

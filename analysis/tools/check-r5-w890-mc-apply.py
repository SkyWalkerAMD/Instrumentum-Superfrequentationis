#!/usr/bin/env python3
"""Compare the W890 MC button CLI with the instruction-replay archive."""
import argparse
import copy
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[2]
FIXTURES = ROOT / "analysis/fixtures"
ORIGINAL = ROOT / "docs/validation/r5-w890-a-rea.json"
NAMES = ("vmin", "vmax", "loadline", "iout", "temp", "dvid")


def check_case(binary, path, full_trace, case, env):
    row = case["row"]
    trace = copy.deepcopy(full_trace)
    if "short_refresh_block_and_length" in case:
        short, length = case["short_refresh_block_and_length"]
        events = trace["ec_trace"]["transactions"]
        position = [i for i, e in enumerate(events) if e["op"] == "read-block"][short]
        del events[position + 1:]
        del events[-1]["bytes"][length:]
    source = case["edits"]
    combos = case["selected_indices"]
    words = case["written_words"]
    operations = []
    for field in NAMES:
        if field not in words:
            continue
        phases = ("stop", "select", "data", "restore") if field in NAMES[:2] else ("stop", "select", "data", "clear", "restore")
        operations.extend((phase, field) for phase in phases)
    assert len(operations) == case["apply_transfers"]
    refused = set(case.get("device_refused_zero_based_apply_transfers", ()))
    rejection = {}
    pages = [[0] * 6 for _ in range(2)]
    selected, gate = 1 - row, 165
    for i, (phase, name) in enumerate(operations):
        if i in refused:
            rejection.setdefault(phase, []).append(name)
        elif phase == "select":
            selected = row
        elif phase == "data":
            pages[selected][NAMES.index(name)] = words[name]
        elif phase in ("stop", "restore"):
            gate = 0 if phase == "stop" else 2
    device = {"vout_exponent": case["base_exponent"], "selected_page": 1 - row, "initial_gate": 165,
              "pages": [[0] * 6 for _ in range(2)], "reject": rejection}
    edits = {f"lineEdit_{13 + 3 * row + i}": v for i, v in enumerate(source)}
    indices = {f"comboBox_{17 + 4 * row + i}": v for i, v in enumerate(combos)}
    capture = {"schema": 1, "board": "w890", "pci_vendor": 0x8086, "gnr_sp": True, "action": "vrm-mc-apply",
               "inputs": {"row": row, "edits": edits, "combos": indices, "base_0x80": device, "refresh_0xac": trace}}
    path.write_text(json.dumps(capture), encoding="utf-8")
    output = subprocess.run([str(binary), "board-panel-decode", "--file", str(path)],
                            env=env, capture_output=True, timeout=30, check=True)
    decoded = json.loads(output.stdout)
    assert not output.stderr and decoded["ok"], (case["case"], decoded)
    data = decoded["data"]
    assert data["offline"] and data["hardware_accessed"] is False
    fields = {f["control"]: f for f in data["fields"]}
    actual = {name: int(fields["mc_write_" + name]["raw"]) for name in NAMES if "mc_write_" + name in fields}
    assert actual == words, (case["case"], actual, words)
    assert (fields["mc_write_address"]["raw"], fields["mc_refresh_address"]["raw"]) == ("128", "172")
    for p in (0, 1):
        assert list(map(int, fields[f"mc_base_page_{p}"]["raw"].split(","))) == pages[p], case["case"]
    assert int(fields["mc_base_active_page"]["raw"]) == selected and int(fields["mc_gate_after_writes"]["raw"]) == gate
    notice = fields["pushButton_5" if row else "pushButton_6"]
    assert [notice["label"], notice["display"]] == case.get("notice", ["Write", "Applied!"])
    widgets = [f for f in data["fields"] if f["control"].startswith(("comboBox_", "lineEdit_"))]
    assert len(widgets) == case["mc_refresh_setters"] and len(trace["ec_trace"]["transactions"]) == case["refresh_transfers"]
    state = "complete" if case["outcome"] == "mc-refreshed" else "short-block"
    assert fields["mc_refresh_state"]["raw"] == state, case["case"]
    assert fields["mc_refresh_gate"]["raw"] == ("2" if state == "complete" else "0")
    if "readback" in case:
        actual_rows = []
        for f in widgets:
            rail, label = f["label"].split(" / ")
            value = int(f["raw"]) if f["control"].startswith("comboBox_") else f["display"]
            actual_rows.append([rail, label, value])
        assert actual_rows == case["readback"], case["case"]
        for page, kind, command, value in case["effective_device_state"]:
            ix = {43: 0, 36: 1}[command] if kind == "word" else {7: 2, 1: 3, 2: 4, 5: 5}[command]
            assert pages[page][ix] == value, case["case"]
    return state


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", required=True, type=Path)
    parser.add_argument("--scratch", required=True, type=Path)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    binary = args.cli.resolve(strict=True)
    source = json.loads(ORIGINAL.read_bytes())
    trace = json.loads((FIXTURES / "board-w890-vrm-mc-ec-refresh.json").read_bytes())["inputs"]
    env = os.environ.copy()
    for var in ("DISPLAY", "WAYLAND_DISPLAY", "QT_QPA_PLATFORM", "DBUS_SESSION_BUS_ADDRESS"):
        env.pop(var, None)
    args.scratch.mkdir(exist_ok=True, parents=True)
    results = {"complete": 0, "short-block": 0}
    with tempfile.TemporaryDirectory(dir=args.scratch) as temp:
        path = Path(temp) / "mc.json"
        for case in source["cases"]:
            try:
                state = check_case(binary, path, trace, case, env)
            except Exception as error:
                raise RuntimeError(case["case"]) from error
            results[state] += 1
    count = sum(results.values())
    assert count == source["case_count"] and all(results.values())
    report = {"cli_sha256": hashlib.sha256(binary.read_bytes()).hexdigest(), "passed_subprocesses": count,
              "original_report_sha256": hashlib.sha256(ORIGINAL.read_bytes()).hexdigest(), "refresh_outcomes": results}
    if args.output:
        args.output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(f"{count} W890 MC Apply CLI comparisons passed")


if __name__ == "__main__":
    main()

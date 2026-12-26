#!/usr/bin/env python3
"""Compare the four independent W890 rail buttons with the public simulated decoder."""
import argparse
from copy import deepcopy
from functools import lru_cache
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[2]
FILES = ROOT / "analysis/fixtures"
EVIDENCE = ROOT / "docs/validation/r6-w890-b-rea.json"
CONTROLS = {"vcore": (1, 1), "faon": (10, 13), "fivra": (4, 5), "ehv": (7, 9),
            "mc0": (13, 17), "mc1": (16, 21)}
NAMES = ("vmin", "vmax", "loadline", "iout", "temp", "dvid")


def control(rail, item):
    first, combo = CONTROLS[rail]
    prefix, n = ("lineEdit", first + item) if item < 3 else ("comboBox", combo + item - 3)
    return prefix if n == 1 else f"{prefix}_{n}"


@lru_cache(maxsize=1)
def baseline():
    names = ("vrm-ec-refresh", "vrm-dual-ec-refresh", "ehv-ec-refresh", "vrm-mc-ec-refresh")
    traces = [json.loads((FILES / f"board-w890-{name}.json").read_bytes())["inputs"]["ec_trace"]["transactions"]
              for name in names]
    def gate(value):
        return dict(op="write-ecram", bank=0, index=4, value=value)
    return [gate(0), *traces[0], gate(2), *traces[1], *traces[2], *traces[3]]


def capture(case, previous=None):
    """Build capture inputs from original-case stimuli and the preceding simulated device registers."""
    trace = deepcopy(baseline())
    if "short_block" in case:
        block, length = case["short_block"]
        stop = [i for i, event in enumerate(trace) if event["op"] == "read-block"][block]
        trace[stop]["bytes"] = trace[stop]["bytes"][:length]
        trace = trace[:stop + 1]
    trace = trace[:case.get("capture_limit", len(trace))]
    rail = case["rail"]
    inputs = dict(rail=rail, edits={control(rail, i): text for i, text in enumerate(case["edits"])},
                  combos={control(rail, 3 + i): n for i, n in enumerate(case["combos"])},
                  mode_reply_at_80=case["mode_reply_at_80"], initial_write_page=case["initial_write_page"],
                  initial_gate=2, initial_registers=previous or [], refused_transfers=case["refused_apply_transfers"],
                  refresh_modes=[0x99, 0x98, 0x99, 0x99, 0x98], refresh_trace=trace)
    return dict(schema=1, board="w890", pci_vendor=0x8086, gnr_sp=True, action="vrm-rail-apply", inputs=inputs)


def registers(text):
    rows = []
    for line in filter(None, text.split(";")):
        addr, page, key, val = line.split(",")
        rows.append([int(addr), int(page), key, int(val)])
    return rows


def ordered_writes(text):
    out = []
    for item in filter(None, text.split(";")):
        op, addr, cmd, data, ok = item.split(",")
        payload = [int(i) for i in data.split(":")] if op == "block" else int(data)
        out.append([op, int(addr), int(cmd), payload, bool(int(ok))])
    return out


def compare(result, case, report):
    rows = result["fields"]
    items = {row["control"]: row for row in rows}
    def raw(key):
        return items[key]["raw"]
    name = case["case"]
    assert raw("rail_outcome") == case["outcome"], name
    assert items[case["button"]]["display"] == "Applied!", name
    for key, original in (("rail_apply_transfers", "apply_transfers"), ("rail_refresh_transfers", "refresh_transfers"),
                          ("rail_published", "published_setters"), ("rail_final_page", "final_write_page")):
        assert int(raw(key)) == case[original], (name, key, raw(key), case[original])
    words = {k: int(raw("rail_write_" + k)) for k in NAMES if "rail_write_" + k in items}
    assert words == case["requested_words"], (name, words)
    events = ordered_writes(raw("rail_apply_trace"))
    assert [i for i, e in enumerate(events) if not e[-1]] == case["refused_apply_transfers"], name
    if "ordered_apply_requests" in case:
        assert events == case["ordered_apply_requests"], (name, events)
    original = report["nominal_readback_by_mode"][hex(case["mode_reply_at_80"])][:case["published_setters"]]
    published = [r for r in rows if r["control"].startswith(("lineEdit", "comboBox"))
                 and r["label"] != "Retained control"]
    assert [r["control"] for r in published] == [control(rail, i) for rail, i, val in original], name
    for row, (rail, i, val) in zip(published, original):
        assert (row["display"] if i < 3 else row["raw"]) == str(val), (name, row, val)
    current = registers(raw("rail_registers"))
    if "device_state" in case:
        ids = {("word", 0x2b): "vmin", ("word", 0x24): "vmax", ("block", 7): "loadline",
               ("block", 1): "iout", ("block", 2): "temp", ("block", 5): "dvid"}
        expected = [[addr, page, ids[kind, cmd], word] for addr, page, kind, cmd, word in case["device_state"]]
        assert sorted(current) == sorted(expected), (name, current, expected)
    return current


def signature(value):
    text = json.dumps(value, sort_keys=True, ensure_ascii=False, separators=(",", ":"))
    return hashlib.sha256(text.encode()).hexdigest()


def matrix(report, evaluate):
    previous = None
    receipts = []
    inputs = set()
    for case in report["cases"]:
        stimulus = capture(case, previous if case["case"].endswith("-step-2") else None)
        result = evaluate(stimulus)
        previous = compare(result, case, report)
        inputs.add(signature([stimulus["inputs"], {}]))
        receipts.append([case["case"], [[r["control"], r["raw"], r["display"]] for r in result["fields"]]])
    # Four separate reads of 0x80 during construction can return different bytes.
    # The first reader always uses the exponent of the VCore parent. Compare all
    # its setters with the independent original 0xf9 window.
    mixed = []
    for rail, vmin, vmax in (("vcore", 64, 153), ("faon", 256, 614), ("ehv", 512, 1228), ("fivra", 256, 614)):
        case = next(item for item in report["cases"] if item["case"] == rail + "-nominal")
        stimulus = capture(case)
        del stimulus["inputs"]["mode_reply_at_80"]
        stimulus["inputs"]["constructor_modes_at_80"] = [0xf9, 0xf7, 0xf6, 0xf8]
        result = evaluate(stimulus)
        by_name = {r["control"]: r for r in result["fields"]}
        assert (int(by_name["rail_write_vmin"]["raw"]), int(by_name["rail_write_vmax"]["raw"])) == (vmin, vmax)
        assert by_name["rail_published"]["raw"] == "42" and by_name["rail_constructor_modes"]["raw"] == "249,247,246,248"
        wanted = report["nominal_readback_by_mode"]["0xf9"]
        actual = [row for row in result["fields"] if row["control"].startswith(("lineEdit", "comboBox"))]
        assert [row["control"] for row in actual] == [control(name, i) for name, i, value in wanted]
        assert [row["raw"] if i >= 3 else row["display"] for row, (name, i, value) in zip(actual, wanted)] == [
            str(value) for name, i, value in wanted]
        inputs.add(signature([stimulus["inputs"], {}]))
        mixed.append([rail, [[r["control"], r["raw"], r["display"]] for r in result["fields"]]])
    return dict(cases=len(receipts), mixed_constructor_cases=len(mixed), evaluated_captures=len(receipts) + len(mixed),
                distinct_inputs=len(inputs), returned_fields_sha256=signature(receipts),
                mixed_returned_fields_sha256=signature(mixed)), inputs


def simulation_report(report, matrix_result, inputs, executable):
    cases = subprocess.run([str(executable), "--case-inputs"], encoding="utf-8", capture_output=True,
                           check=True, timeout=60)
    rows = [json.loads(line) for line in cases.stdout.splitlines()]
    unit = [signature(row[:2]) for row in rows]
    source = "docs/validation/r6-w890-b-rea.json"
    fixtures = [f"analysis/fixtures/r6-w890-rail-{name}.json" for name in ("apply", "short", "modes")]
    unique = set(unit) | inputs
    return {"schema": "octool.r6.w890-rail-apply.sim.v1", "platform": "W890", "track": "B",
            "hardware_accessed": False, "original_report": source,
            "original_report_sha256": hashlib.sha256((ROOT / source).read_bytes()).hexdigest(),
            "original_replays": report["original_instruction_case_count"],
            "independent_simulated_cases": len(unique), "distinct_input_set_sha256": signature(sorted(unique)),
            "core_unit": {"calls": len(unit), "distinct_inputs": len(set(unit)), "expected_invalid": sum(r[2] for r in rows),
                          "inputs_also_in_matrix": len(set(unit) & inputs)},
            "original_comparisons": matrix_result,
            "windows_writer_comparisons_in_elf_matrix": len(report["pe_matched_elf_requests"]),
            "paired_device_sequences": len(report["shared_write_device_sequences"]),
            "fixtures": {name: hashlib.sha256((ROOT / name).read_bytes()).hexdigest() for name in fixtures},
            "entry": "board-panel-decode / vrm-rail-apply; simulated independent w890_vrm_module",
            "publication": {"ordered_devices": ["0xa0", "0xa4", "0xa8", "0xac"],
                            "completed_transfers": [14, 38, 52, 76], "cumulative_setters": [7, 21, 28, 42]},
            "legacy_quirk": report["legacy_quirk"],
            "scope": "EC return data are independently supplied. Captures stop at their last observed event. "
                     "A short returned block raises at index 3. An earlier complete group keeps its new edits. "
                     "The complete refresh differential uses the original Linux ELF. Windows PE executes "
                     "the four original button and writer paths through refresh entry.",
            "r7": "Follow the Windows refresh beyond the four reader calls through MSVC bounds exceptions and Qt setters."}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    binary = parser.add_mutually_exclusive_group(required=True)
    binary.add_argument("--cli", type=Path, help="exercise the public CLI in one subprocess per case")
    binary.add_argument("--core", type=Path, help="exercise r6_w890_b_core_test and its independent unit corpus")
    parser.add_argument("--scratch", type=Path, required=True)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--check", type=Path)
    mode.add_argument("--output", type=Path, help="write a reproducible simulation archive (requires --core)")
    args = parser.parse_args()
    report = json.loads(EVIDENCE.read_bytes())
    if args.core:
        executable = args.core.resolve()
        with subprocess.Popen([str(executable), "--fields"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              encoding="utf-8") as child:
            def evaluate(stimulus):
                child.stdin.write(json.dumps(stimulus) + "\n")
                child.stdin.flush()
                return json.loads(child.stdout.readline())
            try:
                result, inputs = matrix(report, evaluate)
            finally:
                child.stdin.close()
                child.wait(timeout=30)
            assert child.returncode == 0
        archive = simulation_report(report, result, inputs, executable)
        data = (json.dumps(archive, indent=2) + "\n").encode()
        if args.output:
            args.output.write_bytes(data)
        if args.check:
            assert args.check.read_bytes() == data, "W890 simulation archive differs"
        print(f"{result['cases']} original W890 rail comparisons, {result['mixed_constructor_cases']} mixed "
              f"constructors, {archive['independent_simulated_cases']} distinct core inputs.")
    else:
        if args.output:
            parser.error("--output requires --core")
        with tempfile.TemporaryDirectory(dir=args.scratch, prefix="w890-rail-") as scratch:
            path = Path(scratch) / "capture.json"
            def evaluate(stimulus):
                path.write_text(json.dumps(stimulus), encoding="utf-8")
                cmd = [str(args.cli.resolve()), "board-panel-decode", "--file", str(path)]
                run = subprocess.run(cmd, encoding="utf-8", capture_output=True, check=True, timeout=30)
                decoded = json.loads(run.stdout)
                assert decoded["ok"] and not run.stderr, decoded
                data = decoded["data"]
                assert data["offline"] and data["hardware_accessed"] is False
                return data
            result, _ = matrix(report, evaluate)
        if args.check:
            assert json.loads(args.check.read_bytes())["original_comparisons"] == result
        print(f"{result['evaluated_captures']} public Linux CLI W890 rail Apply and ordered refresh comparisons passed.")


if __name__ == "__main__":
    main()

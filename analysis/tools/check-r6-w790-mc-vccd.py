#!/usr/bin/env python3
"""Compare public W790 MC_VCCD results with both OCTool 1.5.06 original slots."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[2]
ORIGINAL = "docs/validation/r6-w790-b-rea.json"
FIXTURES = tuple("analysis/fixtures/r6-w790-mc-vccd-" + name + ".json"
                 for name in ("apply", "short", "refresh"))
TEST = "gui/tests/r6_w790_b_core_test.cpp"


def digest(value):
    encoded = json.dumps(value, sort_keys=True, ensure_ascii=True, separators=(",", ":"))
    return hashlib.sha256(encoded.encode()).hexdigest()


def source_hash(path):
    return hashlib.sha256((ROOT / path).read_bytes().replace(b"\r\n", b"\n")).hexdigest()


def capture(case, source):
    data = json.loads((ROOT / FIXTURES[0]).read_bytes())
    inputs = data["inputs"]
    inputs.update(source_build=source + "-1506", include_trace=True)
    if case.get("action") == "refresh":
        data["action"] = "mc-vccd-refresh"
        del inputs["edits"]
    else:
        inputs["edits"]["lineEdit_5"] = case.get("edit", "1211")
    if "step_limit" in case:
        inputs["step_limit"] = case["step_limit"]
    device = inputs["device"]
    device["page_words"][0][1] = case.get("word_4c", 0x1400)
    for key in ("initial_page", "reject_select", "reject_write", "short_at", "prefix_bytes"):
        if key in case:
            device[key] = case[key]
    return data


def observe(path, data, cli, runner):
    path.write_bytes(json.dumps(data).encode("utf-8"))
    cmd = [cli, "board-panel-decode", "--file", path] if cli else [runner, "--capture", path]
    proc = subprocess.run(cmd, capture_output=True, timeout=20, check=True)
    if proc.stderr:
        raise ValueError(proc.stderr.decode(errors="replace"))
    if cli:
        result = json.loads(proc.stdout)
        out = result["data"]
        if not result["ok"] or not out["offline"] or out["hardware_accessed"] or out["panel"] != "w790_mb":
            raise ValueError("unexpected CLI panel response")
        return {f["control"]: (f["raw"], f["display"]) for f in out["fields"]}
    return {key: (raw, display) for key, raw, display in
            (line.split("\t") for line in proc.stdout.decode("utf-8").splitlines())}


def equal(actual, expected, description):
    if actual != expected:
        raise ValueError(f"{description}: observed {actual!r}, expected {expected!r}")


def compare_panel(fields, expected, name):
    def displayed(key):
        return fields[key][1]

    steps = json.loads(fields["mc_vccd_steps"][0])
    trace = json.loads(fields["mc_vccd_trace"][0])
    selects, reads, writes = json.loads(displayed("mc_vccd_io"))
    got = {
        "status": displayed("mc_vccd_state"), "notice": fields.get("pushButton", ("", ""))[1] == "Applied!",
        "label_12": displayed("label_12"), "qt_uint": json.loads(displayed("mc_vccd_number")),
        "page": int(displayed("mc_vccd_page")), "ec_gate": int(displayed("mc_vccd_gate")),
        "step_count": len(steps), "first_steps": steps[:3], "last_steps": steps[-3:],
        "step_sha256": digest(steps), "select_count": selects, "read_count": reads, "write_count": writes,
        "trace_size": len(trace), "trace_sha256": digest(trace),
        "pages": [json.loads(displayed(k)) for k in ("mc_vccd_page20", "mc_vccd_page2f")],
    }
    if "trace" in expected:
        got["trace"] = trace
    equal(got, expected, name)
    return len(trace)


def compare_word(path, row, cli, runner):
    flag = row["command"] == 0x50
    case = {"edit": "1210"} if flag else {"action": "refresh"}
    available = row["returned_bytes"]
    if available < 2:
        case.update(short_at=int(flag), prefix_bytes=available)
    data = capture(case, row["source"])
    pages = data["inputs"]["device"]["page_words"]
    pages[int(flag)][2 if flag else 1] = row["backing_word"]
    fields = observe(path, data, cli, runner)
    transfers = json.loads(fields["mc_vccd_words"][0])
    addr, command, submission, count, reply = transfers[int(flag)]
    equal([[addr, command, submission]], row["requests"], "EC word request")
    equal([0] * count, row["selected_banks"], "EC bank selections")
    equal(reply, row["delivered_bytes"], "recorded prefix")
    word = (reply[0] | (reply[1] << 8)) if len(reply) == 2 else None
    equal(word, row["word"], "EC word return")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    binary = parser.add_mutually_exclusive_group(required=True)
    binary.add_argument("--cli", type=Path)
    binary.add_argument("--runner", type=Path, help="built r6_w790_b_core_test executable")
    parser.add_argument("--scratch", type=Path, required=True)
    artifact = parser.add_mutually_exclusive_group()
    artifact.add_argument("--check", type=Path)
    artifact.add_argument("--output", type=Path)
    args = parser.parse_args()
    if args.cli and (args.output or args.check):
        parser.error("the simulation receipt also needs the standalone test catalog; use --runner")
    reference = json.loads((ROOT / ORIGINAL).read_bytes())
    args.scratch.mkdir(parents=True, exist_ok=True)
    ordered_events = paired = word_cases = 0
    with tempfile.TemporaryDirectory(dir=args.scratch) as private:
        path = Path(private) / "capture.json"
        for row in reference["cases"]:
            for source in ("linux", "windows"):
                fields = observe(path, capture(row["input"], source), args.cli, args.runner)
                ordered_events += compare_panel(fields, row[source], row["name"] + "/" + source)
                paired += 1
        for row in reference["original_word_prefixes"]:
            compare_word(path, row, args.cli, args.runner)
            word_cases += 1
    if args.runner:
        suite = subprocess.check_output([args.runner], text=True, timeout=30).strip()
        match = re.fullmatch(r"(\d+) accepted captures and (\d+) expected rejections", suite)
        if not match:
            raise ValueError("unexpected standalone catalog: " + suite)
        valid, invalid = map(int, match.groups())
        record = {
            "platform": "W790", "track": "R6 B", "base_commit": "a21e03495347afd0dd85bfb2403a5a41a5436249",
            "hardware_accessed": False, "panel": "w790_mb", "actions": ["mc-vccd-apply", "mc-vccd-refresh"],
            "controls": {"edit": "lineEdit_5", "display": "label_12", "caption": "MC_VCCD"},
            "cli": "octool-cli board-panel-decode --file FILE [--panel-edit lineEdit_5=TEXT]",
            "original_report": ORIGINAL, "original_report_sha256": source_hash(ORIGINAL),
            "source_sha256": {p: source_hash(p) for p in ("gui/core/r6_w790_b.cpp", "gui/core/r6_w790_b.h", TEST)},
            "fixture_sha256": {p: source_hash(p) for p in FIXTURES}, "legacy_quirk": reference["legacy_quirk"],
            "standalone_valid_captures": valid, "standalone_invalid_captures_rejected": invalid,
            "independent_simulated_cases": valid + invalid,
            "paired_original_panel_runs": paired, "paired_original_word_prefixes": word_cases,
            "ordered_original_panel_events_compared": ordered_events,
            "capture": "Device 0xc4 has independent pages 0x20 and 0x2f; each array supplies words 0x48,0x4c,0x50. "
                       "Rejected page and word indices count requests in encounter order. short_at selects one word "
                       "read; prefix_bytes 0 or 1 leaves the EC gate closed. include_trace observes the ordered requests "
                       "and the single-ready-status EC word sequence. step_limit records an open-loop prefix (default "
                       "256, maximum 4096); exhaustion leaves the next writer uncalled and the GUI unpublished.",
            "reproduce": "python analysis/tools/check-r6-w790-mc-vccd.py --runner R6_W790_B_CORE_TEST "
                         "--scratch SCRATCH --check docs/validation/r6-w790-b-sim.json",
        }
        payload = (json.dumps(record, indent=2) + "\n").encode("utf-8")
        if args.output:
            args.output.write_bytes(payload)
        if args.check:
            equal(args.check.read_bytes(), payload, "W790 MC_VCCD simulation receipt")
    print(f"{paired} paired ELF/PE panel executions, {word_cases} EC word prefixes, {ordered_events} ordered events.")


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Compare the SMU context and MP5 two-stage model with the public core or Linux CLI."""

import argparse
import hashlib
import json
from pathlib import Path
import struct
import subprocess

ROOT = Path(__file__).resolve().parents[2]
REPORT = ROOT / "docs/validation/r6-x870e-a-rea.json"
FIXTURES = ROOT / "analysis/fixtures"


def bits(value):
    return struct.unpack("<I", struct.pack("<f", value))[0]


def context(row):
    def words(name):
        return [int(v, 16) if v is not None else None for v in row[name]]
    return {"save_mask": row["save_active_mask"], "restore_mask": row["restore_active_mask"],
            "zero_slots": [] if row["zero_slot"] is None else [row["zero_slot"]],
            "before_save": words("words_before_save"), "previous_save": words("words_in_previous_save"),
            "before_restore": words("words_before_restore")}


def fuse_pairs(n, disabled=(0, 1)):
    return [[0 if i == n and r in disabled else 2+i+r for r in range(2)]
            for i in range(min(n+1, 6))]


def slot_memory(number, n, previous=None):
    # These are the simulated *inputs* of the independent original-instruction
    # run. Slots are adjacent untyped RAM words from offset 0x194 through 0x220.
    words = [None] * 36

    def store(offset, index, value):
        words[(offset-0x194)//4+index] = bits(value)

    axes = ((-1,0,1,2,3,4), (0.5,1,1.5,2,4,4.5))
    for row, (axis, anchor, slope) in enumerate(((0x19c,0x1cc,0x1fc), (0x1b4,0x1e4,0x210))):
        low = (2+number if row == 0 else 18+3*number) + 73*(n < 2)
        for i in range(n):
            store(axis, i, axes[row][i])
        for i in range(max(n-1, 1)):
            store(anchor, i, low)
            store(slope, i, 0)
        if n < 2:
            store(axis, n-2, 0)
            store(anchor, n-2, low)
            store(slope, n-2, 0)
            store(anchor, 0, -1700-number)
    prior = (previous if previous is not None else
             [[bits(900+100*number+20*col+i) for i in range(17)] for col in range(5)])
    return {"record_words": words, "prior_columns": prior}


def model(row, previous=None):
    n = row["fuse_pairs"]
    return {"fuse_pairs": fuse_pairs(n), "frequency_codes": row["frequency_codes"],
            "temperature_codes": [n & 255 for n in row["temperature_anchors"]], "temperature_selectors": [0,2],
            "margin_codes": [n & 1023 for n in row["signed10_fuses"]],
            "receiver_words": [bits(n) for n in row["receiver_signed"]],
            "slots": [slot_memory(i,n,previous[i] if previous is not None else None) for i in range(8)]}


def capture(inputs):
    return {"format":"octool-amd-pm", "schema":1, "version":"0x00620105", "captured_bytes":1828,
            "bclk_mhz":None, "raw_hex":"00"*1828, "granite_context_model_input":inputs}


def write_fixture(path, inputs):
    path.write_text(json.dumps(capture(inputs), separators=(",",":")) + "\n", encoding="utf-8", newline="\n")


def fixture_inputs(report):
    cfg = report["configuration"]["scenarios"]
    normal = next(row for row in cfg if row["save_active_mask"] == row["restore_active_mask"] == 3
                  and row["zero_slot"] is None)
    delayed = next(row for row in cfg if row["save_active_mask"] == row["restore_active_mask"] == 3
                   and row["zero_slot"] == 0x26)
    m = next(row for row in report["model"]["cases"] if row["fuse_pairs"] == 2
             and row["receiver_masks"] == [7,7,1,0,0] and not row["alternate_fuses"])
    normal_inputs = {"context":context(normal), "model":model(m)}
    for slot in normal_inputs["model"]["slots"]:
        # A short capture may omit its prior output columns. Unwritten tails
        # are then returned as null; they are separately checked in differential cases.
        del slot["prior_columns"]
    return {"r6-x870e-context-model.json": normal_inputs, "r6-x870e-context-wait.json":{"context":context(delayed)}}


def check_context(got, row):
    assert got["restored_targets"] == row["restored_targets"]
    assert got["stopped_slot"] == row["stopped_slot"] and got["broadcasts"] == row["broadcasts"]
    assert got["target_words"] == [int(v,16) for v in row["target_words"]]
    assert got["factor_words_if_reinitialized"] == [int(v,16) for v in row["factor_words_after_initialization"]]


def check_model(got, row):
    assert got["common_words"] == [bits(v) for v in row["common_model"]]
    # The independent original replay checks these slopes and their duplicated fifth elements.
    slopes = []
    for r in range(3):
        v = row["common_model"][r*5:r*5+5]
        segment = [bits(b-a) for a,b in zip(v,v[1:])]
        slopes.extend(segment + segment[-1:])
    assert got["slope_words"] == slopes
    assert got["point_count"] == row["core_point_count"]
    assert got["tail_words_per_column"] == row["retained_tail_words_per_column"]
    assert got["last_base_index"] == row["last_base_curve_index"]
    assert got["temperature_words"] == [bits(t) for t in row["temperature_anchors"]]
    assert got["frequency_words"] == [bits(c/10) for c in row["frequency_codes"]]
    cols = got["slot_columns"]
    assert len(cols) == 8 and all(len(s) == 5 and all(len(c) == 17 for c in s) for s in cols)
    assert [c[:got["point_count"]] for c in cols[0]] == row["core0_columns"]
    packed = json.dumps(cols, separators=(",",":")).encode()
    assert hashlib.sha256(packed).hexdigest() == row["core_outputs_sha256"]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--cli", type=Path)
    mode.add_argument("--core", type=Path)
    mode.add_argument("--write-fixtures", action="store_true")
    parser.add_argument("--scratch", type=Path)
    args = parser.parse_args()
    evidence = json.loads(REPORT.read_bytes())
    if args.write_fixtures:
        for name, source in fixture_inputs(evidence).items():
            write_fixture(FIXTURES / name, source)
        return
    if not args.scratch:
        parser.error("supply a project-local --scratch directory")
    args.scratch.mkdir(parents=True, exist_ok=True)
    path = args.scratch / "r6-x870e-context-differential.json"
    scenarios = 0
    calls = 0

    def execute(inputs):
        nonlocal calls
        if args.cli:
            write_fixture(path, inputs)
            p = subprocess.run([str(args.cli.resolve()), "amd-pm-decode", "--file", str(path)],
                               capture_output=True, check=True)
            report = json.loads(p.stdout)["data"]["pm"]
            assert report["granite_context_model_input"] == inputs
            got = report["granite_context_model"]
        else:
            p = subprocess.run([str(args.core.resolve()), "--probe"], input=json.dumps(inputs).encode(),
                               capture_output=True, check=True)
            got = json.loads(p.stdout)
        assert got["same_boot_verified"] is False and got["mp5_commit_verified"] is False
        calls += 1
        return got

    for row in evidence["configuration"]["scenarios"]:
        check_context(execute({"context":context(row)})["context"], row)
        scenarios += 1
    for row in evidence["model"]["cases"]:
        check_model(execute({"model":model(row)})["model"], row)
        scenarios += 1
    for row in evidence["model"]["count_cases"]:
        full = next(item for item in evidence["model"]["cases"] if item["fuse_pairs"] == row["count"])
        inp = model(full)
        inp["fuse_pairs"] = fuse_pairs(row["count"], row["first_zero_sources"])
        check_model(execute({"model":inp})["model"], full)
        scenarios += 1
    ordered = evidence["model"]["ordered_shrink"]
    previous = execute({"model":model(ordered["before"])})["model"]
    check_model(previous, ordered["before"])
    following = execute({"model":model(ordered["after"], previous["slot_columns"])})["model"]
    check_model(following, ordered["after"])
    scenarios += 1
    print(f"{scenarios} original comparison scenarios ({calls} core/CLI invocations): 111 context, "
          "56 models, 19 fuse prefixes, one two-generation shrink. All eight slots matched.")


if __name__ == "__main__":
    main()

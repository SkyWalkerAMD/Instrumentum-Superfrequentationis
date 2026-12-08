#!/usr/bin/env python3
"""Compare the public TR5 power-refresh and paged load-line captures with R6 original instruction results."""
import argparse
from collections import Counter
import hashlib
import json
from pathlib import Path
import re
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[2]
ORIGINAL = ROOT / "docs/validation/r6-trx50-a-rea.json"
FIXTURES = [ROOT / "analysis/fixtures" / name for name in (
    "r6-trx50-fallback-power.json", "r6-trx50-fallback-power-short.json", "r6-trx50-mb2-paged-apply.json")]
SOURCE = ROOT / "gui/core/r6_trx50_a.cpp"
TEST = ROOT / "gui/tests/r6_trx50_a_core_test.cpp"


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def build_captures(original):
    fallback = json.loads(FIXTURES[0].read_bytes())
    main = json.loads(FIXTURES[2].read_bytes())
    for row in original["cases"]:
        args = dict(fallback["inputs"])
        args["prior_display"] = {key: "old " + key for key in row["visible"]}
        source = row["input"]
        for key in ("reply", "initial_pages", "words", "busy", "wait", "abi_length", "refuse"):
            if key in source:
                args[key] = source[key]
        for name in ("6c", "88", "a0"):
            args["probe_" + name] = source.get("probe" + name, False)
        args["coefficient_flag"] = source.get("flag", 0)
        args["alternate_loadline_readback"] = 73
        yield {**fallback, "inputs": args}
    for row in original["mb2_cases"]:
        args = dict(main["inputs"])
        source = row["input"]
        addrs = ("ac", "b0") if row["alt_vrm"] else ("88", "a0")
        args["probe_status"] = 0 if row["alt_vrm"] else 1
        args["initial_pages"] = dict(zip(addrs, source["pages"]))
        args["words"] = dict(zip(addrs, source["words"]))
        args["refuse"] = source.get("refuse", {})
        for key in ("busy", "wait"):
            if key in source:
                args[key] = source[key]
        yield {**main, "inputs": args}


def batch_fields(core, captures):
    stream = "".join(json.dumps(row, separators=(",", ":")) + "\n" for row in captures)
    result = subprocess.run([str(core), "--batch"], input=stream, text=True, check=True, capture_output=True, timeout=60)
    lines = iter(result.stdout.splitlines())
    for capture in captures:
        rc, panel, count = next(lines).split("\t")
        assert rc == "0" and panel == ("tr5_mb" if capture["board"] == "tr5" else "tr5_mb2"), (capture, panel, rc)
        yield [next(lines).split("\t") for _ in range(int(count))]
    assert not list(lines)


def cli_fields(cli, captures, scratch):
    scratch.mkdir(exist_ok=True, parents=True)
    with tempfile.TemporaryDirectory(prefix="trx50-power-", dir=scratch) as temp:
        path = Path(temp) / "capture.json"
        for cap in captures:
            path.write_text(json.dumps(cap), encoding="utf-8")
            r = subprocess.run([str(cli), "board-panel-decode", "--file", str(path)], capture_output=True,
                               check=True, timeout=30)
            data = json.loads(r.stdout)["data"]
            assert data["offline"] and not data["hardware_accessed"] and data["action"] == cap["action"] and not r.stderr
            yield [[f[k] for k in ("control", "label", "raw", "display")] for f in data["fields"]]


def decode_frames(fields):
    frames, events = [], []
    for key, label, raw, display in fields:
        if key.startswith("power_frame_"):
            row = {k: v for k, v in (item.split("=") for item in (raw + " " + display).split())}
            row["op"] = label
            for name in ("page", "issue", "requested", "polls", "word"):
                if name in row:
                    row[name] = int(row[name])
            if "accepted" in row:
                assert row["accepted"] in ("true", "false")
                row["accepted"] = row["accepted"] == "true"
            frames.append(row)
        elif key.startswith("power_event_"):
            events.append([label, raw, int(display)])
    return frames, events


def simulate(original, captures, stream):
    frame_count = event_count = published = 0
    outcomes = Counter()
    index = 0
    for index, (fields, cap) in enumerate(zip(stream, captures), 1):
        values = {key: display for key, _, _, display in fields}
        frames, events = decode_frames(fields)
        if cap["board"] == "tr5":
            row = original["cases"][index - 1]
            trace = original["indexed_traces"][row["trace"]]
            assert frames == trace["frames"] and events == trace["events"], (index, frames, trace)
            assert values["power_controllers"] == " ".join(row["constructor_addresses"])
            assert int(values["power_ec_mode"]) == row["final_ec_mode"]
            assert values["power_outcome"] == row["outcome"]
            for key, expected in row["visible"].items():
                assert values[key] == (str(expected).lower() if isinstance(expected, bool) else expected), (index, key)
            event_count += len(events)
            published += sum(f[0] in row["visible"] and f[2] != "Previous display" for f in fields)
        else:
            row = original["mb2_cases"][index - len(original["cases"]) - 1]
            assert frames == row["frames"], (index, frames, row["frames"])
            assert values["pushButton_2"] == "Applied!"
            modal = next(f for f in fields if f[0] == "pushButton_2")
            assert modal[2] == "EC mode " + str(row["ec_mode_at_notice"])
            published_clocks = [name for name, _, _, _ in fields if name in ("d1_5", "d1_6")]
            assert published_clocks == row["visible_before_wait"][:2]
            assert [values["label_20"], values["label_27"]] == row["labels"]
            addrs = tuple(cap["inputs"]["words"])
            assert [int(values["page_" + a]) for a in addrs] == row["final_pages"]
            assert [[int(values[f"word_{a}_{p}"]) for p in (0, 1)] for a in addrs] == row["actual_words"]
            assert (values["power_outcome"] == "returned") == (row["outcome"] == "returned")
            if row["outcome"] != "returned":
                assert values["power_outcome"] == "waiting " + row["input"]["wait"]
        frame_count += len(frames)
        outcomes[row["outcome"]] += 1
    assert index == len(captures) and next(stream, None) is None
    return dict(fallback_captures=len(original["cases"]), mb2_captures=len(original["mb2_cases"]),
                total_captures=index, ordered_frames=frame_count, fallback_gate_and_vector_events=event_count,
                fallback_observed_controls_published=published, outcomes=dict(sorted(outcomes.items())))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    backend = parser.add_mutually_exclusive_group(required=True)
    backend.add_argument("--core-test", type=Path)
    backend.add_argument("--cli", type=Path)
    parser.add_argument("--scratch", type=Path, help="project-local directory for real CLI captures")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--check", type=Path)
    mode.add_argument("--output", type=Path)
    args = parser.parse_args()
    if args.cli and (not args.scratch or args.output):
        parser.error("CLI comparison needs --scratch; the archive uses the core executable's independent case counts")
    original = json.loads(ORIGINAL.read_bytes())
    caps = list(build_captures(original))
    stream = batch_fields(args.core_test.resolve(), caps) if args.core_test else cli_fields(
        args.cli.resolve(), caps, args.scratch)
    archival = dict(schema="octool.r6.trx50-a-simulation.v1", platform="TRX50", track="A", hardware_accessed=False,
                    scope="First fallback power pair and fixed load-line readers. Clock values, alternate 0x40 "
                          "load-line result and final checkbox return are independent original callback inputs. "
                          "The main-window path records the two physical 0x28 pages of both devices, the modal "
                          "and the pair of load-line labels. Other main-window telemetry is outside this capture.",
                    original_report=str(ORIGINAL.relative_to(ROOT).as_posix()), original_sha256=sha(ORIGINAL),
                    original_replays=original["original_instruction_cases"], legacy_quirk=original["legacy_quirk"],
                    fixtures={f.relative_to(ROOT).as_posix(): sha(f) for f in FIXTURES},
                    implementation={f.relative_to(ROOT).as_posix(): sha(f) for f in (SOURCE, TEST)},
                    differential=simulate(original, caps, stream))
    if args.core_test:
        totals = subprocess.check_output([str(args.core_test.resolve())], text=True).strip()
        match = re.fullmatch(r"(\d+) voltage and probe cases, (\d+) interruption cases, (\d+) paged write cases, "
                             r"(\d+) malformed captures; (\d+) total", totals)
        assert match, totals
        counts = [int(value) for value in match.groups()]
        assert sum(counts[:-1]) == counts[-1]
        archival["independent_simulated_cases"] = counts[-1]
        archival["independent_groups"] = dict(zip(("voltage_and_probes", "interruptions", "paged_writes", "malformed"),
                                                   counts[:-1]))
    if args.check:
        saved = json.loads(args.check.read_bytes())
        assert all(saved[k] == v for k, v in archival.items()), "Archived TR5 simulation differs"
    if args.output:
        args.output.write_bytes((json.dumps(archival, indent=2) + "\n").encode())
    print(f"{len(caps)} public TR5 captures; {archival['differential']['ordered_frames']} ordered SMBus frames matched")


if __name__ == "__main__":
    main()

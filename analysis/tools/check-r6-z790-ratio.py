#!/usr/bin/env python3
"""Compare the recovered Z790 OCMB controls with the archived original ELF executions."""
import argparse
from contextlib import nullcontext
import json
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
DEFAULT_REPORT = ROOT / "docs/validation/r6-z790-b-rea.json"


def document(action, inputs):
    return {"schema": 1, "board": "z790", "pci_vendor": 0x8086, "action": action,
            "inputs": {"pci_device": 0xa700, "hedt_bdf": -1, **inputs}}


def cases(report):
    for name, action in (("cases", "ocmb-ratio-write"), ("readback_cases", "ocmb-ratio-read")):
        for case in report[name]:
            yield name, case, document(action, case["input"])
    for case in report["wrapper_cases"]:
        if case["copied_to_outputs"] is None:
            continue
        targeted = case["target_argument"] is not None
        reads = [] if targeted else ["0x0000000000000000"]
        reads.append({"transfer_result": case["transfer_result"], "transfer_word": case["transfer_word"],
                      "stack_seed": case["synthetic_stack_seed"]})
        inp = {"view": "panel" if targeted else "global-refresh", "ordinal": 0,
               "groups": [3], "targets": [case["target_argument"] or 0], "reads": reads}
        yield "wrapper_reads", case, document("ocmb-ratio-read", inp)


def compare(group, case, rows):
    fields = {f["control"]: f for f in rows}
    if group == "wrapper_reads":
        targeted = case["target_argument"] is not None
        assert fields["read_0" if targeted else "read_1"]["raw"] == case["copied_to_outputs"]
        if targeted:
            assert fields["target_0"]["display"] == case["events"][0][1]
        return
    orig, inputs = case["original"], case["input"]
    events = [f for f in rows if re.fullmatch(r"(read|get|set)_\d+", f["control"])]
    assert len(events) == len(orig["events"])
    for event, native in zip(events, orig["events"]):
        expected_target = "global" if native["target"] is None else f'CPU {native["target"]}'
        assert event["label"] == expected_target
        if native["op"] == "read":
            assert event["control"].startswith("read_")
            assert (event["raw"], event["display"]) == (native["outputs"], native["phase"])
        else:
            key = "set" if "mock_accepted" in native else "get"
            assert event["control"].startswith(key + "_") and event["raw"] == native["word"]
            if key == "set":
                assert (event["display"] == "accepted") == native["mock_accepted"]
    lookups = [(f["control"].split("_")[0], int(f["raw"])) for f in rows
               if re.fullmatch(r"(group|target)_index_\d+", f["control"])]
    assert lookups == [tuple(item) for item in orig["lookups"]]
    stop = orig["boundary"]
    assert ("boundary" in fields) == bool(stop)
    if stop:
        assert fields["boundary"]["raw"] == stop["kind"]
        assert fields["boundary"]["display"] == (stop.get("phase") or stop["vector"])
        if stop["kind"] == "std::out_of_range":
            assert fields["boundary_index"]["display"] == stop["index_as_size_t"]
            assert int(fields["boundary_size"]["raw"]) == stop["size"]
    if group == "cases":
        assert fields["lineEdit_75"]["visible"] == (inputs["option"] == 5)
        assert fields["label_68"]["visible"] == (inputs["option"] == 5)
        assert fields["domain_2"]["raw"] == str(inputs["option"])
        assert [int(fields[k]["raw"]) for k in ("converted_ratio", "selected_core") if k in fields] == orig["converted"]
        assert ("notice" in fields) == bool(orig["dialog"])
        if orig["dialog"]:
            assert (fields["notice"]["raw"], fields["notice"]["display"]) == tuple(orig["dialog"][1:])
    else:
        assert ("ratio" in fields) == bool(orig["published"])
        if orig["published"]:
            assert float(fields["ratio"]["display"]) == float(orig["published"][-1])
        assert ("global_sample" in fields) == (orig["global_sample"] is not None)
        if orig["global_sample"] is not None:
            assert int(fields["global_sample"]["raw"]) == orig["global_sample"]


def probe(binary, jobs):
    payload = "".join(json.dumps(doc) + "\n" for _, _, doc in jobs).encode()
    result = subprocess.run([str(binary), "--probe"], input=payload, capture_output=True, check=True, timeout=90)
    assert not result.stderr
    lines = result.stdout.decode().replace("\r\n", "\n").split("\n")
    rows = []
    for line in lines:
        if line == "END":
            yield rows
            rows = []
        elif line:
            control, label, raw, display, visible = line.split("\t")
            rows.append({"control": control, "label": label, "raw": raw, "display": display, "visible": visible == "1"})
    assert not rows


def cli_results(binary, jobs, scratch):
    path = scratch / "ratio-capture.json"
    for _, _, doc in jobs:
        path.write_text(json.dumps(doc), encoding="utf-8")
        process = subprocess.run([str(binary), "board-panel-decode", "--file", str(path)],
                                 capture_output=True, check=True, timeout=20)
        result = json.loads(process.stdout)
        assert not process.stderr and result["ok"] and result["data"]["hardware_accessed"] is False
        yield result["data"]["fields"]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    route = parser.add_mutually_exclusive_group(required=True)
    route.add_argument("--probe", type=Path, help="R6 Z790 B core test executable")
    route.add_argument("--cli", type=Path, help="installed or built Linux octool-cli")
    parser.add_argument("--report", type=Path, default=DEFAULT_REPORT)
    parser.add_argument("--scratch", type=Path, help="parent for temporary CLI captures")
    args = parser.parse_args()
    archive = json.loads(args.report.read_bytes())
    jobs = list(cases(archive))
    if args.probe:
        items = subprocess.check_output([str(args.probe), "--domains"], timeout=20).decode().splitlines()
        assert items == archive["constructor_items"]
    if args.cli and not args.scratch:
        parser.error("--cli requires --scratch")
    with (tempfile.TemporaryDirectory(dir=args.scratch, prefix="r6-ratio-") if args.cli else nullcontext(None)) as tmp:
        results = cli_results(args.cli, jobs, Path(tmp)) if args.cli else probe(args.probe, jobs)
        counts = {}
        n = 0
        for rows in results:
            group, case, _ = jobs[n]
            try:
                compare(group, case, rows)
            except (AssertionError, KeyError) as error:
                raise ValueError(f"case {n}, {group}, {case.get('case', case.get('wrapper_rva'))}") from error
            counts[group] = counts.get(group, 0) + 1
            n += 1
        assert n == len(jobs)
    print(json.dumps({**counts, "total": n}))


if __name__ == "__main__":
    main()

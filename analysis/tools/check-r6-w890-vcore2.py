#!/usr/bin/env python3
"""Compare the simulated W890 Vcore2 refresh with each original motherboard instruction replay."""
import argparse
from collections import Counter
import hashlib
import json
from pathlib import Path
import re
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[2]
ORIGINAL = ROOT / "docs/validation/r6-w890-a-rea.json"
FIXTURES = ("analysis/fixtures/r6-w890-vcore2-refresh.json", "analysis/fixtures/r6-w890-vcore2-ac-short.json")
SOURCE = "gui/core/r6_w890_a.cpp"
TEST = "gui/tests/r6_w890_a_core_test.cpp"
PRIOR = ("prior B0", "prior AC")
LABELS = ("label_9", "label_18")
DEFAULT_PAGES = [[0x11, 0x22, 0xac, 0xf0], [0x33, 0x44, 0x55, 0x84]]


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def captured(source):
    devices = []
    for index, prefix in enumerate(("first", "ac")):
        word = index == 0 and source.get("force_word21", False)
        transport = "registers" if word else source.get(prefix + "_boundary", "vector")
        device = {"address": (0xa4 if source["probe_status"] & 31 else 0xb0) if index == 0 else 0xac,
                  "selected_page": source.get("initial_page", 0) if index == 0 else 0,
                  "select_accepted": source.get("selection_accepted", True) if index == 0 else True,
                  "transport": transport}
        if transport != "unobserved":
            device["pages"] = source.get(prefix + "_pages", DEFAULT_PAGES)
        if transport == "registers":
            device["statuses"] = source.get("statuses", [0x80])
        devices.append(device)
    data = {"b4_probe_status": source["probe_status"], "vout_modes": source["vout_modes"],
            "devices": devices, "prior_labels": list(PRIOR), "late_ocp_cut": source.get("late_ocp_cut", False),
            "counterfactual_gnr_clear": not source["global_gnr"], "counterfactual_word21": source.get("force_word21", False)}
    return {"schema": 1, "board": "w890", "pci_vendor": 32902, "gnr_sp": True, "action": "board-vcore2-refresh",
            "inputs": data}


def compare(row, actual, constructor):
    by = {name: (raw, text) for name, raw, text in actual}
    assert len(by) == len(actual)
    source, expected = row["input"], row["observed"]
    assert by["controller_mode"][1] == ("counterfactual word 0x21" if source.get("force_word21") else "constructor CD mode")
    assert by["gnr_conversion"][1] == ("set" if source["global_gnr"] else "counterfactual clear")
    for i, prefix in enumerate(("first", "ac")):
        obj = constructor["objects"][i]
        assert int(by[prefix + "_address"][1]) == obj["address"]
        assert obj["controller_mode"] == 1
        for page in range(2):
            assert int(by[f"vout_mode_{page}_exponent"][1]) == obj["exponents"][page]
            assert int(by[f"vout_mode_{page}_format"][1]) == obj["formats"][page]

    events, returned = [], []
    for key, raw, value in actual:
        prefix, _, op = key.partition("_")
        if prefix not in ("first", "ac"):
            continue
        address = int(by[prefix + "_address"][1])
        if op == "reader":
            events.append(["reader", int(value)])
        elif op in ("gate_stop", "gate_start"):
            events.append(["gate", int(value)])
        elif op == "select":
            page = int(value)
            events.append(["select", address, 1, raw == "accepted", page])
        elif op in ("cd_request", "cd_clear"):
            events.append(["write-cd", address, page, list(bytes.fromhex(value))])
        elif op == "read":
            kind = "read-word" if prefix == "first" and source.get("force_word21") else "read-block"
            events.append([kind, address, page, value])
        elif op == "returned":
            returned.append(int(value))
    assert (events, returned) == (expected["events"], expected["returned_readers"])
    assert by["outcome"][1] == expected["outcome"]
    assert int(by["ec_gate"][1]) == expected["gate"]
    assert int(by["qt_setters"][1]) == expected["qt_setters"]
    for i, name in enumerate(LABELS):
        value = expected["published"].get(name)
        assert by[name] == ((value, value) if value is not None else ("", PRIOR[i]))
    error = expected["range_error"]
    assert ("range_index" in by) == ("range_length" in by) == (error is not None)
    if error:
        assert int(by["range_index"][1]) == error["index"] and int(by["range_length"][1]) == error["length"]
    transfer = expected["ec_read"]
    starts = [prefix for prefix in ("first_", "ac_") if prefix + "launches" in by]
    assert len(starts) == int(transfer is not None)
    if transfer:
        prefix = starts[0]
        for name in ("launches", "polls", "delays", "length_writes"):
            assert int(by[prefix + name][1]) == transfer[name]
        assert [int(bank) for bank in by[prefix + "data_banks"][1].split()] == transfer["data_banks"]
        assert transfer["kind"] == ("word" if prefix == "first_" and source.get("force_word21") else "block")
    return len(events)


def probe_fields(binary, captures):
    stream = "".join(json.dumps(capture) + "\n" for capture in captures)
    proc = subprocess.run([str(binary)], input=stream, text=True, capture_output=True, check=True, timeout=90)
    lines = iter(proc.stdout.splitlines())
    for _ in captures:
        rc, panel, _, count = next(lines).split("\t")
        assert (rc, panel) == ("0", "w890_mb")
        yield [next(lines).split("\t")[:3] for _ in range(int(count))]
    assert not list(lines)


def cli_fields(binary, captures, scratch):
    scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=scratch, prefix="w890-vcore2-") as case_dir:
        path = Path(case_dir) / "capture.json"
        for capture in captures:
            path.write_text(json.dumps(capture), encoding="utf-8")
            result = subprocess.run([str(binary), "board-panel-decode", "--file", str(path)],
                                    capture_output=True, check=True, timeout=30)
            doc = json.loads(result.stdout)
            assert not result.stderr and doc["ok"] and doc["data"]["offline"] and not doc["data"]["hardware_accessed"]
            assert doc["data"]["panel"] == "w890_mb"
            yield [(f["control"], f["raw"], f["display"]) for f in doc["data"]["fields"]]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    backend = parser.add_mutually_exclusive_group(required=True)
    backend.add_argument("--probe", type=Path, help="r4-workstation-boundary-probe linked to the shared core")
    backend.add_argument("--cli", type=Path, help="run one public Linux CLI process per original capture")
    parser.add_argument("--temp-dir", "--scratch", type=Path, help="project-local scratch for CLI captures")
    parser.add_argument("--core-test", type=Path, help="also run the independent W890 A unit-test executable")
    output = parser.add_mutually_exclusive_group()
    output.add_argument("--output", type=Path)
    output.add_argument("--check", type=Path)
    args = parser.parse_args()
    if not __debug__:
        raise RuntimeError("Python assertions must be enabled")
    if args.cli and not args.temp_dir:
        parser.error("--cli requires --temp-dir")
    archive = json.loads(ORIGINAL.read_bytes())
    cases = archive["cases"]
    constructors = {(row["probe_status"], tuple(row["constructor_vout_mode_at_6c"])): row
                    for row in archive["constructors"]}
    captures = [captured(row["input"]) for row in cases]
    records = (cli_fields(args.cli.resolve(), captures, args.temp_dir) if args.cli
               else probe_fields(args.probe.resolve(), captures))
    passed, events = Counter(), 0
    for row, fields in zip(cases, records):
        src = row["input"]
        try:
            events += compare(row, fields, constructors[src["probe_status"], tuple(src["vout_modes"])])
        except Exception as error:
            raise RuntimeError(src["name"]) from error
        passed[row["observed"]["outcome"]] += 1
    assert next(records, None) is None and sum(passed.values()) == len(cases) == archive["counts"]["refresh_replays"]
    report = {"schema": 1, "platform": "W890", "track": "A", "action": "board-vcore2-refresh",
              "hardware_accessed": False, "source_elf_sha256": archive["source_elf_sha256"],
              "original_evidence": "docs/validation/r6-w890-a-rea.json", "original_evidence_sha256": sha(ORIGINAL),
              "source_sha256": {name: sha(ROOT / name) for name in (SOURCE, TEST)},
              "fixture_sha256": {name: sha(ROOT / name) for name in FIXTURES}, "legacy_quirk": archive["legacy_quirk"],
              "original_comparisons": {"matched_refreshes": len(cases), "distinct_constructors": len(constructors),
                                       "ordered_events": events, "outcomes": dict(sorted(passed.items()))},
              "scope": "Both Vcore2 getters and the final label publication boundary. Other voltage, clock, loadline "
                       "and OCP values come from mock callbacks in the original replay. A returned short C++ vector, "
                       "a missing vector and a stopped EC register transcript have separate outcomes. The original "
                       "motherboard constructor selects CD mode; word 0x21 and clearing GNR are explicit counterfactuals."}
    if args.core_test:
        line = subprocess.check_output([str(args.core_test.resolve())], text=True, timeout=90).strip()
        match = re.fullmatch(r"(\d+) probe, format and voltage cases; (\d+) publication and page cases; "
                             r"(\d+) EC register cases; (\d+) malformed captures; (\d+) total", line)
        assert match, line
        counts = list(map(int, match.groups()))
        assert counts[-1] == sum(counts[:-1]) and all(counts)
        report["independent_simulated_cases"] = counts[-1]
        report["independent_groups"] = dict(zip(("probe_and_voltage", "publication", "ec_registers", "invalid"), counts))
    if args.check:
        saved = json.loads(args.check.read_bytes())
        assert all(saved[key] == value for key, value in report.items())
    if args.output:
        args.output.write_bytes((json.dumps(report, indent=2) + "\n").encode())
    print(f"{len(cases)} W890 public captures and {events} ordered events matched")


if __name__ == "__main__":
    main()

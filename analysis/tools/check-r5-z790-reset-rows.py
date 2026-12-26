#!/usr/bin/env python3
"""Compare public CLI memory decoding to R5 original MMIO and mailbox executions."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile


def word(value, digits):
    return f"0x{value:0{digits}x}"


def rtl(slot):
    return [word(0 if i == slot else 0xffffffffffffffff, 16) for i in range(4)]


def observations(case):
    document = {
        "format": "octool-intel-adl-reset-rows-v1", "cpu": "intel-06_b7", "host_bridge": "8086:a700",
        "rtl": rtl(2 if case["bank"] else 0), "set_text_observed": case["set_text_executed"], "mmio_reads": [],
    }
    for i, native in enumerate(case["fields"]):
        item = {"field": native["field"], "offset": word(int(native["offset"], 16), 8)}
        if i == len(case["inputs"]):
            assert native["state"] == "not_captured"
            item["kmod_result"] = {"completion_reads": []}
        elif case["mode"] == "kmod":
            states, returned_word, status = case["inputs"][i]
            result = {"completion_reads": [word(x, 16) for x in states], "request_status": status}
            if returned_word is not None:
                result["returned_word"] = word(returned_word, 16)
            item["kmod_result"] = result
        else:
            state, returned_word = case["inputs"][i]
            if state == "mapped":
                item["raw"] = word(returned_word, 8)
            else:
                item[{"null_mapping": "mapping_failed", "mapped_word_missing": "mapped_word_missing",
                      "mapping_result_missing": "mapping_unobserved"}[state]] = True
        document["mmio_reads"].append(item)
    if not case["set_text_executed"] and case["reads_entered_in_group"] == 6:
        # Original capture reached the sixth accessor. No completion was sampled.
        document["following_read"] = {"offset": word(case["bank"] * 0x10000 + 0xe074, 8),
                                      "kmod_result": {"completion_reads": []}}
    return document


def check_group(case, result):
    assert result["set_text_observed"] == case["set_text_executed"] and len(result["fields"]) == 5
    for i, native in enumerate(case["fields"]):
        row = result["fields"][i]
        assert (row["name"], int(row["offset"], 16), row["buffered"], row["confirmed"]) == (
            native["field"], int(native["offset"], 16), native["value"], native["confirmed"]
        ), (case["case"], native, row)
        assert row["display"] == (native["value"] if case["set_text_executed"] else None)
        if "completion_reads_consumed" in native:
            assert row["samples_consumed"] == native["completion_reads_consumed"]
    for row in result["fields"][len(case["fields"]):]:
        assert row["buffered"] is None and row["display"] is None and not row["confirmed"]


def compare(cli, report, scratch):
    calls = []
    path = scratch / "capture.json"

    def run(capture, name):
        path.write_text(json.dumps(capture), encoding="utf-8")
        data = json.loads(subprocess.check_output([str(cli), "intel-memory-decode", "--file", str(path)]))
        assert data["ok"], (name, data)
        calls.append(name)
        return data["data"]["memory"]

    for case in report["cases"]:
        check_group(case, run(observations(case), case["case"]))
    sample = {c["bank"]: c for c in report["cases"] if c["case"] == "five distinct read words"}
    for i, case in enumerate(report["dual_source"]):
        bank = case["mmio_controller"]
        document = observations(sample[bank])
        document["set_text_observed"] = case["mmio_published"] is not None
        if not document["set_text_observed"]:
            document["following_read"] = {"offset": word(bank * 0x10000 + 0xe074, 8),
                                          "kmod_result": {"completion_reads": []}}
        mailbox = case["mailbox"]
        count = case["mailbox_supplied_replies"]
        replies = [int(case["mailbox_first_reply"], 16)] * (count - 1) + [int(case["mailbox_last_reply"], 16)]
        document["trefsbrd_sources"] = {
            "mmio": {"offset": word(bank * 0x10000 + 0xe008, 8), "raw": word(int(case["mmio_input"], 16), 8)},
            "mailbox": {"rtl": rtl((1, 3, 2, 4).index(case["target"])), "selected_row": 0,
                        "request": word(int(mailbox["request"], 16), 16), "reads": [word(x, 16) for x in replies]},
        }
        result = run(document, "trefsbrd pair " + str(i + 1))
        mmio, adl = result["fields"][5:]
        assert (mmio["buffered"], mmio["display"]) == (case["mmio_staged"], case["mmio_published"])
        assert (adl["target_id"], adl["last_reply"], adl["buffered"], adl["display"], adl["confirmed"]) == (
            case["target"], word(int(mailbox["last_reply"], 16), 16), mailbox["formatted"],
            mailbox["formatted"], mailbox["confirmed"]
        )
    return calls


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cli", type=Path)
    parser.add_argument("replay", type=Path)
    parser.add_argument("--scratch", required=True, type=Path)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    report = json.loads(args.replay.read_bytes())
    args.scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.scratch) as tmp:
        cli = args.cli.resolve()
        calls = compare(cli, report, Path(tmp))
    summary = {"hardware_accessed": False, "passed_subprocesses": len(calls), "cases": calls,
               "mmio_groups": len(report["cases"]), "dual_source_pairs": len(report["dual_source"]),
               "cli_sha256": hashlib.sha256(cli.read_bytes()).hexdigest(),
               "replay_sha256": hashlib.sha256(args.replay.read_bytes()).hexdigest()}
    if args.output:
        args.output.write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
    print(f"{len(calls)} Z790 reset timing groups and dual-source comparisons matched the original ELF")


if __name__ == "__main__":
    main()

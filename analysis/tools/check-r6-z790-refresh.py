#!/usr/bin/env python3
"""Compare Z790 refresh timing groups, independent tREFi reads and source layouts with the original ELF."""

import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile


RESET = (("reset_on_command", 0xe0bc), ("reset_delay", 0xe0bc), ("tCAL", 0xe088),
         ("tXPDLL", 0xe050), ("tXP", 0xe050))


def word(value, width):
    return f"0x{value:0{width}x}"


def rtl(slot):
    return [word(0 if i == slot else 0xffffffffffffffff, 16) for i in range(4)]


def observation(raw, mode):
    if raw is None:
        return {"kmod_result": {"completion_reads": []}} if mode == "kmod" else {"mapping_unobserved": True}
    if isinstance(raw[0], list):
        samples, result, status = raw
        record = {"completion_reads": [word(x, 16) for x in samples], "request_status": status}
        if result is not None:
            record["returned_word"] = word(result, 16)
        return {"kmod_result": record}
    state, result = raw
    if state == "mapped":
        return {"raw": word(result, 8)}
    flag = {"null_mapping": "mapping_failed", "mapped_word_missing": "mapped_word_missing",
            "mapping_result_missing": "mapping_unobserved"}[state]
    return {flag: True}


def group_capture(case):
    bank = case["bank"] << 16
    mode = case["mode"]
    zero = observation(([1], 0, "ok") if mode == "kmod" else ("mapped", 0), mode)
    reads = [dict(field=name, offset=word(bank + addr, 8), **zero) for name, addr in RESET]
    for i, entry in enumerate(case["fields"]):
        raw = case["inputs"][i] if i < len(case["inputs"]) else None
        reads.append(dict(field=entry["field"], offset=word(int(entry["offset"], 16), 8),
                          **observation(raw, mode)))
    capture = dict(format="octool-intel-adl-refresh-rows-v1", cpu="intel-06_b7", host_bridge="8086:a700",
                   rtl=rtl(2 if bank else 0), mmio_reads=reads, simulated_d800_type=case["simulated_d800_type"],
                   set_text_observed=case["set_text_executed"])
    if case["following_wait"]:
        capture["following_read"] = dict(offset=word(bank + 0xe440, 8), **observation(None, mode))
    return capture


def check_group(case, result):
    rows = result["fields"]
    assert len(rows) == 11 and result["set_text_observed"] == case["set_text_executed"]
    assert result["simulated_d800_type"] == case["simulated_d800_type"] and rows[6]["name"] == "tZQCS"
    for native, row in zip(case["fields"], rows[5:]):
        assert (row["name"], int(row["offset"], 16), row["buffered"], row["confirmed"]) == (
            native["field"], int(native["offset"], 16), native["value"], native["confirmed"]), (case["case"], native, row)
        assert row["display"] == (native["value"] if case["set_text_executed"] else None)
        if "completion_reads_consumed" in native:
            assert native["completion_reads_consumed"] == row["samples_consumed"]
    for row in rows[5 + len(case["fields"]):]:
        assert row["buffered"] is None and row["display"] is None and not row["confirmed"]


def mailbox(target, replies):
    command = (0x8000011e | target << 16) << 32
    return dict(rtl=rtl((1, 3, 2, 4).index(target)), selected_row=0,
                request=word(command, 16), reads=[word(int(reply, 16), 16) for reply in replies])


def compare(run, report):
    groups = report["cases"]
    for case in groups:
        check_group(case, run(group_capture(case), case["case"]))
    templates = {(c["bank"], c["mode"]): c for c in groups if c["case"] == "DDR4 context and six distinct words"}
    for case in report["dual_source"]:
        bank, mode = case["bank"], case["mode"]
        doc = group_capture(templates[bank, mode])
        native, adl = case["mmio"], case["mailbox"]
        doc["set_text_observed"] = case["mmio_page_published"]
        if native["state"] in ("waiting_at_trace_end", "mapping_result_missing"):
            doc["mmio_reads"] = []
        if case["following_wait"]:
            doc["following_read"] = dict(offset=word((bank << 16) + 0xe440, 8), **observation(None, mode))
        doc["trefi_sources"] = {
            "mmio": dict(offset=word((bank << 16) + 0xe43c, 8), **observation(case["mmio_input"], mode)),
            "mailbox": mailbox(case["target"], case["mailbox_replies"])}
        result = run(doc, case["case"])
        first, second = result["fields"][11:]
        assert (first["name"], int(first["offset"], 16), first["buffered"], first["display"], first["confirmed"]) == (
            "tREFi", int(native["offset"], 16), native["formatted"], native["display"], native["confirmed"]), case["case"]
        reply = None if adl["last_reply"] is None else word(int(adl["last_reply"], 16), 16)
        assert (second["name"], second["index"], second["target_id"], second["last_reply"], second["buffered"],
                second["display"], second["confirmed"], second["display_scope"]) == (
            "tREFi", "0x01", case["target"], reply, adl["formatted"], adl["formatted"], adl["confirmed"],
            "method_formatter"), case["case"]
    for original in report["mailbox_layouts"]:
        target = original["target"]
        doc = group_capture(templates[0, "mapped"])
        doc.update(mmio_reads=[], set_text_observed=False,
                   trefi_sources={"mailbox": mailbox(target, [])})
        result = run(doc, f"source layout for target {target} with no mailbox replies")
        known = result["adl_times_layout"]
        assert all(known[k] == original[k] for k in ("formatted_rows", "descriptor_count", "stored_label_count"))
        names = [tx["field"] for tx in original["transactions"]]
        i = known["first_omitted_ordinal"]
        j = known["first_rtl_descriptor_ordinal"]
        assert names[i:j] == known["omitted_stored_labels"] and names[:i] + names[j:] == original["stored_labels"]
        assert known["first_stored_rtl_ordinal"] == len(names[:i]) and result["fields"][-1]["buffered"] is None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("replay", type=Path)
    parser.add_argument("--core-test", action="store_true", help="use the test executable's JSON decoder")
    parser.add_argument("--scratch", required=True, type=Path)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    exe = args.executable.resolve()
    report = json.loads(args.replay.read_bytes())
    args.scratch.mkdir(parents=True, exist_ok=True)
    names = []
    with tempfile.TemporaryDirectory(dir=args.scratch) as tmp:
        path = Path(tmp) / "capture.json"

        def run(document, case):
            path.write_text(json.dumps(document), encoding="utf-8")
            if args.core_test:
                result = json.loads(subprocess.check_output([str(exe), "--decode", str(path)]))
            else:
                envelope = json.loads(subprocess.check_output([str(exe), "intel-memory-decode", "--file", str(path)]))
                assert envelope["ok"], (case, envelope)
                result = envelope["data"]["memory"]
            names.append(case)
            return result

        compare(run, report)
    if args.output:
        summary = dict(hardware_accessed=False, passed_subprocesses=len(names), cases=names,
                       mmio_groups=len(report["cases"]), dual_source_pairs=len(report["dual_source"]),
                       source_layouts=len(report["mailbox_layouts"]),
                       replay_sha256=hashlib.sha256(args.replay.read_bytes()).hexdigest())
        args.output.write_bytes((json.dumps(summary, indent=2) + "\n").encode("utf-8"))
    print(f"{len(names)} Z790 refresh groups, independent tREFi pairs, and target layouts matched the original.")


if __name__ == "__main__":
    main()

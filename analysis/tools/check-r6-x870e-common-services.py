#!/usr/bin/env python3
"""Compare the R6 common PM service decoder with the archived original SMU results."""
import argparse
import errno
import hashlib
import itertools
import json
from pathlib import Path
import struct
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[2]
EVIDENCE = ROOT / "docs/validation/r6-x870e-b-rea.json"
MASK = 0xffffffff
WITNESSES = {
    "common_288_service": [0, 1, 4, 18, 26, 34, 179],
    "common_288_sequences": [0, 2, 6, 12, 16],
    "common_289_service": [1, 10, 11, 14, 16, 17, 80, 89],
    "common_294_state": [0, 1, 117, 255, 256, 511, 559],
    "offline_prefix_checks": [1, 4, 6, 11, 47],
}


def request(key=None, item=None, *, length=0x724, version=0x620105):
    row = dict(c288=0x7f800001, c289=0x01000001, w294=0x80000000,
               length=length, version=version)
    if key:
        row["input"] = {key: item}
    return row


def batches():
    groups = {name: [] for name in WITNESSES}
    for gate, status, before, latch in itertools.product(
            (0, 128), (0, 0x12345600, 1, 2, 3, 4, 5, 255), (0, 0x7f800001, MASK), (0, 1, 255)):
        for value in ((None, 0, 128) if not gate and status & 255 == 0 else (None,)):
            action = dict(op="service", gate=gate, status=status)
            if value is not None:
                action["second_latch"] = value
            inp = dict(before=before, latch=latch, events=[action])
            meta = dict(gate=gate, status=status, before=before, latch=latch, injected_second_latch=value)
            groups["common_288_service"].append((request("word_288", inp), meta))
    for old, sequence in itertools.product((0, MASK - 1, MASK), ("ss00", "s10", "s0s0", "ds0", "0s5", "sds0")):
        events = [dict(op="arm") if op == "s" else
                  dict(op="service", gate=int(op == "d"), status=0 if op == "d" else int(op)) for op in sequence]
        groups["common_288_sequences"].append(
            (request("word_288", dict(before=old, latch=0, events=events)), dict(old=old, sequence=sequence)))
    polls = [([], []), ([0], []), ([0, 0x7fffffff], []), ([0x80000000], []), ([MASK], [0x1000]),
             ([MASK], [0x3000, 0x2000]), ([0x80000000], [0]), ([0, 0, MASK], [0x1000, 0x2000, 0x3000, 0]),
             ([0x80000001], [0xffffcfff]), ([0x12345678, MASK], [0x3000, 0xffffcfff])]
    for old, flag, (ready, busy) in itertools.product((0, 0x7f800001, MASK), (0, 1, 128), polls):
        meta = dict(before=old, caller_flag=flag, ready=ready, busy=busy)
        groups["common_289_service"].append((request("word_289", meta), meta))
    records = [(3, 1, i, (i * 37 + 13) & 255, i ^ 0xa5) for i in range(256)]
    records += [(3, 1, 0, i, (i * 61) & 255) for i in range(256)]
    records += [(state, status, tag, 193, 241) for state, status, tag in
                itertools.product((0, 1, 2, 3, 4, 255), (0, 2, 3, 255), (0, 117))]
    for k, (state, status, tag, index, fallback) in enumerate(records):
        old = (0x7f800001, 0x80000000, 1, 0xbf800000)[k % 4]
        inp = dict(state=state, status=status, reply_word=(tag << 24) | 0x778899, fallback_index=index,
                   fallback_byte=fallback, before_bits=old, before_mirror_bits=[0x40400000, 0x40800000, 0x40a00000])
        meta = dict(state=state, status=status, payload_msb=tag, fallback_index=index,
                    fallback_byte=fallback, old_pm_bits=hex(old))
        groups["common_294_state"].append((request("word_294", inp), meta))
    lengths = sorted({0, 0x4b4, *(4 * i + j for i in (288, 289, 294) for j in range(5))})
    for mask, length in itertools.product((1, 2, 3), lengths):
        row = request(length=length, version=0x620205 if mask == 3 else 0x620105)
        groups["offline_prefix_checks"].append((row, dict(presence=mask, file_length=length)))
    return groups


def original_fields(group, reply, inputs):
    assert reply["same_boot_verified"] is False and reply["mp5_commit_verified"] is False
    row = inputs.copy()
    if group == "common_288_service":
        v = reply["word_288"]
        row.update(assert_branch_prefix=v["stop"] == "diagnostic_branch",
                   published=v["counter_at_boundary"], remaining_latch=v["remaining_latch"])
    elif group == "common_288_sequences":
        row["latch_counter_after_each"] = reply["word_288"]["completed_event_states"]
    elif group == "common_289_service":
        v = reply["word_289"]
        row.update(ack_seen=v["ack_seen"], pending_read_rva=v["pending_read_rva"],
                   published=v["counter_at_boundary"], remaining_caller_flag=v["remaining_caller_flag"],
                   consumed_register_replies=v["consumed_register_replies"])
    elif group == "common_294_state":
        v = reply["word_294"]
        row.update(published_bits=hex(v["pm_bits"]), mirror_bits=list(map(hex, v["mirror_bits"])))
        fallback = row["state"] == 3 and row["status"] == 1 and row["payload_msb"] == 0
        assert v["legacy_quirk"] == ("granite_smu_common_294_zero_reply_hides_fallback" if fallback else None)
        assert v["fallback_address"] == (0xd24c + row["fallback_index"] if fallback else None)
    else:
        assert group == "offline_prefix_checks"
        row["visible_u32"] = [reply[f"word_{n}"]["raw_word"] for n in (288, 289, 294)]
        for n in (288, 289, 294):
            assert reply[f"word_{n}"]["byte_count"] == max(0, min(4, row["file_length"] - 4 * n))
    return row


def cli_request(binary, filename, row):
    data = bytearray(0x724)
    for index, key in ((288, "c288"), (289, "c289"), (294, "w294")):
        struct.pack_into("<I", data, 4 * index, row[key])
    data = data[:row["length"]]
    record = dict(format="octool-amd-pm", schema=1, version=f"0x{row['version']:08x}",
                  captured_bytes=len(data), bclk_mhz=None, raw_hex=data.hex())
    if "input" in row:
        record["granite_common_services_input"] = row["input"]
    filename.write_text(json.dumps(record), encoding="utf-8")
    cmd = subprocess.run([str(binary), "amd-pm-decode", "--file", str(filename)], capture_output=True, check=False)
    result = json.loads(cmd.stdout)
    assert not cmd.stderr and result["command"] == "amd-pm-decode"
    expected = 0 if "input" in row else -errno.EMSGSIZE
    assert result["error"] == expected and (cmd.returncode == 0) == (expected == 0)
    pm = result["data"]["pm"]
    return pm["granite_common_services_comparison" if "input" in row else "common_service_words"]


def report(binary, evidence):
    tests = {"common_288_single_service": 180, "common_288_event_sequences": 18,
             "common_288_missing_status": 1, "common_289_wait_streams": 90,
             "common_294_publisher_and_mirrors": 560, "hob_or_pm_observable_prefixes": 48,
             "full_table_presence_masks": 3, "fixture_import_export": 2, "malformed_inputs": 6}
    count = sum(tests.values())
    run = subprocess.run([str(binary)], capture_output=True, check=True)
    assert not run.stderr and run.stdout.decode().strip() == f"{count} X870E R6 common PM cases"
    files = ["gui/core/r6_x870e_b.h", "gui/core/r6_x870e_b.cpp", "gui/core/r4_x870e_a.h",
             "gui/core/r4_x870e_a.cpp", "gui/tests/r6_x870e_b_core_test.cpp",
             "analysis/tools/check-r6-x870e-common-services.py"]
    fixtures = ["analysis/fixtures/r6-x870e-common-services.json", "analysis/fixtures/r6-x870e-common-prefix.json"]
    def hashes(paths):
        return {p: hashlib.sha256((ROOT / p).read_bytes()).hexdigest() for p in paths}
    return dict(
        schema=1, platform="ProArt X870E-CREATOR WIFI", track="R6 B", reference_bios="2503",
        reference_smu="98.84.0", hardware_accessed=False, same_boot_verified=False, mp5_commit_verified=False,
        original_evidence=dict(path=EVIDENCE.relative_to(ROOT).as_posix(),
                               sha256=hashlib.sha256(EVIDENCE.read_bytes()).hexdigest(),
                               original_replays=evidence["replay_case_counts"]["total"],
                               offline_file_prefixes=evidence["offline_prefix_checks"]["cases"],
                               capsule_sha256=evidence["capsule_sha256"], smu_sha256=evidence["sources"]["smu"]["sha256"]),
        source_sha256=hashes(files), fixture_sha256=hashes(fixtures),
        entries=dict(pm_cli="amd-pm-decode --file FILE", pm_gui="AMD tuning / PM telemetry / Open PM snapshot",
                     hob_cli="amd-core-status-decode --file HOB --pm-file RAW --pm-version VER --pm-target-row ROW",
                     hob_gui="AMD tuning / SMU / curves / Compare HOB and PM table…"),
        independent_simulated_cases=count, independent_groups=tests,
        original_comparisons={name: dict(cases=evidence["original_cases"][name]["cases"],
                                         normalized_results_sha256=evidence["original_cases"][name]["results_sha256"])
                              for name in ("common_288_service", "common_288_sequences",
                                           "common_289_service", "common_294_state")},
        prefix_comparison=dict(cases=48, normalized_results_sha256=evidence["offline_prefix_checks"]["results_sha256"]),
        legacy_quirk=["granite_smu_common_294_zero_reply_hides_fallback"],
        case_witnesses=[
            "PM 288 re-reads the latch on zero status. Repeated arm events coalesce and an injected change between the two reads controls the unsigned increment.",
            "PM 289 retains the flag and counter when a finite register stream stops before ready or idle. The original caller has already acknowledged. A completed worker clears its flag and increments modulo 2^32.",
            "PM 294 stores +0.0 after an accepted reply with a zero high byte. In the same capture three firmware-local destinations receive the binary32 encoding of fallback byte 42, 0x42280000.",
            "Some valid counter bit patterns would encode a signalling NaN as a float. Both common counters and their stored-word inspector entries retain the unsigned value.",
            "The existing undersized-table error and unparsed target rows coexist with the independently observable leading bytes of all three common fields."],
        scope="The optional service input models observed firmware values and explicit callback or register replies. Raw captured PM bytes stay independent. Counter event meaning, physical units, live target identity and acquisition timing remain unverified.",
        r7="Identify the status source before 0x3117c and the producer of the 0x37ff4 packed reply; trace the runtime initialization and tested range of the fallback lookup at 0xd24c.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--test", type=Path, help="shared core r6_x870e_b_core_test executable")
    mode.add_argument("--cli", type=Path, help="octool-cli, compares original witnesses in separate processes")
    parser.add_argument("--scratch", type=Path, help="isolated parent directory for CLI fixture generation")
    receipt = parser.add_mutually_exclusive_group()
    receipt.add_argument("--output", type=Path, help="write the deterministic core simulation receipt")
    receipt.add_argument("--check", type=Path, help="compare the core simulation receipt byte for byte")
    args = parser.parse_args()
    if args.cli and (args.check or args.output):
        parser.error("receipt generation requires --test")
    groups, evidence = batches(), json.loads(EVIDENCE.read_bytes())
    records = [(name, rows[i]) for name, rows in groups.items() for i in
               (WITNESSES[name] if args.cli else range(len(rows)))]
    if args.cli:
        if not args.scratch:
            parser.error("--cli requires --scratch")
        with tempfile.TemporaryDirectory(dir=args.scratch) as temp:
            replies = [cli_request(args.cli.resolve(), Path(temp) / "pm.json", row) for _, (row, _) in records]
    else:
        payload = "".join(json.dumps(row) + "\n" for _, (row, _) in records)
        run = subprocess.run([str(args.test.resolve()), "--common-batch"], capture_output=True,
                             input=payload.encode(), check=True)
        assert not run.stderr
        replies = [json.loads(line) for line in run.stdout.splitlines()]
    assert len(replies) == len(records)
    results = {name: [] for name in groups}
    for (group, (_, inputs)), reply in zip(records, replies):
        results[group].append(original_fields(group, reply, inputs))
    for group, rows in results.items():
        archived = evidence["offline_prefix_checks"] if group == "offline_prefix_checks" else evidence["original_cases"][group]
        if args.cli:
            assert rows == archived["witnesses"], group
        else:
            data = json.dumps(rows, separators=(",", ":"), sort_keys=True).encode("ascii")
            assert len(rows) == archived["cases"] and hashlib.sha256(data).hexdigest() == archived["results_sha256"], group
    if args.output or args.check:
        data = (json.dumps(report(args.test.resolve(), evidence), indent=2) + "\n").encode("utf-8")
        if args.check:
            assert args.check.read_bytes() == data, "X870E common PM simulation receipt differs"
        else:
            args.output.write_bytes(data)
    print(f"{len(records)} common PM {'CLI witness processes' if args.cli else 'core comparisons'} matched")


if __name__ == "__main__":
    main()

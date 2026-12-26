#!/usr/bin/env python3
"""Compare the R6 WRX90E public capture decoder with original MBEC execution records."""
import argparse
from collections import Counter
import copy
import hashlib
import json
from pathlib import Path
import re
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[2]
ORIGINAL = ROOT / "docs/validation/r6-wrx90-a-rea.json"
FIXTURES = ROOT / "analysis/fixtures"
PREFIX = "tmc_peripherals_1405."


def hexword(value, digits):
    return f"0x{value:0{digits}X}"


def timer_fields(state):
    return {key: hexword(value, 4 if key == "counter" else 2) for key, value in state.items()}


def slot_inputs(before, lower, upper):
    return dict(cache_word=before["cache"], lower_word=lower, upper_word=upper,
                active_word=before["active"], queued_word=before["queued"],
                pending_mask=before["pending_mask"], service_flags=before["service_flags"])


def slot_fields(after):
    return dict(index_cache=hexword(after["cache"], 4), active_word=hexword(after["active"], 4),
                request_word=hexword(after["request"], 4), queued_word=hexword(after["queued"], 4),
                pending_mask=hexword(after["pending_mask"], 2), service_flags=hexword(after["service_flags"], 2))


def host_cases(row):
    initial_index = row["index"]
    # The original MCS-51 mock starts with zeroed XDATA; seed_channel fills
    # exactly one cache word plus the slot state for these host transactions.
    before = dict(cache=row["initial_cache"], active=row["initial_active"], request=0xa55a,
                  queued=0x1b4, pending_mask=0x42, service_flags=0x81)
    seeds = {step["selected_after"] for step in row["steps"] if step["offset"] == 0x50
             and step["selected_after"] != initial_index}
    args = dict(index=initial_index, fb67=0xa6, writes=[], **slot_inputs(before, row["lower"], row["upper"]))
    if seeds:
        args["cache_words"] = [dict(index=index, word=0) for index in sorted(seeds)]
    selected = initial_index
    observed = {}
    for sequence, item in enumerate(row["steps"]):
        write = dict(offset=item["offset"], byte=item["value"])
        if write["offset"] == 0x54 and selected < 0x24:
            write["peer_device_flags"] = 0x40
        args["writes"].append(write)
        selected = item["selected_after"]
        observed[int(item["observed_cache_address"], 0)] = item["after"]["cache"]
        fields = slot_fields(item["after"])
        # A selector write observes the *old* word in the original step record.
        # Compare the new selected word only if its bytes have been observed.
        address = 0xf802 + ((2 * selected) & 255)
        if address in observed:
            fields["index_cache"] = hexword(observed[address], 4)
        else:
            del fields["index_cache"]
        fields.update(index=hexword(selected, 2), index_status=hexword(item["handler_status"], 2))
        if sequence == len(row["steps"]) - 1:
            readback = row["readback"]
            fields.update(index=hexword(readback["page2_index"], 2),
                          index_cache=hexword(readback["page2_cache"], 4),
                          request_word=hexword(readback["page3_request"], 4))
        yield copy.deepcopy(args), fields, before["request"]


def original_cases(replay):
    for row in replay["startup"]:
        fields = timer_fields(row["after"])
        fields.update(startup_mode_after=hexword(row["mode_after"], 2),
                      startup_timer="Called" if "0xd154" in row["calls"] else "Skipped",
                      startup_slot="Called" if "0xa661" in row["calls"] else "Skipped",
                      startup_active=hexword(row["active_after"], 4))
        yield "startup", dict(mode=row["mode"], active_word=0x171, **row["before"]), fields, 0
    for row in replay["gpio"]:
        fields = {f"gpio_{16 * i + 4:02X}": hexword(word, 2) for i, word in enumerate(row["after"])}
        yield "gpio_init", dict(route=row["route"], gpio_group=row["before"]), fields, 0
    for row in replay["timer_borrow"]:
        fields = timer_fields(row["after"])
        fields.update(preload=hexword(row["wait"]["counter"], 4),
                      timer_poll="Returned" if row["returned"] else "Awaiting TF0")
        yield "timer_borrow", dict(counts=row["counts"], overflow_counter=row["supplied_counter_at_tf0"],
                                  **row["before"]), fields, 0
    for row in replay["indexed_request"]:
        args = dict(index=row["index"], raw=row["raw"], **slot_inputs(row["before"], row["lower"], row["upper"]))
        if row["index"] < 0x24:
            if row["injected_generic_return"] is None:
                args["peer_device_flags"] = 0x40
            else:
                args["table_return"] = row["injected_generic_return"]
        fields = slot_fields(row["after"])
        fields["index_status"] = hexword(row["original_return"], 2)
        yield "indexed_request", args, fields, row["before"]["request"]
    for row in replay["host_writes"]:
        for inputs, fields, initial in host_cases(row):
            yield "host_writes", inputs, fields, initial
    for row in replay["scheduled_index24"]:
        before = dict(cache=0xcafe, active=336, request=0xa55a, queued=0x1b4, pending_mask=0x42, service_flags=0x81)
        args = dict(schedule_flags=row["event_before"], dirty_slot_byte=row["dirty_before"],
                    dirty_peer_byte=row["adjacent_before"], raw=row["source"],
                    peer_device_flags=0x40, **slot_inputs(before, 288, 511))
        fields = slot_fields(row["after"])
        fields.update(schedule_flags=hexword(row["event_after"], 2), dirty_slot_byte=hexword(row["dirty_after"], 2),
                      dirty_peer_byte=hexword(row["adjacent_after"], 2),
                      index_calls="1" if row["selected_slot5"] else "0")
        yield "scheduled_index24", args, fields, before["request"]


def compact(value):
    return json.dumps(value, separators=(",", ":"), ensure_ascii=True)


def compare(records, args):
    if args.tester:
        payload = "".join(compact(dict(capture=compact(capture), fields=fields)) + "\n"
                          for capture, fields in records)
        text = subprocess.check_output([str(args.tester.resolve()), "--compare-stream"], input=payload, text=True)
        if text.strip() != f"WRX90E original comparisons {len(records)}":
            raise ValueError("Core test did not run every supplied capture")
        return
    if not args.scratch:
        raise ValueError("CLI comparison requires a caller-owned scratch directory")
    args.scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.scratch) as temp:
        path = Path(temp) / "wrx90e.json"
        for index, (capture, fields) in enumerate(records):
            path.write_text(compact(capture), encoding="utf-8")
            data = json.loads(subprocess.check_output([str(args.cli.resolve()), "board-panel-decode", "--file", str(path)]))
            if not data["ok"]:
                raise ValueError(f"CLI rejected original comparison {index}")
            actual = {row["control"]: row["display"] for row in data["data"]["fields"]}
            for name, expected in fields.items():
                if actual.get(PREFIX + name) != expected:
                    raise ValueError(f"Original comparison {index}, field {name}: {actual.get(PREFIX + name)!r} != {expected!r}")


def simulation_report(args, original, differential):
    if not args.tester:
        raise ValueError("Generating the full simulation receipt requires the native core test")
    output = subprocess.check_output([str(args.tester.resolve())], text=True).strip()
    counts = dict((key, int(number)) for key, number in re.findall(r"(\w+)=(\d+)", output))
    total = counts.pop("total")
    if sum(counts.values()) != total:
        raise ValueError("Independent scenario count differs from the core test output")
    samples = {
        "timer-borrow": dict(timer_poll="Returned", increments="65536", preload="0x0000", counter="0x0007",
                             sfr86="0x82", tcon="0xB7", tmod="0xA7", ie="0x83"),
        "startup-gpio": dict(startup_timer="Called", startup_slot="Called", startup_active="0x0150",
                             startup_request="0x0150", gpio_04="0x20", gpio_34="0x43", gpio_64="0xDF"),
        "indexed-writes": dict(index="0x24", index_cache="0x0325", request_word="0x0151",
                               active_word="0x0150", queued_word="0x0151", index_status="0x01",
                               index_decision="Outside raw bounds", index_calls="2", queue_writes="1"),
        "scheduled-index": dict(schedule_flags="0x20", dirty_slot_byte="0xA0", dirty_peer_byte="0x10",
                                index_cache="0x0150", queued_word="0x01B5", request_word="0xA55A",
                                index_decision="Matches active word", index_calls="1"),
    }
    fixtures, records = {}, []
    for key, fields in samples.items():
        path = FIXTURES / f"r6-wrx90-{key}-1405.json"
        source = path.read_bytes()
        fixtures[path.relative_to(ROOT).as_posix()] = dict(sha256=hashlib.sha256(source).hexdigest(), fields=fields)
        records.append((json.loads(source), fields))
    compare(records, args)
    return dict(platform="WRX90E", track="A", round="R6", hardware_accessed=False,
                instruction_evidence="docs/validation/r6-wrx90-a-rea.json",
                source_sha256=original["source"]["mbec_sha256"],
                implementation="gui/core/r6_wrx90_a.cpp", core_test="gui/tests/r6_wrx90_a_core_test.cpp",
                simulated_core_cases=total, simulated_by_category=counts, core_output=output,
                gui="Original board panel / first-apply; exact Pro WS WRX90E-SAGE SE DMI and captured ec_tmc",
                cli="octool-cli board-panel-decode --file FILE", fixtures=fixtures,
                original_differential=differential, legacy_quirk=original["legacy_quirk"],
                scope=dict(startup="Observe 0x99e9..0x9ac0 and the GPIO writes made by the 100-record table. "
                                   "Unrelated startup callees return at their ABI in the original replay.",
                           timer="TMOD selects the internal timer and mode 1. D01D is an explicitly invoked routine. "
                                 "A missing overflow stops at the first TF0 poll before injected increments; a captured "
                                 "overflow supplies the residual TH0:TL0. No real interval is assigned.",
                           host="Page 2 0x50 selects an index below 0x25. Page 2 0x53 stages the high byte and "
                                "0x54 stages the low byte and invokes the indexed writer. Page 2 0x53/54 and "
                                "page 3 0x6e/6f provide independent original readbacks.",
                           raw_selector="0xa4 is a forced initial F801 value; the normal page-2 selector rejects it.",
                           scheduler="State FE38=1, F4D2.7 and F8A5.4 select F8EE:F8EF. F8A2.4 is separate. "
                                     "The observed peer callbacks use the actual F4D1.6 early return.",
                           physical_pin=None, pwm_or_dac=None, raw_to_physical_units=None,
                           actual_timer_input_hz=None, elapsed_service_time=None),
                r7="Identify the board net, pad mux and chip-specific clock/divider map. Trace callers of the "
                   "immediate adjustment bodies separately from the two demonstrated queued-writer routes.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    binary = parser.add_mutually_exclusive_group(required=True)
    binary.add_argument("--tester", type=Path)
    binary.add_argument("--cli", type=Path)
    parser.add_argument("--original", type=Path, default=ORIGINAL)
    parser.add_argument("--scratch", type=Path)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--sim-output", type=Path, help="Write the full deterministic simulation receipt with a native test")
    parser.add_argument("--check", type=Path, help="Compare the original_differential member of the simulation receipt")
    args = parser.parse_args()
    original = json.loads(args.original.read_bytes())
    template = json.loads((FIXTURES / "r6-wrx90-timer-borrow-1405.json").read_bytes())
    records, counts = [], Counter()
    for kind, params, fields, mirror in original_cases(original["replay"]):
        capture = copy.deepcopy(template)
        capture["inputs"]["ec_tmc"] = list(mirror.to_bytes(2, "big"))
        capture["inputs"]["tmc_peripherals_1405"] = {kind: params}
        records.append((capture, fields))
        counts[kind] += 1
    compare(records, args)
    receipt = dict(original_scenarios=original["original_scenarios"], public_comparisons=len(records),
                   extra_host_prefixes=counts["host_writes"] - len(original["replay"]["host_writes"]),
                   by_category=dict(counts), field_comparisons=sum(len(fields) for _, fields in records),
                   compared_fields_sha256=hashlib.sha256(compact(records).encode()).hexdigest())
    if args.check and receipt != json.loads(args.check.read_bytes())["original_differential"]:
        raise ValueError("Submitted WRX90E differential receipt differs from this run")
    if args.output:
        args.output.write_text(json.dumps(receipt, indent=2) + "\n", encoding="utf-8", newline="\n")
    if args.sim_output:
        full = simulation_report(args, original, receipt)
        args.sim_output.write_text(json.dumps(full, indent=2) + "\n", encoding="utf-8", newline="\n")
    print(f"{receipt['original_scenarios']} original scenarios, {len(records)} public capture comparisons, "
          f"{receipt['field_comparisons']} field comparisons")


if __name__ == "__main__":
    main()

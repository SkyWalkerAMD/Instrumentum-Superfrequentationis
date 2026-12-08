#!/usr/bin/env python3
"""Compare the public WRX90E capture decoder with the 1405 instruction replay."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess


ROOT = Path(__file__).resolve().parents[2]
REPORT = "docs/validation/r5-wrx90-a-rea.json"
RUNTIME_FIXTURE = "analysis/fixtures/board-wrx90e-tmc-runtime-1405.json"
INIT_FIXTURE = "analysis/fixtures/board-wrx90e-tmc-init-1405.json"
PREFIX = "tmc_firmware_1405."


def require(condition, message):
    if not condition:
        raise ValueError(message)


def capture(phase=0, latch=0, events=(), *, active=0x150, target=0x175, pending=0x20,
            flags=0x10, lower=0x120, upper=0x1ff, request=0x55aa, text="", init=None):
    data = json.loads((ROOT / RUNTIME_FIXTURE).read_bytes())
    inputs = data["inputs"]
    inputs["edits"] = {"lineEdit_17": text}
    inputs["ec_tmc"] = list(request.to_bytes(2, "big"))
    runtime = dict(phase=phase, event_latch=latch, events=events)
    if init is not None:
        runtime["init_bytes"] = dict(xdata_0004=init[0], xdata_1050=init[1])
    inputs["tmc_firmware_1405"] = dict(lower_word=lower, upper_word=upper, active_word=active,
                                        queued_word=target, pending_mask=pending, service_flags=flags, runtime=runtime)
    return data


def run_board(probe, data):
    output = subprocess.check_output([probe, "board"], input=json.dumps(data).encode()).decode().splitlines()
    require(output[0] == "0\ttr5_mb2", (output[:2], data))
    state = list(map(int, output[1].split()))
    fields = {}
    for line in output[2:]:
        control, _, _, value, _ = line.split("\t")
        if control.startswith(PREFIX):
            fields[control[len(PREFIX):]] = value
    return state[-1], fields


def integer(fields, key):
    return int(fields[key], 0)


def channel(fields):
    return bytes(int(cell, 16) for cell in fields["output_block"].split()).hex()


def compare(probe, replay):
    counts = {}
    receipt = bytearray()
    for phase in range(256):
        _, fields = run_board(probe, capture(phase, 2, ["dispatch"]))
        receipt.extend((phase, integer(fields, "phase"), integer(fields, "service_calls")))
    digest = hashlib.sha256(receipt).hexdigest()
    require(digest == replay["initial_phase_sweep"]["receipt_sha256"], "phase sweep differs")
    counts["phase_byte_sweep"] = len(receipt) // 3

    prefixes = 0
    for row in replay["event_sequences"]:
        actions = []
        calls = 0
        for step in row["trace"]:
            actions.append("timer0" if step["action"] == "irq" else "dispatch")
            calls += step["service_calls"]
            _, fields = run_board(probe, capture(row["initial_phase"], row["initial_latch"], actions,
                                                 pending=row["mask"], flags=row["service_flags"]))
            # "scan" may service unrelated event bits as well. Compare the timer
            # bit in that case. Isolated entry-1 dispatch and IRQ preserve the other bits.
            latch = integer(fields, "event_latch")
            mask = 2 if any(s["action"] == "scan" for s in row["trace"][:len(actions)]) else 255
            require((integer(fields, "phase"), latch & mask, integer(fields, "service_calls"), integer(fields, "active"))
                    == (step["phase"], step["event_latch"] & mask, calls, step["active"]), (actions, step, fields))
            prefixes += 1
    counts["ordered_event_sequences"] = len(replay["event_sequences"])

    counts["slot5_immediate_adjustments"] = 0
    for row in replay["direct_adjustments"]:
        if row["slot"] != 5:
            continue
        event = {row["direction"]: row["delta"]}
        stored, f = run_board(probe, capture(events=[event], active=row["active_before"], lower=row["lower"],
                                             upper=row["upper"], target=0x323, pending=0x20, flags=0))
        require((integer(f, "active"), stored, integer(f, "adjust_writes"))
                == (row["active_after"], row["request_after"], int(bool(row["writes"]))), row)
        require(integer(f, "queued") == 0x323 and integer(f, "pending") == 0x20 and row["queue_preserved"], row)
        counts["slot5_immediate_adjustments"] += 1

    for row in replay["boot_configuration"]:
        stored, f = run_board(probe, capture(events=["init_output"], init=(row["pin_bank_before"], row["control_before"])))
        require(channel(f) == row["channel_bytes"] and integer(f, "selector_byte") == row["pin_bank_after"], row)
        require(stored == 0x55aa, row)
    counts["boot_channel_configuration"] = len(replay["boot_configuration"])

    for row in replay["runtime_configuration"]:
        stored, f = run_board(probe, capture(events=["load_defaults"], active=row["active_before"],
                                             request=row["request_before"], init=(0x48, row["control_before"])))
        require((channel(f), stored, integer(f, "selector_byte")) == (row["channel_bytes"], row["request"], 0x48), row)
        require([int(x, 16) for x in f["runtime_bounds"].split("..")] == [row["lower"], row["upper"]], row)
        require(integer(f, "queued") == 0x175 and integer(f, "pending") == 0x20 and row["queue_preserved"], row)
    counts["runtime_channel_configuration"] = len(replay["runtime_configuration"])

    for row in replay["host_to_channel"]:
        # This receipt begins after the ROM defaults. Model that state at the
        # host entrance, then deliver the same ordered interrupts and scans.
        text = str((row["request"] * 25 + 3) // 4)
        events = ["timer0"] * row["interrupts"] + ["dispatch"] * row["scans"]
        stored, f = run_board(probe, capture(row["phase_before"], 0, events, active=row["active_before"],
                                             request=0x150, target=0, pending=0, flags=0, text=text))
        require((stored, integer(f, "active"), integer(f, "service_calls"), integer(f, "pending"))
                == (row["request_after"], row["active_after"], row["service_calls"], row["pending_mask_after"]), row)
    counts["host_to_channel_sequences"] = len(replay["host_to_channel"])
    return counts, prefixes, digest


def build(probe, core_test):
    original = json.loads((ROOT / REPORT).read_bytes())
    replay = original["replay"]
    core = subprocess.check_output([core_test], text=True).strip()
    categories = {key: int(n) for key, n in re.findall(r"(\w+)=(\d+)", core)}
    count = categories.pop("total")
    require(sum(categories.values()) == count, core)
    pairs, prefixes, digest = compare(probe, replay)
    fixtures = {}
    for name in (RUNTIME_FIXTURE, INIT_FIXTURE):
        data = (ROOT / name).read_bytes()
        stored, fields = run_board(probe, json.loads(data))
        fixtures[name] = dict(sha256=hashlib.sha256(data).hexdigest(), stored_word=stored, fields=fields)
    return dict(platform="WRX90E", track="A", round="R5", hardware_accessed=False,
                instruction_evidence=REPORT, source_sha256=original["source"]["mbec_sha256"],
                core_test="gui/tests/r5_wrx90_a_core_test.cpp", simulated_core_cases=count,
                simulated_by_category=categories, core_output=core,
                gui="Board Panel / first-apply capture, exact DMI Pro WS WRX90E-SAGE SE",
                cli="board-panel-decode --file FILE", fixtures=fixtures,
                original_differential=dict(scenarios=sum(pairs.values()), by_category=pairs,
                    ordered_trace_prefix_comparisons=prefixes, phase_bytes_sha256=digest,
                    scope="Slot-5 results use the original replay. Extra event-prefix checks overlap the nine ordered sequences. "
                          "The raw timer SFR setup, eight other-slot adjustments and reset-code routing have separate original evidence."),
                evidence_boundaries=dict(timer0_reload="0xf63b", timer_increments_to_overflow=2501,
                    elapsed_service_time=None, timer_frequency_hz=None, normal_slot5_adjust_caller=None,
                    physical_output_pin=None, pwm_or_dac=None, physical_units=None,
                    event_dispatch="Entry 1 only; the full scan also services other pending event bits.",
                    init_output="Explicit 0x0340 block on the 0x0200 boot/recovery branch.",
                    load_defaults="Explicit 0xa661 slot-5 initialization; preserves XDATA[0x0004]."),
                legacy_quirk=original["legacy_quirk"], r6=original["r6"])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--probe", required=True, type=Path, help="analysis/tools/r3-boundary-probe.cpp linked to the shared core")
    parser.add_argument("--core-test", required=True, type=Path, help="r5_wrx90_a_core_test")
    parser.add_argument("--output", type=Path)
    parser.add_argument("--check", type=Path)
    args = parser.parse_args()
    result = build(args.probe.resolve(), args.core_test.resolve())
    if args.check:
        require(result == json.loads(args.check.read_bytes()), "WRX90E slot-5 simulation evidence differs")
    if args.output:
        args.output.write_bytes((json.dumps(result, indent=2) + "\n").encode())
    print(f"{result['simulated_core_cases']} core captures, {result['original_differential']['scenarios']} original scenarios")


if __name__ == "__main__":
    main()

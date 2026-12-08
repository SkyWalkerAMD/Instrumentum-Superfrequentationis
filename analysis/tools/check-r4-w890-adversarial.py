#!/usr/bin/env python3
"""Compare W890 original callbacks with board-boundary-probe linked to the current octool_core."""
import argparse
import copy
import hashlib
import json
from pathlib import Path
import runpy
import subprocess

from unicorn import UC_HOOK_INSN
from unicorn.x86_const import UC_X86_INS_IN, UC_X86_INS_OUT, UC_X86_REG_R14


HERE = Path(__file__).resolve().parent
FIXTURES = HERE.parent / "fixtures"
mc = runpy.run_path(str(HERE / "replay-r4-w890-78f.py"))
mb = runpy.run_path(str(HERE / "replay-r4-w890-address-probe.py"))
w890 = mc["w890"]
DIALOG = (0xa4a5a3, 0xa4a623)


def capture(filename):
    return json.loads((FIXTURES / filename).read_bytes())


def product(probe, obj):
    output = subprocess.run([str(probe)], input=json.dumps(obj), text=True, check=True,
                            stdout=subprocess.PIPE).stdout.splitlines()
    err, panel = output[0].split("\t")
    return int(err), panel, [line.split("\t") for line in output[1:]]


class BothConstructors(mb["Panel"]):
    """Allocate a second, independent panel on the same synthetic heap and EC boundary."""
    def prepare(self, symbol):
        if symbol == "dialog_targets":
            self.uc.reg_write(UC_X86_REG_R14, self.output)
        else:
            super().prepare(symbol)

    def external(self, name):
        if int(name, 16) == 0xa479d0:
            assert self.reg("rdi") == self.output
            self.stop("dialog-refresh-entry")
        else:
            super().external(name)

    def identities(self):
        return [self.u64(self.u64(self.output + offset) + 8) for offset in (0x30, 0x38, 0x40, 0x48)]


class GateTransport(w890.base.Machine):
    """Trace this one original banked EC writer into a recording port mock."""
    out_sites = (0xa7da76, 0xa7da86, 0xa7da94, 0xa7daa4, 0xa7dab2, 0xa7dac0)

    def __init__(self, fixture, value):
        super().__init__(fixture, {})
        self.value = value
        self.outputs = []
        self.uc.hook_add(UC_HOOK_INSN, self.input_ready, None, 1, 0, UC_X86_INS_IN)
        self.uc.hook_add(UC_HOOK_INSN, self.output_byte, None, 1, 0, UC_X86_INS_OUT)

    def input_ready(self, uc, port, size, _):
        assert (self.reg("rip"), port, size) == (0xa7d8c8, 0x66, 1)
        return 0

    def output_byte(self, uc, port, size, value, _):
        assert self.reg("rip") == self.out_sites[len(self.outputs)] and size == 1
        self.outputs.append([port, value])

    def hook(self, uc, pc, size, unused):
        if pc in self.out_sites or pc == 0xa7d8c8:
            self.steps += 1  # Only the exact original IN/OUT sites above use the recording mock.
        else:
            super().hook(uc, pc, size, unused)

    def prepare(self, symbol):
        self.reg("rsi", 0)
        self.reg("rdx", 4)
        self.reg("rcx", self.value)


def investigate(elf, probe):
    if not __debug__:
        raise ValueError("Run without Python optimization; comparisons require assertions.")
    read = w890.elf_reader(elf)
    qt = w890.qt_module.QtGeneralNumber(elf)
    mc_code = w890.instruction_fixture(read, mc["SPANS"])
    mb_code = w890.instruction_fixture(read, dict(mb["SPANS"], dialog_targets=DIALOG))
    vector = capture("board-w890-vrm-mc-refresh.json")
    ec = capture("board-w890-vrm-mc-ec-refresh.json")
    probe_capture = capture("board-w890-vrm-address-probe.json")
    groups = {}
    evidence = {}

    def save(group, record):
        groups.setdefault(group, []).append(record)

    def compare_mc(group, obj, label):
        data = obj["inputs"]
        machine = mc["Panel"](mc_code, read, qt, data.get("gamer_values"), data.get("ec_trace"))
        try:
            outcome = machine.run("refresh", instruction_limit=65536)["outcome"]
        except mc["CaptureEnd"]:
            outcome = "capture-ended"
        assert len(machine.fields) + len(machine.writes) + len(machine.ehv_fields) == 28
        error, panel, fields = product(probe, obj)
        expected = machine.mc_writes
        if outcome == "mc-refreshed":
            assert not error and panel == "w890_vrm_module"
            # Compare the actual Qt setter argument. Invalid combo indices can display an empty label.
            actual = [[*name.split(" / "), int(raw) if widget.startswith("comboBox") else display]
                      for widget, name, raw, display, _ in fields]
            assert actual == expected, (label, expected, actual)
        else:
            assert outcome in ("vector-range-error", "capture-ended") and error and not fields and not expected
        record = [label, outcome, machine.count, expected]
        if machine.range_error:
            record.append(machine.range_error)
        save(group, record)
        return record

    for first in (-2147483648.75, -257.99, -1.9, -0.0, 17.99, 256.9, 2147483647.9, 2147483648):
        for second in (2.99, 193.25, -2.5):
            sample = copy.deepcopy(vector)
            rows = sample["inputs"]["gamer_values"]
            rows[0] = [first, second, -0.0, 3, first, 0x12]
            rows[1] = [second, first, 0.015625, 0, 0x34, second]
            compare_mc("two_dvid_sources", sample, [first, second])

    for n, m in ((0, 0), (0, 5), (1, 0), (1, 3), (2, 1), (3, 2), (4, 3), (5, 4), (5, 5), (5, 6)):
        sample = copy.deepcopy(vector)
        a, b = sample["inputs"]["gamer_values"]
        sample["inputs"]["gamer_values"] = [a[:n], b[:m]]
        compare_mc("both_rows_at_different_lengths", sample, [n, m])

    for limit in (2, 3, 4, 6, 9, 11, 13, 16, 18, 20, 22, 23):
        sample = copy.deepcopy(ec)
        del sample["inputs"]["ec_trace"]["transactions"][limit:]
        compare_mc("missing_ec_transaction", sample, limit)
    block_indices = [i for i, op in enumerate(ec["inputs"]["ec_trace"]["transactions"]) if op["op"] == "read-block"]
    for index in block_indices:
        sample = copy.deepcopy(ec)
        ops = sample["inputs"]["ec_trace"]["transactions"]
        # The supplied tail includes a second fault and a valid closing gate.
        # The original exception at the first short block prevents consuming the tail.
        for pos in block_indices:
            if pos >= index:
                ops[pos]["bytes"] = [255, 255, 255] if pos == index else []
        record = compare_mc("first_short_block_wins_over_tail", sample, index)
        assert record[2] == index + 1 and record[-1] == {"missing_index": 3, "vector_size": 3}

    for first_pow, second_pow in ((-32, -1), (-1, -32)):
        sample = copy.deepcopy(ec)
        data = sample["inputs"]["ec_trace"]
        data["controller_exponents"] = [first_pow, second_pow]
        for i, op in enumerate(data["transactions"]):
            if op["op"] == "read-word":
                op["value"] = 65535 - i
            elif op["op"] == "read-block":
                op["bytes"] = [0xff, 0xff, i, 0xfe, 0xd0, 0xef]
        evidence["exponents_" + str(first_pow)] = compare_mc("overlong_blocks_distinct_exponents",
                                                              sample, [first_pow, second_pow])

    for status, rejected in ((0, 0b1111), (0x20, 0b0110), (0x21, 0b0110),
                             (0x80, 0b1111), (0x81, 0), (0xe0, 0b1001), (0xff, 0b1111)):
        machine = BothConstructors(mb_code, read, status, [i for i in range(4) if rejected >> i & 1])
        assert machine.run("motherboard_construct_targets")["outcome"] == "motherboard-refresh-entry"
        board_targets, board_pointers = machine.addresses(), machine.identities()
        writes, reads = list(machine.writes), list(machine.reads)
        machine.outcome = None
        machine.probing = False
        assert machine.run("dialog_targets")["outcome"] == "dialog-refresh-entry"
        assert writes == machine.writes and reads == machine.reads
        assert not (set(board_pointers) & set(machine.identities()))
        dialog_targets = machine.addresses()
        assert dialog_targets == [0xa0, 0xa4, 0xa8, 0xac] and board_targets[3] == dialog_targets[3]

        sample = copy.deepcopy(probe_capture)
        ops = sample["inputs"]["transactions"]
        ops[-1]["value"] = status
        for i in range(4):
            ops[i]["accepted"] = not (rejected >> i & 1)
        error, panel, fields = product(probe, sample)
        assert not error and panel == "w890_mb"
        assert [int(row[3], 16) for row in fields[1:5]] == board_targets
        assert [row[0] for row in fields[5:] if row[4] == "0"] == [name for name, hidden in machine.hidden if hidden]
        save("both_constructors_same_heap", [status, rejected, board_targets, dialog_targets])
    for filename, address in (("board-w890-vrm-dual-ec-refresh.json", 0xb0),
                              ("board-w890-ehv-ec-refresh.json", 0xb4),
                              ("board-w890-vrm-mc-ec-refresh.json", 0xb4)):
        sample = capture(filename)
        assert product(probe, sample)[0] == 0
        for op in sample["inputs"]["ec_trace"]["transactions"]:
            if "address" in op:
                op["address"] = address
        err, _, fields = product(probe, sample)
        assert err and not fields
        save("separate_dialog_trace_source", [filename, address, "original address accepted; foreign address rejected"])

    gate_spans = {"wrapper": (0x4b2950, 0x4b2970), "write_gate": (0xa7da50, 0xa7dad0),
                  "wait_input_clear": (0xa7d8b0, 0xa7d8e5)}
    gates = w890.instruction_fixture(read, gate_spans)
    for value in (0, 2):
        machine = GateTransport(gates, value)
        assert machine.run("wrapper")["outcome"] == "returned"
        assert machine.outputs == [[0x66, 0x81], [0x62, 0xff], [0x62, 4],
                                   [0x66, 0x81], [0x62, 0], [0x62, value]]
        save("original_gate_wire_order", machine.outputs)
    counts = {name: len(values) for name, values in groups.items()}
    original = sum(counts.values()) - counts["separate_dialog_trace_source"]
    decoder = original - counts["original_gate_wire_order"] + 2 * counts["separate_dialog_trace_source"]
    return {
        "platform": "W890", "hardware_accessed": False, "source_elf_sha256": w890.base.SOURCE_SHA,
        "method": "Original ELF slices in Unicorn contrasted with the current public decodeBoardPanelCapture "
                  "through analysis/tools/board-boundary-probe.cpp. EC data, Qt access and allocation are simulated.",
        "replay": "python -B analysis/tools/check-r4-w890-adversarial.py --elf ORIGINAL_ELF "
                  "--probe BOARD_BOUNDARY_PROBE --check docs/validation/r4-w890-adversarial.json",
        "original_scenario_count": original, "native_decoder_capture_count": decoder,
        "groups": counts, "all_observations_sha256": hashlib.sha256(json.dumps(groups, separators=(",", ":"),
                                                                                allow_nan=False).encode()).hexdigest(),
        "source_rva": {"mc_rows": ["0xa48362", "0xa4839c"], "ec_reader": "0x3d4070",
                       "board_probe": "0xa3ebbd", "independent_dialog_construction": [hex(x) for x in DIALOG],
                       "dialog_constructor_slice_sha256": hashlib.sha256(read(DIALOG[0], DIALOG[1] - DIALOG[0])).hexdigest()},
        "ec_gate_wire_order": {"schema1": "In the historical VRM trace, bank=0 and index=4 are the first and second "
                               "original arguments. The port mock observes register 0 in EC bank 4.",
                               "spans": {name: {"rva": hex(start), "size": end - start,
                                                "sha256": hashlib.sha256(read(start, end - start)).hexdigest()}
                                         for name, (start, end) in gate_spans.items()},
                               "recorded_port_byte_pairs": groups["original_gate_wire_order"]},
        "same_heap_results": groups["both_constructors_same_heap"], "witnesses": evidence,
        "legacy_quirk": ["MC_VDD0 takes DVID nibbles from its temperature slot; MC_VDD1 uses its own DVID slot.",
                         "The first short EC block throws before the closing EC gate and both MC setter groups.",
                         "w890_b4_probe_also_routes_b0", "w890_probe_uses_status_after_unchecked_writes"],
        "r5": "Follow w890_mb::refresh on remapped B0/B4 with only B4 responding and compare with the independent VRM dialog.",
    }


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", type=Path, required=True)
    parser.add_argument("--probe", type=Path, required=True)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--check", type=Path)
    args = parser.parse_args()
    result = investigate(args.elf, args.probe.resolve())
    if args.check and result != json.loads(args.check.read_bytes()):
        raise SystemExit("W890 adversarial observations differ")
    if args.output:
        args.output.write_bytes((json.dumps(result, indent=2) + "\n").encode())
    print(f"Verified {result['original_scenario_count']} original cases and {result['native_decoder_capture_count']} decoder captures.")

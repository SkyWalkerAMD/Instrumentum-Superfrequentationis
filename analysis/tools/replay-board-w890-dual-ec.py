#!/usr/bin/env python3
"""Replay vrm1929's two-page reader against simulated EC transactions."""
import argparse
import copy
import importlib.util
import json
from pathlib import Path
import struct

spec = importlib.util.spec_from_file_location("w890", Path(__file__).with_name("replay-board-w890.py"))
w890 = importlib.util.module_from_spec(spec)
spec.loader.exec_module(w890)
FIXTURE = Path(__file__).resolve().parents[1] / "fixtures/board-w890-vrm-dual-ec-refresh.json"
START, END = 0x3d4070, 0x3d4b0a


class DualReader(w890.Panel):
    def __init__(self, instructions, read, trace):
        super().__init__(instructions, read, None, bus={})
        self.trace = trace
        self.count = 0

    def prepare(self, _symbol):
        controller = self.alloc(0x258)
        table = self.alloc(0x268)
        self.put64(controller, table)
        self.put64(table + 0xa0, 0x3acd20)
        self.put64(table + 0x260, 0x3acd70)
        self.uc.mem_write(controller + 0x209, b"\x01\xa4")
        for offset, exponent in zip((0x238, 0x244), self.trace["controller_exponents"]):
            self.put32(controller + offset, exponent)
        self.reg("rsi", controller)

    def transaction(self, **request):
        record = self.trace["transactions"][self.count]
        self.count += 1
        if any(record.get(key) != value for key, value in request.items()):
            raise ValueError(f"Transaction {self.count}: original requested {request}, fixture recorded {record}")
        return record

    def external(self, name):
        address = int(name, 16)
        dest, arg = self.reg("rdi"), self.reg("rsi")
        data, fourth = self.reg("rdx"), self.reg("rcx")
        if address == 0x229830:
            # The original creates two empty inner vector descriptors.
            self.set_vector(dest, self.vector_bytes(dest) + bytes(self.uc.mem_read(data, 24)))
        elif address == 0x4b2950:
            self.transaction(op="write-ecram", bank=arg, index=data, value=fourth)
        elif address == 0x3a4770:
            self.transaction(op="write-byte", address=dest, command=arg, value=data)
        elif address == 0x3a4250:
            self.ret(self.transaction(op="read-word", address=dest, command=arg)["value"])
            return
        elif address == 0x3a4e80:
            self.transaction(op="write-block", address=dest, command=arg,
                             length=fourth, bytes=list(self.vector_bytes(data)))
        elif address == 0x3a55f0:
            reply = self.transaction(op="read-block", address=arg, command=data, length=fourth)
            self.set_vector(dest, bytes(reply["bytes"]))
            self.ret(dest)
            return
        else:
            super().external(name)
            return
        self.ret()

    def matrix(self):
        return [[word for (word,) in struct.iter_unpack("<d", self.vector_bytes(ptr))]
                for ptr in range(self.u64(self.output), self.u64(self.output + 8), 24)]


def investigate(elf):
    read = w890.elf_reader(elf)
    fixture = w890.instruction_fixture(read, {"dual_reader": (START, END)})
    trace = json.loads(FIXTURE.read_text(encoding="utf-8"))["inputs"]["ec_trace"]
    cases = []
    for name, short in [("two-distinct-pages", None)] + [(f"short-block-{i}", i) for i in range(8)]:
        capture = copy.deepcopy(trace)
        if short is not None:
            blocks = [i for i, op in enumerate(capture["transactions"]) if op["op"] == "read-block"]
            i = blocks[short]
            capture["transactions"][i]["bytes"] = capture["transactions"][i]["bytes"][:3]
            capture["transactions"] = capture["transactions"][:i + 1]
        machine = DualReader(fixture, read, capture)
        outcome = machine.run("dual_reader")["outcome"]
        if machine.count != len(capture["transactions"]):
            raise ValueError("Original EC transfer count differs from fixture")
        case = {"name": name, "outcome": outcome, "transactions": machine.count}
        if short is None:
            rows = machine.matrix()
            if outcome != "returned" or rows != [[500, 1000, 1.25, 2, 52, 239], [125, 750, 2.5, 1, 1, 182]]:
                raise ValueError(f"Unexpected nominal matrix {rows}")
            case["returned_matrix"] = rows
        else:
            if outcome != "vector-range-error" or machine.range_error != {"missing_index": 3, "vector_size": 3}:
                raise ValueError("Expected vector range error on the short EC block")
            case["range_error"] = machine.range_error
        cases.append(case)
    return {"module": "original OCTool Linux x86-64 ELF", "sha256": w890.base.SOURCE_SHA,
            "function": "vrm1929::return_gamer_values_both", "rva": hex(START),
            "function_sha256": fixture["functions"][0]["code_sha256"],
            "capture": FIXTURE.name, "scope": "Original reader with synthetic bus, STL storage and pow.",
            "cases": cases}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", type=Path)
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--output", type=Path)
    group.add_argument("--check", type=Path)
    args = parser.parse_args()
    report = investigate(args.elf)
    if args.check and report != json.loads(args.check.read_text(encoding="utf-8")):
        raise SystemExit("W890 dual EC instruction replay differs from the checked report")
    if args.output:
        args.output.write_bytes((json.dumps(report, indent=2) + "\n").encode("utf-8"))
    print(f"{len(report['cases'])} W890 dual-controller EC instruction replays verified")


if __name__ == "__main__":
    main()

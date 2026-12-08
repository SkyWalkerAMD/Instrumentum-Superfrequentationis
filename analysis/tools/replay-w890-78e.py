#!/usr/bin/env python3
"""Replay the original W890 EHV target construction, EC reads and Qt bindings."""
import argparse
import copy
import hashlib
import importlib.util
import json
from pathlib import Path
import struct

from unicorn.x86_const import UC_X86_REG_R14

spec = importlib.util.spec_from_file_location("dual", Path(__file__).with_name("replay-board-w890-dual.py"))
dual = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dual)
w890 = dual.w890

READER = 0x3d1190
END = 0xa481a4
INIT = {**dual.INIT, "bind_target": (0xa4a5df, 0xa4a5fd)}
SPANS = {**dual.SCOPE, "refresh": (0xa479d0, END), "reader_78e": (READER, 0x3d1a0f),
         "ehv_bounds_inner": (0xa489af, 0xa489db), "ehv_bounds_begin": (0xa48a44, 0xa48a6c)}
OFFSETS = (0x1d8, 0x1f0, 0x208, 0x220, 0x238, 0x250, 0x268)
THIS_GROUP = dict(zip(OFFSETS, dual.LABELS))


class Init(dual.Init):
    def prepare(self, _symbol):
        self.uc.reg_write(UC_X86_REG_R14, self.output)
        self.map(0xa4a5fd, 1)
        self.pages_selected = {}

    def hook(self, uc, pc, size, user):
        if pc == 0xa4a5fd:
            self.stop("ehv-target-bound")
        else:
            w890.base.Machine.hook(self, uc, pc, size, user)


class Panel(dual.Dual):
    def __init__(self, fixture, read, qt_number, values, bus):
        super().__init__(fixture, read, qt_number, rows=[[1, 2, 0, 0, 0], [3, 4, 0, 1, 0, 0]])
        self.ehv_values = values
        self.ehv_bus = bus
        self.ehv_fields = {}
        self.returned_values = None
        self.map(END, 1)

    def prepare(self, symbol):
        super().prepare(symbol)
        parent = self.alloc(16)
        self.put64(self.output + 0x40, parent)
        self.put32(parent + 4, 0x789)
        self.ehv_controller = self.alloc(0x258)
        self.put64(parent + 8, self.ehv_controller)
        table = self.alloc(0x268)
        self.put64(self.ehv_controller, table)
        self.put64(table + 0xa0, 0x3acd20)
        self.put64(table + 0x260, 0x3acd70)
        self.uc.mem_write(self.ehv_controller + 0x209, b"\x01\xa8")
        if self.ehv_bus is not None:
            for offset, exponent in zip((0x238, 0x244), self.ehv_bus["page_exponents"], strict=True):
                self.put32(self.ehv_controller + offset, exponent)
            for address, size in ((0x15cd108, 16), (0x1622430, 4), (0x1620a60, 8), (0x1620a98, 8)):
                self.map(address, size)
                self.uc.mem_write(address, self.read(address, size))

    def hook(self, uc, pc, size, user):
        if pc == END:
            self.stop("ehv-refreshed")
            return
        if pc == READER:
            if self.reg("rsi") != self.ehv_controller:
                raise ValueError("Original reader received the wrong VRM object")
            if self.ehv_bus is None:
                result = self.reg("rdi")
                values = self.ehv_values
                self.set_vector(result, struct.pack(f"<{len(values)}d", *values))
                self.ret(result)
                return
            self.bus = self.ehv_bus
        if pc == 0xa47f7b:
            data = self.vector_bytes(self.reg("rsp") + 0x80)
            self.returned_values = [v for (v,) in struct.iter_unpack("<d", data)]
        w890.base.Machine.hook(self, uc, pc, size, user)

    def external(self, name):
        addr = int(name, 16)
        dest, arg = self.reg("rdi"), self.reg("rsi")
        if addr == 0x4b2950:
            self.transfers.append(["write-ecram", arg, self.reg("rdx"), self.reg("rcx")])
            self.ret()
        elif addr in (0xdc8db0, 0xddc840) and self.widgets[dest] in THIS_GROUP:
            label = THIS_GROUP[self.widgets[dest]]
            self.ehv_fields[label] = w890.signed32(arg) if addr == 0xdc8db0 else self.strings[self.u64(arg)]
            self.ret()
        else:
            super().external(name)


class Replays:
    def __init__(self, elf):
        self.read = w890.elf_reader(elf)
        self.fixture = w890.instruction_fixture(self.read, SPANS)
        self.qt = w890.qt_module.QtGeneralNumber(elf)

    def refresh(self, *, values=None, bus=None):
        if (values is None) == (bus is None):
            raise ValueError("Supply either a controller vector or a simulated EC capture")
        machine = Panel(self.fixture, self.read, self.qt, values, bus)
        result = machine.run("refresh")["outcome"]
        if len(machine.fields) != 7 or len(machine.writes) != 14:
            raise ValueError("Earlier VCore and dual-target controls did not refresh")
        return machine, result


def user_captures(replays):
    directory = Path(__file__).resolve().parents[1] / "fixtures"
    results = []
    for name in ("refresh", "ec-refresh", "ec-short"):
        path = directory / f"board-w890-ehv-{name}.json"
        data = path.read_bytes()
        inputs = json.loads(data)["inputs"]
        calls = []
        if "ec_trace" in inputs:
            trace = inputs["ec_trace"]
            bus = {"page_exponents": [trace["controller_exponent"], -1], "words": {}, "blocks": {}}
            current = None
            for row in trace["transactions"]:
                op = row["op"]
                if op == "write-ecram":
                    request = [row["bank"], row["index"], row["value"]]
                else:
                    request = [row["address"], row["command"]]
                    if op == "write-byte":
                        request.append(row["value"])
                    elif op == "read-word":
                        bus["words"][row["command"]] = row["value"]
                    elif op == "write-block":
                        current = bytes(row["bytes"]).hex()
                        request.extend([row["length"], current])
                    elif op == "read-block" and current is not None:
                        request.append(row["length"])
                        bus["blocks"][current] = bytes(row["bytes"]).hex()
                    else:
                        raise ValueError(f"Unexpected operation in {path.name}: {op}")
                calls.append([op, *request])
            machine, outcome = replays.refresh(bus=bus)
        else:
            if inputs["selector"] != 0x78e:
                raise ValueError("Unexpected fixture selector")
            machine, outcome = replays.refresh(values=inputs["gamer_values"])
        if machine.transfers != calls:
            raise ValueError(f"The capture and original requested different transactions in {path.name}")
        if name == "ec-short":
            if (outcome != "vector-range-error" or machine.ehv_fields or
                    machine.range_error != {"missing_index": 3, "vector_size": 3}):
                raise ValueError("Unexpected response to EHV capture with a short block")
        else:
            fields = ([2, 52, 4, 3, "11", "22", "1.25"] if name == "refresh"
                      else [3, 52, 4, 3, "281", "750", "6.25"])
            if outcome != "ehv-refreshed" or list(machine.ehv_fields.values()) != fields:
                raise ValueError(f"Unexpected EHV fields in {path.name}")
        results.append({"file": path.name, "sha256": hashlib.sha256(data).hexdigest(), "outcome": outcome,
                        "transaction_count": len(calls), "returned": machine.returned_values,
                        "fields": machine.ehv_fields, "range_error": machine.range_error})
    return results


def geometry(read, qt):
    def literal(pc):
        code = read(pc, 7)
        if code[1] != 0x8d or code[2] & 0xc7 != 5:
            raise ValueError(f"Expected a RIP-relative Qt literal at {pc:#x}")
        return read(pc + 7 + struct.unpack_from("<i", code, 3)[0], 48).split(b"\0", 1)[0].decode("ascii")

    def rect(pc):
        return [*struct.unpack("<ii", read(pc + 2, 8)), *struct.unpack("<ii", read(pc + 17, 8))]

    heading, parent = literal(0xa404d9), literal(0xa43131)
    header_rect, layout_rect = rect(0xa42362), rect(0xa4315d)
    if (heading, parent, header_rect[:2], layout_rect[:2]) != ("EHV_1.8v_In", "layoutWidget_6", [500, 290], [500, 310]):
        raise ValueError("Unexpected EHV group location")
    init = w890.Panel(w890.instruction_fixture(read), read, qt)
    if init.run("panel_constructor", instruction_limit=65536)["outcome"] != "first-target-ready":
        raise ValueError("Original constructor did not populate the selectors")
    names = (0xa432cb, 0xa43405, 0xa4353f, 0xa43679, 0xa437b3, 0xa438ed, 0xa43a27)
    labels = (0xa4029b, 0xa402ea, 0xa409b4, 0xa409ef, 0xa40a45, 0xa40a9b, 0xa4047a)
    label_loads = (0xa408fb, 0xa4094d, 0xa4099f, 0xa409e2, 0xa40a30, 0xa40a86, 0xa40adc)
    fields = []
    for i, (offset, pc, label_pc, load_pc) in enumerate(zip(OFFSETS, names, labels, label_loads, strict=True)):
        # All seven widgets use layoutWidget_6 at Ui+0x1b8 as their Qt parent.
        store_pc = pc - 12
        call = read(store_pc - 5, 5)
        target = store_pc + struct.unpack_from("<i", call, 1)[0]
        if (read(store_pc - 18, 7) != bytes.fromhex("48 8b b5 b8 01 00 00") or
                read(store_pc, 7) != bytes.fromhex("4c 89 bd") + struct.pack("<I", offset) or
                call[0] != 0xe8 or target != (0xddc650 if i < 3 else 0xdcdfd0)):
            raise ValueError(f"Unexpected widget/parent at {store_pc:#x}")
        label = literal(label_pc)
        if label != dual.LABELS[i] or read(load_pc, 7) != bytes.fromhex("4c 8b 8b") + struct.pack("<I", offset - 8):
            raise ValueError(f"Unexpected EHV QLabel at {load_pc:#x}")
        field = {"label": label, "label_reference": hex(label_pc), "label_load": hex(load_pc),
                 "object": literal(pc), "offset": hex(offset), "name_reference": hex(pc)}
        if i >= 3:
            field["items"] = init.options[offset]
            if len(field["items"]) != (4, 2, 16, 16)[i - 3]:
                raise ValueError(f"Unexpected number of options for {label}")
        fields.append(field)
    return {"heading": heading, "parent": parent, "heading_rect": header_rect, "layout_rect": layout_rect,
            "fields": fields, "setup": "0xa41950", "translation": "0xa401d0"}


def investigate(path):
    replays = Replays(path)
    init_fixture = w890.instruction_fixture(replays.read, INIT)
    init_cases = []
    constructor_calls = [["write-byte", 0x80, 0, 0], ["read-byte", 0x80, 0x20], ["EC::Wr_ECRAM", 0, 4, 0],
                         ["write-byte", 0x6c, 0, 0], ["read-byte", 0x6c, 0x20], ["write-byte", 0x6c, 0, 1],
                         ["read-byte", 0x6c, 0x20], ["EC::Wr_ECRAM", 0, 4, 2]]
    for raw in ((0x17, 0x19, 0x15), (0xff, 0x80, 0x7f)):
        base, page0, page1 = raw
        init = Init(init_fixture, replays.read, {(0x80, 0): base, (0x6c, 0): page0, (0x6c, 1): page1})
        outcome = init.run("bind_target")["outcome"]
        parent = init.u64(init.output + 0x40)
        obj = init.u64(parent + 8)
        def i32(offset):
            return struct.unpack("<i", init.uc.mem_read(obj + offset, 4))[0]
        state = {"address": init.uc.mem_read(obj + 0x20a, 1)[0], "flag": init.uc.mem_read(obj + 0x209, 1)[0],
                 "parent_class": struct.unpack("<I", init.uc.mem_read(parent + 4, 4))[0],
                 "base_exponent": i32(0x1d4), "page_exponents": [i32(0x238), i32(0x244)],
                 "page_modes": [i32(0x240), i32(0x24c)]}
        if (outcome != "ehv-target-bound" or init.bus_calls != constructor_calls or
                state != {"address": 0xa8, "flag": 1, "parent_class": 0x789,
                "base_exponent": (base & 31) - 32, "page_exponents": [(x & 31) - 32 for x in raw[1:]],
                "page_modes": [page0 >> 5, page1 >> 5]}):
            raise ValueError(f"Unexpected 0x78e target state {state}")
        init_cases.append({"raw_mode_bytes": list(raw), "state": state, "transactions": init.bus_calls})

    selectors = ("00070000", "00010000", "00020000", "00050000")
    nominal = {"page_exponents": [-7, -2], "words": {43: 64, 36: 128},
               "blocks": dict(zip(selectors, ("aabb0001", "ccdd0200", "abcd3400", "deadba00")))}
    expected_reads = [["write-ecram", 0, 4, 0], ["write-byte", 168, 0, 0],
                      ["read-word", 168, 43], ["read-word", 168, 36]]
    for selector in selectors:
        expected_reads.extend([["write-block", 168, 205, 4, selector], ["read-block", 168, 205, 4]])
    expected_reads.extend([["write-block", 168, 205, 4, "00000000"], ["write-ecram", 0, 4, 2]])
    cases = []
    def check(label, inputs, expected=None, texts=None, requests=None, missing=None, transfers=()):
        m, result = replays.refresh(**inputs)
        if missing is not None:
            if (result != "vector-range-error" or m.ehv_fields or
                    m.range_error != {"missing_index": missing[0], "vector_size": missing[1]}):
                raise ValueError(f"Unexpected failure path in {label}: {m.range_error}")
        else:
            order = [*dual.LABELS[3:], *dual.LABELS[:3]]
            if (result != "ehv-refreshed" or m.returned_values != expected or
                    list(m.ehv_fields) != order or list(m.ehv_fields.values()) != requests + texts):
                raise ValueError(f"Unexpected state in {label}: {m.returned_values}, {m.ehv_fields}")
        if m.transfers != list(transfers):
            raise ValueError(f"Unexpected EC sequence in {label}: {m.transfers}")
        record = dict(inputs)
        if "bus" in record:
            bus = record["bus"]
            record = {"bus": {**bus, "words": {hex(k): v for k, v in bus["words"].items()}}}
        cases.append({"name": label, "input": record, "outcome": result, "returned_vector": m.returned_values,
                      "earlier_updated_fields": len(m.fields) + len(m.writes), "ehv_fields": m.ehv_fields,
                      "range_error": m.range_error, "transactions": m.transfers})

    normal = [11.9, 22.7, 1.25, 2.9, 52.75, 186]
    for name, values in (("six-slots", normal), ("minimum-five", normal[:5]),
                         ("ignored-slew-word-and-tail", normal[:5] + [17, 211])):
        check(name, {"values": values}, values, ["11", "22", "1.25"], [2, 52, 4, 3])
    values = [2147483648, -11.9, -123456.5, -2.5, -1.7]
    check("negative-overflow-and-qt-midpoint", {"values": values}, values,
          ["-2147483648", "-11", "-123457"], [-2, -1, 15, 15])
    for length, missing in enumerate((0, 1, 3, 3, 4)):
        check(f"short-vector-{length}", {"values": normal[:length]}, missing=(missing, length))
    for page1 in (-2, -31):
        bus = {**nominal, "page_exponents": [-7, page1]}
        check(f"unused-page1-exponent-{page1}", {"bus": bus}, [500, 1000, 5, 2, 52, 186],
              ["500", "1000", "5"], [2, 52, 4, 3], transfers=expected_reads)
    bus = copy.deepcopy(nominal)
    bus["page_exponents"] = [-11, -7]
    bus["blocks"] = {k: v+"de" for k, v in bus["blocks"].items()}
    bus["blocks"][selectors[0]] = "aabbffffde"
    check("fractional-values-and-clamped-LL", {"bus": bus}, [31.25, 62.5, 19.98, 2, 52, 186],
          ["31", "62", "19.98"], [2, 52, 4, 3], transfers=expected_reads)
    for n, key in enumerate(selectors):
        bus = copy.deepcopy(nominal)
        bus["blocks"][key] = bus["blocks"][key][:6]
        check("short-block-" + key, {"bus": bus}, missing=(3, 3), transfers=expected_reads[:6+2*n])
    return {"source_elf_sha256": w890.base.SOURCE_SHA, "module": "original Linux x86-64 octool",
            "selector": "0x78e", "static_view_sha256": hashlib.sha256(w890.rea_view(replays.read)).hexdigest(),
            "scope": "Original selector binding and refresh from its function entry through the EHV setters. "
                     "Preceding VCore and dual-rail return values are fixed. EHV cases either inject the vector "
                     "or execute vrm1929::return_gamer_values with synthetic EC operations. Qt combo indices are "
                     "requests. The Qt double formatter runs on original instructions.",
            "spans": {s["symbol"]: {"rva": hex(s["address"]), "size": s["size"], "sha256": s["code_sha256"]}
                      for s in init_fixture["functions"] + replays.fixture["functions"]},
            "ui": geometry(replays.read, replays.qt), "constructor": init_cases, "cases": cases,
            "normal_entry_fixtures": user_captures(replays)}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", type=Path)
    parser.add_argument("--check", type=Path)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--rea-view", type=Path)
    args = parser.parse_args()
    if args.rea_view:
        args.rea_view.write_bytes(w890.rea_view(w890.elf_reader(args.elf)))
    result = investigate(args.elf)
    if args.check and result != json.loads(args.check.read_text(encoding="utf-8")):
        raise SystemExit("W890 0x78e results differ from the saved report")
    output = json.dumps(result, ensure_ascii=False, indent=2) + "\n"
    if args.output:
        args.output.write_text(output, encoding="utf-8", newline="\n")
    else:
        print(output, end="")

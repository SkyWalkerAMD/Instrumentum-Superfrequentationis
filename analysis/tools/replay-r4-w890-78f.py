#!/usr/bin/env python3
"""Run the original W890 MC target constructor, two-page EC reader and Qt setters."""
import argparse
import copy
import hashlib
import importlib.util
import json
from pathlib import Path
import struct

from capstone import Cs, CS_ARCH_X86, CS_MODE_64
from unicorn.x86_const import UC_X86_REG_R14


def sibling(name, filename):
    spec = importlib.util.spec_from_file_location(name, Path(__file__).with_name(filename))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


ehv = sibling("ehv", "replay-w890-78e.py")
ec = sibling("ec", "replay-board-w890-dual-ec.py")
w890, dual = ehv.w890, ehv.dual
FIXTURES = Path(__file__).resolve().parents[1] / "fixtures"
ROWS = ("MC_VDD0", "MC_VDD1")
OFFSETS = ((0x358, 0x370, 0x388, 0x3a0, 0x3b8, 0x3d0, 0x3e8),
           (0x428, 0x440, 0x458, 0x470, 0x488, 0x4a0, 0x4b8))
FIELDS = {offset: (row, field) for row, offsets in enumerate(OFFSETS)
          for field, offset in enumerate(offsets)}
END = 0xa48624  # immediately after MC_VDD1's last setText
BIND_END = 0xa4a61b
BIND = {**dual.INIT, "bind_target": (0xa4a5fd, BIND_END)}
SPANS = {**ehv.SPANS, "refresh": (0xa479d0, END), "mc_ranges": (0xa4888c, 0xa48afb),
         "mc_ec_reader": (ec.START, ec.END)}
EC_BOUNDARIES = (0x229830, 0x4b2950, 0x3a4770, 0x3a4250, 0x3a4e80, 0x3a55f0)


class Init(dual.Init):
    def prepare(self, _symbol):
        self.uc.reg_write(UC_X86_REG_R14, self.output)
        self.map(BIND_END, 1)
        self.pages_selected = {}

    def hook(self, uc, pc, size, unused):
        if pc == BIND_END:
            self.stop("mc-target-bound")
        else:
            w890.base.Machine.hook(self, uc, pc, size, unused)


class CaptureEnd(Exception):
    """A synthetic boundary has no supplied reply for the next original request."""


class Panel(ehv.Panel):
    def __init__(self, instructions, read, qt, rows=None, trace=None):
        super().__init__(instructions, read, qt, [1, 2, 0, 0, 0], None)
        self.mc_rows = rows
        self.trace = trace
        self.count = 0
        self.mc_writes = []
        self.matrix = None
        self.in_mc_reader = False
        self.map(END, 1)

    def prepare(self, symbol):
        super().prepare(symbol)
        parent = self.alloc(16)
        self.put64(self.output + 0x48, parent)
        self.put32(parent + 4, 0x789)
        self.mc = self.alloc(0x258)
        self.put64(parent + 8, self.mc)
        self.uc.mem_write(self.mc + 0x209, b"\x01\xac")
        if self.trace is not None:
            methods = self.alloc(0x268)
            self.put64(self.mc, methods)
            self.put64(methods + 0xa0, 0x3acd20)
            self.put64(methods + 0x260, 0x3acd70)
            for offset, power in zip((0x238, 0x244), self.trace["controller_exponents"], strict=True):
                self.put32(self.mc + offset, power)
            for address, size in ((0x15cd108, 16), (0x1622430, 4), (0x1620a60, 8), (0x1620a98, 8)):
                self.map(address, size)
                self.uc.mem_write(address, self.read(address, size))

    def transaction(self, **request):
        if self.count == len(self.trace["transactions"]):
            raise CaptureEnd(request)
        return ec.DualReader.transaction(self, **request)

    def hook(self, uc, pc, size, user):
        if pc == END:
            self.stop("mc-refreshed")
            return
        if pc == ehv.END:
            w890.base.Machine.hook(self, uc, pc, size, user)
            return
        if pc == ec.START:
            dest, obj = self.reg("rdi"), self.reg("rsi")
            if obj == self.controller:
                dual.Dual.external(self, hex(pc))  # previous, independent 0x78d matrix
                return
            if obj != self.mc:
                raise ValueError("Unexpected controller at the MC reader")
            if self.trace is None:
                table = self.alloc(24 * len(self.mc_rows))
                for i, row in enumerate(self.mc_rows):
                    self.set_vector(table + 24 * i, struct.pack(f"<{len(row)}d", *row))
                finish = table + 24 * len(self.mc_rows)
                self.uc.mem_write(dest, struct.pack("<3Q", table, finish, finish))
                self.ret(dest)
                return
            self.in_mc_reader = True
        if pc == 0xa481b0:
            self.in_mc_reader = False
            vector = self.reg("rsp") + 0xa0
            self.matrix = [[v for (v,) in struct.iter_unpack("<d", self.vector_bytes(ptr))]
                           for ptr in range(self.u64(vector), self.u64(vector + 8), 24)]
        super().hook(uc, pc, size, user)

    def external(self, name):
        address = int(name, 16)
        if self.in_mc_reader and address in EC_BOUNDARIES:
            ec.DualReader.external(self, name)
            return
        dest, arg = self.reg("rdi"), self.reg("rsi")
        if address in (0xdc8db0, 0xddc840) and self.widgets[dest] in FIELDS:
            row, field = FIELDS[self.widgets[dest]]
            value = w890.signed32(arg) if address == 0xdc8db0 else self.strings[self.u64(arg)]
            self.mc_writes.append([ROWS[row], dual.LABELS[field], value])
            self.ret()
            return
        super().external(name)


def read_capture(name):
    path = FIXTURES / name
    data = path.read_bytes()
    return json.loads(data)["inputs"], hashlib.sha256(data).hexdigest()


def ui_geometry(read, qt):
    def literal(pc):
        data = read(pc, 7)
        assert data[1:3] in (b"\x8d\x15", b"\x8d\x35")
        address = pc + 7 + struct.unpack_from("<i", data, 3)[0]
        return read(address, 48).split(b"\0", 1)[0].decode("ascii")

    def rect(pc):
        return [*struct.unpack("<ii", read(pc + 2, 8)), *struct.unpack("<ii", read(pc + 17, 8))]

    init = w890.Panel(w890.instruction_fixture(read), read, qt)
    assert init.run("panel_constructor", instruction_limit=65536)["outcome"] == "first-target-ready"
    names = ((0xa446f6, 0xa44830, 0xa4496a, 0xa44aa4, 0xa44bde, 0xa44d18, 0xa44e52),
             (0xa4522c, 0xa45366, 0xa454a0, 0xa455da, 0xa45714, 0xa4584e, 0xa45988))
    groups = []
    for row, (head, head_geom, layout_pc, parent) in enumerate((
            (0xa41055, 0xa4503a, 0xa44588, 0x338), (0xa4127e, 0xa45a37, 0xa450be, 0x408))):
        title = literal(head)
        heading, layout = rect(head_geom), rect(layout_pc)
        assert title == ROWS[row] and heading[:2] == [layout[0], layout[1] - 20]
        fields = []
        for i, (offset, pc) in enumerate(zip(OFFSETS[row], names[row], strict=True)):
            store = pc - 12
            assert read(store, 7) == b"\x4c\x89\xbd" + struct.pack("<I", offset)
            assert read(store - 18, 7) == b"\x48\x8b\xb5" + struct.pack("<I", parent)
            call = read(store - 5, 5)
            assert call[0] == 0xe8 and store + struct.unpack_from("<i", call, 1)[0] == (
                0xddc650 if i < 3 else 0xdcdfd0)
            field = {"field": dual.LABELS[i], "ui_offset": hex(offset),
                     "object": literal(pc), "name_at": hex(pc)}
            if i >= 3:
                field["items"] = init.options[offset]
                assert len(field["items"]) == (4, 2, 16, 16)[i - 3]
            fields.append(field)
        groups.append({"heading": title, "heading_at": hex(head), "heading_rect": heading,
                       "layout_rect": layout, "layout_member": hex(parent), "fields": fields})
    return groups


def investigate(elf):
    if not __debug__:
        raise RuntimeError("Run this replay without Python optimization so every evidence assertion executes.")
    read = w890.elf_reader(elf)
    qt = w890.qt_module.QtGeneralNumber(elf)
    bind = w890.instruction_fixture(read, BIND)
    instructions = w890.instruction_fixture(read, SPANS)
    ctor = []
    for base, page0, page1 in ((0xb7, 0xf9, 0x98), (0x0, 0x80, 0x7f)):
        replies = {(0x80, 0): base, (0x6c, 0): page0, (0x6c, 1): page1}
        m = Init(bind, read, replies)
        assert m.run("bind_target")["outcome"] == "mc-target-bound"
        slot = m.u64(m.output + 0x48)
        controller = m.u64(slot + 8)
        def integer(address):
            return struct.unpack("<i", m.uc.mem_read(address, 4))[0]
        state = {"selector_class": integer(slot + 4), "flag": m.uc.mem_read(controller + 0x209, 1)[0],
                 "final_address": m.uc.mem_read(controller + 0x20a, 1)[0],
                 "base_exponent": integer(controller + 0x1d4),
                 "page_exponents": [integer(controller + i) for i in (0x238, 0x244)],
                 "mode": [integer(controller + i) for i in (0x240, 0x24c)]}
        assert state == {"selector_class": 0x789, "flag": 1, "final_address": 0xac,
                         "base_exponent": (base & 31) - 32, "page_exponents": [(v & 31) - 32 for v in (page0, page1)],
                         "mode": [v >> 5 for v in (page0, page1)]}
        assert m.bus_calls == [["write-byte", 128, 0, 0], ["read-byte", 128, 32], ["EC::Wr_ECRAM", 0, 4, 0],
                               ["write-byte", 108, 0, 0], ["read-byte", 108, 32], ["write-byte", 108, 0, 1],
                               ["read-byte", 108, 32], ["EC::Wr_ECRAM", 0, 4, 2]]
        ctor.append({"mode_bytes": [base, page0, page1], "state": state, "transactions": m.bus_calls})

    cases = []
    def check(name, *, rows=None, trace=None, fields=None, missing=None, capture_end=None, matrix=None):
        m = Panel(instructions, read, qt, rows, trace)
        next_request = None
        try:
            outcome = m.run("refresh", instruction_limit=65536)["outcome"]
        except CaptureEnd as exc:
            outcome, next_request = "simulated-capture-exhausted", exc.args[0]
        assert len(m.fields) + len(m.writes) + len(m.ehv_fields) == 28
        if missing is not None:
            assert outcome == "vector-range-error" and not m.mc_writes
            assert m.range_error == {"missing_index": missing[0], "vector_size": missing[1]}, (name, m.range_error)
        elif capture_end is not None:
            assert outcome == "simulated-capture-exhausted" and next_request == capture_end and not m.mc_writes
        else:
            expected = [[ROWS[r], dual.LABELS[i], fields[r][i]]
                        for r in range(2) for i in (3, 4, 5, 6, 0, 1, 2)]
            assert outcome == "mc-refreshed" and m.mc_writes == expected, (name, outcome, m.mc_writes)
        if trace is not None:
            assert len(trace["transactions"]) == m.count
        if matrix is not None:
            assert matrix == m.matrix
        record = {"name": name, "outcome": outcome, "earlier_setters": 28, "mc_setters": len(m.mc_writes)}
        if m.mc_writes:
            record["writes"] = m.mc_writes
        if rows is not None:
            record["rows"] = rows
        if trace is not None:
            record["transactions_consumed"] = m.count
        if m.matrix is not None and rows is None:
            record["returned_matrix"] = m.matrix
        if m.range_error:
            record["range_error"] = m.range_error
        if next_request:
            record["next_original_request"] = next_request
        cases.append(record)

    values = [[11.9, -22.8, 1.25, 2.9, 52.75, 239], [31.8, 42, 2.5, 1.7, 1.25, 182.9]]
    fields = [["11", "-22", "1.25", 2, 52, 4, 3], ["31", "42", "2.5", 1, 1, 6, 11]]
    check("distinct-sentinel-slots", rows=values, fields=fields)
    check("row0-ignored-DVID-and-extra-rows", rows=[values[0][:5] + [128, 0], values[1], []], fields=fields)
    check("minimal-matrix", rows=[values[0][:5], values[1]], fields=fields)
    check("independent-row1-DVID", rows=[values[0], values[1][:5] + [0xc3]],
          fields=[fields[0], ["31", "42", "2.5", 1, 1, 3, 12]])
    check("integer-overflow-and-signed-truncation",
          rows=[[2147483648, -3.9, -123456.5, -2.8, -1.9], [5, 6, 1.25, 2147483648, -1, 2147483648]],
          fields=[["-2147483648", "-3", "-123457", -2, -1, 15, 15], ["5", "6", "1.25", -2147483648, -1, 0, 0]])
    check("empty-outer-vector", rows=[], missing=(0, 0))
    check("empty-first-row-precedes-second-outer-check", rows=[[]], missing=(0, 0))
    check("missing-second-row", rows=[values[0]], missing=(1, 1))
    for row, required in enumerate(((0, 1, 3, 3, 4), (0, 1, 3, 3, 4, 5))):
        for length, index in enumerate(required):
            sliced = values.copy()
            sliced[row] = sliced[row][:length]
            check(f"row-{row}-length-{length}", rows=sliced, missing=(index, length))

    trace_inputs, source_hash = read_capture("board-w890-vrm-dual-ec-refresh.json")
    nominal = trace_inputs["ec_trace"]
    for transaction in nominal["transactions"]:
        if "address" in transaction:
            transaction["address"] = 0xac
    nominal_fields = [["500", "1000", "1.25", 2, 52, 4, 3], ["125", "750", "2.5", 1, 1, 6, 11]]
    actual_matrix = [[500, 1000, 1.25, 2, 52, 239], [125, 750, 2.5, 1, 1, 182]]
    check("complete-two-page-EC", trace=nominal, fields=nominal_fields, matrix=actual_matrix)
    blocks = [i for i, step in enumerate(nominal["transactions"]) if step["op"] == "read-block"]
    for block, pos in enumerate(blocks):
        for length in range(4):
            trace = copy.deepcopy(nominal)
            trace["transactions"] = trace["transactions"][:pos + 1]
            trace["transactions"][-1]["bytes"] = trace["transactions"][-1]["bytes"][:length]
            # The word load at byte 2 is guarded by a check for index 3.
            check(f"EC-block-{block}-length-{length}", trace=trace, missing=(3, length))
    long_trace = copy.deepcopy(nominal)
    for pos in blocks:
        long_trace["transactions"][pos]["bytes"].append(255)
    check("overlong-EC-blocks-ignore-tail", trace=long_trace, fields=nominal_fields, matrix=actual_matrix)
    for length in (0, 1, 12, 23):
        trunc = {**nominal, "transactions": nominal["transactions"][:length]}
        request = {k: v for k, v in nominal["transactions"][length].items()
                   if k != "bytes" or nominal["transactions"][length]["op"] != "read-block"}
        check(f"EC-capture-exhausted-{length}", trace=trunc, capture_end=request)

    captures = []
    for filename in ("board-w890-vrm-mc-refresh.json", "board-w890-vrm-mc-ec-refresh.json"):
        inputs, digest = read_capture(filename)
        if "ec_trace" in inputs:
            check("normal-entry-EC-file", trace=inputs["ec_trace"],
                  fields=[["281", "500", "5.625", 2, 34, 2, 2], ["500", "703", "19.98", 3, 1, 7, 12]],
                  matrix=[[281.25, 500, 5.625, 2, 34, 254], [500, 703.125, 19.98, 3, 1, 199]])
        else:
            first, second = inputs["gamer_values"]
            # Qt requests truncate the fixture's fractional VMin/VMax. Compare
            # all four slew nibbles and the complete order at the actual setters.
            expected = []
            for row, source in ((first, first[4]), (second, second[5])):
                expected.append([str(int(row[0])), str(int(row[1])), qt(row[2]), int(row[3]), int(row[4]),
                                 int(source) & 15, (int(source) >> 4) & 15])
            check("normal-entry-vector-file", rows=inputs["gamer_values"], fields=expected)
        captures.append({"file": filename, "sha256": digest})

    decoder = Cs(CS_ARCH_X86, CS_MODE_64)
    focus = (0xa4a607, 0xa4a612, 0xa4a617, 0x3bf0b4, 0x3bf0c0, 0x3d55d7, 0x3d5664,
             0x3d4165, 0x3d4188, 0x3d4199, 0x3d4249, 0x3d433f, 0x3d435d, 0x3d48dc,
             0xa481a4, 0xa481ab, 0xa482c3, 0xa482da, 0xa482e9, 0xa48301, 0xa48362, 0xa48372,
             0xa4837e, 0xa4838b, 0xa48396, 0xa4839c, 0xa483c8, 0xa483cb, 0xa483d3, 0xa483e6,
             0xa483fa, 0xa4840e, 0xa48434, 0xa48484, 0xa484db, 0xa48518, 0xa4852c, 0xa4853e,
             0xa48551, 0xa48578, 0xa485c8, 0xa4861f)
    evidence = []
    for pc in focus:
        ins = next(decoder.disasm(read(pc, 15), pc, count=1))
        evidence.append({"elf_va": hex(pc), "bytes": ins.bytes.hex(), "instruction": f"{ins.mnemonic} {ins.op_str}"})
    return {"source_elf_sha256": w890.base.SOURCE_SHA, "module": "original Linux x86-64 OCTool",
            "address_basis": "Original ELF link-time virtual addresses; ELF minimum PT_LOAD vaddr is zero, so module-relative offsets equal these VAs.",
            "scope": "Original constructor and refresh before the final MC text destructor. Three earlier controller replies are synthetic. The MC reader executes against synthetic EC and STL boundaries in EC cases; vector cases inject just its return. Setters record requested Qt indices and strings, with the ELF double formatter.",
            "selector": "0x78f", "controller_address": "0xac", "spans": {
                f["symbol"]: {"rva": hex(f["address"]), "size": f["size"], "sha256": f["code_sha256"]}
                for f in bind["functions"] + instructions["functions"]},
            "instructions": evidence, "ui": ui_geometry(read, qt), "constructor": ctor,
            "legacy_quirk": [
                {"behavior": "MC_VDD0 derives both DVID selector requests from its temperature slot 4. Its DVID slot 5 is ignored; MC_VDD1 uses its own slot 5.",
                 "elf_vas": ["0xa48362", "0xa4837e", "0xa4838b", "0xa4839c"],
                 "cases": ["distinct-sentinel-slots", "row0-ignored-DVID-and-extra-rows", "independent-row1-DVID"]},
                {"behavior": "A short EC reply reaches the original vector range exception before the trailing Wr_ECRAM(0,4,2) call and before either MC row setter.",
                 "elf_vas": ["0x3d435d", "0x3d48dc", "0x3d4a5f"], "cases": "EC-block-*"}],
            "nominal_ec_capture": {"derived_from": "board-w890-vrm-dual-ec-refresh.json",
                                   "source_sha256": source_hash, "transactions": nominal["transactions"]},
            "normal_entry_fixtures": captures, "case_count": len(cases) + len(ctor), "cases": cases}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", type=Path)
    parser.add_argument("--check", type=Path)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    report = investigate(args.elf)
    if args.check and json.loads(args.check.read_text(encoding="utf-8")) != report:
        raise SystemExit("W890 MC original-instruction results differ from the stored evidence")
    if args.output:
        args.output.write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n", encoding="utf-8", newline="\n")
    print(f"{report['case_count']} original W890 0x78f cases verified")

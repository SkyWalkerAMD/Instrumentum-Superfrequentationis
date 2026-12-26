#!/usr/bin/env python3
"""Replay the original W890 0x78d constructor and its two Qt field groups."""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import struct

from unicorn.x86_const import UC_X86_REG_R14

spec = importlib.util.spec_from_file_location("w890", Path(__file__).with_name("replay-board-w890.py"))
w890 = importlib.util.module_from_spec(spec)
spec.loader.exec_module(w890)

ROWS = ("FAON_1.0v_In", "FIVRA_1.8V_In")
LABELS = ("VMin", "VMax", "Gamer LL Override MOhms", "IOut Scale", "Temp Scale",
          "DVID Slew Up", "DVID Slew Down")
OFFSETS = ((0x120, 0x138, 0x150, 0x168, 0x180, 0x198, 0x1b0),
           (0x28, 0x40, 0x58, 0x70, 0x88, 0xa0, 0xb8))
UI_FIELDS = {offset: (row, field) for row, offsets in enumerate(OFFSETS)
             for field, offset in enumerate(offsets)}
SCOPE = {"refresh": (0xa479d0, 0xa47f6a), "first_range_errors": (0xa489db, 0xa48a2f),
         "first_reader": (0x3d2200, 0x3d22d0), "dual_reader": (0x3d55a0, 0x3d5670),
         "bounds_a": (0xa48910, 0xa489af), "bounds_b": (0xa48ab9, 0xa48afb)}
INIT = {**w890.INIT_SPANS, "bind_target": (0xa4a5c1, 0xa4a5df),
        "derived_constructor": (0x3ba1f0, 0x3ba32a), "derived_set_address": (0x3acd00, 0x3acd0c)}


def rea_view(read):
    """Build a static-only PE accepted by the Windows provider at the original ELF VAs."""
    sections = [(b".setaddr", 0x3ac000, 0x1000), (b".base", 0x3b3000, 0x2000),
                (b".derived", 0x3ba000, 0x1000), (b".parent", 0x3be000, 0x2000),
                (b".reader", 0x3d4000, 0x2000), (b".panel", 0xa47000, 0x4000)]
    # Reuse the validated static PE header, then replace its section table.
    data = bytearray(w890.rea_view(read)[:0x400])
    optional = 0x98
    table = optional + 0xf0
    data[table:] = bytes(len(data) - table)
    struct.pack_into("<H", data, 0x86, len(sections))
    struct.pack_into("<I", data, optional + 4, sum(size for _, _, size in sections))
    struct.pack_into("<I", data, optional + 20, sections[0][1] - 0x10000)
    struct.pack_into("<I", data, optional + 56, 0xa4b000 - 0x10000)
    for i, (name, va, size) in enumerate(sections):
        struct.pack_into("<8sIIIIIIHHI", data, table + 40*i, name, size, va - 0x10000,
                         size, len(data), 0, 0, 0, 0, 0x60000020)
        data.extend(read(va, size))
    return data


class Init(w890.ControllerInit):
    def prepare(self, symbol):
        self.uc.reg_write(UC_X86_REG_R14, self.output)
        self.map(0xa4a5df, 1)
        self.pages_selected = {}

    def hook(self, uc, pc, size, unused):
        if pc == 0xa4a5df:
            self.stop("second-parent-bound")
        else:
            super().hook(uc, pc, size, unused)

    def external(self, name):
        addr = int(name, 16)
        dest, arg = self.reg("rdi"), self.reg("rsi")
        if addr == 0x3a4770 and arg == 0:
            self.pages_selected[dest] = self.reg("rdx")
        if addr == 0x3a4180:
            self.bus_calls.append(["read-byte", dest, arg])
            self.ret(self.reply[(dest, self.pages_selected[dest])])
        else:
            super().external(name)


class Dual(w890.Panel):
    def __init__(self, fixture, read, qt_number, rows):
        super().__init__(fixture, read, qt_number, values=[100, 200, 1.25, 1, 0])
        self.rows = rows
        self.writes = []
        self.map(0xa47f6a, 1)

    def prepare(self, symbol):
        super().prepare(symbol)
        parent = self.alloc(16)
        self.put64(self.output + 0x38, parent)
        self.put32(parent + 4, 0x789)
        self.controller = self.alloc(0x258)
        self.put64(parent + 8, self.controller)

    def hook(self, uc, pc, size, unused):
        if pc == 0xa47f6a:
            self.stop("two-groups-refreshed")
        elif pc == 0xa47bb7:
            w890.base.Machine.hook(self, uc, pc, size, unused)
        else:
            super().hook(uc, pc, size, unused)

    def external(self, name):
        addr = int(name, 16)
        dest, arg = self.reg("rdi"), self.reg("rsi")
        if addr == 0x3d4070:
            if arg != self.controller:
                raise ValueError("Unexpected source for the two VRM rows")
            table = self.alloc(24 * len(self.rows))
            for row, values in enumerate(self.rows):
                self.set_vector(table + row*24, struct.pack(f"<{len(values)}d", *values))
            end = table + 24 * len(self.rows)
            self.uc.mem_write(dest, struct.pack("<QQQ", table, end, end))
            self.ret(dest)
        elif addr in (0xdc8db0, 0xddc840) and self.widgets[dest] in UI_FIELDS:
            row, field = UI_FIELDS[self.widgets[dest]]
            value = w890.signed32(arg) if addr == 0xdc8db0 else self.strings[self.u64(arg)]
            self.writes.append((ROWS[row], LABELS[field], value))
            self.ret()
        else:
            super().external(name)


def geometry(read):
    def literal(pc):
        code = read(pc, 7)
        if code[1] != 0x8d or code[2] & 0xc7 != 5:
            raise ValueError(f"Expected RIP-relative text at {pc:#x}")
        raw = read(pc + 7 + struct.unpack_from("<i", code, 3)[0], 48)
        return raw.split(b"\0", 1)[0].decode("ascii")

    def rect(pc):
        # movabs x/y at pc and x2/y2 15 bytes later in the setupUi sequence.
        return [*struct.unpack("<ii", read(pc + 2, 8)), *struct.unpack("<ii", read(pc + 17, 8))]

    groups = [(0xa40631, 0xa426de, 0xa427e4, 0x100,
               [0xa42952, 0xa42a8c, 0xa42bc6, 0xa42d00, 0xa42e3a, 0xa42f74, 0xa430ae]),
              (0xa405db, 0xa4265a, 0xa41ab8, 0x8,
               [0xa41c02, 0xa41d15, 0xa41e28, 0xa41f3b, 0xa4205a, 0xa42185, 0xa422b6])]
    result = []
    for row, (pc, heading_pc, layout_pc, parent_offset, names) in enumerate(groups):
        heading = literal(pc)
        heading_rect, layout_rect = rect(heading_pc), rect(layout_pc)
        if heading != ROWS[row] or heading_rect[0:2] != [layout_rect[0], layout_rect[1] - 20]:
            raise ValueError("Heading or group geometry does not match the original")
        controls = []
        for i, (label, offset, name_pc) in enumerate(zip(LABELS, OFFSETS[row], names)):
            # setupUi calls the widget constructor with this layout widget as
            # its QWidget parent, then immediately stores the new control.
            store = (b"\x4c\x89\x7d" + bytes([offset]) if offset <= 127
                     else b"\x4c\x89\xbd" + struct.pack("<i", offset))
            parent_load = (b"\x48\x8b\x75" + bytes([parent_offset]) if parent_offset <= 127
                           else b"\x48\x8b\xb5" + struct.pack("<i", parent_offset))
            store_pc = name_pc - 5 - len(store)
            parent_pc = store_pc - 11 - len(parent_load)
            call = read(store_pc - 5, 5)
            ctor = store_pc + struct.unpack_from("<i", call, 1)[0]
            if (read(store_pc, len(store)) != store or read(parent_pc, len(parent_load)) != parent_load
                    or call[0] != 0xe8 or ctor != (0xddc650 if i < 3 else 0xdcdfd0)):
                raise ValueError(f"Unexpected parent or Qt constructor at {store_pc:#x}")
            controls.append({"label": label, "ui_offset": hex(offset), "parent_load_at": hex(parent_pc),
                             "object_name": literal(name_pc), "object_name_at": hex(name_pc)})
        result.append({"heading": heading, "heading_literal_at": hex(pc), "heading_rect": heading_rect,
                       "layout_member": hex(parent_offset), "layout_rect": layout_rect, "controls": controls})
    return result


def investigate(path):
    read = w890.elf_reader(path)
    init_fixture = w890.instruction_fixture(read, INIT)
    constructor = []
    for base, page0, page1 in [(0x17, 0x19, 0x15), (0xff, 0x80, 0x7f)]:
        replies = {(0x80, 0): base, (0x6c, 0): page0, (0x6c, 1): page1}
        m = Init(init_fixture, read, replies)
        outcome = m.run("bind_target")["outcome"]
        parent = m.u64(m.output + 0x38)
        obj = m.u64(parent + 8)
        def integer(offset):
            return struct.unpack("<i", m.uc.mem_read(obj + offset, 4))[0]
        state = {"base_exponent": integer(0x1d4), "page_exponents": [integer(0x238), integer(0x244)],
                 "page_modes": [integer(0x240), integer(0x24c)],
                 "target_flag": m.uc.mem_read(obj + 0x209, 1)[0],
                 "target_address": m.uc.mem_read(obj + 0x20a, 1)[0]}
        if (outcome != "second-parent-bound" or bytes(m.uc.mem_read(parent + 4, 4)) != struct.pack("<I", 0x789)
                or state != {"base_exponent": (base & 31) - 32,
                             "page_exponents": [(x & 31) - 32 for x in (page0, page1)],
                             "page_modes": [page0 >> 5, page1 >> 5], "target_flag": 1, "target_address": 0xa4}
                or m.bus_calls != [["write-byte", 128, 0, 0], ["read-byte", 128, 32], ["EC::Wr_ECRAM", 0, 4, 0],
                                   ["write-byte", 108, 0, 0], ["read-byte", 108, 32],
                                   ["write-byte", 108, 0, 1], ["read-byte", 108, 32], ["EC::Wr_ECRAM", 0, 4, 2]]):
            raise ValueError("Original second target constructor differs")
        constructor.append({"mode_replies": [base, page0, page1], "state": state, "simulated_calls": m.bus_calls})

    qt = w890.qt_module.QtGeneralNumber(path)
    option_init = w890.Panel(w890.instruction_fixture(read), read, qt)
    if option_init.run("panel_constructor", instruction_limit=65536)["outcome"] != "first-target-ready":
        raise ValueError("The constructor did not finish populating the panel selectors")
    groups = geometry(read)
    for group, offsets in zip(groups, OFFSETS):
        group["selector_items"] = {LABELS[field]: option_init.options[offsets[field]] for field in range(3, 7)}
        if [len(items) for items in group["selector_items"].values()] != [4, 2, 16, 16]:
            raise ValueError("Unexpected number of Qt selector items")
    fixture = w890.instruction_fixture(read, SCOPE)
    normal = [[11.9, -22.8, 1.25, 2.8, 52.9, 239], [31.8, 42, 2.5, 1.7, 1.7, 182.9]]
    expected = [["11", "-22", "1.25", 2, 52, 4, 3], ["31", "42", "2.5", 1, 1, 6, 11]]
    order = [(r, i) for i in range(3, 7) for r in range(2)] + [(r, i) for r in range(2) for i in range(3)]
    cases = []
    def check(label, rows, missing=None, fields=expected):
        m = Dual(fixture, read, qt, rows)
        outcome = m.run("refresh")["outcome"]
        if len(m.fields) != 7:
            raise ValueError("The preceding VCore refresh did not complete")
        if missing is None:
            should_write = [(ROWS[r], LABELS[i], fields[r][i]) for r, i in order]
            if outcome != "two-groups-refreshed" or m.writes != should_write:
                raise ValueError(f"Unexpected Qt results in {label}: {m.writes}")
        elif (outcome != "vector-range-error" or m.writes or
              m.range_error != {"missing_index": missing[0], "vector_size": missing[1]}):
            raise ValueError(f"Unexpected range-check path in {label}: {m.range_error}")
        cases.append({"name": label, "rows": rows, "outcome": outcome, "preceding_vcore_fields": len(m.fields),
                      "writes": [list(write) for write in m.writes], "range_error": m.range_error})

    check("distinct-rails", normal)
    check("minimal-rows", [normal[0][:5], normal[1]])
    check("ignored-sparse-tail", [normal[0][:5] + [17, 71], normal[1] + [129], []])
    check("signed-and-x86-overflow", [[1, 2, -123456.5, -2.75, -1.75, 42.5],
                                       [3, 4, 1.25, 2147483648, 0, 2147483648]],
          fields=[["1", "2", "-123457", -2, -1, 15, 15],
                  ["3", "4", "1.25", -2147483648, 0, 0, 0]])
    check("no-outer-rows", [], (0, 0))
    check("first-empty-before-outer-second", [[]], (0, 0))
    check("one-complete-row", [normal[0]], (1, 1))
    for row, indices in enumerate(([0, 1, 3, 3, 4], [0, 1, 3, 3, 4, 5])):
        for length, index in enumerate(indices):
            rows = normal.copy()
            rows[row] = rows[row][:length]
            check(f"short-row{row}-length{length}", rows, (index, length))
    return {"source_elf_sha256": w890.base.SOURCE_SHA, "module": "octool, Linux x86-64",
            "static_view_sha256": hashlib.sha256(rea_view(read)).hexdigest(),
            "scope": "Original GNR panel construction for selector 0x78d and refresh up to the next VRM. "
                     "The layout uses original setupUi/translation references. The matrix replay substitutes "
                     "only the vrm1929 return at the controller boundary. Qt requests use synthetic widgets "
                     "and the ELF's actual double formatter. Constructor EC traffic is intercepted.",
            "spans": {f["symbol"]: {"address": hex(f["address"]), "bytes": f["size"], "sha256": f["code_sha256"]}
                      for f in init_fixture["functions"] + fixture["functions"]},
            "ui": groups, "constructor": constructor, "cases": cases}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", type=Path)
    parser.add_argument("--check", type=Path)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--rea-view", type=Path)
    args = parser.parse_args()
    if args.rea_view:
        args.rea_view.write_bytes(rea_view(w890.elf_reader(args.elf)))
    report = investigate(args.elf)
    if args.check and report != json.loads(args.check.read_text(encoding="utf-8")):
        raise SystemExit("W890 dual replay differs from its recorded results")
    encoded = json.dumps(report, ensure_ascii=False, indent=2) + "\n"
    if args.output:
        args.output.write_text(encoded, encoding="utf-8", newline="\n")
    else:
        print(encoded, end="")

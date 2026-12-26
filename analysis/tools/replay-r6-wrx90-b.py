#!/usr/bin/env python3
"""Replay the Windows tr5_mb2 internal CLK1 Apply and refresh with a memory-backed FCH."""

import argparse
from collections import Counter
from functools import lru_cache
import hashlib
import json
from pathlib import Path
import runpy
import struct

from unicorn import UC_HOOK_CODE
from unicorn import x86_const as x86

HERE = Path(__file__).resolve().parent
MANUAL = runpy.run_path(str(HERE / "replay-r5-trx50-a.py"))
MB2 = runpy.run_path(str(HERE / "replay-r5-wrx90-b.py"))
CORE = MANUAL["SHARED"]
Image, Replay, require, u64 = (CORE[k] for k in ("Image", "Replay", "require", "u64"))
STACK, PANEL, UI, WIDGETS, QDATA, STOP = (CORE[k] for k in ("STACK", "PANEL", "UI", "WIDGETS", "QDATA", "STOP"))
PE = MANUAL["PE_BASE"]
FCH = MANUAL["FCH_BASE"]
CONTEXT = PANEL + 0x50
INDEX_SCALE, INVALID_BASE = 0xfc96e8, 0xfc9968
GETTER = 0x1e2db0
REFRESH_STOP = 0xce68ad
SLOT = 0xce5a30
REFRESH = 0xce67a0
QUIRKS = ["tr5_mb2_fch_clk1_read_mixes_samples", "tr5_mb2_fch_clk1_ignores_read_status"]
INITIAL = {"08": 0x11, "10": 0xa4a50f0f, "40": 0x1240}
CONTROL = {WIDGETS + 0xe0: "d1_5", WIDGETS + 0x160: "d1_6"}
CODE = [
    ("tr5_mb2::qt_static_metacall", 0xd9dcc0, 0x47),
    ("tr5_mb2::on_pushButton_7_clicked", SLOT, 0x251),
    ("tr5_mb2::refresh clock prefix", REFRESH, REFRESH_STOP - REFRESH),
    ("tr5_mb2 constructor original flags", 0xce557e, 9),
    ("tr5_mb2 post-refresh gate clear", 0xce746d, 7),
    ("FCH CLK1 reader", GETTER, 0xf1),
    ("FCH clock setter", 0x240f30, 0x117),
    ("FCH field read/modify/write and update", 0x1d9e40, 0xc5),
    ("width mask", 0x4e8e90, 0x1a),
]
PCS = [0xd9dcf2, 0xd9dd01, 0xce5556, 0xce555a, 0xce557e, 0xce5664, 0xce566d,
       0xce5a80, 0xce5a89, 0xce5a93, 0xce5aa9, 0xce5ac2, 0xce5acf, 0xce67c6, 0xce67cd,
       0xce67d3, 0xce67da, 0xce67ee, 0xce6813, 0xce681f, 0xce6866, 0xce746d,
       0x1e2dd4, 0x1e2ddd, 0x1e2de1, 0x1e2de4, 0x1e2dec, 0x1e2e03, 0x1e2e0b,
       0x1e2e0d, 0x1e2e12, 0x1e2e15, 0x1e2e1d, 0x1e2e30, 0x1e2e37, 0x1e2e44,
       0x1e2e4c, 0x1e2e4f, 0x1e2e51, 0x1e2e79, 0x1e2e82, 0x1d9e7b, 0x1d9eb7,
       0x1d9ed6, 0x1d9f02, 0x240fe7, 0x241027, 0x1cba45, 0x1cba6e, 0x1cba8a]


def decoded(first, second):
    index = (first >> 4) & 0x1ff
    fraction = (second >> 25) & 15
    return (96 + (index ^ 4) if index < 56 else 151) + fraction / 16


class Panel:
    def __init__(self, pe, table, parse, number):
        self.m = Replay()
        self.cpu = self.m.cpu
        self.parse, self.number = parse, number
        for _, rva, size in CODE:
            self.m.put(PE + rva, pe.read(PE + rva, size))
        for rva in (INDEX_SCALE, INVALID_BASE, 0xf914b8):
            self.m.put(PE + rva, pe.read(PE + rva, 8))
        self.m.put(CONTEXT + 0x94, struct.pack("<I", FCH))
        self.m.put(CONTEXT + 0x78, u64(UI + 0x200) + u64(UI + 0x200 + len(table)))
        self.m.put(UI + 0x200, table)
        self.m.put(PANEL + 0x190, u64(UI))
        for address in CONTROL:
            self.m.put(UI + address - WIDGETS, u64(address))
        self.hooks = {}
        for idx, (iat, name) in enumerate(MANUAL["PE_IAT"].items()):
            target = 0x60500000 + 16 * idx
            self.m.put(PE + iat, u64(target))
            self.hooks[target] = name
        for idx, name in enumerate(("mmio_read", "mmio_write")):
            target = 0x60500100 + 16 * idx
            self.m.put(CONTEXT + 0x58 + idx * 8, u64(target))
            self.hooks[target] = name
        for addr in self.hooks:
            self.m.hook(addr, self.external)
        self.cpu.hook_add(UC_HOOK_CODE, self.enter_getter, begin=PE + GETTER, end=PE + GETTER)

    def reg(self, which):
        return self.cpu.reg_read(getattr(x86, "UC_X86_REG_" + which))

    def set(self, which, value):
        self.cpu.reg_write(getattr(x86, "UC_X86_REG_" + which), value)

    def enter_getter(self, uc, pc, size, _user):
        require(self.reg("RCX") == CONTEXT, "reader received the wrong FCH object")
        self.readback = True

    def external(self, uc, pc, size, _user):
        key = self.hooks[pc]
        a, b = self.reg("RCX"), self.reg("RDX")
        if key == "mmio_write":
            require(not self.readback, "CLK1 reader attempted an MMIO write")
            reg = a - FCH
            value = b & 0xffffffff
            accepted = len(self.writes) not in self.refused
            self.writes.append([reg, value, accepted])
            if accepted:
                self.mmio[reg] = value
            self.set("EAX", int(accepted))
        elif key == "mmio_read":
            reg = a - FCH
            require(bytes(uc.mem_read(b, 8)) == bytes(8), "FCH read did not clear its output")
            if not self.readback:
                uc.mem_write(b, u64(self.mmio[reg]))
                self.setter_reads.append(reg)
                self.set("EAX", 1)
                return
            require(reg == 0x10, "unexpected FCH CLK1 register")
            if len(self.returned) == len(self.replies):
                self.pending = len(self.returned)
                uc.emu_stop()
                return
            reply = dict(self.replies[len(self.returned)])
            if reply.pop("device", False):
                reply["word"] = self.mmio[reg]
            if "word" in reply:
                uc.mem_write(b, struct.pack("<I", reply["word"]))
            # The chosen callback status and whether it touches the out-parameter
            # are independent. The original consumes the cleared/written local.
            self.set("EAX", reply["status"])
            self.returned.append(reply)
        elif key == "text":
            control = CONTROL[a]
            self.text_reads.append(control)
            self.qt[b] = self.edits[control]
            self.m.put(b, u64(QDATA))
            self.set("RAX", b)
        elif key == "double":
            require(b == 0, "QString::toDouble requested a success flag")
            self.set("XMM0", MANUAL["bits"](self.parse(self.qt[a])))
        elif key == "number":
            require((self.reg("R8B"), self.reg("R9D")) == (ord("g"), 6), "incorrect Qt format")
            self.qt[a] = self.number(MANUAL["double"](self.reg("XMM1")))
            self.m.put(a, u64(QDATA))
            self.set("RAX", a)
        elif key == "set_text":
            control = CONTROL[a]
            self.edits[control] = self.qt[b]
            self.updates.append(control)
        elif key != "qstr_dtor":
            raise ValueError(key)

    def run_at(self, rva, stop, registers):
        for name, value in registers.items():
            self.set(name, value)
        sp = STACK + 0xfc8
        self.set("RSP", sp)
        self.m.put(sp, u64(STOP))
        self.cpu.emu_start(PE + rva, stop, count=20000)
        if self.pending is None:
            require(self.reg("RIP") == stop, "original did not reach its boundary")

    def begin(self, replies):
        self.pending = None
        self.replies = replies
        self.returned = []
        self.readback = False

    def raw_pair(self, first, second, status):
        self.begin([{"status": status, "word": first}, {"status": status ^ 1, "word": second}])
        self.run_at(GETTER, STOP, {"RCX": CONTEXT})
        require(len(self.returned) == 2, "incomplete original getter")
        return MANUAL["double"](self.reg("XMM0"))

    def execute(self, case):
        self.begin(case["read_replies"])
        self.edits = {"d1_5": case["clk1"], "d1_6": case["clk0"]}
        self.mmio = {int(k, 16): v for k, v in case["initial_fch"].items()}
        self.refused = case["refused_writes"]
        self.writes, self.setter_reads, self.text_reads, self.updates, self.qt = [], [], [], [], {}
        self.m.put(PANEL + 0x144, bytes([1, case["refresh_clock_gate"]]))
        apply = case["action"] == "apply"
        stop = STOP if apply else PE + REFRESH_STOP
        self.run_at(MB2["PE_META"], stop, {"RCX": PANEL, "EDX": 0, "R8D": 3 if apply else 0})
        active = apply or case["refresh_clock_gate"]
        require(self.readback == bool(active), "clock gate mismatch")
        require(self.text_reads == (["d1_5"] if apply else []), "wrong originating edit")
        require(self.edits["d1_6"] == case["clk0"], "CLK0 modified in internal branch")
        expected_registers = [8, 64, 64, 64, 16, 64, 16, 64] if apply else []
        require(self.setter_reads == expected_registers and
                [r[0] for r in self.writes] == expected_registers, "setter access order")
        if self.pending is None and active:
            value = decoded(*(r.get("word", 0) for r in self.returned))
            require(self.edits["d1_5"] == self.number(value) and self.updates == ["d1_5"],
                    "readback formula does not match original code")
        else:
            require(self.edits["d1_5"] == case["clk1"] and not self.updates, "updated before both reads")
        return {**case, "expected": {
            "clk1_display": self.edits["d1_5"], "clk0_display": self.edits["d1_6"],
            "read_count": len(self.returned), "pending_sample": self.pending,
            "sample_returns": self.returned, "updated_controls": self.updates,
            "setter_read_offsets": self.setter_reads, "mmio_writes": self.writes,
            "final_fch": {f"{reg:02x}": val for reg, val in self.mmio.items()}}}


def cases():
    result = []

    def add(name, action, replies, clock="112.9375", refused=(), gate=1):
        result.append({"name": name, "action": action, "clk1": clock, "clk0": "old CLK0",
                       "refresh_clock_gate": gate, "initial_fch": INITIAL,
                       "refused_writes": list(refused), "read_replies": replies})

    device = [{"device": True, "status": 1}, {"device": True, "status": 1}]
    for name, clk in (("lower limit", "96"), ("upper limit", "151"), ("below table", "95.25"),
                      ("above table", "151.875"), ("fraction rounding", "100.0625"),
                      ("zero", "0"), ("empty", ""), ("bad", "bad"), ("negative", "-1.5")):
        add(name, "apply", device, clk)
    for mask in range(256):
        refused = [idx for idx in range(8) if mask & (1 << idx)]
        add(f"write refusals {mask:02x}", "apply", device, refused=refused, gate=mask & 1)
    for action in ("apply", "refresh"):
        for ra in ({"status": 0}, {"status": 1}, {"status": 0, "word": 0x1e000370},
                   {"status": 1, "word": 0x1e000380}, {"status": 2, "word": 0xffffffff}):
            for rb in ({"status": 0}, {"status": 1}, {"status": 0, "word": 0x02000000},
                       {"status": 0x80000000, "word": 0x1e000000}):
                add(f"{action} returned sample pair {len(result)}", action, [ra, rb])
        add(f"{action} pending first sample", action, [])
        add(f"{action} pending second sample", action, [{"status": 0, "word": 0x1e000370}])
        add(f"{action} two words from different times", action,
            [{"status": 1, "word": 0x02000000}, {"status": 1, "word": 0x1e000340}])
    add("refresh gate already clear", "refresh", [], gate=0)
    add("refresh ignores supplied replies when gate clear", "refresh", device, gate=0)
    for gate in (2, 127, 128, 255):
        add(f"refresh flag byte {gate:02x}", "refresh", device, gate=gate)
    return result


def matrix(panel):
    evidence = hashlib.sha256()
    histogram = Counter()
    for index in range(512):
        for fraction in range(16):
            # Unrelated bits and the opposite sample's fields deliberately differ.
            first = (0xb5ac5a67 & ~0x1ff0) | (index << 4)
            second = (0x0fab96f3 & ~(15 << 25)) | (fraction << 25)
            value = panel.raw_pair(first, second, index & 1)
            require(value == decoded(first, second), "original scalar readback differs")
            evidence.update(struct.pack("<IId", first, second, value))
            histogram["in_table" if index < 56 else "fallback"] += 1
    return {"original_calls": sum(histogram.values()), "index_range": [0, 511], "fraction_range": [0, 15],
            "outcomes": dict(histogram), "sequence_encoding": "little-endian uint32 value supplied by first callback, "
            "uint32 value supplied by second callback, IEEE754 binary64 return; ordered by index then fraction",
            "sha256": evidence.hexdigest()}


def native_windows_qt(path, parse, number, rows):
    """Check both pure Qt boundaries with the matching Windows distribution, when available."""
    import ctypes
    import os

    path = path.resolve()
    require(hashlib.sha256(path.read_bytes()).hexdigest() == CORE["QT_SHA"], "unexpected Windows Qt5Core")
    with os.add_dll_directory(str(path.parent)):
        library = ctypes.CDLL(str(path))
        ptr = ctypes.c_void_p
        to_double = getattr(library, "?toDouble@QString@@QEBANPEA_N@Z")
        to_double.argtypes, to_double.restype = [ctypes.POINTER(ptr), ptr], ctypes.c_double
        qt_number = getattr(library, "?number@QString@@SA?AV1@NDH@Z")
        qt_number.argtypes, qt_number.restype = [ctypes.POINTER(ptr), ctypes.c_double, ctypes.c_char, ctypes.c_int], ptr
        destroy = getattr(library, "??1QString@@QEAA@XZ")
        destroy.argtypes, destroy.restype = [ctypes.POINTER(ptr)], None
        for text in {r["clk1"] for r in rows}:
            data = text.encode("utf-16-le")
            buf = ctypes.create_string_buffer(struct.pack("<iiQq", -1, len(data) // 2, 0, 24) + data + bytes(2))
            obj = ptr(ctypes.addressof(buf))
            require(to_double(ctypes.byref(obj), None) == parse(text), "Windows/ELF Qt parse differs")
        for integer in range(96, 152):
            for fraction in range(16):
                value = integer + fraction / 16
                obj = ptr()
                qt_number(ctypes.byref(obj), value, b"g", 6)
                try:
                    _, size, _, offset = struct.unpack("<iiQq", ctypes.string_at(obj.value, 24))
                    text = ctypes.string_at(obj.value + offset, size * 2).decode("utf-16-le")
                    require(text == number(value), "Windows/ELF Qt number differs")
                finally:
                    destroy(ctypes.byref(obj))


def report(args):
    elf = Image(args.elf, CORE["ELF_SHA"])
    pe = Image(args.windows, CORE["PE_SHA"])
    parse = lru_cache(maxsize=None)(MANUAL["QtDouble"](args.elf))
    number = lru_cache(maxsize=None)(MANUAL["NUMBER"]["QtGeneralNumber"](args.elf))
    table, data_rvas = MANUAL["clock_table"](pe, True)
    panel = Panel(pe, table, parse, number)
    rows = [panel.execute(case) for case in cases()]
    grind = matrix(panel)
    if args.qt_core:
        native_windows_qt(args.qt_core, parse, number, rows)
    # Execute the actual constructor's 16-bit store and the refresh tail's clear. The
    # intervening non-clock refresh stages are outside this replay's input boundary.
    panel.set("RDI", PANEL)
    panel.cpu.emu_start(PE + 0xce557e, PE + 0xce5587)
    flags = list(panel.cpu.mem_read(PANEL + 0x144, 2))
    panel.cpu.emu_start(PE + 0xce746d, PE + 0xce7474)
    later = list(panel.cpu.mem_read(PANEL + 0x144, 2))
    require(flags == [0, 1] and later == [0, 0], "unexpected clock flags")
    linux_routes = MB2["linux_routes"](elf)
    constants = []
    for rva, expect in [(INDEX_SCALE, 1 / 16), (INVALID_BASE, 151.0), (0xf914b8, 16.0)]:
        raw = pe.read(PE + rva, 8)
        require(struct.unpack("<d", raw)[0] == expect, "unexpected original floating point constant")
        constants.append({"rva": hex(rva), "bytes": raw.hex(), "binary64": expect})
    pe_ev = MB2["evidence"](pe, PE, CODE + [("constructor clock table loads and copy",
                                             0x1cb950, 0x141)], PCS)
    elf_ev = MB2["evidence"](elf, 0, [("tr5_mb2::qt_static_metacall", MB2["LINUX_META"], 0x56)],
                             [0xa79978, 0xa79987, 0xa7998e])
    return {
        "schema": 1, "platform": "Pro WS WRX90E-SAGE SE", "track": "B", "panel": "tr5_mb2",
        "originals": {"windows": {"file": "Tool.exe", "sha256": CORE["PE_SHA"], **pe_ev},
                      "linux": {"file": "octool-linux/octool", "sha256": CORE["ELF_SHA"], **elf_ev}},
        "legacy_quirk": QUIRKS, "reaffirmed_legacy_quirk": ["tr5_windows_clock_button_blank_clk1_reaches_setter"],
        "scope": "Original Windows Qt method 3 including FCH setter, ordered read/modify/writes, two-sample "
                 "getter and text publication. Method 0 runs to the first non-clock widget at PE RVA 0xce68ad. "
                 "The tail flag store is verified separately. Qt widgets and FCH accesses are in memory; the "
                 "FCH base is a fixture and a rejected write only affects its simulated state. No device access.",
        "qt_boundary": {"method": "Pinned ELF QString::toDouble(nullptr) and QString::number(g,6) execute. "
                                  "On Windows --qt-core additionally compares every representable display and "
                                  "all simulated edit text conversions to the pinned native Qt5Core.dll.",
                        "windows_dll_sha256": CORE["QT_SHA"], "representable_displays": 56 * 16,
                        "distinct_inputs": len({r["clk1"] for r in rows})},
        "panel_gate": {"constructor_flags_at_144_145": flags, "after_successful_refresh_tail": later,
                       "linux_metacall": linux_routes},
        "readback": {"register_offset": "0x10", "index_from_first_read": [4, 12],
                     "fraction_from_second_read": [25, 28], "valid_table_entries": len(table) // 4,
                     "constructor_rvas": data_rvas, "lookup_table_le_sha256": hashlib.sha256(table).hexdigest(),
                     "constants": constants,
                     "unreturned_callback": "Stops the replay before a text setter; edit remains unchanged.",
                     "returned_callback_without_word": "Cleared original output remains zero; status is ignored."},
        "cases": rows, "getter_matrix": grind,
        "executed": {"full_apply_or_refresh_prefix": len(rows), "independent_getters": grind["original_calls"],
                     "linux_meta_routing": len(linux_routes), "total": len(rows) + grind["original_calls"] + len(linux_routes)},
        "r7": "Trace the FCH callback installation and provider's precise output widths/status contract. "
              "Follow the independent first-refresh gate through other tr5_mb2 fields and toggle operations."}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", required=True, type=Path)
    parser.add_argument("--windows", "--pe", required=True, type=Path)
    parser.add_argument("--qt-core", type=Path, help="also verify the original Windows Qt conversions natively")
    options = parser.add_mutually_exclusive_group()
    options.add_argument("--output", type=Path)
    options.add_argument("--check", type=Path)
    args = parser.parse_args()
    result = report(args)
    if args.check:
        require(result == json.loads(args.check.read_bytes()), "R6 WRX90E B original replay differs")
    elif args.output:
        args.output.write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8", newline="\n")
    print(f"{len(result['cases'])} original Apply/refresh scenarios, {result['getter_matrix']['original_calls']} "
          f"independent FCH getters, {len(result['panel_gate']['linux_metacall'])} Linux routes")


if __name__ == "__main__":
    main()

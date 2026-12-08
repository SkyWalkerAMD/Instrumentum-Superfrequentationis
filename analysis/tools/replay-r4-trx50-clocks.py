#!/usr/bin/env python3
"""Replay the routed TRX50 clock controls and the distinct fallback TR5 writer."""

import argparse
import hashlib
import json
from pathlib import Path
import runpy
import struct

from capstone import Cs, CS_ARCH_X86, CS_MODE_64
from unicorn.x86_const import UC_X86_REG_FPCW, UC_X86_REG_XMM0


HERE = Path(__file__).resolve().parent
FULL = runpy.run_path(str(HERE / "replay-trx50-full-refresh.py"))
MENU = runpy.run_path(str(HERE / "emulate-legacy-menu-routing.py"))
BASE = FULL["BASE"]
elf_reader = runpy.run_path(str(HERE / "replay-board-w890.py"))["elf_reader"]
STEP = 0x3a50a0
READ1, READ0 = 0x3a52b0, 0x3a51e0
WRITE1, WRITE0 = 0x3a5a40, 0x3a5d70
SIBLING = 0x9c6140
META = "tr5_mb2::qt_static_metacall"
REGS = (0xc0, 0xc2, 0xe7, 0xe6, 0xe5, 0xe4, 0xf0, 0xe0)
PAGES = [(0x1124, 0xeeee, 0, 0, 0, 0, 20, 40),
         (0xa000, 0x5248, 16, 0, 0, 0, 99, 49),
         (0x1001, 0x4321, 0, 0, 0, 0, 25, 125)]
EDITED = ["111.25", "222.50"]
SPANS = {
    "routed_menu": (0x8ee5f0, 0x414), "routed_constructor": (0x9ce260, 0x17d),
    "routed_metacall": (0xa79950, 0x56), "routed_refresh": (0x9cd670, 0xbe9),
    "routed_apply1": (0x9ce3e0, 0x12e9), "routed_apply2": (0x9cf6d0, 0x38b),
    "set_cg_fd1_stepsize": (STEP, 0x59), "rd_cg_bclk_fd1": (READ1, 0xc8),
    "rd_cg_bclk_fd0": (READ0, 0xc8), "fallback_button7": (SIBLING, 0x278),
    "wr_cg_bclk_fd1": (WRITE1, 0x323), "wr_cg_bclk_fd0": (WRITE0, 0x323),
}


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def native(read, name):
    start, length = SPANS[name]
    data = read(start, length)
    return dict(symbol=name, address=start, size=length, code_hex=data.hex(),
                code_sha256=hashlib.sha256(data).hexdigest(), calls=[])


def panel_fixture(elf, read):
    fixture, constants = FULL["make_fixture"](elf)
    for name in ("set_cg_fd1_stepsize", "routed_apply2"):
        fixture["functions"].append(native(read, name))
    calls = fixture["functions"][0]["calls"]
    calls[:] = [row for row in calls if row["target"] != STEP]
    calls.append({"target": 0x3a4900, "symbols": ["clock_word_write"]})
    return fixture, constants


class BoardClock(FULL["FullPanel"]):
    """Keep selected hardware page and persisted words independent of requests."""

    def __init__(self, fixture, constants, case):
        config = {**FULL["SAMPLE"], **case}
        super().__init__(fixture, constants, config)
        self.page = 0
        self.registers = [dict(zip(REGS, page)) for page in PAGES]
        self.words_seen = []
        self.transactions = []
        self.edit_reads = []
        self.clock_stage = ""
        self.reading_c0 = False
        self.window_initialized = True  # execute through the constructor's initial refresh

    def hook(self, uc, pc, size, unused):
        if pc in (STEP, READ1, READ0):
            self.clock_stage = {STEP: "init", READ1: "fd1", READ0: "fd0"}[pc]
        if pc == 0x3a4250 and self.reg("rdi") == 0xd2:
            require(self.clock_stage == "init" and self.reg("rsi") == 0xc0, "unexpected step word")
            self.reading_c0 = True
            self.transactions.append(["read16", self.page, "c0"])
        if pc == 0x3a50cb:
            self.reading_c0 = False
        if pc == 0x3a4180 and self.reg("rdi") == 0xd2:
            self.transactions.append(["read8", self.page, f"{self.reg('rsi'):02x}"])
        super().hook(uc, pc, size, unused)

    def external(self, name):
        target, reg, value = [self.reg(r) for r in ("rdi", "rsi", "rdx")]
        if name == "smb_write" and target == 0xd2:
            require(reg == 0xfd and value in (1, 2), "unexpected clock page")
            # legacy_quirk: the helper continues on its current page if the device ignores FD.
            accepted = self.clock_stage + "_page" not in self.inputs.get("reject_clock", ())
            self.transactions.append(["select", self.clock_stage, self.page, value, accepted])
            if accepted:
                self.page = value
            self.ret()
            return
        if name == "clock_word_write":
            require(self.clock_stage == "init" and target == 0xd2 and reg in (0xc0, 0xc2),
                    "unexpected write to step-size calculator")
            key = f"{reg:02x}"
            accepted = key not in self.inputs.get("reject_clock", ())
            self.transactions.append(["write16", self.page, key, value, accepted])
            if accepted:
                self.registers[self.page][reg] = value
            # legacy_quirk: neither step word is read back for confirmation.
            self.ret()
            return
        if name == "line_text":
            self.edit_reads.append(self.widgets[reg])
        super().external(name)

    def bus_value(self):
        target, reg = self.smb_operation
        if target == 0xd2:
            return self.registers[self.page][reg]
        return super().bus_value()

    def input_byte(self, pc, port):
        if self.reading_c0 and self.bank == 0:
            if self.index in (4, 5):
                lane = self.index - 4
                if pc == 0xa7d9d3 and self.inputs.get("c0_wait_lane") == lane:
                    self.polls += 1
                    if self.polls == 8:
                        self.waiting = f"C0:{lane}"
                        self.stop("waiting for EC data")
                    return 0
                if pc == 0xa7d9e8:
                    value = (self.registers[self.page][0xc0] >> (lane * 8)) & 255
                    self.words_seen.append(value)
                    return value
            if pc == 0xa7d9e8 and self.index == 1:
                return 0 if self.inputs.get("c0_busy") else 0x80
        return super().input_byte(pc, port)

    def execute_action(self, slot=None):
        self.prepare("")
        self.values.update(dict(zip((0xe0, 0x160), EDITED)))
        self.enter("constructor_presence_and_refresh")
        require(self.probes == ([0xd2] if self.waiting and self.reading_c0 else [0xd2, 0x6c]),
                "constructor probe order")
        if slot is not None:
            require(self.outcome == "refresh_returned_to_constructor", self.outcome)
            self.phase = "edit fields"
            self.transactions.clear()
            self.updates.clear()
            self.events.clear()
            self.values.update(dict(zip((0xe0, 0x160), EDITED)))
            self.inputs["fields"] = {0xe0: EDITED[0], 0x160: EDITED[1]}
            self.inputs["stalled"] = self.inputs.get("action_wait")
            self.enter(META, slot)
        return {
            "outcome": self.outcome, "wait": self.waiting,
            "selector_page": self.page,
            "C0_C2_by_page": [[p[0xc0], p[0xc2]] for p in self.registers],
            "C0_bytes_delivered_low_first": self.words_seen,
            "bus": self.transactions, "ui_CLK1_CLK0": [self.values[o] for o in (0xe0, 0x160)],
            "hidden": [FULL["OBJECTS"][o] for o in self.hidden],
            "qt_setters_CLK1_CLK0": [row for row in self.updates if row[0] in ("d1_5", "d1_6")],
            "clock_text_reads_by_button": sum(o in (0xe0, 0x160) for o in self.edit_reads),
            "message": [e[1:3] for e in self.events if e[0] == "message"],
            "simulated_poll_delays": self.delays,
        }


def board_cases(elf, read):
    fixture, constants = panel_fixture(elf, read)
    rows = []
    initial = [list(page[:2]) for page in PAGES]

    def check(name, config, clocks, *, p0=None, p2=None, slot=None, wait=None, page=1):
        result = BoardClock(fixture, constants, config).execute_action(slot)
        words = [p0 or initial[0], initial[1], p2 or initial[2]]
        hidden = [] if config.get("d2_present", True) else ["label_45", "d1_6"]
        expected = {
            "selector_page": page, "C0_C2_by_page": words, "ui_CLK1_CLK0": clocks,
            "outcome": "waiting for EC data" if wait else
                       "refresh_returned_to_constructor" if slot is None else "returned",
            "wait": wait, "hidden": hidden, "clock_text_reads_by_button": 0,
            "message": [["Write", "Applied!"]] if slot in (1, 2) else [],
        }
        for field, value in expected.items():
            require(result[field] == value, (name, field, result[field], value))
        # A wait may prevent submission of either field independently of prior edit text.
        setters = [[field, value] for field, value, old in zip(("d1_5", "d1_6"), clocks, EDITED)
                   if value != old]
        require(result["qt_setters_CLK1_CLK0"] == setters, (name, setters))
        if slot is not None:
            require(all(r[0] in ("select", "read8") for r in result["bus"]),
                    "Apply treated clock text as a frequency request")
        rows.append({"case": name, "inputs": config, "qt_method": slot, **result})
        return result

    updated = [0x1281, 0x60]
    ok = check("constructor accepts all", {}, ["100", "200"], p2=updated)
    require(ok["bus"] == [
        ["select", "init", 0, 2, True], ["read16", 2, "c0"],
        ["write16", 2, "c0", 0x1281, True], ["write16", 2, "c2", 0x60, True],
        ["select", "fd1", 2, 1, True], *[["read8", 1, r] for r in ("e7", "e6", "e5", "e4", "f0")],
        ["select", "fd0", 1, 1, True], *[["read8", 1, r] for r in ("e7", "e6", "e5", "e4", "e0")],
    ], "complete D2 transaction sequence")
    require(ok["C0_bytes_delivered_low_first"] == [1, 16], "step word byte order")
    check("step selector ignored by device", {"reject_clock": ["init_page"]},
          ["100", "200"], p0=[0x13a4, 0x60])
    check("first write refused", {"reject_clock": ["c0"]}, ["100", "200"], p2=[0x1001, 0x60])
    check("last write refused", {"reject_clock": ["c2"]}, ["100", "200"], p2=[0x1281, 0x4321])
    check("both writes refused", {"reject_clock": ["c0", "c2"]}, ["100", "200"])
    check("FD1 selector refused", {"reject_clock": ["fd1_page"]}, ["400", "200"], p2=updated)
    check("FD0 selector refused on already selected page", {"reject_clock": ["fd0_page"]},
          ["100", "200"], p2=updated)
    check("both refresh selectors refused", {"reject_clock": ["fd1_page", "fd0_page"]},
          ["400", "80"], p2=updated, page=2)
    check("all writes refused", {"reject_clock": ["init_page", "c0", "c2", "fd1_page", "fd0_page"]},
          ["500", "250"], page=0)
    # legacy_quirk: refresh still reads CLK0 and writes its hidden QLineEdit.
    check("D2 probe failed, fresh bytes still delivered", {"d2_present": False}, ["100", "200"])
    check("D2 failed and hidden FD0 stalls", {"d2_present": False, "stalled": "FD0:e0"},
          ["100", EDITED[1]], wait="FD0:e0")
    for lane in (0, 1):
        row = check(f"C0 stalls at data byte {lane}", {"c0_wait_lane": lane}, EDITED,
                    wait=f"C0:{lane}", page=2)
        require(row["C0_bytes_delivered_low_first"] == [1][:lane] and
                row["bus"] == [["select", "init", 0, 2, True], ["read16", 2, "c0"]],
                "an incomplete C0 word led to a write")
    # legacy_quirk: the native poll limit falls through to the data window.
    row = check("C0 SMBus completion bit never set; data window returns", {"c0_busy": True},
                ["100", "200"], p2=updated)
    require(row["simulated_poll_delays"] == 51, "word polling count differs")
    for slot in (0, 1, 2):
        # legacy_quirk: both Apply methods ignore the typed clocks and show Applied! before refresh.
        check(f"typed clock text; invoke method {slot}", {}, ["100", "200"], p2=updated, slot=slot)
        for source, clocks in [("FD1:e7", EDITED), ("FD0:e0", ["100", EDITED[1]])]:
            check(f"method {slot} with read wait at {source}", {"action_wait": source},
                  clocks, p2=updated, slot=slot, wait=source)
    return rows


def menu_cases(read):
    fixture = MENU["load_fixture"]()
    for fn in fixture["functions"]:
        require(read(fn["address"], fn["size"]) == bytes.fromhex(fn["code_hex"]), fn["symbol"])
    cases = []
    for product, bdf, shimada, panels in [
        ("Pro WS TRX50-SAGE WIFI", -1, False, ["tr5_mb2"]),
        ("Pro WS TRX50-SAGE WIFI", 0x100, True, ["tr5_mb2"]),
        ("WRX90E TRX50", 0, True, ["tr5_mb2"]),
        ("trx50", 0x100, False, ["tr5_mb", "am5_vrm_module", "am5_vrm_module"]),
        ("generic", -1, True, ["tr5_mb", "am5_vrm_module", "am5_vrm_module"]),
    ]:
        inputs = dict(vendor=0x1022, board=product, tr5_bdf=bdf, shimada=shimada)
        machine = MENU["MenuMachine"](fixture, inputs)
        outcome = machine.run(MENU["AMD"])
        require(outcome["outcome"] == "returned" and [p["panel"] for p in machine.panels] == panels,
                (inputs, machine.panels))
        cases.append(dict(inputs=inputs, panels=panels, ctor_call_rvas=[hex(p["call_site"]) for p in machine.panels]))
    return cases


class FallbackClock(BASE.Machine):
    """Execute the other window's slot and writers with synthetic linear SMBus storage."""

    def __init__(self, fixture, read, fd0_text, refused, internal):
        super().__init__(fixture, {})
        self.fd0_text = fd0_text
        self.refused = refused
        self.internal = internal
        self.trace = []
        self.strings = {}
        self.bus = dict(zip(REGS, PAGES[1]))
        for address, size in ((0x1620a50, 8), (0x16239c8, 4), (0x1622448, 4),
                              (0x1622478, 4), (0x16239c4, 4)):
            self.map(address, size)
            self.uc.mem_write(address, read(address, size))

    def prepare(self, symbol):
        panel, ui = self.alloc(0x110), self.alloc(0x200)
        self.put64(panel + 0xf8, ui)
        self.uc.mem_write(panel + 0x49, bytes([self.internal]))
        self.edit = {}
        for offset, text in ((0x30, "125"), (8, self.fd0_text)):
            widget = self.alloc(8)
            self.put64(ui + offset, widget)
            self.edit[widget] = text
        self.reg("rdi", panel)
        self.uc.reg_write(UC_X86_REG_FPCW, 0x37f)

    def external(self, name):
        obj, arg, data = (self.reg(r) for r in ("rdi", "rsi", "rdx"))
        result = 0
        if name == "edit":
            text = self.edit[arg]
            saved = self.alloc(8)
            self.put32(saved, -1)
            self.put32(saved + 4, len(text))
            self.put64(obj, saved)
            self.strings[saved] = text
        elif name == "double":
            # Cases use the exact Qt decimal inputs 125 and 160.
            bits, = struct.unpack("<Q", struct.pack("<d", float(self.strings[self.u64(obj)])))
            self.uc.reg_write(UC_X86_REG_XMM0, bits)
        elif name == "page":
            require((obj, arg, data) == (0xd2, 0xfd, 1), "unexpected fallback selector")
            self.trace.append(["select", 1])
        elif name == "read":
            require(obj == 0xd2, "wrong fallback read address")
            result = self.bus[arg]
            self.trace.append(["read", hex(arg), result])
        elif name == "vector_insert":
            # One allocation with room for the eight bytes; subsequent pushes execute inline.
            require(self.u64(obj) == 0 and arg == 0, "unexpected vector reallocation")
            store = self.alloc(8)
            self.uc.mem_write(store, bytes(self.uc.mem_read(data, 1)))
            self.uc.mem_write(obj, struct.pack("<3Q", store, store + 1, store + 8))
        elif name == "payload":
            first, end = self.u64(data), self.u64(data + 8)
            require((obj, end - first, self.reg("rcx")) == (0xd2, 8, 8) and arg in (0xf0, 0xe0),
                    "unexpected frequency payload")
            payload = bytes(self.uc.mem_read(first, 8))
            plane = "fd1" if arg == 0xf0 else "fd0"
            accepted = plane not in self.refused
            self.trace.append(["command", hex(arg), payload.hex(), accepted])
            if accepted:
                self.bus.update({arg + offset: value for offset, value in enumerate(payload)})
        elif name == "internal_bclk":
            self.trace.append(["internal_bclk"])
        elif name not in ("scratch0", "scratch1", "mmio_ctor", "strap", "mmio_dtor", "delete"):
            raise ValueError(name)
        self.ret(result)

    def explicit_read(self, address):
        stack = BASE.STACK + 0xfff8
        self.reg("rsp", stack)
        self.put64(stack, BASE.STOP)
        self.outcome = None
        self.uc.emu_start(address, BASE.STOP + 1, count=10000)
        require(self.outcome == "returned", "post-slot explicit read failed")
        bits = self.uc.reg_read(UC_X86_REG_XMM0) & ((1 << 64) - 1)
        return struct.unpack("<d", struct.pack("<Q", bits))[0]


def fallback_cases(read):
    names = ("fallback_button7", "rd_cg_bclk_fd1", "rd_cg_bclk_fd0", "wr_cg_bclk_fd1", "wr_cg_bclk_fd0")
    functions = [native(read, name) for name in names]
    mocks = {0xddc6d0: "edit", 0x14318f0: "double", 0x3a4770: "page", 0x3a4180: "read",
             0x22a020: "vector_insert", 0x3a3e10: "payload", 0x14a2a0: "delete",
             0x225340: "scratch0", 0x225380: "scratch1", 0x25d070: "mmio_ctor",
             0x233140: "strap", 0x232130: "mmio_dtor", 0x233030: "internal_bclk"}
    functions[0]["calls"] = [dict(target=a, symbols=[s]) for a, s in mocks.items()]
    fixture = {"functions": functions, "literals": [], "objects": {}}
    rows = []
    for text, refused, internal in [
        ("160", (), False), ("160", ("fd1",), False), ("160", ("fd0",), False),
        ("160", ("fd1", "fd0"), False), ("", (), False), ("160", (), True),
    ]:
        machine = FallbackClock(fixture, read, text, refused, internal)
        end = machine.run("fallback_button7")
        require(end["outcome"] == "returned", "fallback setter did not return")
        trace = list(machine.trace)
        read1 = [["select", 1], *[["read", hex(r), PAGES[1][REGS.index(r)]]
                                  for r in (0xe7, 0xe6, 0xe5, 0xe4, 0xf0)]]
        expected = [["internal_bclk"]] if internal else read1 + [
            ["select", 1], ["command", "0xf0", "5000000000000000", "fd1" not in refused]]
        if text and not internal:
            expected += [["select", 1], ["command", "0xe0", "3e00000000000008", "fd0" not in refused]]
        require(trace == expected, ("fallback emitted unexpected request or implicit readback", trace, expected))
        # Independently invoke both original readers after the slot returned. The linear device
        # model makes the common E7..E4 fraction observable after an accepted E0 payload write.
        readback = [machine.explicit_read(a) for a in (READ1, READ0)]
        target1 = 80 if not internal and "fd1" not in refused else 99
        target0 = 62 if text and not internal and "fd0" not in refused else 49
        fraction = .5 if target0 == 62 else 1
        require(readback == [10000 / (target + fraction) for target in (target1, target0)],
                "explicit clock read disagrees with register model")
        rows.append({"sibling": "tr5_mb, fallback menu only", "fd1_input": "125", "fd0_input": text,
                     "mode_byte_49": int(internal), "refused_at_device": refused, "slot_bus": trace,
                     "post_write_ui_refresh_in_slot": False, "later_independent_fd1_fd0_reads": readback,
                     "fallback_device_model": "Eight payload bytes persist at consecutive addresses on acceptance."})
    return rows


def static_evidence(read):
    header = read(0, 64)
    require(header[:6] == b"\x7fELF\x02\x01" and struct.unpack_from("<H", header, 16)[0] == 3,
            "expected position-independent little-endian 64-bit original")
    phoff = struct.unpack_from("<Q", header, 32)[0]
    step, count = struct.unpack_from("<HH", header, 54)
    phdrs = [struct.unpack("<II6Q", read(phoff + step * i, 56)) for i in range(count)]
    require(min(p[3] for p in phdrs if p[0] == 1) == 0, "unexpected ELF RVA base")
    cs = Cs(CS_ARCH_X86, CS_MODE_64)
    pins = {}
    for name, (start, size) in SPANS.items():
        code = read(start, size)
        pins[name] = dict(elf_rva=hex(start), bytes=size, sha256=hashlib.sha256(code).hexdigest())
    anchors = {}
    for pc in (0x8ee65e, 0x8ee71b, 0x9ce31d, 0x9ce324, 0x9ce326, 0x9ce330,
               0x9ce37a, 0x9ce392, 0x3a50b7, 0x3a50c6, 0x3a50d5, 0x3a50dc,
               0x3a50f4, 0x9ce340, 0x9cd6a3, 0x9cd6ce, 0x9cd6fc, 0x9cd727,
               0x9cf914, 0x9c61f0, 0x9c61fa, 0x9c62b9, 0x3a5c10, 0x3a5f40, 0x9cc2b1,
               0x9cae1c, 0x9cae3d, 0x9cb6f3, 0x9cb714, 0xa79968, 0xa79990, 0xa799a0):
        ins = next(cs.disasm(read(pc, 16), pc))
        anchors[hex(pc)] = dict(bytes=ins.bytes.hex(), instruction=f"{ins.mnemonic} {ins.op_str}")
    slots = ["tr5_mb2", "refresh", "", "on_pushButton_clicked", "on_pushButton_2_clicked",
             "closeEvent", "QCloseEvent*"]
    require(read(0x168a340 + 168, 88).split(b"\0")[:7] == [s.encode() for s in slots], "Qt method metadata")
    for name in ("routed_apply1", "routed_apply2"):
        start, size = SPANS[name]
        decoded = list(cs.disasm_lite(read(start, size), start))
        require(sum(row[1] for row in decoded) == size, f"incomplete decode of {name}")
        targets = {int(op, 16) for _, _, m, op in decoded if m in ("call", "jmp") and op.startswith("0x")}
        require({WRITE1, WRITE0}.isdisjoint(targets) and 0x9cd670 in targets, name)
    return {"elf_type": "ET_DYN", "lowest_PT_LOAD": "0x0", "code": pins, "anchors": anchors,
            "qt_method_strings_rva": "0x168a3e8", "qt_method_strings": slots}


def rea_view(elf):
    builder = runpy.run_path(str(HERE / "rea-tr5-panel-view.py"))
    builder["FUNCTIONS"].update(SPANS)
    return builder["build"](elf)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", required=True, type=Path)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--check", type=Path, help="require freshly replayed evidence to match this JSON")
    parser.add_argument("--rea-view", type=Path, help="emit a static sparse PE for Ghidra")
    args = parser.parse_args()
    read = elf_reader(args.elf)
    if args.rea_view:
        data, _ = rea_view(args.elf)
        args.rea_view.write_bytes(data)
    report = dict(schema=1, source="OCPak_1506/octool-linux/octool", source_elf_sha256=BASE.SOURCE_SHA,
                  entry="Original AMD board menu, tr5_mb2 constructor/FD step helper/clock readers and both Apply methods.",
                  simulated_boundaries="Synthetic devices and Qt objects, SMBus writes may persist independently. The real C0 word reader and clock byte readers run through the original EC wrappers with intercepted port instructions. Previous text is synthetic UI state.",
                  static_evidence=static_evidence(read), initial_pages={hex(i): dict(zip(map(hex, REGS), page))
                  for i, page in enumerate(PAGES)}, initial_page=0, menu_cases=menu_cases(read),
                  clock_cases=board_cases(args.elf, read))
    report["fallback_cases"] = fallback_cases(read)
    report["legacy_quirk"] = [
        "Selecting the FD step page and both word writes ignore write acceptance; there is no C0/C2 readback. A rejected selector can redirect both writes.",
        "With a negative D2 probe the constructor hides CLK0 and its label; refresh still reads and updates the hidden CLK0.",
        "The two Apply buttons ignore typed CLK1/CLK0. Their Applied! message precedes refresh and does not confirm a clock write.",
        "The C0 reader still takes both data-window bytes after 51 unsuccessful SMBus completion polls. An EC data-port wait can instead block it before a complete word.",
    ]
    report["cases_passed"] = sum(len(report[group]) for group in ("menu_cases", "clock_cases", "fallback_cases"))
    encoded = (json.dumps(report, indent=2) + "\n").encode()
    if args.check:
        require(json.loads(encoded) == json.loads(args.check.read_bytes()), "replay differs from archived evidence")
    if args.output:
        args.output.write_bytes(encoded)
    print(f"{report['cases_passed']} original TR5 menu, clock and fallback cases passed")


if __name__ == "__main__":
    main()

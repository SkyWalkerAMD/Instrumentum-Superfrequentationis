#!/usr/bin/env python3
"""Replay the eight-edit second Apply of OCTool 1506's fallback Linux tr5_mb window."""

import argparse
import hashlib
from itertools import product
import json
from pathlib import Path
import runpy
import struct

from capstone import Cs, CS_ARCH_X86, CS_MODE_64
from unicorn import UC_HOOK_CODE
from unicorn import x86_const as x86


HERE = Path(__file__).resolve().parent
ORIGINAL = runpy.run_path(str(HERE / "replay-board-w790.py"))
QT = runpy.run_path(str(HERE / "replay-tr5-qt-loadline-input.py"))
MENU = runpy.run_path(str(HERE / "emulate-legacy-menu-routing.py"))

METACALL, CTOR, APPLY, REFRESH = 0xa797a0, 0x9c7100, 0x9c8480, 0x9c63d0
FIELDS = (8, 9, 10, 11, 13, 14, 15, 18)
OFFSETS = tuple(range(0x250, 0x290, 8))
GATE_CALLS = (0x9c84ee, 0x9c8582, 0x9c8623, 0x9c86bb, 0x9c8769, 0x9c87fd, 0x9c8898, 0x9c893e)
NAME_LEAS = (0x9c43fd, 0x9c4488, 0x9c4513, 0x9c459e, 0x9c4629, 0x9c46b4, 0x9c473f, 0x9c47ca)
PANEL, WIDGETS, HEAP = 0x5100000, 0x5101000, 0x5102000
INITIAL_MODE = 0xa5
DEFAULT_EDITS = ("2", "3", "65537", "4294967295", "6", "1777", "8", "65538")
EC_PAGE, EC_READ, EC_WORD, EC_MODE = 0x3a4770, 0x3a4180, 0x3a4900, 0x4b2950
AMD_PAGE, AMD_WORD = 0x232c70, 0x232ad0
LL_TABLE = (0xc8c3, 0xc8a7, 0xc88c, 0xc870, 0xc835, 0xc81c, 0xc801)
AMD_TABLE = (0xc86d, 0xc860, 0xc84d, 0xc83a, 0xc826, 0xc813, 0xc802)
SIXC_TABLE = (0xc8bb, 0xc88d, 0xc87e, 0xc85e, 0xc83f, 0xc826, 0xc802)
QUIRKS = ("tr5_fallback_ll2_reads_other_edit", "tr5_fallback_loadline_uses_fixed_88_a0",
          "tr5_fallback_amd_ocp_overflow_writes_zero")
MOCK = {
    0xd44660: "widget-ctor", 0x9c1a50: "setup-ui", 0x25d070: "mmio-ctor",
    0x142ec90: "from-ascii", 0xd33800: "window-title", 0x3a3cb0: "probe",
    0x3a50a0: "clock-stepsize", 0x14c6b0: "new", 0x6b9f70: "tuner-ctor",
    0xd3fdc0: "show", 0xd356f0: "set-attribute", 0xd2b8d0: "hide", REFRESH: "refresh",
    0xddc6d0: "edit-text", 0xe96ab0: "message-ctor", 0xd2d610: "base-size",
    0xe97a60: "notice", 0xe93cd0: "message-dtor",
    EC_PAGE: "ec-page", EC_READ: "ec-read", EC_WORD: "ec-word", EC_MODE: "ec-mode",
    AMD_PAGE: "amd-page", AMD_WORD: "amd-word",
}
# Original type selectors in the outer constructor create the parent/child objects.
# The panel and button run their real constructors, including both local EC transactions.
FUNCTIONS = {
    "tr5_mb::qt_static_metacall": (METACALL, 0x5d), "tr5_mb::tr5_mb": (CTOR, 0x351),
    "tr5_mb::on_pushButton_2_clicked": (APPLY, 0xa53), "vrm192c::vrm192c": (0x3b3dc0, 0x404),
    "VRM_PARENT::VRM_PARENT": (0x3becb0, 0x91e), "VRM_PARENT::set_address": (0x3bda70, 0x2e5),
    "VRM_PARENT::wr_ocp1": (0x3c0830, 0x330), "VRM_PARENT::wr_ocp2": (0x3c0be0, 0x189),
    "VRM_PARENT::wr_ll": (0x431a10, 0x23e), "vrm192c::wr_ll_tr5": (0x3ad6f0, 0x62),
    "vrm192c::wr_ll2_tr5": (0x3ad760, 0x65), "vrm192c::wr_ocp1": (0x3ad890, 0x58),
    "vrm192c::wr_ocp2": (0x3ad8f0, 0x5b), "vrm1928::wr_ll2": (0x235b10, 0x5a),
    "vrm1928::wr_ocp2": (0x235a60, 0x54), "vrm1929::vrm1929": (0x3ba1f0, 0x13a),
    "vrm1929::set_ll": (0x3af3a0, 0x102), "vrm1929::wr_ocp1": (0x3aefd0, 0xe8),
    "vrm192c::stopec": (0x3acd20, 0x45), "vrm1929::startec": (0x3acd70, 0x48),
}


def equal(actual, expected, description):
    if actual != expected:
        raise AssertionError((description, actual, expected))


def sha(data):
    return hashlib.sha256(data).hexdigest()


def uname(field):
    return f"lineEdit_{field}"


def word_for(table, default, level):
    return table[level - 2] if 2 <= level <= 8 else default


def evidence(image):
    decoder = Cs(CS_ARCH_X86, CS_MODE_64)
    names = []
    for field, offset, pc in zip(FIELDS, OFFSETS, NAME_LEAS):
        data = image.read(pc, 7)
        equal(data[:3], bytes.fromhex("488d35"), "setupUi RIP-relative edit name")
        at = pc + 7 + struct.unpack_from("<i", data, 3)[0]
        name = uname(field).encode("ascii")
        equal(image.read(at, len(name) + 1), name + bytes(1), "original control name")
        names.append({"control": uname(field), "ui_offset": hex(offset), "lea_rva": hex(pc), "string_rva": hex(at)})
    for at, words in ((0x1625ff0, LL_TABLE), (0x15ff250, AMD_TABLE), (0x1625f90, SIXC_TABLE)):
        equal(struct.unpack("<7H", image.read(at, 14)), words, "original LL lookup table")
    anchors = sorted(set(NAME_LEAS + GATE_CALLS + (
        0xa797a8, 0xa797f8, 0x9c71d7, 0x9c71e5, 0x9c71f6, 0x9c7228, 0x9c7248,
        0x9c7279, 0x9c72db, 0x9c72f8, 0x9c7380, 0x9c7390, 0x3becc1, 0x3bedcf, 0x3bf288,
        0x3ba226, 0x3b4194, 0x3b4199, 0x3b419e, 0x3b41a6, 0x9c84c6, 0x9c84df,
        0x9c854c, 0x9c85b8, 0x9c85ed, 0x9c8685, 0x9c86f1, 0x9c8725, 0x9c872e,
        0x9c8733, 0x9c87c7, 0x9c885f, 0x9c888e, 0x9c88cb, 0x9c88d0, 0x9c88e2,
        0x9c88fb, 0x9c8905, 0x9c89ba, 0x9c8a3b, 0x9c8a89, 0x9c8af5, 0x9c8b54,
        0x9c8b85, 0x9c8bac, 0x9c8c05, 0x3c0c88, 0x3c0a40, 0x235aa6, 0x235aac,
        0x3ad8c7, 0x3ad8cb, 0x431c2a, 0x431c49, 0x3acd17, 0x3af3ef, 0x3af425)))
    instructions = []
    for pc in anchors:
        ins = next(decoder.disasm(image.read(pc, 15), pc, count=1))
        instructions.append({"rva": hex(pc), "bytes": ins.bytes.hex(),
                             "instruction": f"{ins.mnemonic} {ins.op_str}".rstrip()})
    functions = [{"symbol": name, "rva": hex(pc), "size": size, "sha256": sha(image.read(pc, size))}
                 for name, (pc, size) in FUNCTIONS.items()]
    return {"functions": functions, "instruction_anchors": instructions, "controls": names}


class Window:
    """One original ELF image. All Qt widget state, SMBus transfers and EC RAM are in memory."""

    def __init__(self, elf):
        self.cpu = QT["OriginalQt"](elf).uc
        self.cpu.mem_map(PANEL, 0x12000)
        for pc in MOCK:
            self.cpu.hook_add(UC_HOOK_CODE, self.external, begin=pc, end=pc)
        for pc in (0x9c84be, 0x9c84ce):
            self.cpu.hook_add(UC_HOOK_CODE, self.local_ctor, begin=pc, end=pc)
        self.cpu.hook_add(UC_HOOK_CODE, self.conversion, begin=0x14317a0, end=0x14317a0)

    def reg(self, name):
        return self.cpu.reg_read(getattr(x86, "UC_X86_REG_" + name))

    def put_reg(self, name, value):
        self.cpu.reg_write(getattr(x86, "UC_X86_REG_" + name), value)

    def qword(self, address):
        return struct.unpack("<Q", self.cpu.mem_read(address, 8))[0]

    def store(self, address, value):
        self.cpu.mem_write(address, struct.pack("<Q", value))

    def allocate(self, length):
        start = self.heap
        self.heap += (length + 15) & ~15
        if self.heap >= PANEL + 0x12000:
            raise AssertionError("synthetic heap exhausted")
        return start

    def string(self, text):
        raw = text.encode("utf-16-le")
        ptr = self.allocate(len(raw) + 26)
        self.cpu.mem_write(ptr, struct.pack("<iiQQ", -1, len(raw) // 2, 0, 24) + raw + bytes(2))
        self.strings[ptr] = text
        return ptr

    def invoke(self, pc, first, second=0, third=0):
        self.store(QT["STACK"], QT["STOP"])
        for reg, val in (("RSP", QT["STACK"]), ("RDI", first), ("RSI", second), ("RDX", third)):
            self.put_reg(reg, val)
        self.cpu.emu_start(pc, QT["STOP"], count=200000)
        if self.waiting is None:
            equal(self.reg("RIP"), QT["STOP"], f"original call returned {pc:#x}")

    def local_ctor(self, _cpu, pc, _size, _unused):
        self.control = "local88" if pc == 0x9c84be else "locala0"

    def conversion(self, _cpu, _pc, _size, _unused):
        equal((self.reg("RSI"), self.reg("RDX")), (0, 10), "QString::toUInt(nullptr, 10)")
        self.conversions.append([self.control, self.last_edit])

    def external(self, _cpu, pc, _size, _unused):
        name = MOCK[pc]
        a, b, c, d = (self.reg(reg) for reg in ("RDI", "RSI", "RDX", "RCX"))
        stack = self.reg("RSP")
        ret = self.qword(stack)
        value = 0
        if name == "new":
            value = self.allocate(a)
        elif name == "setup-ui":
            for off in (8, 0x10, *OFFSETS):
                self.store(a + off, WIDGETS + off)
        elif name == "from-ascii":
            value = self.string(bytes(self.cpu.mem_read(a, b)).decode("ascii"))
        elif name == "probe":
            self.probes.append(a)
            value = int(self.present[a])
        elif name == "edit-text":
            offset = b - WIDGETS
            field = FIELDS[OFFSETS.index(offset)]
            if ret - 5 in GATE_CALLS:
                equal(field, FIELDS[GATE_CALLS.index(ret - 5)], "gate reads its own edit")
                self.control = field
                self.gates.append(field)
            self.last_edit = field
            self.store(a, self.string(self.edits[FIELDS.index(field)]))
            value = a
        elif name == "notice":
            self.messages.append([self.strings[self.qword(b)], self.strings[self.qword(c)]])
        elif name == "refresh":
            self.refresh_calls += 1
        elif pc in (EC_PAGE, EC_READ, EC_WORD, EC_MODE, AMD_PAGE, AMD_WORD):
            if pc == EC_MODE:
                equal((b, c), (0, 4), "ECRAM bank 4 index 0")
                domain, op, addr, cmd, val = "ec-ram", "mode", 4, 0, d & 255
            elif pc in (AMD_PAGE, AMD_WORD):
                # The original AMD writers pass the local RW_MMIO_AMD member as this.
                equal(a, self.qword(PANEL + 0x40) + 8, "standalone 1928 AMD IO object")
                domain, op, addr, cmd, val = "amd-smb", "page" if pc == AMD_PAGE else "word", b, c, d
            else:
                domain, op, addr, cmd, val = "ec-smb", {EC_PAGE: "page", EC_READ: "read", EC_WORD: "word"}[pc], a, b, c
            value = self.transfer(domain, op, addr, cmd, val)
            if self.waiting is not None:
                return
        self.put_reg("RAX", value & ((1 << 64) - 1))
        self.put_reg("RSP", stack + 8)
        self.put_reg("RIP", ret)

    def transfer(self, domain, op, address, command, value):
        if op == "page":
            equal(command, 0, "page command byte")
            value &= 255
        if op == "word":
            equal(command in (0x28, 0x46), True, "VRM word register")
            value &= 65535
        numeric = (domain, address)
        page = self.pages.get(numeric, self.initial_page)
        if op == "read":
            value = 0x1c - page  # deterministic VOUT_MODE bytes; distinct before and after refused PAGE
            equal(command, 0x20, "temporary/parent constructor VOUT_MODE register")
        n = len(self.events)
        if self.phase == "apply" and n == self.wait_before:
            self.waiting = [self.control, domain, op, address, command]
            self.cpu.emu_stop()
            return 0
        accepted = self.phase != "apply" or n not in self.refused
        if op == "mode" and accepted:
            self.mode = value
        elif op == "page" and accepted:
            self.pages[numeric] = page = value
        elif op == "word" and accepted:
            self.words[domain, address, page, command] = value
        self.events.append([self.control, domain, op, address, command, value, accepted,
                            None if op == "mode" else page])
        return value if op == "read" else int(accepted)

    def construct(self, config):
        self.cpu.mem_write(PANEL, bytes(0x12000))
        self.heap, self.strings = HEAP, {}
        self.events, self.probes, self.refresh_calls = [], [], 0
        self.gates, self.conversions, self.messages, self.last_edit = [], [], [], None
        self.phase, self.control, self.waiting = "constructor", "constructor", None
        self.present = dict(zip((0x6c, 0x88, 0xa0), config["probes"]))
        self.present[0xd2] = config.get("d2", True)
        self.initial_page, self.mode = config.get("initial_page", 1), INITIAL_MODE
        self.pages, self.words = {}, {}
        self.refused, self.wait_before = set(config.get("refused", [])), config.get("wait_before")
        self.edits = config["edits"]
        self.invoke(CTOR, PANEL)
        equal(self.probes, [0xd2, 0x6c, 0x88, 0xa0], "constructor probe sequence")
        equal(self.refresh_calls, 1, "constructor's first refresh dispatch")
        def child(offset):
            return self.qword(self.qword(PANEL + offset) + 8)
        obj_a, obj_b = child(0x30), child(0x38)
        sources = [self.cpu.mem_read(obj_a + 8, 1)[0], self.cpu.mem_read(obj_b + 8, 1)[0]]
        if self.present[0x6c]:
            obj_c = child(0x50)
            sources += [self.cpu.mem_read(self.qword(PANEL + 0x40) + 0xa0, 1)[0],
                        self.cpu.mem_read(obj_c + 0x20a, 1)[0]]
        equal(sources, [0x88 if self.present[0x88] else 0x84, 0xa0 if self.present[0xa0] else 0x90]
              + ([0x40, 0x6c] if self.present[0x6c] else []), "constructor-installed addresses")
        return {"probes": self.probes, "supply_addresses": sources, "initial_bus": self.events,
                "d2": self.present[0xd2], "hidden_clock": self.cpu.mem_read(PANEL + 0x49, 1)[0] != 0}

    def apply(self, config):
        self.construct(config)
        # A capture begins on an already open window. The fixture supplies the device state at click.
        self.events, self.pages, self.words, self.mode = [], {}, {}, INITIAL_MODE
        self.phase, self.refresh_calls = "apply", 0
        self.invoke(METACALL, PANEL, 0, 2)
        return {"gate_order": self.gates, "value_sources": self.conversions, "events": self.events,
                "message": self.messages, "refresh_calls": self.refresh_calls, "wait": self.waiting,
                "final_ec_mode": self.mode,
                "words": [[*k, v] for k, v in sorted(self.words.items())]}

# Expected conversion of the explicit witnesses, independently stated for the reference model.
UINT_WITNESSES = {str(v): v for v in (0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 23, 1777, 65535, 65536,
                                       65537, 65538, 70000, 2147483647, 2147483648, 2147483649,
                                       4294967295)}
UINT_WITNESSES.update({"": 0, "bad": 0, "-2": 0, "2.0": 0, "4294967296": 0, "  +0007\t": 7,
                       "7\x00x": 0, "\u30008\u3000": 8})


def expected(config):
    sixc, present88, presenta0 = config["probes"]
    supply_a, supply_b = 0x88 if present88 else 0x84, 0xa0 if presenta0 else 0x90
    output = {"gate_order": [], "value_sources": [], "events": [], "message": [], "refresh_calls": 0,
              "wait": None, "final_ec_mode": INITIAL_MODE}
    pages, words = {}, {}

    def emit(field, domain, op, address, register, value):
        n = len(output["events"])
        if n == config.get("wait_before"):
            output["wait"] = [field, domain, op, address, register]
            return False
        page = pages.get((domain, address), config.get("initial_page", 1))
        accepted = n not in config.get("refused", ())
        if op == "read":
            value = 0x1c - page
        if accepted:
            if op == "page":
                pages[domain, address] = page = value
            elif op == "word":
                words[domain, address, page, register] = value
            elif op == "mode":
                output["final_ec_mode"] = value
        output["events"].append([field, domain, op, address, register, value, accepted,
                                 None if op == "mode" else page])
        return True

    def run():
        for field in ("local88", "locala0"):
            if not (emit(field, "ec-smb", "page", 0x80, 0, 0) and emit(field, "ec-smb", "read", 0x80, 0x20, 0)):
                return
        for field, text in zip(FIELDS, config["edits"]):
            output["gate_order"].append(field)
            if not text:
                continue
            # legacy_quirk tr5_fallback_ll2_reads_other_edit
            source = 13 if field == 15 and not sixc else field
            output["value_sources"].append([field, source])
            level = UINT_WITNESSES[config["edits"][FIELDS.index(source)]]
            # legacy_quirk tr5_fallback_loadline_uses_fixed_88_a0
            target = {8: 0x88, 9: 0x40 if sixc else 0x88, 10: supply_a, 11: 0x40 if sixc else supply_a,
                      13: 0xa0, 14: supply_b, 15: 0x6c if sixc else 0xa0, 18: 0x6c if sixc else supply_b}[field]
            bus = "amd-smb" if target == 0x40 else "ec-smb"
            page = int(field in (9, 11) or (field in (15, 18) and not sixc))
            if field in (8, 9, 13, 15):
                cmd = 0x28
                table, default = ((AMD_TABLE, 0xd040) if bus == "amd-smb" else
                                  (SIXC_TABLE, 0xc8e0) if target == 0x6c else (LL_TABLE, 0xc8e1))
                value = word_for(table, default, level)
            else:
                cmd = 0x46
                # legacy_quirk tr5_fallback_amd_ocp_overflow_writes_zero
                value = 0 if bus == "amd-smb" and level >= 1 << 31 else level & 0xffff
            if bus == "ec-smb" and not emit(field, "ec-ram", "mode", 4, 0, 0):
                return
            if not (emit(field, bus, "page", target, 0, page) and emit(field, bus, "word", target, cmd, value)):
                return
            if bus == "ec-smb" and not emit(field, "ec-ram", "mode", 4, 0, 2):
                return
        output["message"] = [["Write", "Applied!"]]
        output["refresh_calls"] = 1

    run()
    output["words"] = [[*k, v] for k, v in sorted(words.items())]
    return output


def source_routes(image):
    fixture = MENU["load_fixture"]()
    for fn in fixture["functions"]:
        equal(image.read(fn["address"], fn["size"]), bytes.fromhex(fn["code_hex"]), fn["symbol"])
    rows = []
    for dmi, bdf, shimada, panel in [
            ("Pro WS TRX50-SAGE WIFI", 0x106, True, "tr5_mb2"),
            ("Pro WS WRX90E-SAGE SE", 0x106, True, "tr5_mb2"),
            ("Pro WS trx50-SAGE WIFI", 0x106, False, "tr5_mb"),
            ("Pro WS wrx90e-SAGE SE", -1, True, "tr5_mb"),
            ("WRX90E TRX50", -1, False, "tr5_mb2"),
            ("Pro WS trx50-SAGE WIFI", -1, False, "am5_mb3")]:
        args = {"board": dmi, "tr5_bdf": bdf, "shimada": shimada, "vendor": 0x1022}
        m = MENU["MenuMachine"](fixture, args)
        outcome = m.run(MENU["AMD"])
        equal(outcome["outcome"], "returned", "original menu returned")
        opened = [item["panel"] for item in m.panels]
        equal(opened, [panel] + (["am5_vrm_module"] * 2 if panel == "tr5_mb" else []), "original AMD menu")
        rows.append({"capture": args, "opened": opened, "second_apply_rva": hex(APPLY) if panel == "tr5_mb" else None})
    return rows


def cases():
    blanks = ("",) * len(FIELDS)
    for probes in product((False, True), repeat=3):
        for name, edits in (("all", DEFAULT_EDITS), ("empty", blanks)):
            yield name + "-" + "".join(str(int(b)) for b in probes), {"probes": probes, "edits": edits}
    for sixc in (False, True):
        suffix = "-6c" if sixc else "-regular"
        config = {"probes": (sixc, False, False), "edits": DEFAULT_EDITS}
        for field in FIELDS:
            values = list(blanks)
            values[FIELDS.index(field)] = DEFAULT_EDITS[FIELDS.index(field)]
            yield "single" + str(field) + suffix, {**config, "edits": values}
        for index, text in enumerate(UINT_WITNESSES):
            yield f"uint-{index}{suffix}", {**config, "edits": [text] * len(FIELDS), "initial_page": index % 2}
        baseline = expected(config)["events"]
        writes = [i for i, event in enumerate(baseline) if event[2] != "read"]
        for i in range(len(baseline)):
            yield f"wait-{i}{suffix}", {**config, "wait_before": i}
        for i in writes:
            yield f"refuse-{i}{suffix}", {**config, "refused": [i]}
        for field in FIELDS:
            selected = [i for i in writes if baseline[i][0] == field]
            yield f"refuse-field-{field}{suffix}", {**config, "refused": selected}
        yield "refuse-all" + suffix, {**config, "refused": writes}
        yield "earlier-refusal-and-wait" + suffix, {**config, "refused": [5, 6], "wait_before": len(baseline) - 2}
        yield "bad-gate-other-valid" + suffix, {**config, "edits": ["", "", "", "", "7", "", "bad", ""]}
        yield "valid-gate-empty-source" + suffix, {**config, "edits": ["", "", "", "", "", "", "8", ""]}


def investigate(elf):
    image = ORIGINAL["Image"](elf, ORIGINAL["ELF_SHA"])
    src = evidence(image)
    window = Window(elf)
    menus = source_routes(image)
    constructors = []
    for sixc, present88, presenta0, d2 in product((False, True), repeat=4):
        probes = (sixc, present88, presenta0)
        state = window.construct({"probes": probes, "edits": ("",) * len(FIELDS), "d2": d2})
        equal(state["hidden_clock"], not d2, "D2 independently controls clock widget visibility")
        constructors.append({"probe_replies": [d2, sixc, present88, presenta0], "state": state})
    catalog, event_numbers, rows = [], {}, []
    for name, config in cases():
        result = window.apply(config)
        equal(result, expected(config), name)
        ids = []
        for item in result.pop("events"):
            key = tuple(item)
            if key not in event_numbers:
                event_numbers[key] = len(catalog)
                catalog.append(item)
            ids.append(event_numbers[key])
        rows.append({"case": name, "input": config, "event_ids": ids, **result})
    return {"schema": 1, "platform": "TRX50", "track": "B", "hardware_accessed": False,
            "source": "OCPak_1506/octool-linux/octool", "source_elf_sha256": ORIGINAL["ELF_SHA"],
            "image_base": "0x0", **src,
            "capture_scope": "Original Qt method 2 of tr5_mb. Every click executes both local vrm192c constructors, "
                             "the full eight-edit slot, QString::toUInt and its Qt locale implementation, native "
                             "controller dispatch/setters, modal call and separate refresh dispatch. Window creation "
                             "executes the original outer constructor and its VRM constructors. The actual refresh "
                             "body is a boundary in this track. Menus run separately; uppercase TRX50/WRX90E opens "
                             "tr5_mb2. Source_build here is Linux 1506.",
            "simulation": "Qt widget data, allocator, unrelated tuner/clock construction, SMBus transfers, ECRAM "
                          "and refresh are hooked. EC and AMD SMBus have independent selected pages. A refusal leaves "
                          "device state unchanged and returns to the caller. wait_before ends the prefix at entry to "
                          "the selected transport operation; it does not time out or fabricate a response. At click "
                          "all observed devices start on the captured page and ECRAM[4,0] is 0xa5. Ctor VOUT_MODE "
                          "samples use 0x1c minus the selected page. No device ports or drivers are used.",
            "quirk_witnesses": {
                QUIRKS[0]: ["single15-regular", "single15-6c", "bad-gate-other-valid-regular"],
                QUIRKS[1]: ["all-000", "all-011"],
                QUIRKS[2]: ["all-000", "all-100"]},
            "legacy_quirk": [*QUIRKS, "tr5_loadline_restore_forces_ec_mode_two"],
            "menus": menus, "constructors": constructors,
            "event_columns": ["edit_or_local_ctor", "transport", "operation", "address_or_ec_bank", "command_or_index",
                              "value", "accepted", "selected_page_after_or_null"],
            "event_catalog": catalog, "cases": rows,
            "case_counts": {"button": len(rows), "window_constructor": len(constructors), "menu": len(menus)},
            "original_instruction_cases": len(rows) + len(constructors) + len(menus),
            "r7": "Follow the independent window refresh into all four OCP labels after partial writes, compare the "
                  "PE second button's lineEdit_15 source and pin its register paths against the ELF cases."}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", type=Path)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    args = parser.parse_args()
    result = investigate(args.elf)
    encoded = (json.dumps(result, indent=2, allow_nan=False) + "\n").encode("utf-8")
    if args.output:
        args.output.write_bytes(encoded)
    if args.check:
        equal(encoded, args.check.read_bytes(), "byte-identical archived fallback Apply evidence")
    print(f"{result['original_instruction_cases']} original scenarios passed: {result['case_counts']}")


if __name__ == "__main__":
    main()

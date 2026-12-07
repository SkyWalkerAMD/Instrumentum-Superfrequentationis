#!/usr/bin/env python3
"""Replay the original tr5_mb2 Load-Line controls against a synthetic EC and Qt UI."""

import argparse
from collections import deque
import hashlib
import importlib.util
import json
from pathlib import Path
import struct

from capstone import Cs, CS_ARCH_X86, CS_MODE_64


dispatch_spec = importlib.util.spec_from_file_location(
    "original_dispatch", Path(__file__).with_name("emulate-legacy-dispatch.py"))
dispatch = importlib.util.module_from_spec(dispatch_spec)
dispatch_spec.loader.exec_module(dispatch)

# Linked virtual addresses from the original x86-64 v1.5.06 ELF symbol table.
NATIVE = {
    "tr5_mb2::qt_static_metacall": (0xa79950, 0x56),
    "tr5_mb2::tr5_mb2": (0x9ce260, 0x17d),
    "tr5_mb2::refresh": (0x9cd670, 0xbe9),
    "tr5_mb2::on_pushButton_2_clicked": (0x9cf6d0, 0x38b),
    "vrm192c::rd_ll_tr5": (0x3ad020, 0xab),
    "vrm192c::wr_ll_tr5": (0x3ad6f0, 0x62),
    "vrm192c::stopec": (0x3acd20, 0x45),
    "vrm192c::startec": (0x3acd70, 0x48),
    "is_device_ecsmb": (0x3a3cb0, 0x96),
    "Rd_ECSMB_Word": (0x3a4250, 0xfe),
    "comby::get_16bit": (0x4b15c0, 0x10),
    "QString::toUInt": (0x14317a0, 0x6d),
}
MOCK = {
    0xd44660: "QWidget constructor", 0x25d070: "RW_MMIO_AMD constructor",
    0x14c6b0: "operator new", 0x9c9ee0: "Ui_tr5_mb2::setupUi",
    0x142ec90: "QString::fromAscii_helper", 0xd33800: "QWidget::setWindowTitle",
    0x3a50a0: "set_cg_fd1_stepsize", 0xd2b8d0: "QWidget::setHidden",
    0x3a52b0: "rd_cg_bclk_fd1", 0x3a51e0: "rd_cg_bclk_fd0",
    0x3a4180: "Rd_ECSMB_Byte", 0x4b2950: "EC::Wr_ECRAM", 0x4b2920: "EC::Rd_ECRAM",
    0x3b3dc0: "vrm192c constructor", 0x3b41d0: "vrm192c destructor",
    0x3a4770: "Wr_ECSMB_Byte", 0x3a4900: "Wr_ECSMB_Word",
    0x14c0a0: "usleep",
    0x1431cd0: "QString::number(int)", 0x1431e90: "QString::number(double)",
    0xdd6610: "QLabel::setText", 0xddc840: "QLineEdit::setText",
    0xdbc390: "QAbstractButton::setChecked", 0xddc6d0: "QLineEdit::text",
    0x140dac0: "QLocaleData::c", 0x1410820: "QLocaleData::stringToUnsLongLong",
    0xe96ab0: "QMessageBox constructor", 0xd2d610: "QWidget::setBaseSize",
    0xe97a60: "QMessageBox::information", 0xe93cd0: "QMessageBox destructor",
}
DATA = {
    "vrm192c vtable through startec": (0x1c0e338, 0x268),
    "LL levels 2..8 encoding": (0x1625ff0, 14),
    "refresh floating point constant": (0x1620910, 8),
}
LITERALS = {0x166235a: "TR5 MB", 0x162e2fd: "Applied!", 0x15ea1e4: "Write"}
INPUTS = (0x1c0, 0x1c8)
OUTPUTS = (0x1a0, 0x1a8)
CHECKBOX = 0x158
QT_OBJECT_STORES = {
    0x9cb656: (CHECKBOX, "checkBox"), 0x9cbbc6: (OUTPUTS[0], "label_20"),
    0x9cbc53: (OUTPUTS[1], "label_27"), 0x9cbdf7: (INPUTS[0], "lineEdit_8"),
    0x9cbe82: (INPUTS[1], "lineEdit_13"), 0x9cc028: (0x1e0, "label_16"),
    0x9cc0b5: (0x1e8, "label_28"), 0x9cc13c: (0x1f0, "pushButton_2"),
}


def check_object_names(region, decoder):
    # Read Ui_tr5_mb2::setupUi from each widget-pointer assignment through
    # QObject::setObjectName. The same r15 is stored and passed as its this pointer.
    names = []
    decoder.detail = True
    for address, (offset, name) in QT_OBJECT_STORES.items():
        code = list(decoder.disasm(region(address, 0x2b), address, count=8))
        if ([ins.mnemonic for ins in code] !=
                ["mov", "mov", "lea", "mov", "call", "mov", "mov", "call"]):
            raise ValueError(f"Qt object naming sequence differs at {address:#x}")
        source = code[2].address + code[2].size + code[2].operands[1].mem.disp
        if (code[0].op_str != f"qword ptr [rbp + {offset:#x}], r15" or
                code[1].operands[1].imm != len(name) or
                code[4].operands[0].imm != 0x142ee50 or code[6].op_str != "rdi, r15" or
                code[7].operands[0].imm != 0x1532bc0 or
                region(source, len(name) + 1) != name.encode("ascii") + b"\0"):
            raise ValueError(f"Qt field or object name differs at {address:#x}")
        names.append({"object": name, "ui_offset": hex(offset), "store": hex(address),
                      "literal": hex(source), "setObjectName": hex(code[7].address)})
    return names


def extract(path):
    data = path.read_bytes()
    if hashlib.sha256(data).hexdigest() != dispatch.SOURCE_SHA:
        raise ValueError("expected the original OCTool x86-64 ELF with the pinned SHA-256")
    phoff = struct.unpack_from("<Q", data, 32)[0]
    entsize, count = struct.unpack_from("<HH", data, 54)
    segments = [struct.unpack_from("<II6Q", data, phoff + i * entsize) for i in range(count)]

    def region(address, size):
        for stype, _, offset, vaddr, _, filesz, _, _ in segments:
            delta = address - vaddr
            if stype == 1 and 0 <= delta <= filesz - size:
                return data[offset + delta:offset + delta + size]
        raise ValueError(f"address outside the original PT_LOAD mappings: {address:#x}+{size}")

    decoder = Cs(CS_ARCH_X86, CS_MODE_64)
    functions = []
    for name, (address, size) in NATIVE.items():
        code = region(address, size)
        calls = []
        for _, _, opcode, operand in decoder.disasm_lite(code, address):
            if opcode == "call" and operand.startswith("0x"):
                target = int(operand, 16)
                if target in MOCK:
                    calls.append({"target": target, "symbols": [MOCK[target]]})
        functions.append({"address": address, "size": size, "symbol": name, "calls": calls,
                          "code_hex": code.hex(), "code_sha256": hashlib.sha256(code).hexdigest()})
    for address, text in LITERALS.items():
        if region(address, len(text) + 1) != text.encode("ascii") + b"\0":
            raise ValueError(f"incorrect Qt literal at {address:#x}")
    blobs = {address: region(address, length) for address, length in DATA.values()}
    return ({"functions": functions, "objects": {}, "object_names": check_object_names(region, decoder),
             "literals": [{"address": a, "text": t} for a, t in LITERALS.items()]}, blobs)


class Panel(dispatch.Machine):
    def __init__(self, fixture, blobs, probe_status, words, fields=("", ""), ignore_writes=False):
        super().__init__(fixture, {})
        for address, blob in blobs.items():
            self.map(address, len(blob))
            self.uc.mem_write(address, blob)
        self.panel = self.alloc(0xf8)
        self.widgets = {}
        self.qstrings = {}
        self.status = probe_status
        self.probe_target = None
        self.words = words.copy()
        self.fields = dict(zip(INPUTS, fields))
        self.ignored_targets = set(words) if ignore_writes else set()
        self.log = []
        self.display = {}
        self.enable_status = 0
        self.enable_events = []
        self.word_cycles = []
        self.word_target = None
        self.word_register = None
        self.poll_states = deque()

    def string_data(self, text):
        raw = text.encode("utf-16-le")
        data = self.alloc(26 + len(raw))
        self.put32(data, -1)  # immortal synthetic QArrayData
        self.put32(data + 4, len(raw) // 2)
        self.put64(data + 0x10, 24)
        self.uc.mem_write(data + 24, raw + b"\0\0")
        self.qstrings[data] = text
        return data

    def external(self, name):
        arg, arg2, arg3, arg4 = [self.reg(r) for r in ("rdi", "rsi", "rdx", "rcx")]
        caller_return = self.u64(self.reg("rsp"))
        result = 0
        if name == "operator new":
            result = self.alloc(arg)
        elif name == "Ui_tr5_mb2::setupUi":
            for offset in range(0, 0x200, 8):
                widget = self.alloc(8)
                self.widgets[widget] = offset
                self.put64(arg + offset, widget)
        elif name == "vrm192c constructor":
            self.put64(arg, DATA["vrm192c vtable through startec"][0])
        elif name == "EC::Wr_ECRAM":
            if caller_return == 0x3a3cf4:
                self.probe_target = arg4
            elif caller_return in (0x3acd4b, 0x3acd9e):
                self.log.append(["ec", arg2, arg3, arg4])
            elif caller_return == 0x3a4292 and (arg2, arg3) == (2, 0):
                self.word_target = arg4
            elif caller_return == 0x3a42a6 and (arg2, arg3) == (3, 0):
                self.word_register = arg4
            elif caller_return == 0x3a42b7:
                if (arg2, arg3, arg4, self.word_register) != (0, 0, 9, 0x28):
                    raise ValueError("unexpected EC SMBus word-read command")
                self.word_cycles.append({"target": self.word_target, "status_reads": 0, "delays": 0})
        elif name == "EC::Rd_ECRAM" and caller_return == 0x3a3d25:
            result = self.status[self.probe_target]
            self.log.append(["probe", self.probe_target, result])
        elif name == "EC::Rd_ECRAM" and caller_return == 0x9cdf92:
            self.enable_events.append(["read", arg2, arg3])
            if (arg2, arg3) != (0x5d, 2):
                raise ValueError("unexpected Enable checkbox data source")
            result = self.enable_status
        elif name == "EC::Rd_ECRAM" and caller_return == 0x3a42e1:
            if (arg2, arg3) != (1, 0):
                raise ValueError("unexpected SMBus EC status window")
            self.word_cycles[-1]["status_reads"] += 1
            result = self.poll_states.popleft() if self.poll_states else 0x80
        elif name == "EC::Rd_ECRAM" and caller_return in (0x3a42ff, 0x3a4310):
            offset = {0x3a42ff: 4, 0x3a4310: 5}[caller_return]
            if (arg2, arg3) != (offset, 0):
                raise ValueError("unexpected SMBus EC data window")
            result = (self.words[self.word_target] >> (8 * (offset - 4))) & 0xff
        elif name == "usleep":
            if arg != 100:
                raise ValueError("unexpected poll delay")
            self.word_cycles[-1]["delays"] += 1
        elif name == "Wr_ECSMB_Byte":
            self.log.append(["page", arg, arg2, arg3])
        elif name == "Wr_ECSMB_Word":
            self.log.append(["write", arg, arg2, arg3])
            if arg not in self.ignored_targets:
                self.words[arg] = arg3
        elif name == "QLineEdit::text":
            self.put64(arg, self.string_data(self.fields[self.widgets[arg2]]))
        elif name == "QString::fromAscii_helper":
            result = self.string_data(bytes(self.uc.mem_read(arg, arg2)).decode("ascii"))
        elif name == "QString::number(int)":
            if arg3 != 10:
                raise ValueError("unexpected display base")
            self.put64(arg, self.string_data(str(arg2 & 0xffffffff)))
        elif name == "QString::number(double)":
            self.put64(arg, self.string_data("0"))
        elif name == "QLabel::setText" and self.widgets[arg] in OUTPUTS:
            slot = self.widgets[arg]
            self.display[slot] = self.qstrings[self.u64(arg2)]
            self.log.append(["label", slot, self.display[slot]])
        elif name == "QAbstractButton::setChecked":
            self.enable_events.append(["setChecked", self.widgets[arg], arg2])
        elif name == "QLocaleData::stringToUnsLongLong":
            # Exercise the reference QString::toUInt narrowing instructions. Only this
            # locale service is mocked, with ASCII decimal / invalid fixtures below.
            if arg4 != 10 or self.reg("r8") or self.reg("r9") != 2:
                raise ValueError("QString locale conversion arguments differ")
            text = bytes(self.uc.mem_read(arg3, arg2 * 2)).decode("utf-16-le")
            result = int(text, 10) if text.isascii() and text.isdecimal() else 0
        elif name == "QMessageBox::information":
            self.log.append(["message", self.qstrings[self.u64(arg2)],
                             self.qstrings[self.u64(arg3)]])
        self.ret(result)

    def hook(self, uc, pc, size, unused):
        if pc == 0x3a432e:  # after comby::get_16bit(low, high)
            self.log.append(["read", self.word_target, self.word_register, self.reg("rax") & 0xffff])
        super().hook(uc, pc, size, unused)

    def call_panel(self, symbol, slot=0):
        self.log.clear()
        self.enable_events.clear()
        self.word_cycles.clear()
        self.outcome = None
        stack = dispatch.STACK + 0xfff8
        self.reg("rsp", stack)
        self.put64(stack, dispatch.STOP)
        self.reg("rdi", self.panel)
        self.reg("rsi", 0)
        self.reg("rdx", slot)
        self.uc.emu_start(self.entries[symbol], dispatch.STOP + 1, timeout=5000000, count=10000)
        if self.outcome != "returned":
            raise AssertionError(f"{symbol} did not return within 10000 instructions")
        return list(self.log)


def exercise(fixture, blobs):
    # Witnesses use both neighbors at each change in the disassembled read ladder.
    witnesses = [(0, 8), (0xc81b, 8), (0xc81c, 7), (0xc834, 7), (0xc835, 6),
                 (0xc86f, 6), (0xc870, 5), (0xc88b, 5), (0xc88c, 4),
                 (0xc8a6, 4), (0xc8a7, 3), (0xc8c2, 3), (0xc8c3, 2),
                 (0xc8e0, 2), (0xc8e1, 1), (0xffff, 1)]
    levels = (0xc8e1, 0xc8c3, 0xc8a7, 0xc88c, 0xc870, 0xc835, 0xc81c, 0xc801)
    cases = []

    def transactions(kind, lane_values):
        events = []
        for address, value in lane_values:
            events.extend((["ec", 0, 4, 0], ["page", address, 0, 0],
                           [kind, address, 0x28, value], ["ec", 0, 4, 2]))
        return events

    def labels(pair):
        return [["label", offset, str(value)] for offset, value in zip(OUTPUTS, pair)]

    # The input models the selected tr5_mb2 object, after the separately recovered
    # case-sensitive AMD menu/DMI predicate. Both boards may have either probe result.
    for index in range(0, len(witnesses), 2):
        selected = index % 4 == 0
        status = {0xd2: 0x1f if index % 4 else 0x80, 0x6c: 0xa0 if selected else 0x81}
        pair = (0xac, 0xb0) if selected else (0x88, 0xa0)
        samples = witnesses[index:index + 2]
        words = {address: raw for address, (raw, _) in zip(pair, samples)}
        panel = Panel(fixture, blobs, status, words)
        observed = panel.call_panel("tr5_mb2::tr5_mb2")
        expected = [["probe", addr, value] for addr, value in status.items()]
        expected += transactions("read", words.items()) + labels([level for _, level in samples])
        if observed != expected:
            raise AssertionError(("constructor/refresh", observed, expected))
        cases.append({"case": "constructor-refresh", "events": observed})

    for i, (fields, values, displayed, ignored) in enumerate([
        (("1", "2"), (levels[0], levels[1]), (1, 2), False),
        (("3", "4"), (levels[2], levels[3]), (3, 4), False),
        (("5", "6"), (levels[4], levels[5]), (5, 6), False),
        (("7", "8"), (levels[6], levels[7]), (7, 8), False),
        (("", "0007"), (None, levels[6]), (4, 7), False),
        (("8", ""), (levels[7], None), (8, 6), False),
        (("", ""), (None, None), (4, 6), False),
        (("0", "9"), (levels[0], levels[0]), (1, 1), False),
        (("invalid", "4294967296"), (levels[0], levels[0]), (1, 1), False),
        (("2", "7"), (levels[1], levels[6]), (4, 6), True),
    ]):
        status = {0xd2: 0x80, 0x6c: 0 if i % 2 else 1}
        pair = (0xac, 0xb0) if i % 2 else (0x88, 0xa0)
        initial = (levels[3], levels[5])
        panel = Panel(fixture, blobs, status, dict(zip(pair, initial)), fields, ignored)
        panel.call_panel("tr5_mb2::tr5_mb2")
        observed = panel.call_panel("tr5_mb2::qt_static_metacall", slot=2)
        sent = [(address, val) for address, val in zip(pair, values) if val is not None]
        expected = transactions("write", sent) + [["message", "Write", "Applied!"]]
        readback = [old if ignored or val is None else val for old, val in zip(initial, values)]
        expected += transactions("read", zip(pair, readback)) + labels(displayed)
        if observed != expected:
            raise AssertionError(("apply", fields, observed, expected))
        cases.append({"case": "apply", "fields": fields, "backend_ignores_writes": ignored,
                      "events": observed})
    # Reuse one panel so clearing a previously checked box is also verified.
    panel = Panel(fixture, blobs, {0xd2: 0, 0x6c: 0}, {0xac: levels[3], 0xb0: levels[5]})
    panel.call_panel("tr5_mb2::tr5_mb2")
    for raw, checked in [(0x08, 1), (0x80, 0), (0xff, 1), (0xf7, 0), (0x00, 0)]:
        panel.enable_status = raw
        panel.call_panel("tr5_mb2::qt_static_metacall", slot=0)
        if panel.enable_events != [["read", 0x5d, 2], ["setChecked", CHECKBOX, checked]]:
            raise AssertionError(("Enable", raw, panel.enable_events))
        cases.append({"case": "enable-checkbox-refresh", "ec_byte": raw,
                      "events": list(panel.enable_events)})
    # The low-level read still consumes the data window on an exhausted poll. At
    # exactly 50 delays a set high bit causes a re-issued command before data access.
    for pattern, statuses, counts in [
        ("immediate, lower bits set", [0x9f], [(1, 0)]),
        ("transient busy", [0, 0, 0x80], [(3, 2)]),
        ("never ready", [0] * 52, [(52, 51)]),
        ("ready after 50 delays", [0] * 50 + [0x80, 0x80], [(51, 50), (1, 0)]),
    ]:
        panel.poll_states = deque(statuses)
        panel.call_panel("tr5_mb2::qt_static_metacall", slot=0)
        expected = [{"target": 0xac, "status_reads": n, "delays": delays} for n, delays in counts]
        expected.append({"target": 0xb0, "status_reads": 1, "delays": 0})
        if (panel.word_cycles != expected or panel.poll_states or
                [panel.display[o] for o in OUTPUTS] != ["4", "6"]):
            raise AssertionError(("Rd_ECSMB_Word polling", pattern, panel.word_cycles))
        cases.append({"case": "word-read-polling", "status_pattern": pattern, "cycles": expected,
                      "displayed": [panel.display[o] for o in OUTPUTS]})

    # Use the same two checked-in captures as the application, with explicit
    # expectations independent of its C++ decoder and JSON formatting.
    fixtures = Path(__file__).resolve().parents[1] / "fixtures"
    path = fixtures / "board-trx50-loadline-apply.json"
    capture = json.loads(path.read_bytes())
    inputs = capture["inputs"]
    devices = inputs["devices"]
    addresses = (0xac, 0xb0)
    panel = Panel(fixture, blobs, {0xd2: 0, 0x6c: inputs["probe_status"]},
                  {a: d["raw"] for a, d in zip(addresses, devices)},
                  (inputs["vcore0"], inputs["vcore1"]))
    panel.ignored_targets.update(a for a, d in zip(addresses, devices) if not d.get("accepts_write", True))
    panel.call_panel("tr5_mb2::tr5_mb2")
    observed = panel.call_panel("tr5_mb2::qt_static_metacall", slot=2)
    expected = transactions("write", [(0xac, 0xc8c3), (0xb0, 0xc81c)])
    expected += [["message", "Write", "Applied!"]]
    expected += transactions("read", [(0xac, 0xc8c3), (0xb0, 0xc835)]) + labels([2, 6])
    if capture["dmi_product"] != "Pro WS TRX50-SAGE WIFI" or observed != expected:
        raise AssertionError(("GUI/CLI capture", observed))
    cases.append({"case": "application-capture", "fixture": path.name, "dmi": capture["dmi_product"],
                  "fixture_sha256": hashlib.sha256(path.read_bytes()).hexdigest(), "events": observed})

    path = fixtures / "board-trx50-enable-refresh.json"
    capture = json.loads(path.read_bytes())
    panel.enable_status = capture["inputs"]["ec_5d_02"]
    panel.call_panel("tr5_mb2::qt_static_metacall", slot=0)
    if panel.enable_events != [["read", 0x5d, 2], ["setChecked", CHECKBOX, 1]]:
        raise AssertionError(("GUI/CLI checkbox capture", panel.enable_events))
    cases.append({"case": "application-capture", "fixture": path.name, "dmi": capture["dmi_product"],
                  "fixture_sha256": hashlib.sha256(path.read_bytes()).hexdigest(),
                  "ec_byte": panel.enable_status, "events": list(panel.enable_events)})
    return cases


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", type=Path)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    fixture, blobs = extract(args.elf)
    cases = exercise(fixture, blobs)
    report = {
        "source": "octool-linux/octool", "sha256": dispatch.SOURCE_SHA,
        "address_space": "ELF linked virtual addresses, unrebased",
        "scope": "Synthetic EC/SMBus and widgets. VCore0 and VCore1 are original labels. Physical core identity and effect remain unverified.",
        "route": "AMD menu case-sensitive board product substring WRX90E or TRX50; see docs/legacy-menu-routing.md",
        "ui": {"meta_call": "0xa79950 index 0 refresh, index 2 on_pushButton_2_clicked",
               "setup": "0x9c9ee0", "auto_connect": "0x9cc2b1 connectSlotsByName",
               "translate": "0x9c8ee0", "button": "pushButton_2 (Apply), ui+0x1f0",
               "inputs": ["lineEdit_8 +0x1c0", "lineEdit_13 +0x1c8"],
               "outputs": ["label_20 +0x1a0", "label_27 +0x1a8"],
               "captions": ["label_16 +0x1e0 VCore0 LL", "label_28 +0x1e8 VCore1 LL"],
               "verified_object_names": fixture["object_names"],
               "enable": "checkBox +0x158, original caption Enable at 0x9c96cc; refresh tests bit 3 of Rd_ECRAM(0x5d, 2), register 0x5d in bank 2, at 0x9cdfa0"},
        "functions": [{"symbol": f["symbol"], "address": hex(f["address"]),
                       "size": f["size"], "sha256": f["code_sha256"]} for f in fixture["functions"]],
        "simulated_boundaries": {"integer_conversion": "Original QString::toUInt wrapper with synthetic ASCII-decimal locale results; untested locale strings are outside these cases.",
                                 "hardware": "EC RAM reads/writes, SMBus write helpers, unrelated clock, byte monitor and delay services; Rd_ECSMB_Word and byte combination execute original instructions",
                                 "ui": "Qt construction, strings, displayed text and modal message"},
        "related_evidence": {
            "rea_native_functions": "docs/validation/six-tr5-rea.json",
            "original_qt_integer_conversion": "docs/validation/six-trx50-qt-input.json",
            "load_line_simulator_fixture": "analysis/fixtures/board-trx50-loadline-apply.json",
            "enable_simulator_fixture": "analysis/fixtures/board-trx50-enable-refresh.json",
        },
        "cases_passed": len(cases), "cases": cases,
    }
    if args.output:
        args.output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(f"{len(cases)} original-instruction TR5 Load-Line cases passed")


if __name__ == "__main__":
    main()

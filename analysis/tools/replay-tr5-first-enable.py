#!/usr/bin/env python3
"""Replay the TR5 first Apply checkbox transaction, original EC wrappers and readback."""

import argparse
import hashlib
import json
from pathlib import Path
import runpy
import struct


HERE = Path(__file__).resolve().parent
WRX = runpy.run_path(str(HERE / "replay-board-wrx90e.py"))
BASE = WRX["base"]
FIRST = HERE.parent / "fixtures/legacy-tr5-first-apply.json"
FIRST_SHA = "06265001c3dd22b34ea40049b92d0c62e9ae6d090e0aa7715d166320da20b50d"
SOURCE = BASE.SOURCE_SHA
CONTROL = 0x158
TAIL = 0x9ceef0
REFRESH = 0x9cd670
NATIVE = {
    "tr5_mb2::qt_static_metacall": (0xa79950, 0x56),
    "EC::Rd_ECRAM": (0x4b2920, 0x19),
    "EC::Wr_ECRAM": (0x4b2950, 0x20),
    "EC input buffer wait": (0xa7d8b0, 0x35),
    "banked EC read": (0xa7d960, 0x95),
    "banked EC write": (0xa7da50, 0x80),
}
QT = {
    0xddc6d0: "line_text", 0x1431730: "to_int", 0x14317a0: "to_uint",
    0xdbb350: "is_checked", 0xe96ab0: "message_ctor", 0xe93cd0: "message_dtor",
    0xd2d610: "base_size", 0x142ec90: "ascii", 0xe97a60: "information",
}
REA_EXPORTS = {
    "ec_rd_ecram": "EC::Rd_ECRAM", "ec_wr_ecram": "EC::Wr_ECRAM",
    "ec_input_wait": "EC input buffer wait", "ec_banked_read": "banked EC read",
    "ec_banked_write": "banked EC write",
}


def port_view(elf):
    builder = runpy.run_path(str(HERE / "rea-tr5-panel-view.py"))
    builder["FUNCTIONS"].update({export: NATIVE[name] for export, name in REA_EXPORTS.items()})
    return builder["build"](elf)


def load(elf):
    fixture, constants = WRX["load_fixture"](elf)
    raw = elf.read_bytes()
    if hashlib.sha256(raw).hexdigest() != SOURCE:
        raise ValueError("unexpected original OCTool ELF SHA256")
    phoff = struct.unpack_from("<Q", raw, 32)[0]
    step, count = struct.unpack_from("<HH", raw, 54)
    segments = [struct.unpack_from("<II6Q", raw, phoff + step * i) for i in range(count)]

    def read(va, length):
        for kind, _, offset, start, _, filesz, _, _ in segments:
            if kind == 1 and 0 <= va - start <= filesz - length:
                pos = offset + va - start
                return raw[pos:pos + length]
        raise ValueError(f"unmapped ELF virtual address {va:#x}")

    first_raw = FIRST.read_bytes()
    if hashlib.sha256(first_raw).hexdigest() != FIRST_SHA:
        raise ValueError("first Apply instruction fixture differs")
    first = json.loads(first_raw)["functions"][0]
    if read(first["address"], first["size"]) != bytes.fromhex(first["code_hex"]):
        raise ValueError("first Apply fixture differs from original ELF")
    functions = fixture["functions"] + [first]
    for name, (address, size) in NATIVE.items():
        code = read(address, size)
        functions.append(dict(symbol=name, address=address, size=size, code_hex=code.hex(),
                              code_sha256=hashlib.sha256(code).hexdigest()))
    boundaries = {**WRX["BOUNDARIES"], **QT}
    for address, _ in NATIVE.values():
        boundaries.pop(address, None)
    for fn in functions:
        fn["calls"] = []
    functions[0]["calls"] = [dict(target=address, symbols=[name]) for address, name in boundaries.items()]
    literals = [{"address": 0x162e2fd, "text": "Applied!"}, {"address": 0x15ea1e4, "text": "Write"}]
    for item in literals:
        if read(item["address"], len(item["text"]) + 1) != item["text"].encode() + b"\0":
            raise ValueError("original message literal differs")
    return {"functions": functions, "literals": literals, "objects": {}}, constants


class FirstApply(WRX["PanelMachine"]):
    def __init__(self, fixture, constants, case):
        super().__init__(fixture, constants, {"clock_registers": [0] * 6})
        self.inputs = case
        self.bank = self.index = self.command = 0
        self.expect_data = False
        self.phase = "edit fields"
        self.events = []
        self.read_polls = []
        self.memory = {(2, r): v for r, v in zip((0x5c, 0x58, 0x5d, 0x59), case["initial"])}
        self.memory.update({(4, r): v for r, v in zip((7, 8, 5, 9, 10), case.get("selector0", ()))})
        self.checked = case["checked"]
        self.polls = 0
        self.active = None

    def prepare(self, symbol):
        super().prepare(symbol)
        self.reg("rdi", self.panel_object)
        self.reg("rsi", 0)
        self.reg("rdx", 1)  # QMetaObject::InvokeMetaMethod, slot 1

    def captured(self):
        return self.phase == "enable" or (self.phase == "refresh" and self.active == ("read", 2, 0x5d))

    def output_byte(self, port, value):
        if port == 0x66 and value in (0x80, 0x81):
            self.command, self.expect_data = value, False
            return
        if port != 0x62 or self.command not in (0x80, 0x81):
            raise ValueError("unexpected EC output outside the simulated port protocol")
        if not self.expect_data:
            self.index = value
            self.expect_data = True
        elif self.command == 0x81 and self.index == 0xff:
            self.bank = value
        elif self.command == 0x81:
            if self.active != ("write", self.bank, self.index):
                raise ValueError("EC bank or register differs from native wrapper arguments")
            accepted = self.inputs.get("accepts_writes", True) and (
                self.phase != "enable" or self.index not in self.inputs.get("reject", ()))
            if accepted:
                self.memory[self.bank, self.index] = value
            if self.captured():
                self.events.append(["write", self.bank, self.index, value, accepted])
        else:
            raise ValueError("unexpected extra data during EC read selection")

    def input_byte(self, pc, port):
        if port == 0x66 and pc == 0xa7d8c8:
            return 0  # bit 1 clear, output can proceed
        if port == 0x66 and pc == 0xa7d9d3:
            self.polls += 1
            if (self.phase, self.bank, self.index) == self.inputs.get("stalled"):
                if self.polls == 8:
                    self.events.append(["waiting", self.bank, self.index, self.polls])
                    self.stop("waiting for data")
                return 0
            return int(self.polls > self.inputs.get("delayed", {}).get((self.phase, self.index), 0))
        if pc != 0xa7d9e8 or port != 0x62 or self.active != ("read", self.bank, self.index):
            raise ValueError("unexpected EC input outside the simulated port protocol")
        value = (self.inputs["readback_byte"] if self.phase == "refresh" and self.active == ("read", 2, 0x5d)
                 and "readback_byte" in self.inputs else self.memory.get((self.bank, self.index), 0))
        if self.captured():
            self.events.append(["read", self.bank, self.index, value])
            self.read_polls.append([self.phase, self.index, self.polls])
        return value

    def hook(self, uc, pc, size, unused):
        if pc in (0x4b2920, 0x4b2950):
            self.active = ("read" if pc == 0x4b2920 else "write", self.reg("rdx"), self.reg("rsi"))
            self.polls = 0
        elif pc == TAIL:
            self.phase = "enable"
        elif pc == REFRESH:
            self.phase = "refresh"
            self.events.append(["refresh"])
        operation = self.instructions.get(pc)
        if operation in ("in", "out"):
            # Intercept each original port instruction before it executes.
            if operation == "out":
                self.output_byte(self.reg("rdx") & 0xffff, self.reg("rax") & 255)
            else:
                value = self.input_byte(pc, self.reg("rdx") & 0xffff)
                self.reg("rax", (self.reg("rax") & ~255) | value)
            self.reg("rip", pc + size)
            return
        super().hook(uc, pc, size, unused)

    def string_data(self, string):
        data = self.alloc(8)
        self.put32(data, -1)
        self.put32(data + 4, len(string))
        self.texts[data] = string
        return data

    def external(self, name):
        obj, arg, extra = (self.reg(r) for r in ("rdi", "rsi", "rdx"))
        value = 0
        if name == "line_text":
            self.put64(obj, self.string_data(self.inputs.get("fields", {}).get(self.widgets[arg], "")))
        elif name in ("to_int", "to_uint"):
            if arg or extra != 10:
                raise ValueError("unexpected integer conversion outside the chosen edit fixtures")
            value = int(self.texts[self.u64(obj)] or "0")
        elif name == "is_checked":
            if self.widgets[obj] != CONTROL:
                raise ValueError("unexpected checkbox")
            value = int(self.checked)
            self.events.append(["isChecked", bool(value)])
        elif name == "set_checked":
            if self.widgets[obj] != CONTROL:
                raise ValueError("unexpected refresh checkbox")
            self.checked = bool(arg)
            self.events.append(["setChecked", self.checked])
        elif name == "ascii":
            value = self.string_data(bytes(self.uc.mem_read(obj, arg)).decode("ascii"))
        elif name == "information":
            if obj != self.panel_object:
                raise ValueError("unexpected information dialog parent")
            self.events.append(["message", self.texts[self.u64(arg)], self.texts[self.u64(extra)],
                                self.reg("rcx"), self.reg("r8")])
            value = self.inputs.get("dialog_return", 0x400)
        elif name not in ("message_ctor", "message_dtor", "base_size"):
            # Existing WRX replay supplies the unrelated clock and Qt formatting boundaries.
            super().external(name)
            return
        self.ret(value)


def replay(elf):
    fixture, constants = load(elf)
    initial = [0xa7, 0x42, 0xf3, 0x67]  # 5c, 58, 5d, 59; all discriminate replacement and masking
    cases = [
        ("checked", dict(checked=True), [(0x58, 2), (0x5c, 0xa5), (0x59, 8), (0x5d, 0xfb)], True),
        ("unchecked", dict(checked=False, initial=[0xff, 1, 0xff, 0x29]), [(0x59, 8), (0x5d, 0xf7)], False),
        ("already checked", dict(checked=True, initial=[0, 2, 8, 8]), [(0x58, 2), (0x5c, 0), (0x59, 8), (0x5d, 8)], True),
        ("reject 5d set", dict(checked=True, reject=[0x5d]), [(0x58, 2), (0x5c, 0xa5), (0x59, 8), (0x5d, 0xfb)], False),
        ("reject 5d clear", dict(checked=False, initial=[0, 1, 0xfb, 7], reject=[0x5d]), [(0x59, 8), (0x5d, 0xf3)], True),
        ("reject 5c and 59", dict(checked=True, reject=[0x5c, 0x59]), [(0x58, 2), (0x5c, 0xa5), (0x59, 8), (0x5d, 0xfb)], True),
        ("all zero replies", dict(checked=False, initial=[0, 0, 0, 0]), [(0x59, 8), (0x5d, 0)], False),
        ("all ones, dialog ignored", dict(checked=True, initial=[255] * 4, dialog_return=0), [(0x58, 2), (0x5c, 0xfd), (0x59, 8), (0x5d, 255)], True),
        ("read delayed, populated first field", dict(checked=True, fields={0xf8: "1450"}, delayed={("enable", 0x5d): 3}),
         [(0x58, 2), (0x5c, 0xa5), (0x59, 8), (0x5d, 0xfb)], True),
        ("independent readback", dict(checked=True, readback_byte=0x87), [(0x58, 2), (0x5c, 0xa5), (0x59, 8), (0x5d, 0xfb)], False),
        ("first read remains pending", dict(checked=True, stalled=("enable", 2, 0x5c)), [], None),
        ("third read remains pending", dict(checked=False, stalled=("enable", 2, 0x5d)), [], None),
        ("readback remains pending", dict(checked=True, stalled=("refresh", 2, 0x5d)), [(0x58, 2), (0x5c, 0xa5), (0x59, 8), (0x5d, 0xfb)], None),
    ]
    rows = []
    for label, options, writes, displayed in cases:
        inputs = {"initial": initial, **options}
        machine = FirstApply(fixture, constants, inputs)
        status = machine.run("tr5_mb2::qt_static_metacall", instruction_limit=120000)["outcome"]
        stalled = inputs.get("stalled")
        expected_state = dict(zip((0x5c, 0x58, 0x5d, 0x59), inputs["initial"]))
        if not stalled or stalled[0] == "refresh":
            expected = [["read", 2, reg, value] for reg, value in expected_state.items()] + [["isChecked", inputs["checked"]]]
            for reg, value in writes:
                accepts = reg not in inputs.get("reject", ())
                expected.append(["write", 2, reg, value, accepts])
                if accepts:
                    expected_state[reg] = value
            expected += [["message", "Write", "Applied!", 0x400, 0], ["refresh"]]
            if not stalled:
                expected += [["read", 2, 0x5d, inputs.get("readback_byte", expected_state[0x5d])], ["setChecked", displayed]]
        else:
            expected = []
            for reg, value in expected_state.items():
                if reg == stalled[2]:
                    break
                expected.append(["read", 2, reg, value])
        if stalled:
            expected.append(["waiting", 2, stalled[2], 8])
        if (status != ("waiting for data" if stalled else "returned") or machine.events != expected or
                any(machine.memory[2, reg] != value for reg, value in expected_state.items())):
            raise AssertionError((label, status, expected, machine.events))
        delays = inputs.get("delayed", {})
        for phase, reg, polls in machine.read_polls:
            if polls != 1 + delays.get((phase, reg), 0):
                raise AssertionError((label, phase, reg, polls))
        rows.append({"case": label, "initial": inputs["initial"], "requested": inputs["checked"],
                     "reject_writes": inputs.get("reject", []), "edits": inputs.get("fields", {}),
                     "dialog_return": inputs.get("dialog_return", 0x400),
                     "override_readback": inputs.get("readback_byte"), "stalled_read": stalled,
                     "read_polls": machine.read_polls, "outcome": status, "events": machine.events})
    for name, expected_byte, expected_writes in [
            ("board-trx50-first-apply.json", 0xff, [(0x58, 2), (0x5c, 0xfd), (0x59, 8), (0x5d, 0xff)]),
            ("board-trx50-first-apply-rejected.json", 0xff, [(0x59, 8), (0x5d, 0xf7)]),
            ("board-wrx90e-first-apply.json", 0x48, [(0x58, 2), (0x5c, 0xfd), (0x59, 8), (0x5d, 0x48)])]:
        capture_path = FIRST.parent / name
        data = json.loads(capture_path.read_bytes())
        captured = data["inputs"]
        accepts = captured.get("accepts_writes", True)
        inputs = {"checked": captured["checked"], "initial": [captured["enable_ec"][r] for r in ("5c", "58", "5d", "59")],
                  "selector0": captured["ec_selector0"], "accepts_writes": accepts,
                  "fields": {0xf8: captured["edits"]["lineEdit"], 0x138: captured["edits"]["lineEdit_20"]}}
        machine = FirstApply(fixture, constants, inputs)
        status = machine.run("tr5_mb2::qt_static_metacall", instruction_limit=120000)["outcome"]
        expected = [["read", 2, r, v] for r, v in zip((0x5c, 0x58, 0x5d, 0x59), inputs["initial"])]
        expected.append(["isChecked", inputs["checked"]])
        expected.extend([["write", 2, reg, value, accepts] for reg, value in expected_writes])
        expected.extend([["message", "Write", "Applied!", 0x400, 0], ["refresh"],
                         ["read", 2, 0x5d, expected_byte], ["setChecked", True]])
        if (status != "returned" or machine.events != expected or
                [machine.values[0x10], machine.values[0x50]] != ["1535", "35"]):
            raise AssertionError((name, status, machine.events, machine.values))
        rows.append({"case": name, "dmi": data["dmi_product"],
                     "capture_sha256": hashlib.sha256(capture_path.read_bytes()).hexdigest(),
                     "label_8": machine.values[0x10], "label_40": machine.values[0x50], "events": machine.events})
    return {"schema": 1, "module": "OCPak_1506/octool-linux/octool", "source_elf_sha256": SOURCE,
            "scope": "Original meta slot 1, full button, EC wrappers and polling, refresh. All IN/OUT intercepted against synthetic ports. Other panel edits blank except the named integer case. Ancillary clock/Qt services are simulated.",
            "samples": {"first_button": FIRST.name, "first_fixture_sha256": FIRST_SHA,
                        "refresh_fixture": "legacy-wrx90e-panel.json", "qt": "ui+0x158 checkBox"},
            "ui_rea": "docs/validation/tr5-first-apply-rea.json",
            "ec_transport_rea": "docs/validation/tr5-first-ec-rea.json",
            "read_semantics": "Bank 2 registers are read in the listed order. Zero and 0xff are real data when ready. The original wrappers poll readiness without a retry counter or an error byte. A still-pending case stops after eight simulated attempts.",
            "native": [{"symbol": f["symbol"], "va": hex(f["address"]), "size": f["size"],
                        "sha256": f["code_sha256"]} for f in fixture["functions"]],
            "initial_order": ["bank2.5c", "bank2.58", "bank2.5d", "bank2.59"],
            "cases_passed": len(rows), "cases": rows}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", required=True, type=Path)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--rea-view", type=Path, help="write the byte-identical sparse static analysis view")
    args = parser.parse_args()
    if args.rea_view:
        view, manifest = port_view(args.elf)
        args.rea_view.write_bytes(view)
        print("REA view SHA256", manifest["view_sha256"])
    report = replay(args.elf)
    if args.output:
        args.output.write_bytes((json.dumps(report, indent=2) + "\n").encode())
    print(f"{report['cases_passed']} original first Apply Enable cases passed")

#!/usr/bin/env python3
"""Run the original TR5 Apply and refresh bodies with synthetic EC, SMBus and Qt state."""

import argparse
import hashlib
import json
from pathlib import Path
import re
import runpy
import struct


HERE = Path(__file__).resolve().parent
PREVIOUS = runpy.run_path(str(HERE / "replay-tr5-first-enable.py"))
BASE = PREVIOUS["BASE"]
EXTRA = {
    "Rd_ECSMB_Byte": (0x3a4180, 0xcf), "Rd_ECSMB_Word": (0x3a4250, 0xfe),
    "comby::get_16bit": (0x4b15c0, 0x10), "vrm192c::rd_ll_tr5": (0x3ad020, 0xab),
    "vrm192c::stopec": (0x3acd20, 0x45), "vrm192c::startec": (0x3acd70, 0x48),
}
VTABLE = 0x1c0e338
OFFSETS = (0xe0, 0x160, 0x10, 0x18, 0x20, 0x28, 0x30, 0x38, 0x40, 0x48,
           0x50, 0x58, 0x60, 0x68, 0x1a0, 0x1a8, 0x158)
NAMES = ("d1_5", "d1_6", "label_8", "label_9", "label_10", "label_11", "label_12",
         "label_14", "label_25", "label_35", "label_40", "label_42", "label_47", "label_48",
         "label_20", "label_27", "checkBox")
OBJECTS = dict(zip(OFFSETS, NAMES))
OBJECTS[0x188] = "label_45"
EDIT_FIELDS = {"lineEdit": 0xf8, "lineEdit_2": 0x100, "lineEdit_3": 0x108,
               "lineEdit_4": 0x110, "lineEdit_5": 0x118, "lineEdit_7": 0x120,
               "lineEdit_12": 0x128, "lineEdit_17": 0x130, "lineEdit_20": 0x138,
               "lineEdit_21": 0x140, "lineEdit_22": 0x148, "lineEdit_23": 0x150,
               "lineEdit_8": 0x1c0, "lineEdit_13": 0x1c8}
REA_EXPORTS = {"qlabel_text": (0xdd6610, 581), "qline_text": (0xddc840, 13),
               "qbutton_checked": (0xdbc390, 649), "qwidget_hidden": (0xd2b8d0, 17),
               "ec_read": (0x4b2920, 25), "ec_write": (0x4b2950, 32)}
REGS = (7, 8, 5, 9, 10)
SAMPLE = {
    "d2_present": True, "alt_vrm": False, "checked": True,
    "selectors": [[1, 2, 1, 0, 7], [0, 9, 2, 0, 11], [0, 2, 0, 255, 255],
                  [0, 5, 3, 0, 13], [0, 10, 1]],
    "sideband": [0x83, 0x85], "clock_planes": [[16, 0, 0, 0, 99], [16, 0, 0, 0, 49]],
    "loadline_words": [0xc8c3, 0xc835], "initial": [0xf7, 0, 0xa5, 0],
}


def verify_widget_names(read):
    # Ui_tr5_mb2::setupUi saves r15 in the UI block and passes that same
    # widget to setObjectName after constructing its literal QString.
    decoder = BASE.Cs(BASE.CS_ARCH_X86, BASE.CS_MODE_64)
    decoder.detail = True
    wanted = {**OBJECTS, **{offset: name for name, offset in EDIT_FIELDS.items()}}
    code = list(decoder.disasm(read(0x9c9ee0, 0x3686), 0x9c9ee0))
    found = {}
    for idx, ins in enumerate(code):
        match = re.fullmatch(r"qword ptr \[rbp \+ (0x[0-9a-f]+)\], r15", ins.op_str)
        if not match or int(match[1], 16) not in wanted or ins.mnemonic != "mov":
            continue
        offset = int(match[1], 16)
        arg, literal, _, from_string, _, receiver, set_name = code[idx + 1:idx + 8]
        if (literal.mnemonic != "lea" or not literal.op_str.startswith("rsi, [rip") or
                from_string.op_str != "0x142ee50" or receiver.op_str != "rdi, r15" or
                set_name.op_str != "0x1532bc0"):
            raise ValueError(f"unexpected Qt objectName construction at {ins.address:#x}")
        address = literal.address + literal.size + literal.operands[1].mem.disp
        name = wanted[offset]
        if arg.operands[1].imm != len(name) or read(address, len(name) + 1) != name.encode() + b"\0":
            raise ValueError(f"unexpected widget name for UI offset {offset:#x}")
        found[offset] = {"object": name, "ui_offset": hex(offset), "store": hex(ins.address),
                         "name_literal": hex(address), "setObjectName": hex(set_name.address)}
    if found.keys() != wanted.keys():
        raise ValueError("missing original widget bindings")
    return list(found.values())


def make_fixture(elf):
    fixture, constants = PREVIOUS["load"](elf)
    raw = elf.read_bytes()  # load() verified the complete ELF digest.
    start = struct.unpack_from("<Q", raw, 32)[0]
    step, count = struct.unpack_from("<HH", raw, 54)
    segments = [struct.unpack_from("<II6Q", raw, start + step * i) for i in range(count)]

    def read(va, n):
        for kind, _, offset, start, _, size, _, _ in segments:
            if kind == 1 and 0 <= va - start <= size - n:
                idx = offset + va - start
                return raw[idx:idx + n]
        raise ValueError(f"unmapped ELF address {va:#x}")

    for name, (va, size) in EXTRA.items():
        data = read(va, size)
        fixture["functions"].append(dict(symbol=name, address=va, size=size, code_hex=data.hex(),
                                         code_sha256=hashlib.sha256(data).hexdigest(), calls=[]))
    calls = fixture["functions"][0]["calls"]
    calls[:] = [c for c in calls if c["target"] not in {v for v, _ in EXTRA.values()}]
    calls.append({"target": 0x14c0a0, "symbols": ["poll_delay"]})
    constants = list(constants)
    for address, size in ((VTABLE, 0x268), (0x15cd120, 8)):  # TMC edit divisor
        constants.append({"address": hex(address), "size": size, "hex": read(address, size).hex()})
    fixture["verified_widgets"] = verify_widget_names(read)
    return fixture, constants


def make_rea_view(elf):
    view = runpy.run_path(str(HERE / "rea-tr5-panel-view.py"))
    view["FUNCTIONS"].update(REA_EXPORTS)
    return view["build"](elf)


class FullPanel(PREVIOUS["FirstApply"]):
    def __init__(self, fixture, constants, config):
        super().__init__(fixture, constants, config)
        self.case.update({"d2": config["d2_present"], "6c": config["alt_vrm"]})
        self.pages = [dict(zip(REGS, values)) for values in config["selectors"]]
        self.selected = 0
        self.clock = None
        self.smb_operation = None
        self.sample_name = None
        self.requests = []
        self.tmc_writes = []
        self.updates = []
        self.waiting = None
        self.delays = 0
        self.window_initialized = False

    def external(self, name):
        obj, arg, extra = (self.reg(r) for r in ("rdi", "rsi", "rdx"))
        if name == "vrm_ctor":
            self.put64(obj, VTABLE)
            self.ret()
            return
        if name == "poll_delay":
            if obj != 100:
                raise ValueError("unexpected poll interval")
            self.delays += 1
            self.ret()
            return
        if name == "smb_write":
            if self.phase == "refresh":
                self.requests.append(["smb_write", obj, arg, extra])
            self.ret()
            return
        if name in ("edit_text", "label_text", "set_checked") and self.phase == "refresh":
            offset = self.widgets[obj]
            value = bool(arg) if name == "set_checked" else self.texts[self.u64(arg)]
            self.updates.append([OBJECTS[offset], value])
            self.values[offset] = value
        super().external(name)

    def hook(self, uc, pc, size, unused):
        if pc == 0x9ce340 and not self.window_initialized:
            self.stop("constructor reached initial refresh")
            return
        if self.phase == "refresh":
            if pc == 0x3a52b0:
                self.clock = 1
            elif pc == 0x3a51e0:
                self.clock = 0
            elif pc in (0x3a4180, 0x3a4250):
                addr, reg = self.reg("rdi"), self.reg("rsi")
                self.smb_operation = (addr, reg)
                if addr == 0xd2:
                    self.sample_name = f"FD{self.clock}:{reg:02x}"
                else:
                    self.sample_name = f"SMB:{addr:02x}:{reg:02x}"
                self.requests.append(["smb_read", addr, reg, 1 if pc == 0x3a4180 else 2])
        super().hook(uc, pc, size, unused)

    def output_byte(self, port, value):
        is_write = port == 0x62 and self.expect_data and self.command == 0x81 and self.index != 0xff
        if is_write and self.bank == 4 and self.index == 2:
            self.selected = value
            if self.phase == "refresh":
                self.requests.append(["selector", self.selected])
        if is_write and self.bank == 4 and self.index in REGS and self.inputs.get("accepts_writes", True):
            if self.selected < len(self.pages):
                self.pages[self.selected][self.index] = value
        if is_write and self.phase == "edit fields" and self.bank == 3 and self.index in (0x6e, 0x6f):
            self.tmc_writes.append([self.bank, self.index, value])
        super().output_byte(port, value)

    def bus_value(self):
        addr, reg = self.smb_operation
        if addr == 0xd2:
            registers = [0xe7, 0xe6, 0xe5, 0xe4, 0xf0 if self.clock else 0xe0]
            return self.inputs["clock_planes"][1 - self.clock][registers.index(reg)]
        if addr == 0x22:
            return self.inputs["sideband"][(1, 2).index(reg)]
        addresses = (0xac, 0xb0) if self.inputs["alt_vrm"] else (0x88, 0xa0)
        if reg != 0x28:
            raise ValueError("unexpected load-line register")
        value = self.inputs["loadline_words"][addresses.index(addr)]
        return (value >> (8 * (self.index - 4))) & 255

    def input_byte(self, pc, port):
        selected_source = None
        if self.phase == "refresh":
            if self.bank == 4 and self.index in REGS:
                selected_source = f"S{self.selected}:{self.index:02x}"
            elif (self.bank, self.index) == (2, 0x5d):
                selected_source = "Enable"
            elif (pc == 0xa7d9e8 and self.bank == 3 and self.index in (0x6e, 0x6f) and
                  self.active == ("read", 3, self.index)):
                raise ValueError("unexpected TMC write-register read during tr5_mb2 refresh")
            elif self.bank == 0 and self.index in (4, 5):
                selected_source = self.sample_name
            if pc == 0xa7d9d3 and selected_source is not None and selected_source == self.inputs.get("stalled"):
                self.polls += 1
                if self.polls == 8:
                    self.waiting = selected_source
                    self.stop("waiting for EC data")
                return 0
            if pc == 0xa7d9e8 and selected_source is not None:
                if self.bank == 4:
                    self.requests.append(["ec_read", 4, self.selected, self.index])
                    return self.pages[self.selected][self.index]
                if self.bank == 0:
                    return self.bus_value()
                self.requests.append(["ec_read", 2, 0x5d])
            if pc == 0xa7d9e8 and (self.bank, self.index) == (0, 1):
                return 0 if self.inputs.get("smb_busy") == self.sample_name else 0x80
        return super().input_byte(pc, port)

    def enter(self, name, slot=0):
        sp = BASE.STACK + 0xfff8
        self.reg("rsp", sp)
        self.put64(sp, BASE.STOP)
        self.reg("rdi", self.panel_object)
        self.reg("rsi", 0)
        self.reg("rdx", slot)
        self.outcome = None
        self.uc.emu_start(self.entries[name], BASE.STOP + 1, count=200000, timeout=8000000)
        if self.outcome is None:
            raise AssertionError("emulation stopped outside a known completion or wait")

    def execute(self):
        self.prepare("")
        self.enter("constructor_presence_and_refresh")
        if self.outcome != "constructor reached initial refresh":
            raise AssertionError("constructor returned before selecting the board layout")
        self.window_initialized = True
        for offset, name in zip(OFFSETS, NAMES):
            self.values[offset] = self.inputs.get("previous", {}).get(name, "previous " + name)
        self.values[0x158] = self.checked  # the checkbox state at entry is the one isChecked() will return
        for offset in EDIT_FIELDS.values():
            self.values[offset] = self.inputs.get("fields", {}).get(offset, "")
        apply = self.inputs.get("action", "first-apply") == "first-apply"
        self.enter("tr5_mb2::qt_static_metacall", slot=1 if apply else 0)
        notice = ["message", "Write", "Applied!", 0x400, 0]
        if (notice in self.events) != apply or ["refresh"] not in self.events:
            raise AssertionError("unexpected Apply message or refresh entry")
        for offset in EDIT_FIELDS.values():
            if self.values[offset] != self.inputs.get("fields", {}).get(offset, ""):
                raise AssertionError(f"an edit field changed during refresh: {offset:#x}")
        return {"outcome": self.outcome, "wait": self.waiting, "requests": self.requests,
                "first_apply_tmc_writes": self.tmc_writes,
                "updates": self.updates, "hidden": [OBJECTS[o] for o in self.hidden],
                "state": {name: self.values[offset] for offset, name in zip(OFFSETS, NAMES)},
                "simulated_delays": self.delays}


def run_case(fixture, constants, config):
    return FullPanel(fixture, constants, {**SAMPLE, **config}).execute()


def capture_config(path):
    captured = json.loads(path.read_bytes())["inputs"]
    full = captured["full_refresh"]
    opts = {"d2_present": full["responds_at_d2"], "alt_vrm": (full["probe_status"] & 31) == 0,
            "clock_planes": [full["fd1"], full["fd0"]],
            "selectors": [captured["ec_selector0"]] + [captured["ec_selectors"][str(i)] for i in range(1, 5)],
            "sideband": [captured["smb_22"][str(i)] for i in (1, 2)],
            "loadline_words": [row["raw"] for row in full["devices"]],
            "initial": [captured["enable_ec"][r] for r in ("5c", "58", "5d", "59")],
            "checked": captured["checked"],
            "fields": {EDIT_FIELDS[key]: value for key, value in captured.get("edits", {}).items()}}
    if "enable_readback" in captured:
        opts["readback_byte"] = captured["enable_readback"]
    if "wait" in full:
        wait = full["wait"]
        opts["stalled"] = f"S{wait['selector']}:{wait['reg']:02x}"
    if captured.get("enable_wait") == {"phase": "refresh", "reg": 0x5d}:
        opts["stalled"] = "Enable"
    return opts


VALUES = ("100", "200", "1535", "0", "0", "1750", "255", "39", "985",
          "2400", "35", "55", "65", "327675", "2", "6", True)


def study(elf):
    fixture, constants = make_fixture(elf)
    rows = []

    def check(name, options, count, expected=VALUES):
        result = run_case(fixture, constants, options)
        pairs = [[key, value] for key, value in zip(NAMES[:count], expected[:count])]
        if result["updates"] != pairs or result["wait"] != options.get("stalled"):
            raise AssertionError((name, pairs, result))
        old = options.get("previous", {})
        state = dict(pairs)
        state.update({key: old.get(key, "previous " + key) for key in NAMES[count:]})
        if count < len(NAMES):
            state["checkBox"] = options.get("checked", SAMPLE["checked"])
        hidden = [] if options.get("d2_present", True) else ["label_45", "d1_6"]
        if result["state"] != state or result["hidden"] != hidden:
            raise AssertionError((name, state, result))
        rows.append({"case": name, "options": options, **result})
        return result

    complete = check("distinct replies", {}, 17)
    expected_bus = [[0xd2, i] for i in [0xe7, 0xe6, 0xe5, 0xe4, 0xf0, 0xe7, 0xe6, 0xe5, 0xe4, 0xe0]]
    expected_bus += [[0x22, 1], [0x22, 2], [0x88, 0x28], [0xa0, 0x28]]
    received = [r[1:3] for r in complete["requests"] if r[0] == "smb_read"]
    expected_reads = [["ec_read", 4, i, r] for i in range(5) for r in (REGS if i < 4 else REGS[:3])]
    if received != expected_bus or [r for r in complete["requests"] if r[:2] == ["ec_read", 4]] != expected_reads:
        raise AssertionError("unexpected hardware request order")
    alternate = check("hidden FD0 and alternate VRM", {"d2_present": False, "alt_vrm": True}, 17)
    if [r[1:3] for r in alternate["requests"] if r[0] == "smb_read"][-2:] != [[0xac, 0x28], [0xb0, 0x28]]:
        raise AssertionError("alternate VRM addresses differ")
    extremes = [[0, 0, 1, 255, 255], [255, 255, 4, 0, 0], [0, 3, 3, 0, 4], [0, 4, 2, 0, 1], [255, 255, 2]]
    check("mode and arithmetic boundaries", {"selectors": extremes, "sideband": [0x80, 0xff],
          "loadline_words": [0, 0xffff], "checked": False}, 17,
          ("100", "200", "0", "327920", "0", "530", "0", "1100", "1000", "2400",
           "327675", "0", "5", "20", "8", "1", False))
    tmc = check("constant TMC after original edit", {"fields": {0x130: "2510"}}, 17)
    if tmc["first_apply_tmc_writes"] != [[3, 0x6e, 1], [3, 0x6f, 0x91]]:
        raise AssertionError("the TMC edit did not reach both original register writes")
    check("refresh slot without first Apply", {"action": "refresh"}, 17, (*VALUES[:-1], False))
    stale = check("SMBus never signals completion but data window returns", {"smb_busy": "SMB:22:01"}, 17)
    if stale["simulated_delays"] != 51:
        raise AssertionError("SMBus data window was expected after 51 simulated delays")
    for stalled, count in [("FD1:e7", 0), ("FD0:e0", 1), ("S0:07", 2), ("S2:08", 2),
                           ("S4:05", 2), ("SMB:22:01", 2), ("SMB:22:02", 2),
                           ("SMB:88:28", 2), ("SMB:a0:28", 2), ("Enable", 16)]:
        check("pending " + stalled, {"stalled": stalled, "checked": False, "previous": {"label_35": "2411"}}, count)
    path = HERE.parent / "fixtures/board-trx50-first-apply-full-refresh.json"
    config = capture_config(path)
    captured = ("100", "200", "1535", "0", "250", "1780", "440", "1100", "995", "2400",
                "35", "5", "10", "327675", "3", "7", False)
    for stalled, count in [(None, 17), ("S2:08", 2), ("Enable", 16)]:
        check("GUI/CLI capture" + (" pending " + stalled if stalled else ""),
              {**config, "stalled": stalled}, count, captured)
    return {"schema": 1, "source_elf_sha256": BASE.SOURCE_SHA, "source": "OCPak_1506/octool-linux/octool",
            "scope": "Original constructor probe branch, Qt first Apply, EC port wrappers, full original refresh, clock math, SMBus byte and word reads, and load-line decoding. All ports and UI boundaries are simulated.",
            "entry": "A routed tr5_mb2 panel after its constructor probe, before invoking the first Apply or refresh Qt method.",
            "verified_widgets": fixture["verified_widgets"],
            "capture_sha256": hashlib.sha256(path.read_bytes()).hexdigest(), "unchanged_edits": list(EDIT_FIELDS),
            "rea_evidence": "docs/validation/r3-trx50-full-refresh-rea.json",
            "input": SAMPLE, "cases_passed": len(rows), "cases": rows}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", required=True, type=Path)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--rea-view", type=Path, help="write the sparse static PE view for Ghidra")
    args = parser.parse_args()
    if args.rea_view:
        view, manifest = make_rea_view(args.elf)
        args.rea_view.write_bytes(view)
        print("REA view SHA256", manifest["view_sha256"])
    report = study(args.elf)
    if args.output:
        args.output.write_bytes((json.dumps(report, indent=2) + "\n").encode())
    print(f"{report['cases_passed']} full TR5 refresh cases passed")

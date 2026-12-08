#!/usr/bin/env python3
"""Replay the Linux TR5 fallback window's first Apply, modal and following refresh."""

import argparse
from collections import Counter
import hashlib
from itertools import product
import json
from pathlib import Path
import runpy
import struct
from zipfile import Path as ZipPath, ZipFile

from capstone import Cs, CS_ARCH_X86, CS_MODE_64
from unicorn import UC_HOOK_CODE
from unicorn import x86_const as x86


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
R6 = runpy.run_path(str(HERE / "replay-r6-trx50-b.py"))
PANEL, WIDGETS = R6["PANEL"], R6["WIDGETS"]
META, FIRST, REFRESH = R6["METACALL"], 0x9c7460, R6["REFRESH"]
CLOCK1, CLOCK0 = 0x3a52b0, 0x3a51e0
TO_INT, TO_UINT = 0x1431730, 0x14317a0
ELF_SHA = R6["ORIGINAL"]["ELF_SHA"]
MASK64 = (1 << 64) - 1

# setupUi's three vertical layouts contain aligned captions, readings and input
# widgets. The button checks the inputs in a different order from the layout.
EDIT_ROWS = (
    ("lineEdit",    "Vcore0",       0x140, 0x9c315e, 0x9c7499, 0x9c07b2),
    ("lineEdit_2",  "VSOC",         0x148, 0x9c31e9, 0x9c752a, 0x9c0801),
    ("lineEdit_3",  "VDDIO",        0x150, 0x9c3274, 0x9c75c8, 0x9c085e),
    ("lineEdit_5",  "Vcore1",       0x160, 0x9c338a, 0x9c7666, 0x9c08f9),
    ("lineEdit_7",  "MC Volt",      0x168, 0x9c3415, 0x9c76f7, 0x9c0948),
    ("lineEdit_4",  "1.8VPLL",      0x158, 0x9c32ff, 0x9c778e, 0x9c08aa),
    ("lineEdit_12", "C1V0",         0x170, 0x9c34a0, 0x9c7863, 0x9c0997),
    ("lineEdit_17", "TMC",          0x178, 0x9c352b, 0x9c7922, 0x9c09e0),
    ("lineEdit_20", "Core0 Offset", 0x180, 0x9c35b6, 0x9c79f3, 0x9c0a3f),
    ("lineEdit_21", "Soc Offset",   0x188, 0x9c3641, 0x9c7ac6, 0x9c0a95),
    ("lineEdit_22", "Misc Offset",  0x190, 0x9c36cc, 0x9c7bba, 0x9c0aeb),
    ("lineEdit_23", "Core1 Offset", 0x198, 0x9c3757, 0x9c7caa, 0x9c0b41),
)
EDITS = tuple(row[0] for row in EDIT_ROWS)
NAMES = {row[2]: row[0] for row in EDIT_ROWS}
GATES = {row[4]: row[0] for row in EDIT_ROWS}
GUARDS = {0x9c7a82: "lineEdit", 0x9c7b55: "lineEdit_2",
          0x9c7c49: "lineEdit_2", 0x9c7d39: "lineEdit_2"}

UI = {
    0x00: ("label_44", 0x9c1b30), 0x08: ("d1_6", 0x9c1be1),
    0x10: ("label_45", 0x9c1c77), 0x18: ("checkBox", 0x9c1d0b),
    0x30: ("d1_5", 0x9c1f00), 0x38: ("pushButton", 0x9c1f94),
    0xe8: ("label_11", 0x9c2b52), 0x100: ("label_25", 0x9c2cf9),
    0x108: ("label_35", 0x9c2d86), 0x110: ("label_40", 0x9c2e13),
    0x118: ("label_42", 0x9c2ea0), 0x120: ("label_47", 0x9c2f2d),
    0x128: ("label_48", 0x9c2fba), 0xb8: ("label_49", 0x9c2808),
}
OBSERVED = ("d1_5", "d1_6", "label_11", "label_25", "label_35",
            "label_40", "label_42", "label_47", "label_49", "checkBox")

WRITERS = {
    0x3cf550: "VRM_PARENT::wr_vcore", 0x3cec90: "VRM_PARENT::wr_vcore2",
    0x235510: "vrm1928::wr_vcore", 0x2358f0: "vrm1928::wr_vcore2",
    0x3cb410: "VRM_PARENT::wr_offset", 0x3cdbe0: "VRM_PARENT::wr_offset2",
    0x235b70: "vrm1928::wr_offset2",
}
OFFSET_READERS = {0x3cd240: "VRM_PARENT::rd_offset", 0x3cd790: "VRM_PARENT::rd_offset2",
                  0x29e020: "vrm1928::rd_offset"}
READ_BOUNDARIES = {0x3ce3a0, 0x29de00, 0x235950, 0x3cc420, 0x29e310, 0x2359e0,
                   0x432770, 0x3bff40, 0x3c0230, 0x3cc950, 0x3ad020, 0x3ad0d0}
EXTRAS = {*WRITERS, *OFFSET_READERS, *READ_BOUNDARIES, 0x3b3dc0, 0x3b41d0, 0x4b2920,
          0xdbb350, 0xdbc390, 0x1431e90, 0x1431cd0, 0xddc840, 0xdd6610, 0x150f900, 0xdbb0c0}
SPANS = {
    "tr5_mb::qt_static_metacall": (META, 0x5d), "tr5_mb::on_pushButton_clicked": (FIRST, 0x1020),
    "tr5_mb::refresh": (REFRESH, 0xd22), "tr5_mb::constructor": (R6["CTOR"], 0x351),
    "Ui_tr5_mb::setupUi": (0x9c1a50, 0x45c8), "Ui_tr5_mb::retranslateUi": (0x9c0520, 0x152e),
    "rd_cg_bclk_fd1": (CLOCK1, 0xc8), "rd_cg_bclk_fd0": (CLOCK0, 0xc8),
}
ROLES = {0x30: "primary-parent", 0x38: "secondary-parent", 0x40: "vrm1928", 0x50: "third-parent"}
# Independent captured reader replies. Absolute-voltage samples of zero let the
# original VSOC/Core0 display branches publish the nonzero signed offset.
OFFSET_SAMPLES = {
    ("primary-parent", "VRM_PARENT::rd_offset"): -5,
    ("primary-parent", "VRM_PARENT::rd_offset2"): -10,
    ("secondary-parent", "VRM_PARENT::rd_offset"): -15,
    ("secondary-parent", "VRM_PARENT::rd_offset2"): 20,
    ("third-parent", "VRM_PARENT::rd_offset2"): 25,
    ("vrm1928", "vrm1928::rd_offset"): 15,
}
Q_READ = 0x4b2920
Q_WRITE = 0x4b2950
SMB_READ, SMB_WRITE = 0x3a4180, 0x3a4770
INT_FORMAT, DBL_FORMAT = 0x1431cd0, 0x1431e90
EDIT_SET, LABEL_SET = 0xddc840, 0xdd6610
CLOCK_BYTES = {0xe7: 0, 0xe6: 0, 0xe5: 0, 0xe4: 0, 0xf0: 100, 0xe0: 80}
NORMAL_VALUES = dict(zip(EDITS, ("1050", "1000", "1100", "1040", "1000", "1818",
                                 "1008", "2375", "-5", "-10", "+15", "-20")))


def equal(actual, expected, label):
    if actual != expected:
        raise AssertionError((label, actual, expected))


def sha(data):
    return hashlib.sha256(data).hexdigest()


def signed(value):
    return struct.unpack("<i", struct.pack("<I", value & 0xffffffff))[0]


def real(value):
    return struct.unpack("<d", struct.pack("<Q", value & MASK64))[0]


def decoded(raw, base, step):
    return base + step * (raw & 127) * (-1 if raw & 128 else 1)


def encoded(value, base, step):
    distance = abs(value - base) // step
    return distance | (128 if value < base else 0)


def label_at(image, pc, text):
    ins = image.read(pc, 7)
    equal((ins[1], ins[2] & 0xc7), (0x8d, 5), "RIP-relative string address")
    target = pc + 7 + struct.unpack_from("<i", ins, 3)[0]
    equal(image.read(target, len(text) + 1), text.encode("ascii") + bytes(1), text)
    return {"rva": hex(pc), "string_rva": hex(target), "value": text}


def helper_symbols(image):
    # Resolve the named ABI boundaries against the ELF's own .symtab and
    # linked string table. Only the ten fixed read/write methods are requested.
    expected = {
        0x3cf550: "_ZN10VRM_PARENT8wr_vcoreEi", 0x3cec90: "_ZN10VRM_PARENT9wr_vcore2Ei",
        0x235510: "_ZN7vrm19288wr_vcoreEi", 0x2358f0: "_ZN7vrm19289wr_vcore2Ei",
        0x3cb410: "_ZN10VRM_PARENT9wr_offsetEi", 0x3cdbe0: "_ZN10VRM_PARENT10wr_offset2Ei",
        0x235b70: "_ZN7vrm192810wr_offset2Ed", 0x3cd240: "_ZN10VRM_PARENT9rd_offsetEv",
        0x3cd790: "_ZN10VRM_PARENT10rd_offset2Ev", 0x29e020: "_ZN7vrm19289rd_offsetEv",
    }
    data = image.data
    start = struct.unpack_from("<Q", data, 40)[0]
    width, count = struct.unpack_from("<HH", data, 58)
    sections = [struct.unpack_from("<IIQQQQIIQQ", data, start + i * width) for i in range(count)]
    table, = [s for s in sections if s[1] == 2]
    string_offset = sections[table[6]][4]
    found = {}
    for pos in range(table[4], table[4] + table[5], table[9]):
        relative, flags, _, _, va, size = struct.unpack_from("<IBBHQQ", data, pos)
        if va not in expected or flags & 15 != 2:
            continue
        name_offset = string_offset + relative
        name = data[name_offset:data.index(0, name_offset)].decode("ascii")
        if name == expected[va]:
            found[va] = {"rva": hex(va), "size": size, "name": name, "symbol_file_offset": hex(pos),
                         "string_file_offset": hex(name_offset), "body_sha256": sha(image.read(va, size))}
    equal(set(found), set(expected), "ELF function symbols at all reader/writer boundaries")
    return [found[va] for va in sorted(found)]


def source(image):
    decoder = Cs(CS_ARCH_X86, CS_MODE_64)
    controls = []
    for name, caption, offset, bind, gate, translate in EDIT_ROWS:
        # Verify setupUi stores this widget pointer immediately before binding the name.
        store = image.read(bind - 12, 7)
        equal(store[:3], bytes.fromhex("4c89bd"), name + " widget store")
        equal(struct.unpack_from("<i", store, 3)[0], offset, name + " UI offset")
        controls.append({"control": label_at(image, bind, name), "ui_offset": hex(offset),
                         "caption": label_at(image, translate, caption), "empty_test_call": hex(gate)})
    addresses = sorted({*GATES, *GUARDS, 0xa797a8, 0xa797b6, 0xa797e8, 0xa797f0, 0xa797f8,
                        0xa797c8, 0x9c4833, 0x9c483b, 0x9c7177, 0x9c71dc, 0x9c71e5, 0x9c7292,
                        0x9c7308, 0x9c7352, 0x9c73b4, 0x9c73c9,
                        0x9c74f6, 0x9c7594, 0x9c7632, 0x9c76c3, 0x9c7778, 0x9c784d, 0x9c790c,
                        0x9c79b6, 0x9c79c8, 0x9c79dd, 0x9c7aaf, 0x9c7b82, 0x9c7ba2, 0x9c7c76,
                        0x9c7c90, 0x9c7d66, 0x9c82ee, 0x9c8347, 0x9c835f, 0x9c8377, 0x9c7f80,
                        0x9c7fd0, 0x9c7d81, 0x9c7d96, 0x9c7da8, 0x9c7dbc, 0x9c7dcc, 0x9c7df1,
                        0x9c7e0c, 0x9c7e23, 0x9c7e38, 0x9c7f32, 0x9c7f4c, 0x9c7ea0, 0x9c7eee,
                        0x9c6403, 0x9c642b, 0x9c6459, 0x9c6481, 0x9c6504, 0x9c6559, 0x9c6d59,
                        0x9c6d80, 0x9c65a5, 0x9c65c2, 0x9c65cd, 0x9c65e6, 0x9c6794, 0x9c687b,
                        0x9c68af, 0x9c68c9, 0x9c6963, 0x9c69b0, 0x9c69eb, 0x9c69fd,
                        0x9c0b2c, 0x9c0b41, 0x9c0ed6, 0x9c0eeb, 0x9c0ef9,
                        0x9c6c9c, 0x9c6cac, 0x9c6cb9, 0x9c6d3a})
    anchors = []
    for pc in addresses:
        ins = next(decoder.disasm(image.read(pc, 15), pc, count=1))
        anchors.append({"rva": hex(pc), "bytes": ins.bytes.hex(),
                        "instruction": (ins.mnemonic + " " + ins.op_str).strip()})
    table = 0x168a048
    branches = [table + delta for delta in struct.unpack("<5i", image.read(table, 20))]
    equal(branches, [0xa797e8, 0xa797f0, 0xa797f8, 0xa797c8, 0xa797d0], "Qt metacall cases")
    equal(struct.unpack("<d", image.read(0x15cd120, 8))[0], 6.25, "TMC divisor")
    return {
        "module": "OCPak_1506/octool-linux/octool", "sha256": sha(image.data), "image_base": "0x0",
        "functions": [{"symbol": k, "rva": hex(a), "size": n, "sha256": sha(image.read(a, n))}
                      for k, (a, n) in SPANS.items()],
        "helper_boundary_symbols": helper_symbols(image),
        "controls_in_gate_order": controls, "named_widgets": [dict(label_at(image, pc, name), ui_offset=hex(off))
                                                              for off, (name, pc) in sorted(UI.items())],
        "clock_and_modal_captions": [label_at(image, pc, name) for pc, name in
                                     ((0x9c05ad, "CLK1"), (0x9c05f9, "CLK0"), (0x9c0645, "Enable"),
                                      (0x9c0683, "Apply"), (0x9c0774, "Apply BCLK"),
                                      (0x9c7e5e, "Applied!"), (0x9c7e6f, "Write"))],
        "qt_slot_branch_rvas": [hex(x) for x in branches], "instruction_anchors": anchors,
    }


class FirstApply(R6["Window"]):
    """Use original Qt integer parsing and hide all physical-device and window endpoints."""

    def __init__(self, elf):
        super().__init__(elf)
        for pc in EXTRAS - R6["MOCK"].keys():
            self.cpu.hook_add(UC_HOOK_CODE, self.external, begin=pc, end=pc)
        self.cpu.hook_add(UC_HOOK_CODE, self.conversion, begin=TO_INT, end=TO_INT)
        for pc in (0x9c717c, 0x9c7357):
            self.cpu.hook_add(UC_HOOK_CODE, self.back_to_constructor, begin=pc, end=pc)
        self.pc_counts = {}
        for name in ("tr5_mb::qt_static_metacall", "tr5_mb::on_pushButton_clicked", "tr5_mb::refresh",
                     "rd_cg_bclk_fd1", "rd_cg_bclk_fd0", "Ui_tr5_mb::retranslateUi"):
            start, size = SPANS[name]
            self.pc_counts[name] = Counter()
            self.cpu.hook_add(UC_HOOK_CODE, self.count_instruction, name, start, start + size - 1)

    def count_instruction(self, _cpu, pc, _size, name):
        if self.phase != "constructor":
            self.pc_counts[name][pc] += 1

    def conversion(self, _cpu, pc, _size, _data):
        equal((self.reg("RSI"), self.reg("RDX")), (0, 10), "Qt base-10 conversion ABI")
        self.converted.append([self.active, "int" if pc == TO_INT else "uint", self.last_edit])

    def back_to_constructor(self, _cpu, pc, _size, _unused):
        equal(self.phase, "translate" if pc == 0x9c717c else "initial-refresh", "constructor resumed")
        self.phase = "constructor"

    def finish_call(self, value=0):
        sp = self.reg("RSP")
        self.put_reg("RAX", value & MASK64)
        self.put_reg("RIP", self.qword(sp))
        self.put_reg("RSP", sp + 8)

    def external(self, cpu, pc, size, data):
        if self.phase == "constructor":
            if pc == 0x9c1a50:
                # The original setupUi calls retranslateUi before returning to
                # the constructor. Provide widget objects, tail-call the real
                # retranslateUi and preserve the real constructor return address.
                ui = self.reg("RDI")
                for off in range(0, 0x290, 8):
                    self.store(ui + off, WIDGETS + off)
                self.phase = "translate"
                self.put_reg("RIP", SPANS["Ui_tr5_mb::retranslateUi"][0])
            elif pc == REFRESH:
                self.roles = {self.qword(PANEL + off): name for off, name in ROLES.items() if self.qword(PANEL + off)}
                self.phase = "initial-refresh"
                self.refresh_calls += 1
                self.flow.append(["refresh"])
            elif pc in R6["MOCK"]:
                if pc == 0xd2b8d0:
                    equal(self.reg("RSI"), 1, "constructor setHidden")
                    self.hidden.append(UI[self.reg("RDI") - WIDGETS][0])
                super().external(cpu, pc, size, data)
            return
        a, b, c, d = (self.reg(x) for x in ("RDI", "RSI", "RDX", "RCX"))
        if self.phase == "translate":
            if pc == 0x150f900:
                equal(bytes(self.cpu.mem_read(b, 7)), b"tr5_mb\0", "translation context")
                text = bytes(self.cpu.mem_read(c, 48)).split(bytes(1), 1)[0].decode("ascii")
                self.store(a, self.string(text))
                self.finish_call(a)
            else:
                equal(pc in (LABEL_SET, 0xdbb0c0, 0xd33800), True, "translation receiver")
                if a - WIDGETS in UI:
                    name, text = UI[a - WIDGETS][0], self.strings[self.qword(b)]
                    self.translation[name] = text
                    if (name in OBSERVED and name != "checkBox") or name == "label_48":
                        self.display[name] = text
                self.finish_call()
            return
        value = 0
        if pc == REFRESH:
            self.phase = "refresh"
            self.flow.append(["refresh"])
            return
        if pc == 0xddc6d0:
            caller = self.qword(self.reg("RSP")) - 5
            field = NAMES[b - WIDGETS]
            if caller in GATES:
                equal(field, GATES[caller], "gate site")
                self.active = field
                self.gates.append(field)
            elif caller in GUARDS:
                equal(field, GUARDS[caller], "offset guard source")
                self.guard_reads.append([self.active, field])
            self.last_edit = field
            self.store(a, self.string(self.inputs[field]))
            value = a
        elif pc in WRITERS:
            operand = real(self.reg("XMM0")) if pc == 0x235b70 else signed(b)
            self.helper_calls.append([self.active, self.roles[a], WRITERS[pc], operand])
        elif pc in OFFSET_READERS:
            reader = (self.roles[a], OFFSET_READERS[pc])
            value = OFFSET_SAMPLES[reader] + self.offset_adjust
            self.offset_samples.append([*reader, value])
        elif pc in READ_BOUNDARIES or pc in (0x3b3dc0, 0x3b41d0):
            # Related rail/OCP/load-line reads are boundary samples; their physical
            # backends and the temporary constructors are outside this slot proof.
            value = 0
        elif pc in (SMB_READ, SMB_WRITE):
            if a == 0xd2:
                if pc == SMB_WRITE:
                    equal((b, c), (0xfd, 1), "clock page selection")
                    self.clock_io.append(["page", 1])
                else:
                    value = self.clock_bytes[b]
                    self.clock_io.append(["read", b, value])
            else:
                equal(a, 0x22, "fixed rail device")
                equal(b in (1, 2), True, "fixed rail register")
                if pc == SMB_WRITE:
                    self.rails[b] = c & 255
                    self.rail_io.append(["write", b, c & 255])
                else:
                    value = self.rails[b]
                    self.rail_io.append(["read", b, value])
        elif pc in (Q_READ, Q_WRITE):
            equal(a, PANEL + 0x48, "panel EC object")
            equal((c, b) in ((0, 0x28), (3, 0x6e), (3, 0x6f), (2, 0x5c), (2, 0x58),
                              (2, 0x5d), (2, 0x59)), True, "fixed EC fields")
            if pc == Q_WRITE:
                self.ec[c, b] = d & 255
                self.ec_io.append([self.phase, "write", c, b, d & 255])
            else:
                value = self.ec[c, b]
                self.ec_io.append([self.phase, "read", c, b, value])
        elif pc == 0xdbb350:
            equal(a, WIDGETS + 0x18, "requested Enable")
            value = self.requested
        elif pc == 0xdbc390:
            equal(a, WIDGETS + 0x18, "observed Enable")
            self.publish("checkBox", bool(b))
        elif pc in (INT_FORMAT, DBL_FORMAT):
            if pc == INT_FORMAT:
                equal(c, 10, "label decimal format")
                content = str(signed(b))
            else:
                equal((b, c), (ord("g"), 6), "clock text format")
                content = format(real(self.reg("XMM0")), ".6g")
            self.store(a, self.string(content))
            value = a
        elif pc in (EDIT_SET, LABEL_SET):
            off = a - WIDGETS
            if off in UI:
                self.publish(UI[off][0], self.strings[self.qword(b)])
        elif pc == 0xe97a60:
            equal((self.strings[self.qword(b)], self.strings[self.qword(c)], d), ("Write", "Applied!", 0x400),
                  "modal text and buttons")
            self.flow.append(["modal", "Write", "Applied!"])
            self.at_modal = self.display.copy()
            if self.after_modal is not None:
                self.ec[2, 0x5d] = self.after_modal
        elif pc == 0x142ec90:
            value = self.string(bytes(self.cpu.mem_read(a, b)).decode("ascii"))
        else:
            equal(pc in (0xe96ab0, 0xd2d610, 0xe93cd0), True, "unexpected external call")
        self.finish_call(value)

    def publish(self, control, value):
        self.flow.append(["publish", control])
        self.display[control] = value

    def apply(self, cfg):
        self.translation, self.display, self.hidden = {}, {}, []
        self.flow, self.rail_io, self.ec_io, self.clock_io, self.offset_samples = [], [], [], [], []
        self.rails, self.ec = {1: 1, 2: 1}, {(2, 0x5d): 0x20}
        self.clock_bytes, self.offset_adjust = {**CLOCK_BYTES, 0xe0: 100}, 5
        ctor = super().construct({"probes": (cfg["six_c"], True, True), "d2": cfg["d2"], "edits": []})
        defaults = {k: self.translation[k] for k in
                    ("label_44", "label_45", "label_48", "label_49", "checkBox", "pushButton")}
        startup_display, startup_flow = self.display.copy(), self.flow
        self.inputs = dict.fromkeys(EDITS, "")
        self.inputs.update(cfg["edits"])
        self.active, self.last_edit = None, None
        self.requested, self.after_modal = cfg["checked"], cfg["after_modal"]
        self.display["checkBox"] = self.requested
        self.at_modal = None
        self.gates, self.converted, self.guard_reads, self.helper_calls, self.offset_samples = [], [], [], [], []
        self.rails = {1: cfg["rail_bytes"][0], 2: cfg["rail_bytes"][1]}
        self.ec = {(2, reg): val for reg, val in zip((0x58, 0x5c, 0x59, 0x5d), cfg["enable_bytes"])}
        self.ec.update({(3, 0x6e): 1, (3, 0x6f): 128})
        self.clock_bytes, self.offset_adjust = CLOCK_BYTES, 0
        self.flow, self.rail_io, self.ec_io, self.clock_io = [], [], [], []
        self.phase = "first-apply"
        self.put_reg("FPCW", 0x037f)
        self.invoke(META, PANEL, 0, 1)
        return {
            "gates": self.gates, "conversions": self.converted, "guard_reads": self.guard_reads,
            "helper_calls": self.helper_calls, "offset_samples": self.offset_samples,
            "rail_io": self.rail_io, "ec_io": self.ec_io, "clock_io": self.clock_io,
            "translated": defaults, "constructor_display": startup_display, "constructor_flow": startup_flow,
            "flow": self.flow, "at_modal": self.at_modal, "display": self.display,
            "clk0_visible": not ctor["hidden_clock"], "hidden_widgets": self.hidden,
            "tmc_word": self.ec[3, 0x6e] * 256 + self.ec[3, 0x6f],
        }


def expected(cfg):
    sixc, edits = cfg["six_c"], cfg["edits"]
    primary, secondary, third, amd = "primary-parent", "secondary-parent", "third-parent", "vrm1928"
    parent_prefix, amd_prefix = "VRM_PARENT::", "vrm1928::"
    targets = {
        "lineEdit": (primary, "wr_vcore"), "lineEdit_2": (amd, "wr_vcore") if sixc else (primary, "wr_vcore2"),
        "lineEdit_3": (third, "wr_vcore") if sixc else (secondary, "wr_vcore2"),
        "lineEdit_5": (secondary, "wr_vcore"), "lineEdit_7": (amd, "wr_vcore2"),
        "lineEdit_20": (primary, "wr_offset"), "lineEdit_21": (amd if sixc else primary, "wr_offset2"),
        "lineEdit_22": (third, "wr_offset") if sixc else (secondary, "wr_offset2"),
        "lineEdit_23": (secondary, "wr_offset"),
    }
    checked = cfg["checked"]
    conversions, guards, calls, ec_io, rail_io = [], [], [], [], []
    rails, tmc_word = list(cfg["rail_bytes"]), 0x180
    for field in EDITS:
        if not edits.get(field):
            continue
        is_offset = field in EDITS[-4:]
        conversions.append([field, "int" if is_offset else "uint", field])
        val = int(edits[field], 10)
        if is_offset:
            blocker = "lineEdit" if field == "lineEdit_20" else "lineEdit_2"
            guards.append([field, blocker])
            if edits.get(blocker):
                continue
        if field in targets:
            role, helper = targets[field]
            method = (amd_prefix if role == amd else parent_prefix) + helper
            calls.append([field, role, method, float(val) if method == "vrm1928::wr_offset2" else val])
        elif field in ("lineEdit_4", "lineEdit_12"):
            idx = 1 if field == "lineEdit_4" else 0
            base, step = (1800, 10) if idx == 1 else (1000, 5)
            if idx == 1:
                ec_io.append(["first-apply", "write", 0, 0x28, 0])
            rails[idx] = encoded(val, base, step)
            rail_io.append(["write", idx + 1, rails[idx]])
        else:
            equal(field, "lineEdit_17", "fixed TMC edit")
            tmc_word = val * 4 // 25
            ec_io.extend([["first-apply", "write", 3, 0x6e, tmc_word >> 8],
                          ["first-apply", "write", 3, 0x6f, tmc_word & 255]])
    initial = dict(zip((0x58, 0x5c, 0x59, 0x5d), cfg["enable_bytes"]))
    for reg in (0x5c, 0x58, 0x5d, 0x59):
        ec_io.append(["first-apply", "read", 2, reg, initial[reg]])
    if checked:
        ec_io.extend([["first-apply", "write", 2, 0x58, 2], ["first-apply", "write", 2, 0x5c, initial[0x5c] & 0xfd]])
    enable_byte = (initial[0x5d] & 0xf7) | (8 if checked else 0)
    ec_io.extend([["first-apply", "write", 2, 0x59, 8], ["first-apply", "write", 2, 0x5d, enable_byte]])
    if cfg["after_modal"] is not None:
        enable_byte = cfg["after_modal"]
    ec_io.extend([["refresh", "write", 0, 0x28, 0], ["refresh", "read", 2, 0x5d, enable_byte]])
    rail_io.extend([["read", i + 1, raw] for i, raw in enumerate(rails)])
    sampled_methods = [(primary, parent_prefix + "rd_offset"),
                       (amd, amd_prefix + "rd_offset") if sixc else (primary, parent_prefix + "rd_offset2"),
                       (third if sixc else secondary, parent_prefix + "rd_offset2"),
                       (secondary, parent_prefix + "rd_offset")]
    offsets = [[role, method, OFFSET_SAMPLES[role, method]] for role, method in sampled_methods]
    clock_io = []
    for last in (0xf0, 0xe0):
        clock_io.append(["page", 1])
        clock_io.extend([["read", addr, CLOCK_BYTES[addr]] for addr in (0xe7, 0xe6, 0xe5, 0xe4, last)])
    translated = {"label_44": "CLK1", "label_45": "CLK0", "label_48": "TMC", "label_49": "Core1 Offset",
                  "pushButton": "Apply", "checkBox": "Enable"}
    startup = {"d1_5": "100", "d1_6": "100", "label_11": "1810", "label_25": "1005", "label_35": "2400",
               "label_40": str(offsets[0][2] + 5), "label_42": str(offsets[1][2] + 5),
               "label_47": str(offsets[2][2] + 5), "label_49": str(offsets[3][2] + 5),
               "label_48": "TMC", "checkBox": False}
    refreshed = [["refresh"], *[["publish", k] for k in OBSERVED]]
    return {
        "gates": list(EDITS), "guard_reads": guards, "conversions": conversions, "helper_calls": calls,
        "offset_samples": offsets, "rail_io": rail_io, "ec_io": ec_io, "clock_io": clock_io,
        "translated": translated, "constructor_display": startup, "constructor_flow": refreshed,
        "at_modal": {**startup, "checkBox": checked}, "clk0_visible": cfg["d2"],
        "hidden_widgets": [] if cfg["d2"] else ["label_45", "d1_6"], "tmc_word": tmc_word,
        "flow": [["modal", "Write", "Applied!"], *refreshed],
        "display": {"d1_5": "100", "d1_6": "125", "label_11": str(decoded(rails[1], 1800, 10)),
                    "label_25": str(decoded(rails[0], 1000, 5)), "label_35": "2400",
                    "label_40": str(offsets[0][2]), "label_42": str(offsets[1][2]),
                    "label_47": str(offsets[2][2]), "label_49": str(offsets[3][2]),
                    "label_48": "TMC", "checkBox": bool(enable_byte & 8)},
    }


def cases():
    common = {"d2": True, "checked": False, "after_modal": None,
              "rail_bytes": [0x83, 2], "enable_bytes": [0x51, 0x27, 0x44, 0x3c]}
    for sixc in (False, True):
        prefix = "6c-present" if sixc else "6c-absent"
        base = {**common, "six_c": sixc}
        for checked, visible in product((False, True), repeat=2):
            yield f"{prefix}/empty-enable{int(checked)}-D2{int(visible)}", {
                **base, "checked": checked, "d2": visible, "edits": {}}
        for name, value in NORMAL_VALUES.items():
            yield f"{prefix}/single-{name}", {**base, "edits": {name: value}}
        for voltage in ("lineEdit", "lineEdit_2", "lineEdit_3", "lineEdit_5"):
            for offset in EDITS[-4:]:
                yield f"{prefix}/{voltage}+{offset}", {
                    **base, "edits": {k: NORMAL_VALUES[k] for k in (voltage, offset)}}
        for blocker in ("lineEdit", "lineEdit_2"):
            yield f"{prefix}/three-offsets-with-{blocker}", {
                **base, "edits": {k: NORMAL_VALUES[k] for k in (*EDITS[-4:], blocker)}}
        yield f"{prefix}/all", {**base, "edits": NORMAL_VALUES.copy(), "checked": True}
        yield f"{prefix}/signed-normal", {**base, "edits": dict(zip(EDITS[-4:], (" -5 ", "+010", "0", "-015")))}
        for b1, b2 in ((0, 0x80), (0x80, 0), (1, 0x81), (0x82, 0x82), (3, 0x82)):
            yield f"{prefix}/rail-read-{b1:02x}-{b2:02x}", {**base, "rail_bytes": [b1, b2], "edits": {}}
        for mv1, mv2, tmc in ((996, 1799, 2381), (994, 1789, 2475), (1000, 1800, 2400),
                              (1004, 1809, 2425), (1010, 1820, 2368)):
            yield f"{prefix}/rail-apply-{mv1}-{mv2}-{tmc}", {
                **base, "edits": dict(zip(("lineEdit_12", "lineEdit_4", "lineEdit_17"), map(str, (mv1, mv2, tmc))))}
        # The modal event loop separates the button's write from a later independent read.
        for checked, later in ((True, 0xa0), (False, 0xab)):
            yield f"{prefix}/new-enable-sample-{int(checked)}", {
                **base, "checked": checked, "after_modal": later, "edits": {}}


def stable_digest(value):
    return sha(json.dumps(value, ensure_ascii=True, separators=(",", ":"), sort_keys=True).encode())


def replay(elf):
    image = R6["ORIGINAL"]["Image"](elf, ELF_SHA)
    info = source(image)
    routes = []
    for case in R6["source_routes"](image):
        routes.append({"input": case["capture"], "opened": case["opened"]})
    machine = FirstApply(elf)
    rows, witnesses = [], {}
    key_cases = {"6c-present/single-lineEdit_21", "6c-present/single-lineEdit_22",
                 "6c-present/lineEdit_3+lineEdit_22", "6c-present/lineEdit_2+lineEdit_22",
                 "6c-absent/signed-normal", "6c-absent/all", "6c-present/empty-enable0-D20",
                 "6c-absent/rail-apply-994-1789-2475", "6c-present/new-enable-sample-1"}
    totals = Counter()
    for name, config in cases():
        result = machine.apply(config)
        model = expected(config)
        equal(sorted(result), sorted(model), name + " result keys")
        for key, value in result.items():
            equal(value, model[key], name + "/" + key)
        for key in ("gates", "guard_reads", "conversions", "helper_calls", "offset_samples",
                    "rail_io", "clock_io", "ec_io", "flow"):
            totals[key] += len(result[key])
        if name in key_cases:
            witnesses[name] = result
        rows.append({"name": name, "input": config, "observed_sha256": stable_digest(result)})
    equal(set(witnesses), key_cases, "requested witnesses")
    equal(len({stable_digest(row["input"]) for row in rows}), len(rows), "distinct window scenarios")
    instruction_counts = {
        k: {"distinct_instruction_rvas": len(c), "instruction_executions": sum(c.values())}
        for k, c in sorted(machine.pc_counts.items())}
    return {
        "schema": "octool.r7.trx50-b.first-apply.v1", "platform": "TRX50", "track": "B",
        "baseline": "ef0846966ca380b03d87546c1da618b506dde429", "hardware_accessed": False,
        "source": info, "route_replays": routes,
        "baseline_comparison": [
            "R6 Linux fallback covered the second Apply at 0x9c8480 and the first voltage/load-line reads. R5 separately replayed Apply BCLK at 0x9c6140.",
            "The named tr5_mb2 first-Apply code already records the shared four offset blockers, fixed 2400 TMC display and Enable convention. This track verifies them in another window and identifies its distinct helper routing and two display/control discrepancies.",
        ],
        "legacy_quirk": [
            "tr5_fallback_6c_offset_write_read_methods_differ",
            "tr5_fallback_core1_offset_overwrites_caption",
        ],
        "witnesses_for_quirks": {
            "tr5_fallback_6c_offset_write_read_methods_differ": ["6c-present/single-lineEdit_21",
                                                               "6c-present/single-lineEdit_22", "6c-absent/signed-normal"],
            "tr5_fallback_core1_offset_overwrites_caption": ["6c-present/empty-enable0-D20", "6c-absent/all"],
        },
        "source_conclusions": [
            "The first Apply checks 12 named edits, consumes unsigned or signed decimal Qt conversions, then handles Enable even when all edits are empty. The four offset edits re-read their respective blocker after converting the offset.",
            "With the 6c response, Soc Offset calls vrm1928::wr_offset2 but samples vrm1928::rd_offset on that vrm1928 object. Misc Offset calls VRM_PARENT::wr_offset and samples VRM_PARENT::rd_offset2 on the third parent. The 6c-absent cases dispatch to the paired primary/secondary parent methods.",
            "With the default translation, label_49 starts as Core1 Offset and label_48 as TMC. Both the constructor's initial refresh and the post-modal refresh overwrite the caption label_49 with the secondary parent's signed offset. Both preserve label_48.",
            "Write / Applied! precedes both named clock publications. The first Apply does not read the clock edit text. CLK0 still receives a readback when hidden. Apply BCLK is slot 3.",
            "After fixed 0x22 byte samples, 1.8VPLL label_11 and C1V0 label_25 use signed-magnitude steps of 10 and 5 from 1800 and 1000. TMC label_35 is always 2400. The last checkbox reads bit 3 of the later Enable sample.",
        ],
        "method": [
            "Unicorn executes the pinned ELF's Qt metacall, first-button body, Qt integer parser, post-modal refresh and FD1/FD0 read helpers. The existing in-memory constructor harness installs real panel controller addresses with fixed probe replies.",
            "The setupUi callback supplies widget objects and tail-calls original retranslateUi at the constructor setup call, with an identity English translation callback. The same constructor subsequently executes its real initial refresh. The clock, offset and rail samples change between opening the window and clicking Apply. The modal snapshots are the initialized displays with the user's checkbox selection.",
            "Clock format and label setters are callbacks. Fixtures use exactly representable clock values. VRM writes are named, bounded helper observations. Independent normal voltage/offset samples enter the original refresh at the reader ABI. Ordinary SMB and Enable requests terminate in a fixed memory-backed device.",
            "Each listed case is one constructor including translation and initial refresh, followed by one slot-1 click and its post-modal refresh. Instruction counts cover both refreshes and the listed non-stub ELF routines. Distinct PCs are counted per symbol. Older menu cases are re-executed and counted separately.",
        ],
        "limits": [
            "Changing a VRM setting does not prove the corresponding read/write methods share a physical selector. The physical behavior of the vrm1928 and third controller, voltage scale, timing, Windows first Apply, and actual board acceptance remain unverified.",
            "Original Qt widget allocation and real event loops, physical EC/SMBus/MMIO transport, unrelated VRM telemetry backends, and writes outside ordinary fixed mock operands are outside this replay.",
        ],
        "case_counts": {"first_apply_including_constructor_and_post_modal_refresh": len(rows), "menu_routing": len(routes)},
        "original_instruction_cases": len(rows) + len(routes), "instruction_counts": instruction_counts,
        "observations_across_first_apply_cases": dict(sorted(totals.items())),
        "cases": rows, "full_witnesses": witnesses,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", type=Path)
    parser.add_argument("--linux-zip", type=Path, default=ROOT / "dist/octool-linux.zip")
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    args = parser.parse_args()
    if args.elf:
        report = replay(args.elf)
    else:
        with ZipFile(args.linux_zip) as archive:
            report = replay(ZipPath(archive, "octool-linux/octool"))
    encoded_report = (json.dumps(report, indent=2, ensure_ascii=False, allow_nan=False) + "\n").encode()
    if args.output:
        args.output.write_bytes(encoded_report)
    else:
        equal(json.loads(args.check.read_bytes()), report, "archived first-Apply evidence")
    print(json.dumps({"cases": report["case_counts"], "observations": report["observations_across_first_apply_cases"]}))


if __name__ == "__main__":
    main()

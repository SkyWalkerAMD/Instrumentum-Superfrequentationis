#!/usr/bin/env python3
"""Replay the fixed Linux fallback TRX50 voltage controls against typed memory-only rails."""

import argparse
from dataclasses import dataclass, asdict
import hashlib
import itertools
import json
import math
from pathlib import Path
import runpy
import struct
import zipfile

from capstone import Cs, CS_ARCH_X86, CS_MODE_64
from capstone.x86_const import X86_OP_MEM, X86_REG_RBP, X86_REG_RBX, X86_REG_RDI, X86_REG_RSI
from unicorn import UC_HOOK_CODE, UcError
from unicorn import x86_const


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
COMMON = runpy.run_path(str(HERE / "replay-board-w790.py"))
Image, Replay, u64 = (COMMON[k] for k in ("Image", "Replay", "u64"))
PANEL, WIDGETS, STACK, STOP = (COMMON[k] for k in ("PANEL", "WIDGETS", "STACK", "STOP"))
HEAP = 0x62000000
META, CTOR, REFRESH, APPLY = 0xa797a0, 0x9c7100, 0x9c63d0, 0x9c7460
AMD_CTOR = 0x25d070
PAGE, READ, WRITE, EXECUTE = 0x232c70, 0x2328f0, 0x232ad0, 0x231a20
REGISTER_BRANCH = {0x232ca5: PAGE, 0x232924: READ, 0x232b06: WRITE}
OPERATIONS = {PAGE: (5, 1), READ: (6, 2), WRITE: (7, 2)}
PARENT_VOLTAGE, PARENT_OFFSET2 = 0x3ce3a0, 0x3cd790
FACTOR, GNR = 0x1620910, 0x1c7c641
UI = {0xd8: "label_9", 0xe0: "label_10", 0xf8: "label_14",
      0x118: "label_42", 0x120: "label_47"}
NAMES = {
    0x9c0728: "MV", 0x9c0801: "VSOC", 0x9c085e: "VDDIO", 0x9c0948: "MC Volt",
    0x9c0a95: "Soc Offset", 0x9c0aeb: "Misc Offset", 0x9c2a38: "label_9",
    0x9c2ac5: "label_10", 0x9c2c6c: "label_14", 0x9c2ea0: "label_42",
    0x9c2f2d: "label_47", 0x9c31e9: "lineEdit_2", 0x9c3415: "lineEdit_7",
    0x9c7e5e: "Applied!", 0x9c7e6f: "Write",
}
FUNCTIONS = {
    "tr5_mb::qt_static_metacall": (META, 0x5d), "tr5_mb::tr5_mb": (CTOR, 0x351),
    "tr5_mb::refresh": (REFRESH, 0xd22), "tr5_mb::on_pushButton_clicked": (APPLY, 0x1020),
    "VRM_PARENT::VRM_PARENT": (0x3becb0, 0x91e), "vrm1929::vrm1929": (0x3ba1f0, 0x13a),
    "vrm1928::rd_vcore": (0x29de00, 0x21e), "vrm1928::rd_offset": (0x29e020, 0x2f0),
    "vrm1928::rd_vcore2": (0x235950, 0x85), "vrm1928::wr_vcore": (0x235510, 0x53),
    "vrm1928::wr_vcore2": (0x2358f0, 0x56), "VRM_PARENT::rd_vcore": (PARENT_VOLTAGE, 9),
    "VRM_PARENT::rd_voltage": (0x3ce090, 0x30e), "VRM_PARENT::rd_offset2": (PARENT_OFFSET2, 0x119),
    "vrm1929::rd_vcore": (0x3cdd50, 0x337), "vrm1929::rd_offset2": (0x3cd380, 0x40a),
    "RW_MMIO_AMD::SMB_WR_Byte": (PAGE, 0x178), "RW_MMIO_AMD::SMB_RD_WORD": (READ, 0x1d4),
    "RW_MMIO_AMD::SMB_WR_WORD": (WRITE, 0x198), "RW_MMIO_AMD::RW_MMIO_AMD": (AMD_CTOR, 0x1150),
}
STUBS = {
    0xd44660: "widget-constructor", 0x9c1a50: "setup-ui", 0x230de0: "parent-io-constructor",
    0x14b5e0: "allocate-string", 0x250e80: "populate-other-config", 0x25ce20: "populate-other-config",
    0x21e210: "tr5-es", 0x230ee0: "captured-base-word", 0x232260: "captured-controller-base",
    0x142ec90: "ascii", 0xd33800: "window-title", 0x14c6b0: "allocate",
    0x3a3cb0: "device-presence", 0x3a50a0: "clock-step", 0x6b9f70: "tuner-constructor",
    0xd3fdc0: "show", 0xd356f0: "attribute", 0x3bda70: "set-primary-address",
    0x3b3dc0: "other-controller-constructor", 0x3b41d0: "other-controller-destructor",
    0x3acd20: "constructor-gate", 0x3acd70: "constructor-gate",
    0x3a4180: "other-byte", 0x3a4770: "third-page", 0x3a4250: "third-offset",
    0x3a55f0: "third-voltage", 0x3a4e80: "third-voltage-selector", 0x3ae590: "assign-four",
    0x14a2a0: "deallocate", 0x14daa0: "log2", 0x4b2920: "ec-read", 0x4b2950: "ec-write",
    0xdd6610: "set-label", 0xddc840: "set-clock", 0xdbc390: "set-checked",
    0x1431cd0: "format-int", 0x1431e90: "format-clock", 0x3a52b0: "clock1", 0x3a51e0: "clock0",
    0xddc6d0: "edit-text", 0x14317a0: "edit-uint", 0xdbb350: "checkbox",
    0xe96ab0: "message-constructor", 0xd2d610: "widget-size", 0xe97a60: "notice",
    0xe93cd0: "message-destructor", EXECUTE: "selected-service",
    **dict.fromkeys((0x3ad020, 0x3ad0d0, 0x2359e0, 0x29e310, 0x3bff40, 0x3c0230,
                     0x3cc950, 0x432770), "other-read"),
    0x3cc420: "other-vcore2", 0x3cd240: "other-offset",
}
SAVED = ("RBP", "RBX", "R12", "R13", "R14", "R15")


def equal(actual, expected, what):
    if actual != expected:
        raise ValueError(f"{what}: {actual!r} != {expected!r}")


def digest(blob):
    return hashlib.sha256(blob).hexdigest()


def fingerprint(value):
    return digest(json.dumps(value, sort_keys=True, separators=(",", ":")).encode())


def scaled(word):
    return word * 125 // 32


def offset_mv(word):
    return -scaled(65535 - word) if word >= 32768 else scaled(word)


@dataclass(frozen=True)
class Sample:
    soc_word: int = 257
    soc_offset_word: int = 2
    mc_word: int = 346
    vddio_reply_word: int = 0xa0d3
    misc_offset_word: int = 0xfffe
    alternate_soc_mv: int = 1051
    alternate_offset_mv: int = 17
    alternate_vddio_mv: int = 1175
    alternate_misc_offset_mv: int = -11


def expected_labels(sample, present, soc_edit=None, mc_edit=None):
    soc_word = soc_edit * 32 // 125 if soc_edit is not None else sample.soc_word
    mc_word = mc_edit * 32 // 125 if mc_edit is not None else sample.mc_word
    soc = scaled(soc_word) if present else sample.alternate_soc_mv
    offset = offset_mv(sample.soc_offset_word) if present else sample.alternate_offset_mv
    if 751 <= soc <= 2299 or offset == 0:
        offset = 0
    else:
        soc = 0
    code = sample.vddio_reply_word & 0xfff
    vddio = (5 * (code + 49) if code else 0) if present else sample.alternate_vddio_mv
    misc = offset_mv(sample.misc_offset_word) if present else sample.alternate_misc_offset_mv
    return dict(zip(UI.values(), map(str, (soc, vddio, scaled(mc_word), offset, misc))))


class Window:
    """Sparse original code. Only fixed voltage pages and named readbacks have memory models."""

    def __init__(self, image, present, default_mode, es=False):
        self.m = Replay()
        self.cpu = self.m.cpu
        self.present = present
        self.default_mode = default_mode
        self.es = es
        self.amd_objects = []
        for address, length in FUNCTIONS.values():
            self.m.put(address, image.read(address, length))
        self.m.put(HEAP, bytes(0x12000))
        self.m.put(GNR, b"\0")
        for pc, n in ((0x168a048, 20), (FACTOR, 32), (0x1620f60, 16),
                      (0x1623b08, 15 * 4), (0x1c0e688, 0x268), (0x16218e0, 0x1a0)):
            self.m.put(pc, image.read(pc, n))
        # ELF string arguments for the window title and its acknowledgement.
        for pc, n in ((0x9c7181, 7), (0x9c7e5e, 9), (0x9c7e6f, 6)):
            target = lea_target(image, pc)
            self.m.put(target, image.read(target, n))
        for pc in STUBS:
            self.m.hook(pc, self.stub)
        for pc in (AMD_CTOR, PAGE, READ, WRITE, *REGISTER_BRANCH, REFRESH, PARENT_VOLTAGE, PARENT_OFFSET2):
            self.cpu.hook_add(UC_HOOK_CODE, self.boundary, begin=pc, end=pc)
        self.top = HEAP
        self.phase = "construct"
        self.constructor_probes = []
        self.third_page = 0
        self.first_refresh = 0
        self.strings = {}
        self.invoke(CTOR, PANEL)
        self.standalone = self.qword(PANEL + 0x40)
        self.third = self.qword(PANEL + 0x50)
        stand = self.standalone
        equal(self.cpu.mem_read(stand, 1), b"\0", "normal vrm1928 word mode")
        equal(self.cpu.mem_read(stand + 0xa0, 1), b"\x40", "standalone source")
        equal(struct.unpack("<d", self.cpu.mem_read(stand + 0xc8, 8))[0], 3.90625, "constructor offset factor")
        equal(self.amd_objects, [PANEL + 0x58, stand + 8], "panel and rail have independently constructed AMD objects")
        for obj in self.amd_objects:
            equal(self.cpu.mem_read(obj + 0x58, 4), struct.pack("<I", self.default_mode), "default backend")
            equal(self.cpu.mem_read(obj + 0x90, 1), bytes([2 if es else 255]), "independent engineering-sample selector")
        equal((self.constructor_probes, self.first_refresh, bool(self.third)),
              ([0xd2, 0x6c, 0x88, 0xa0], 1, present), "constructor probe route")
        if self.third:
            child = self.qword(self.third + 8)
            equal(self.cpu.mem_read(self.third + 4, 4), struct.pack("<I", 0x789), "third parent class")
            equal(self.cpu.mem_read(child + 0x209, 2), b"\x01\x6c", "derived constructor then parent block mode")
            equal(struct.unpack("<d", self.cpu.mem_read(child + 0x230, 8))[0], 3.90625, "third offset factor")
        self.after_ctor = self.top

    def reg(self, name):
        return self.cpu.reg_read(getattr(x86_const, "UC_X86_REG_" + name))

    def put_reg(self, name, n):
        self.cpu.reg_write(getattr(x86_const, "UC_X86_REG_" + name), n)

    def qword(self, address):
        return struct.unpack("<Q", self.cpu.mem_read(address, 8))[0]

    def allocate(self, size):
        addr = self.top
        self.top += (max(1, size) + 15) & ~15
        if self.top > HEAP + 0x12000:
            raise ValueError("fixture heap exhausted")
        self.cpu.mem_write(addr, bytes(max(size, 1)))
        return addr

    def return_to_caller(self, value):
        sp = self.reg("RSP")
        self.put_reg("RAX", value & ((1 << 64) - 1))
        self.put_reg("RIP", self.qword(sp))
        self.put_reg("RSP", sp + 8)

    def invoke(self, pc, first, second=0, third=0):
        sp = STACK + 0xfc8
        self.cpu.mem_write(sp, u64(STOP))
        for name, n in (("RSP", sp), ("RDI", first), ("RSI", second), ("RDX", third)):
            self.put_reg(name, n)
        try:
            self.cpu.emu_start(pc, STOP, count=12000)
        except UcError as error:
            raise RuntimeError(f"original instruction at {self.reg('RIP'):#x} during {self.phase}") from error
        if not getattr(self, "paused", None):
            equal(self.reg("RIP"), STOP, "original call returned")

    def string(self, text):
        data = text.encode("utf-16-le")
        ptr = self.allocate(26 + len(data))
        self.cpu.mem_write(ptr, struct.pack("<iiQQ", -1, len(data) // 2, 0, 24) + data + b"\0\0")
        self.strings[ptr] = text
        return ptr

    def boundary(self, _cpu, pc, _n, _data):
        obj = self.reg("RDI")
        if pc == AMD_CTOR:
            self.amd_objects.append(obj)
            self.cpu.mem_write(obj + 0x58, b"\xaa" * 4)
        elif pc == REFRESH:
            if self.phase == "construct":
                self.first_refresh += 1
                self.return_to_caller(0)
            else:
                self.phase = "refresh"
                self.sequence.append("refresh")
        elif pc in (PARENT_VOLTAGE, PARENT_OFFSET2):
            if obj != self.third:
                first = obj == self.qword(PANEL + 0x30)
                if pc == PARENT_VOLTAGE:
                    self.return_to_caller(1100)
                else:
                    self.return_to_caller(self.sample.alternate_offset_mv if first else self.sample.alternate_misc_offset_mv)
        elif pc in OPERATIONS:
            equal((obj, self.reg("RSI")), (self.standalone + 8, 0x40), "isolated AMD controller")
            self.pending = (pc, self.reg("RDX"), self.reg("RCX"))
            self.entry_stack = self.reg("RSP")
            self.entry_saved = {k: self.reg(k) for k in SAVED}
        else:
            equal(REGISTER_BRANCH[pc], self.pending[0], "register branch caller")
            if self.mode == 1:
                raise ValueError("mode one reached register branch")
            op, cmd, arg = self.pending
            self.transfer(op, cmd, arg, "register")
            if self.paused:
                return
            for name, n in self.entry_saved.items():
                self.put_reg(name, n)
            self.put_reg("RSP", self.entry_stack)
            self.return_to_caller(1)

    def transfer(self, op, command, arg, backend):
        """Only page-0/1 selection, voltage word and page-0 SoC offset exist here."""
        if op == PAGE:
            equal(command, 0, "select dedicated voltage page")
            if arg not in (0, 1):
                raise ValueError("unexpected voltage page")
            action, data = "select", arg
        elif op == WRITE:
            equal(command, 0x21, "voltage edit destination")
            if self.phase != "apply" or arg not in self.allowed_edit_words:
                raise ValueError("unexpected voltage edit")
            action, data = "write-voltage", arg
        else:
            if command == 0x23 and self.page == 0:
                action, data = "read-offset", self.sample.soc_offset_word
            elif command == 0x21:
                action, data = "read-voltage", self.words[self.page]
            else:
                raise ValueError("unsupported telemetry field")
        event = [self.phase, backend, action, self.page, data]
        if self.hold == (action, self.page) and self.phase == "refresh":
            self.paused = event[:4]
            self.cpu.emu_stop()
            return
        self.events.append(event)
        if op == PAGE:
            self.page = arg
        elif op == WRITE:
            self.words[self.page] = arg
        else:
            self.cpu.mem_write(arg, struct.pack("<H", data))

    def stub(self, _cpu, pc, _n, _data):
        name = STUBS[pc]
        a, b, c, d = (self.reg(k) for k in ("RDI", "RSI", "RDX", "RCX"))
        result = 0
        if name == "allocate":
            result = self.allocate(a)
        elif name == "setup-ui":
            for off in range(8, 0x290, 8):
                self.cpu.mem_write(a + off, u64(WIDGETS + off))
        elif name == "allocate-string":
            n = self.qword(b)
            if n > 128:
                raise ValueError("unexpected static constructor string")
            result = self.allocate(n + 1)
        elif name == "populate-other-config":
            self.cpu.mem_write(a, bytes(24))
        elif name == "tr5-es":
            result = int(self.es)
        elif name == "captured-base-word":
            result = 0xabcd
        elif name == "captured-controller-base":
            result = 0
        elif name == "ascii":
            result = self.string(bytes(self.cpu.mem_read(a, b)).decode("ascii"))
        elif name == "device-presence":
            self.constructor_probes.append(a)
            result = int(self.present if a == 0x6c else True)
        elif name == "edit-text":
            self.cpu.mem_write(a, u64(self.string(self.edits.get(b - WIDGETS, ""))))
            result = a
        elif name == "edit-uint":
            equal((b, c), (0, 10), "unsigned decimal edit")
            text = self.strings[self.qword(a)]
            if not text.isascii() or not text.isdecimal() or not 800 <= int(text) <= 1500:
                raise ValueError("only normal requested voltage edits belong to this replay")
            result = int(text)
        elif name == "notice":
            equal([self.strings[self.qword(b)], self.strings[self.qword(c)]], ["Write", "Applied!"], "apply acknowledgement")
            self.sequence.append("Applied!")
        elif name in ("clock1", "clock0"):
            clock = 102.0 if name == "clock1" else 100.0
            self.put_reg("XMM0", struct.unpack("<Q", struct.pack("<d", clock))[0])
        elif name == "log2":
            n = struct.unpack("<d", u64(self.reg("XMM0") & ((1 << 64) - 1)))[0]
            self.put_reg("XMM0", struct.unpack("<Q", struct.pack("<d", math.log2(n)))[0])
        elif name in ("format-int", "format-clock"):
            if name == "format-int":
                equal(c, 10, "decimal Qt number")
                text = str(struct.unpack("<i", struct.pack("<I", b & 0xffffffff))[0])
            else:
                equal((b, c), (ord("g"), 6), "clock precision")
                text = "clock"
            self.cpu.mem_write(a, u64(self.string(text)))
            result = a
        elif name == "set-clock":
            self.sequence.append("clock1" if a - WIDGETS == 0x30 else "clock0")
        elif name == "set-label":
            key = UI.get(a - WIDGETS)
            if key:
                self.labels[key] = self.strings[self.qword(b)]
                self.sequence.append(key)
        elif name == "other-vcore2":
            result = self.sample.alternate_soc_mv if a == self.qword(PANEL + 0x30) else self.sample.alternate_vddio_mv
        elif name == "other-offset":
            result = 0
        elif name == "other-read":
            result = 3
        elif name == "other-byte" and self.phase == "construct":
            equal((a, b), (0x6c, 0x20), "third constructor mode probe")
            result = 0x18
        elif name == "third-page":
            equal((a, b), (0x6c, 0), "third controller page")
            if c not in (0, 1):
                raise ValueError("unexpected third-controller page")
            self.third_page = c
            if self.phase == "refresh":
                self.third_events.append(["select", c])
        elif name == "third-voltage-selector":
            equal((a, b, d, self.third_page), (0x6c, 0xcd, 4, 0), "fixed third-voltage selector")
            begin, end = self.qword(c), self.qword(c + 8)
            equal(end - begin, 4, "fixed selector length")
            token = bytes(self.cpu.mem_read(begin, 4))
            equal(token, b"\0\0\0\x20" if self.third_events[-1] == ["select", 0] else bytes(4), "voltage selector/reset")
            self.third_events.append(["request" if token[-1] else "clear"])
        elif name == "third-voltage":
            equal((b, c, d, self.third_page), (0x6c, 0xcd, 4, 0), "typed VDDIO reply")
            ptr = self.allocate(4)
            self.cpu.mem_write(ptr, struct.pack("<HH", 0x5aa5, self.sample.vddio_reply_word))
            self.cpu.mem_write(a, struct.pack("<QQQ", ptr, ptr + 4, ptr + 4))
            self.third_events.append(["read-voltage", self.sample.vddio_reply_word])
            result = a
        elif name == "assign-four":
            equal((c - b, self.qword(a + 8) - self.qword(a)), (4, 4), "reset four-byte selector")
            self.cpu.mem_write(self.qword(a), bytes(self.cpu.mem_read(b, 4)))
        elif name == "third-offset":
            equal((a, b, self.third_page), (0x6c, 0x23, 1), "typed Misc Offset reply")
            result = self.sample.misc_offset_word
            self.third_events.append(["read-offset", result])
        elif name == "selected-service":
            op, command, entry_arg = self.pending
            expected_id, size = OPERATIONS[op]
            sp = self.reg("RSP")
            equal((a, b, c, d, self.reg("R8"), self.qword(self.reg("R9")), self.qword(sp + 16)),
                  (self.standalone + 8, 0x40, command, expected_id, 0, size, 1), "original mode-one service signature")
            equal(self.mode, 1, "service selected by exact mode one")
            data = self.qword(sp + 8)
            if op == READ:
                equal(data, entry_arg, "service uses caller's word output")
            else:
                data = int.from_bytes(self.cpu.mem_read(data, size), "little")
                equal(data, entry_arg, "service forwards typed page or voltage value")
            self.transfer(op, command, data, "SmbusExecute")
            if self.paused:
                return
        self.return_to_caller(result)

    def run(self, sample, mode, soc_edit=None, mc_edit=None, hold=None):
        self.sample, self.mode, self.hold = sample, mode, hold
        self.top = self.after_ctor
        self.strings, self.events, self.third_events, self.sequence = {}, [], [], []
        self.labels = {k: "previous" for k in UI.values()}
        self.edits = {k: str(v) for k, v in ((0x148, soc_edit), (0x168, mc_edit)) if v is not None}
        if self.edits and not self.present:
            raise ValueError("this normal Apply comparison owns the 0x6c-present controls")
        self.allowed_edit_words = {int(text) * 32 // 125 for text in self.edits.values()}
        self.phase, self.paused = "apply" if self.edits else "refresh", None
        self.page, self.third_page, self.words = 0, 0, [sample.soc_word, sample.mc_word]
        self.cpu.mem_write(self.standalone + 8 + 0x58, struct.pack("<I", mode))
        self.invoke(META, PANEL, 0, 1 if self.edits else 0)
        if hold is None:
            equal(self.labels, expected_labels(sample, self.present, soc_edit, mc_edit), "original UI vs rational model")
            equal(self.sequence, (["Applied!"] if self.edits else []) + ["refresh", "clock1", "clock0", *UI.values()],
                  "original notice/refresh and label publication order")
            equal(self.third_events, [["select", 0], ["request"], ["read-voltage", sample.vddio_reply_word],
                                      ["clear"], ["select", 1], ["read-offset", sample.misc_offset_word]]
                  if self.present else [], "third controller vs independent source")
        return dict(labels=self.labels, sequence=self.sequence, typed_amd=self.events, typed_third=self.third_events,
                    final_voltage_words=self.words, held=self.paused)


def lea_target(image, pc):
    data = image.read(pc, 7)
    equal(data[:2], b"\x48\x8d" if data[0] == 0x48 else b"\x4c\x8d", "RIP-relative string LEA")
    return pc + 7 + struct.unpack_from("<i", data, 3)[0]


def original_layout_rows(image):
    """Match each selected caption, reading and edit using three original QBoxLayout insertion orders."""
    start = 0x9c1a50
    dis = Cs(CS_ARCH_X86, CS_MODE_64)
    dis.detail = True
    instructions = list(dis.disasm(image.read(start, 0x9c37ba - start), start))
    columns = {0x58: [], 0xc8: [], 0x138: []}
    for position, ins in enumerate(instructions):
        if ins.mnemonic != "call" or ins.op_str != "0xd17e90":
            continue
        args = {}
        for prior in instructions[max(0, position - 5):position]:
            if prior.mnemonic == "mov" and prior.operands[1].type == X86_OP_MEM:
                src = prior.operands[1].mem
                if src.base == X86_REG_RBP:
                    args[prior.operands[0].reg] = src.disp
        container = args.get(X86_REG_RDI)
        if container in columns:
            columns[container].append((args[X86_REG_RSI], hex(ins.address)))
    equal([len(items) for items in columns.values()], [12, 12, 12], "three complete original voltage columns")
    selected = {}
    selected_rows = ((1, "VSOC", 0xd8, 0x9c07fd, 0x9c0801, 0x9c0824),
                     (2, "VDDIO", 0xe0, 0x9c084c, 0x9c085e, 0x9c0870),
                     (5, "MC Volt", 0xf8, 0x9c0933, 0x9c0948, 0x9c095a),
                     (9, "Soc Offset", 0x118, 0x9c0a80, 0x9c0a95, 0x9c0aae),
                     (10, "Misc Offset", 0x120, 0x9c0ad6, 0x9c0aeb, 0x9c0b04))
    for row, caption, offset, load_pc, string_pc, setter_pc in selected_rows:
        label, value, edit = (items[row] for items in columns.values())
        equal((label[0], value[0], edit[0]), (0x60 + 8 * row, offset, 0x140 + 8 * row),
              "actual caption, readback and edit share this row")
        label_window = list(dis.disasm(image.read(load_pc, setter_pc + 5 - load_pc), load_pc))
        equal((label_window[0].operands[1].mem.base, label_window[0].operands[1].mem.disp),
              (X86_REG_RBX, label[0]), "retranslation begins with the matching caption widget")
        equal(NAMES[string_pc], caption, "verified translated literal")
        if not any(ins.address == string_pc for ins in label_window):
            raise ValueError("caption literal is outside its widget translation")
        equal([ins.op_str for ins in label_window if ins.mnemonic == "call"],
              ["0x150f900", "0xdd6610"], "caption translation and setter")
        selected[caption] = dict(zero_based_row=row, readback=UI[offset], caption_ui=hex(label[0]),
                                 value_ui=hex(value[0]), edit_ui=hex(edit[0]),
                                 add_widget_rvas=[label[1], value[1], edit[1]],
                                 translate_widget_range=[hex(load_pc), hex(setter_pc)])
    return selected


def reference_events(sample, present, mode, soc_edit, mc_edit):
    sequence = []
    backend = "SmbusExecute" if mode == 1 else "register"
    page = 0
    words = [sample.soc_word, sample.mc_word]
    for rail, edit in enumerate((soc_edit, mc_edit)):
        if edit is not None:
            sequence.append(["apply", backend, "select", page, rail])
            page = rail
            words[rail] = edit * 32 // 125
            sequence.append(["apply", backend, "write-voltage", page, words[rail]])
    read_order = [(0, "read-voltage", words[0]), (0, "read-offset", sample.soc_offset_word)] if present else []
    for rail, field, data in [*read_order, (1, "read-voltage", words[1])]:
        sequence.append(["refresh", backend, "select", page, rail])
        page = rail
        sequence.append(["refresh", backend, field, page, data])
    return sequence


def selector_initialization(image):
    pc, end = 0x25d1f1, 0x25d1fa
    native = Replay()
    native.put(pc, image.read(pc, end - pc))
    native.cpu.reg_write(x86_const.UC_X86_REG_R12, PANEL)
    native.cpu.mem_write(PANEL + 0x54, b"\xaa" * 8)
    native.cpu.emu_start(pc, end, count=1)
    equal(native.cpu.reg_read(x86_const.UC_X86_REG_RIP), end, "single original selector initializer")
    boundary = bytes(native.cpu.mem_read(PANEL + 0x54, 8))
    equal(boundary, struct.pack("<II", 0x0b000b00, 0), "constructor writes zero to +0x58")
    return int.from_bytes(boundary[4:], "little")


def service_statuses(image):
    comparisons = []
    for method, pc, end, output in (("select", 0x232ddb, 0x232de1, "AL"),
                                    ("read-voltage", 0x232ab6, 0x232abd, "R12B"),
                                    ("write-voltage", 0x232c5b, 0x232c61, "AL")):
        for status in (0, 1, 5, 0x8000000000000001):
            native = Replay()
            native.put(pc, image.read(pc, end - pc))
            native.cpu.reg_write(x86_const.UC_X86_REG_RAX, status)
            native.cpu.emu_start(pc, end, count=2)
            equal(native.cpu.reg_read(x86_const.UC_X86_REG_RIP), end, "two original status instructions")
            got = native.cpu.reg_read(getattr(x86_const, "UC_X86_REG_" + output))
            equal(got, int(status == 0), "service success maps to wrapper boolean")
            comparisons.append(dict(operation=method, service_status=hex(status), wrapper_boolean=bool(got)))
    return comparisons


def study(image, vector_output=None):
    default = selector_initialization(image)
    status_rows = service_statuses(image)
    constructors = {(seen, es): Window(image, seen, default, es) for seen, es in itertools.product((False, True), repeat=2)}
    windows = {seen: constructors[seen, False] for seen in (False, True)}
    results = []
    examples = {}
    groups = {}

    def run(name, group, present, mode, sample, soc_edit=None, mc_edit=None, hold=None, example=False):
        native = windows[present].run(sample, mode, soc_edit, mc_edit, hold)
        expected = reference_events(sample, present, mode, soc_edit, mc_edit)
        if hold:
            stop = next(i for i, event in enumerate(expected) if event[0] == "refresh"
                        and (event[2], event[3]) == hold)
            equal(native["held"], expected[stop][:4], "paused before callback returns")
            expected = expected[:stop]
            equal(native["labels"], {k: "previous" for k in UI.values()}, "previous labels before publication")
            equal(native["sequence"], (["Applied!"] if soc_edit or mc_edit else []) + ["refresh", "clock1", "clock0"],
                  "clock setters precede the named callback")
        equal(native["typed_amd"], expected, "page, operation, backend and exact order")
        equal(native["final_voltage_words"],
              [sample.soc_word if soc_edit is None else soc_edit * 32 // 125,
               sample.mc_word if mc_edit is None else mc_edit * 32 // 125], "independent named pages")
        record = dict(case=name, present_6c=present, backend_selector=mode, input=asdict(sample),
                      edit_mv=[soc_edit, mc_edit], pause_before=hold, observed=native)
        entry = groups.setdefault(group, {"cases": 0, "typed_amd_callbacks_completed": 0,
                                          "typed_third_events": 0, "selected_label_setters": 0})
        entry["cases"] += 1
        entry["typed_amd_callbacks_completed"] += len(expected)
        entry["typed_third_events"] += len(native["typed_third"])
        entry["selected_label_setters"] += sum(v != "previous" for v in native["labels"].values())
        results.append(record)
        if example:
            examples[name] = record

    for seen, mode in itertools.product((False, True), (0, 1, 2, 0x101)):
        run(f"route-{int(seen)}-{mode}", "probe_and_exact_backend", seen, mode, Sample(),
            example=(seen and mode == 1) or (not seen and mode == 0))
    vddio = (0, 1, 0x00c8, 0xa0d3, 0xf201)
    misc = (0, 1, 0xfffe, 0xffff, 0xfff8)
    for i, (mode, soc, offset, mc) in enumerate(itertools.product(
            (0, 1), (0, 192, 193, 256, 588, 589, 600), (0, 1, 0xfffe, 0xffff), (233, 347))):
        sample = Sample(soc, offset, mc, vddio[i % len(vddio)], misc[(i // 2) % len(misc)])
        name = f"words-{mode}-{soc}-{offset}-{mc}"
        run(name, "independent_readback_words", True, mode, sample,
            example=mode == 1 and (soc, offset, mc) in ((192, 0xfffe, 233), (193, 1, 347),
                                                         (588, 1, 233), (589, 0xffff, 347)))
    for mode, mv, offset in itertools.product((0, 1), (750, 751, 2299, 2300), (0, 17)):
        run(f"absent-threshold-{mode}-{mv}-{offset}", "absent_parent_returns", False, mode,
            Sample(alternate_soc_mv=mv, alternate_offset_mv=offset))
    for mode, soc_edit, mc_edit in itertools.product((0, 1), (None, 950, 1001, 1249), (None, 1000, 1301)):
        if soc_edit is None and mc_edit is None:
            continue
        run(f"apply-{mode}-{soc_edit}-{mc_edit}", "ordinary_first_apply", True, mode, Sample(), soc_edit, mc_edit,
            example=(mode, soc_edit, mc_edit) in ((1, 1001, 1301), (0, None, 1000)))
    for mode in (0, 1):
        for field, page in (("read-voltage", 0), ("read-offset", 0), ("read-voltage", 1)):
            run(f"hold-{mode}-{field}-{page}", "typed_normal_prefix", True, mode, Sample(),
                hold=(field, page), example=(mode, field, page) == (1, "read-offset", 0))
        run(f"absent-hold-{mode}", "typed_normal_prefix", False, mode, Sample(), hold=("read-voltage", 1))
        run(f"apply-hold-{mode}", "typed_normal_prefix", True, mode, Sample(), 1001, 1301,
            hold=("read-voltage", 1), example=mode == 1)
    anchors = (0x9c71d7, 0x9c71dc, 0x9c71e5, 0x9c7272, 0x9c727c, 0x9c72db, 0x9c72e4,
               0x9c72f8, 0x25d1f1, 0x25e029, 0x25e09c, 0x3bf288, 0x3bf28d, 0x3ba22b, 0x3ba30a,
               0x9c64e7, 0x9c64f8, 0x9c6504, 0x9c6514, 0x9c6525, 0x9c6532, 0x9c654c, 0x9c6559,
               0x9c6d74, 0x9c6d80, 0x9c6d9b, 0x29de39, 0x29de52, 0x29de64, 0x29de6c,
               0x29e06e, 0x29e080, 0x29e08e, 0x29e096, 0x29e267, 0x29e278,
               0x235959, 0x23599b, 0x2359ad, 0x2359c9, 0x3ce22a, 0x3cd8a4, 0x3cddb0, 0x3cde57,
               0x3cde8d, 0x3cdf79, 0x3cdf8a, 0x3cd3dd, 0x3cd5c0, 0x3cd5d8, 0x3cd5f1,
               0x232c9b, 0x23291a, 0x232afc, 0x232dd4, 0x232aaf, 0x232c54,
               0x9c756e, 0x9c7fd0, 0x9c7778, 0x235546, 0x235554, 0x235929, 0x235937,
               0x9c7ea0, 0x9c7eee, 0x9c66fa, 0x9c6747, 0x9c682e, 0x9c6963, 0x9c69b0)
    dis = Cs(CS_ARCH_X86, CS_MODE_64)
    code = []
    for pc in sorted(set(anchors)):
        ins = next(dis.disasm(image.read(pc, 15), pc, count=1))
        code.append(dict(rva=hex(pc), bytes=ins.bytes.hex(), instruction=f"{ins.mnemonic} {ins.op_str}".rstrip()))
    literals = []
    for pc, label in sorted(NAMES.items()):
        target = lea_target(image, pc)
        equal(image.read(target, len(label) + 1), label.encode() + b"\0", "original Qt name or caption")
        literals.append(dict(rva=hex(pc), string_rva=hex(target), text=label))
    equal(len({r["case"] for r in results}), len(results), "unique replay case names")
    if vector_output:
        vector_output.write_bytes((json.dumps(results, separators=(",", ":"), sort_keys=True) + "\n").encode())
    return dict(
        schema="octool.r7.trx50.a.original.v1", platform="TRX50", track="A", baseline="ef0846966ca380b03d87546c1da618b506dde429",
        hardware_accessed=False,
        source=dict(module="OCPak_1506/octool-linux/octool", image_base="0x0", sha256=COMMON["ELF_SHA"],
                    spans=[dict(symbol=k, rva=hex(pc), size=n, sha256=digest(image.read(pc, n)))
                           for k, (pc, n) in sorted(FUNCTIONS.items(), key=lambda item: item[1])],
                    instruction_anchors=code, qt_strings=literals,
                    factor=dict(rva=hex(FACTOR), bytes=image.read(FACTOR, 8).hex(), mV_per_count=3.90625)),
        scope="Fallback tr5_mb on the pinned Linux image. The original selector, readers, first Apply and refresh consume named in-memory telemetry and ordinary voltage edits.",
        original_voltage_layout=original_layout_rows(image),
        findings={
            "source_selection": "Probe 0x6c gates an independent parent class 0x789 at 0x6c. The standalone vrm1928 always has AMD address 0x40, word mode and offset factor 3.90625. Presence selects standalone page 0 for VSOC/Soc Offset. Absence selects the first parent second-rail getters. Both routes read standalone page 1 for MC Volt.",
            "backend": "The original constructor store at 0x25d1f1 zeroes the +0x58 dword on both AMD objects. Across both ordinary and engineering-sample identity replies the complete constructor returns mode zero. The engineering-sample branch changes +0x90 to 2, distinct from +0x58. Exactly 1 at +0x58 selects RW_MMIO_AMD::SmbusExecute at 0x231a20. The page-byte write, voltage/offset word read and voltage word write carry operation IDs 5/6/7 and lengths 1/2/2. A zero service status gives wrapper success. Slots trust the supplied ordinary telemetry word.",
            "display": "The original voltage area has an MV caption. Each selected numeric readback is rendered in base 10 without a suffix. Voltage words scale by 125/32 mV/count and truncate toward zero. A high-bit offset uses the complement of its low 16 bits and negates before scaling; 0xffff gives 0, 0xfffe gives -3. The VSOC pair displays voltage with zero offset if voltage is 751..2299 or the decoded offset is zero. Otherwise it displays zero voltage and the decoded offset. MC Volt directly displays its independent page-1 word.",
            "third_controller": "The 0x789 wrapper forces the third device at 0x6c into CD mode. With the ordinary AMD zero GNR flag, VDDIO uses page 0, CD reply bytes 2:4, low 12 bits, zero maps to zero and other codes map to (code+49)*5 mV. Misc Offset instead reads page 1 word 0x23, uses the constructed 125/32 mV/count and the complement for negative raw values. Both reach their own Qt decimal setters without the VSOC suppression.",
            "apply": "The 0x6c-present first Apply reads lineEdit_2 (VSOC) and lineEdit_7 (MC Volt). Each nonempty normal edit writes trunc(mV*32/125) on its own page. The original 'Applied!' acknowledgement precedes refresh. The refreshed number is truncated again from the stored word; e.g. 1001 mV becomes word 256 and reads back 1000 mV. MC Volt is displayed directly even when the SoC pair suppresses its voltage.",
        },
        labels={k: dict(ui_offset=hex(off), caption=cap) for (off, k), cap in zip(UI.items(),
                ("VSOC", "VDDIO", "MC Volt", "Soc Offset", "Misc Offset"))},
        constructor_observations=[dict(probe_6c=seen, is_tr5_es=es, panel_and_standalone_mode=[default, default],
                                       panel_and_standalone_field_90=[2 if es else 255] * 2)
                                  for seen, es in sorted(constructors)],
        service_status_observations=status_rows, groups=groups, examples=examples,
        counts=dict(original_window_scenarios=len(results),
                    original_complete_slot_runs=len(results) - groups["typed_normal_prefix"]["cases"],
                    original_paused_slot_prefixes=groups["typed_normal_prefix"]["cases"],
                    original_panel_constructors=len(constructors),
                    nested_original_amd_constructors=sum(len(w.amd_objects) for w in constructors.values()),
                    original_selector_initializer=1,
                    original_status_tail_runs=len(status_rows), instruction_anchors=len(code),
                    verified_function_spans=len(FUNCTIONS), verified_qt_strings=len(literals),
                    selected_row_triplets=len(UI)),
        comparison_sha256=fingerprint(results),
        boundaries=[
            "No original executable process or driver was started. The service and register backend receive typed memory-only operations on the fixed 0x40 object. The original mode-one wrapper executes before and after the mocked service; the register path ends at its first taken body boundary and resumes the caller from that abstract completion.",
            "The sparse replay runs the original panel, AMD, parent and third-controller constructors. Qt setup, the AMD base-class initializer, constructor configuration containers, board-identity replies, unrelated parent initializers/address setting, other sensors, allocation, log2 and string formatting are bounded fixtures. The embedded and standalone AMD constructors both run through return with each ES reply. The selector store also executes once in isolation. The 6c-present readers, normal voltage conversions, controller choices, numeric arguments and downstream label destinations execute their original instructions.",
            "The five label setters are observed with simulated Qt objects. The two bounded positive decimal edit values are parsed at the Qt conversion boundary. Empty or individual edits are separately visited. The previous label state during an unreturned typed callback is a replay prefix, independent of hardware error semantics.",
            "Real-board activation of mode one, device identity, voltage calibration, transport timing and faults require operator evidence. The absent-route parent voltage and offset replies are fixture inputs. Third-controller data and the GNR flag are inputs on the AMD startup path. The third-controller voltage block is always four bytes. The main tr5_mb2 window and Windows PE have distinct ownership.",
        ])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", type=Path)
    parser.add_argument("--linux-zip", type=Path, default=ROOT / "dist/octool-linux.zip")
    parser.add_argument("--vectors", type=Path, help="also save the per-scenario original UI and typed results for comparison")
    action = parser.add_mutually_exclusive_group(required=True)
    action.add_argument("--output", type=Path)
    action.add_argument("--check", type=Path)
    args = parser.parse_args()
    if args.elf:
        image = Image(args.elf, COMMON["ELF_SHA"])
    else:
        with zipfile.ZipFile(args.linux_zip) as archive:
            image = Image(zipfile.Path(archive, "octool-linux/octool"), COMMON["ELF_SHA"])
    report = study(image, args.vectors)
    raw = (json.dumps(report, indent=2, ensure_ascii=False) + "\n").encode()
    if args.check:
        existing = args.check.read_bytes()
        if raw != existing:
            raise ValueError(f"generated/report SHA-256 mismatch: {digest(raw)} / {digest(existing)}")
    else:
        args.output.write_bytes(raw)
    print(json.dumps(report["counts"], sort_keys=True))
    print("SHA-256", digest(raw))


if __name__ == "__main__":
    main()

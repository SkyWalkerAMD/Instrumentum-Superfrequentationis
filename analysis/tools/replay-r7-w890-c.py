#!/usr/bin/env python3
"""Replay the W890 motherboard's four load-line readbacks and ordinary secondary Apply edits."""

import argparse
from collections import Counter
from contextlib import contextmanager
import hashlib
import json
from pathlib import Path
import runpy
import shutil
import struct
import tempfile
from zipfile import ZipFile

from capstone import Cs, CS_ARCH_X86, CS_MODE_64
from capstone.x86_const import X86_OP_MEM, X86_REG_RIP
from unicorn import UC_HOOK_CODE
from unicorn import x86_const as x86


TOOLS = Path(__file__).resolve().parent
ROOT = TOOLS.parents[1]
R4 = runpy.run_path(str(TOOLS / "check-r4-evidence.py"))
MODEL = runpy.run_path(str(TOOLS / "replay-board-w790.py"))
A6 = runpy.run_path(str(TOOLS / "replay-r6-w890-a.py"))
B6 = runpy.run_path(str(TOOLS / "replay-r6-w890-b.py"))
QT = runpy.run_path(str(TOOLS / "replay-tr5-qt-loadline-input.py"))
WIN_PARSER = runpy.run_path(str(TOOLS / "replay-r7-w790-a.py"))["WindowsQtUnsigned"]
DECIMAL = runpy.run_path(str(TOOLS / "replay-r7-w890-b.py"))
PANEL, UI, STACK, STOP, WIDGETS = (MODEL[k] for k in ("PANEL", "UI", "STACK", "STOP", "WIDGETS"))
MEMBERS = (0x30, 0x38, 0x38, 0x40)
CAPTIONS = ("VCore LL", "FIVRA LL", "FAON LL", "EHV LL")
LABELS = ("label_24", "label_25", "label_44", "label_45")
EDITS = ("lineEdit_12", "lineEdit_13", "lineEdit_20", "lineEdit_21")
LABEL_OFFSETS = (0x18, 0x20, 0x1b8, 0x1c0)
EDIT_OFFSETS = (0x268, 0x270, 0x1e8, 0x1f0)
OCP_EDITS = (0x278, 0x280, 0x1f8, 0x200)
PUBLISH = (7, 8, 11, 12)
FLOORS = (90, 75, 52, 50, 36, 21, 11)
GNR_FLOORS = (0xc86d, 0xc853, 0xc849, 0xc83d, 0xc831, 0xc820, 0xc811)
GNR_WORDS = (*GNR_FLOORS, 0xc800)
PAGE0_WORDS = (0xc8e0, 0xc8bb, 0xc88d, 0xc87e, 0xc85e, 0xc83f, 0xc826, 0xc802)
PAGE1_WORDS = (0xd040, 0xc86d, 0xc860, 0xc84d, 0xc83a, 0xc826, 0xc813, 0xc802)
A0_SLOPES = (1.75, 1.46, 1.1, .98, .73, .49, .3, .01)
ELF = dict(
    panel=0xa3e080, button=0xa3f9d0, gnr=0x1c7c641,
    getters=(0xa3e1cf, 0xa3e1dc, 0xa3e1e9, 0xa3e1f6),
    writers=(0xa3fa61, 0xa3faee, 0xa3fc95, 0xa3fd22),
    setters=(0xa3e418, 0xa3e45f, 0xa3e537, 0xa3e581),
    names=(0xa399f4, 0xa39a70, 0xa3b7df, 0xa3b86a, 0xa3c3f8, 0xa3c481, 0xa3bb1c, 0xa3bba5),
    vtables=(0x1c0e338, 0x1c0e688), ocp_final=0xa3e22a, notice=0xa3fec8, after_apply=0xa3ff14,
    spans={"panel": (0xa3e080, 2565), "button": (0xa3f9d0, 2042),
           "parent read page 0": (0x432770, 0x283), "parent read page 1": (0x3cc950, 0x135),
           "192c read": (0x3acdc0, 0x25a), "192c raw CD slope": (0x3c9470, 0x1f5),
           "1929 read page 0": (0x3cca90, 0x3ca), "1929 read page 1": (0x3cc580, 0x3ca),
           "parent write page 0": (0x431a10, 0x23e), "parent write page 1": (0x3c4870, 0x125),
           "192c write thunk": (0x3accd0, 13), "1929 write thunk": (0x3acd10, 13),
           "192c set level": (0x3ad5e0, 0x104), "192c write CD slope": (0x3c73c0, 0x16c),
           "1929 set page 0": (0x3af3a0, 0x102), "1929 set page 1": (0x3af290, 0x102),
           "gate close": (0x3acd20, 69), "gate restore": (0x3acd70, 72)},
    functions={"gate": 0x4b2950, "page": 0x3a4770, "read_word": 0x3a4250, "word": 0x3a4900,
               "block": 0x3a4e80, "read_block": 0x3a55f0, "allocate": 0x14c6b0, "free": 0x14a2a0,
               "assign": 0x3ae590, "edit": 0xddc6d0, "uint": 0x14317a0, "number": 0x1431cd0,
               "set": 0xdd6610, "ascii": 0x142ec90, "notice": 0xe97a60, "dialog": 0xe96ab0,
               "size": 0xd2d610, "destroy": 0xe93cd0, "byte": 0x3a4180, "voltage0": 0x3ce3a0,
               "voltage1": 0x3cc420, "ocp0": 0x3bff40, "ocp1": 0x3c0230},
    anchors=(0x432978, 0x4329b1, 0x3acdee, 0x3ace8d, 0x3aceae, 0x3aceb2, 0x3acec1,
             0x3acf42, 0x3acf4a, 0x3acf99, 0x3cc6de, 0x3cc6ee, 0x3cc707, 0x3cc713,
             0x3cc77a, 0x3cc7dd, 0x3ccbeb, 0x3ccc28, 0x3ad629, 0x3ad6d0, 0x3ad67d,
             0x3af2f1, 0x3af318, 0x3af401, 0x3af425, 0xa3fa05, 0xa3fa48, 0xa3fa57))
PE = dict(
    panel=0xd66680, button=0xd65c00, gnr=0x45280ac,
    getters=(0xd667b8, 0xd667c4, 0xd667d0, 0xd667dc),
    writers=(0xd65c6c, 0xd65cd3, 0xd65e08, 0xd65e6f),
    setters=(0xd6697c, 0xd669af, 0xd66a4b, 0xd66a81),
    names=(0xd67ab9, 0xd67b3b, 0xd698ca, 0xd69952, 0xd6a4ca, 0xd6a54e, 0xd69c05, 0xd69c8a),
    vtables=(0xfeed68, 0xfef0b0), ocp_final=0xd6680c, notice=0xd65fbe, after_apply=0xd65fdd,
    spans={"panel": (0xd66680, 0x59d), "button": (0xd65c00, 0x3ff),
           "parent read page 0": (0x437890, 0x843), "parent read page 1": (0x436760, 0x467),
           "192c read": (0x438930, 0x2f3), "192c raw CD slope": (0x435d20, 0x2c9),
           "1929 read page 0": (0x438530, 0x3f1), "1929 read page 1": (0x436e10, 0x3e3),
           "parent write page 0": (0x4481a0, 0x4ed), "parent write page 1": (0x446b50, 0x3e4),
           "write thunk": (0x448700, 9), "192c set level": (0x444780, 0x2c4),
           "192c write CD slope": (0x4460f0, 0x1f1), "1929 set page 0": (0x4446b0, 0xcc),
           "1929 set page 1": (0x4472e0, 0xcc), "gate close": (0x445000, 0x4f),
           "gate restore": (0x244350, 0x4f)},
    functions={"gate": 0x4d75e0, "page": 0x28e4f0, "read_word": 0x28df20, "word": 0x28e9d0,
               "block": 0x28e1d0, "read_block": 0x28d7c0, "allocate": 0xe51c2c, "free": 0xe51c68,
               "cookie": 0xe52030, "byte": 0x28db10, "voltage0": 0x43da80, "voltage1": 0x43c380,
               "ocp0": 0x438ea0, "ocp1": 0x439550, "probe": 0x28edd0},
    imports={"edit": 0xf89a98, "uint": 0xf876f8, "number": 0xf87718, "set": 0xf8a178,
             "ascii": 0xf879e0, "notice": 0xf89938, "dialog": 0xf89948, "qsize": 0xf876f0,
             "size": 0xf89998, "destroy": 0xf89940, "qdestroy": 0xf87a10},
    anchors=(0xd659c0, 0xd659e1, 0xd65a02, 0xd65a35, 0xd65a46, 0x437be7, 0x437fcc, 0x436ba1,
             0x43893a, 0x438967, 0x43896f, 0x438a52, 0x438a80, 0x438b4c, 0x438b56, 0x438b61,
             0x4385d5, 0x436eb5, 0x4387a7, 0x437087, 0x4447b3, 0x4447dd, 0x44473d,
             0x447387, 0xd65c24, 0xd65c51, 0xd65c61))


def digest(data):
    return hashlib.sha256(data).hexdigest()


def encoded(data):
    return json.dumps(data, sort_keys=True, separators=(",", ":")).encode()


def ptr(value):
    return struct.pack("<Q", value)


def level(word, floors):
    return next((i for i, low in enumerate(floors, 1) if word >= low), 8)


def elf_objects(image, alternate):
    w = A6["w890"]
    fixture = w.instruction_fixture(image.read, A6["probe"]["SPANS"])
    machine = A6["Constructor"](fixture, image.read, 0x40 if alternate else 0xe1, (0x99, 0x98))
    assert machine.run("motherboard_construct_targets", instruction_limit=32000)["outcome"] == "motherboard-refresh-entry"
    return {m: bytes(machine.uc.mem_read(machine.u64(machine.u64(machine.output + m) + 8),
                                         0x210 if m == 0x30 else 0x258)) for m in (0x30, 0x38, 0x40, 0x48)}


class Board:
    """One original window on a private Unicorn, with fixed Qt and four-byte controller callbacks."""
    def __init__(self, image, spec, parser, formatter):
        self.image, self.s, self.parser, self.formatter = image, spec, parser, formatter
        self.parsed = {}
        self.pe, self.base = bool(image.base), image.base
        self.m = MODEL["Replay"]()
        self.uc = self.m.cpu
        self.ip = {}
        self.md = Cs(CS_ARCH_X86, CS_MODE_64)
        self.md.detail = True
        spans = dict(spec["spans"])
        if self.pe:
            spans.update({"board constructors": (0xd659b1, 0xa5), "parent set address": (0x4450d0, 5),
                          "derived address dispatch": (0x4437a0, 0x161)})
            for va, size in B6["PE_CTORS"].items():
                if va != 0xd6c23c:
                    spans[f"controller constructor/address {va:x}"] = (va, size)
        self.spans = spans
        for name, (rva, size) in spans.items():
            code = image.read(rva, size)
            self.m.put(self.base + rva, code)
            self.uc.hook_add(UC_HOOK_CODE, self.visit, name, begin=self.base + rva, end=self.base + rva + size - 1)
            # Constants and tables referenced by the selected spans. Code execution stays within mapped functions.
            for ins in self.md.disasm(code, rva):
                for op in ins.operands:
                    if op.type != X86_OP_MEM or op.mem.base != X86_REG_RIP:
                        continue
                    target = ins.address + ins.size + op.mem.disp
                    if (0xf00000 if self.pe else 0x1450000) <= target < (0x4400000 if self.pe else 0x1c7c000):
                        if ins.mnemonic not in ("call", "jmp"):
                            self.m.put(self.base + target, image.read(target, 64))
        for tab in spec["vtables"]:
            self.m.put(self.base + tab, image.read(tab, 0x338))
        if self.pe:
            self.m.put(self.base + 0x4520ab8, image.read(0x4520ab8, 8))
        for role, address in spec["functions"].items():
            self.install(self.base + address, role)
        for n, (role, iat) in enumerate(spec.get("imports", {}).items()):
            target = 0x60700000 + 16 * n
            self.m.put(self.base + iat, ptr(target))
            self.install(target, role)
        self.m.put(PANEL + 0x50, ptr(UI))
        for off in range(0, 0x290, 8):
            self.m.put(UI + off, ptr(WIDGETS + off))
        self.coverage = {k: Counter() for k in spans}

    def install(self, addr, role):
        self.ip[addr] = role
        self.m.hook(addr, self.callback)

    def reg(self, name, value=None):
        register = getattr(x86, "UC_X86_REG_" + name.upper())
        if value is None:
            return self.uc.reg_read(register)
        self.uc.reg_write(register, value)

    def u64(self, addr):
        return struct.unpack("<Q", self.uc.mem_read(addr, 8))[0]

    def alloc(self, size):
        assert 0 < size <= 0x300
        address = self.heap
        self.heap += (size + 15) & ~15
        assert self.heap < 0x606f0000
        self.m.put(address, bytes(size))
        return address

    def string(self, text):
        p = self.alloc(8)
        self.m.put(p, struct.pack("<ii", -1, len(text.encode("utf-16le")) // 2))
        self.text[p] = text
        return p

    def stop(self, why):
        self.stopped = why
        self.uc.emu_stop()

    def site(self, size=5):
        return self.u64(self.reg("rsp")) - self.base - size

    def visit(self, _cpu, addr, _size, name):
        pc = addr - self.base
        self.coverage[name][pc] += 1
        if self.constructing:
            return
        if pc in self.s["getters"]:
            self.row = self.s["getters"].index(pc)
            self.phase = "read"
            owner = self.reg("rcx" if self.pe else "rdi")
            assert owner == self.parents[MEMBERS[self.row]]
            self.getter_calls.append(self.row)
        elif pc in self.s["writers"]:
            self.row = self.s["writers"].index(pc)
            self.phase = "apply"
            owner, value = (self.reg(k) for k in (("rcx", "edx") if self.pe else ("rdi", "esi")))
            assert owner == self.parents[MEMBERS[self.row]] and 1 <= value <= 8
            self.requests.append([self.row, value])
        elif pc - 5 in self.s["getters"]:
            self.returns.append(self.reg("eax"))
        elif pc in ((0x435ea8, 0x436faf, 0x4386cf) if self.pe else (0x3c95d2, 0x3cc71f, 0x3ccc2c)):
            bits = self.reg("xmm6" if self.pe else "xmm0") & 0xffffffffffffffff
            self.scaled.append([self.row, struct.unpack("<d", ptr(bits))[0]])
        elif pc == self.s["panel"]:
            self.refresh_started = True
            assert self.case["action"] == "refresh" or self.message == ["Write", "Applied!"]

    def controller(self, alternate):
        self.constructing = True
        self.heap = 0x60600000
        self.probe = alternate
        self.selected = {}
        self.m.put(self.base + self.s["gnr"], bytes(4))
        if self.pe:
            self.reg("rbx", PANEL)
            self.reg("rsp", STACK + 0xb80)
            self.uc.emu_start(self.base + 0xd659b1, self.base + 0xd65a56, count=24000)
            assert self.reg("rip") == self.base + 0xd65a56
            images = {}
            for m in (0x30, 0x38, 0x40, 0x48):
                parent = self.u64(PANEL + m)
                assert struct.unpack("<I", self.uc.mem_read(parent + 4, 4))[0] == (0x781 if m == 0x30 else 0x789)
                images[m] = bytes(self.uc.mem_read(self.u64(parent + 8), 0x210 if m == 0x30 else 0x260))
        else:
            images = elf_objects(self.image, alternate)
        off = 0x210 if self.pe else 0x209
        addresses = (0xa0, 0xb0 if alternate else 0xa4, 0xb4 if alternate else 0xa8, 0xac)
        for (member, blob), address in zip(images.items(), addresses, strict=True):
            table = self.s["vtables"][member != 0x30]
            assert struct.unpack_from("<Q", blob)[0] == self.base + table
            if member == 0x30:
                assert blob[8] == address and blob[0x208] == 0
            else:
                assert blob[off:off + 2] == bytes((1, address))
        self.constructing = False
        return images

    def callback(self, _cpu, addr, _size, _data):
        role = self.ip[addr]
        a, b, c, d = (self.reg(k) for k in (("rcx", "rdx", "r8", "r9") if self.pe else ("rdi", "rsi", "rdx", "rcx")))
        if role == "allocate":
            self.reg("rax", self.alloc(a))
        elif role == "cookie":
            assert a == self.u64(self.base + 0x4520ab8)
        elif role in ("free", "destroy", "qdestroy", "dialog", "size"):
            pass
        elif role == "qsize":
            self.reg("rax", a)
        elif self.constructing:
            if role == "gate":
                assert (b & 255, c & 255, d & 255) in ((0, 4, 0), (0, 4, 2))
            elif role == "page":
                assert b & 255 == 0
                self.selected[a & 255] = c & 255
            elif role == "byte":
                assert b & 255 == 0x20
                self.reg("eax", {(0x80, 0): 0xf8, (0x6c, 0): 0x99, (0x6c, 1): 0x98}[a & 255, self.selected[a & 255]])
            elif role == "probe":
                assert a & 255 == 0xb4
                self.reg("eax", int(self.probe))
            else:
                raise ValueError(f"Unexpected constructor callback {role}")
        elif role in ("byte", "voltage0", "voltage1", "ocp0", "ocp1"):
            self.unrelated.append(role)
            if self.site() == self.s["ocp_final"] and self.case.get("cut_ocp"):
                self.stop("before-final-OCP-return")
            else:
                self.reg("eax", 100 + len(self.unrelated))
        elif role == "edit":
            dest, obj = (b, a) if self.pe else (a, b)
            off = obj - WIDGETS
            assert off in (*EDIT_OFFSETS, *OCP_EDITS)
            reads = self.edit_getters.count(off)
            self.edit_getters.append(off)
            values = self.case.get("second_edits", self.case["edits"]) if reads else self.case["edits"]
            value = values[EDIT_OFFSETS.index(off)] if off in EDIT_OFFSETS else ""
            self.m.put(dest, ptr(self.string(value)))
            self.reg("rax", dest)
        elif role == "uint":
            assert b == 0 and c == 10
            text = self.text[self.u64(a)]
            if text not in self.parsed:
                self.parsed[text] = self.parser.convert(text)
            value = self.parsed[text]
            assert 1 <= value <= 8
            self.reg("eax", value)
        elif role == "ascii":
            self.reg("rax", self.string(self.image.read(a - self.base, b).decode("ascii")))
        elif role == "notice":
            assert self.site(6 if self.pe else 5) == self.s["notice"]
            self.message = [self.text[self.u64(b)], self.text[self.u64(c)]]
            self.reg("eax", 0x400)
        elif role == "number":
            assert c == 10 and len(self.returns) == 4 and len(self.unrelated) == 15
            val = b & 0xffffffff
            text = self.formatter.format(val) if 1 <= val <= 8 else str(val)
            self.m.put(a, ptr(self.string(text)))
            self.reg("rax", a)
        elif role == "set":
            if self.case.get("cut_after_setters") == self.qt_count:
                self.stop("before-next-setter")
                return
            off = a - WIDGETS
            self.qt_count += 1
            if off in LABEL_OFFSETS:
                i = LABEL_OFFSETS.index(off)
                assert self.site(6 if self.pe else 5) == self.s["setters"][i] and self.qt_count == PUBLISH[i]
                self.visible[i] = self.text[self.u64(b)]
        elif role == "assign":
            assert c - b == 4 and self.u64(a + 8) - self.u64(a) == 4
            self.m.put(self.u64(a), bytes(self.uc.mem_read(b, 4)))
        else:
            self.transfer(role, a, b, c, d)

    def transfer(self, role, a, b, c, d):
        row = self.row
        assert row is not None
        address = self.address[row]
        if role == "gate":
            assert (b & 255, c & 255) == (0, 4) and d & 255 in (0, 2)
            self.gate = d & 255
            op = ["gate", self.gate]
        elif role == "page":
            assert self.gate == 0 and (a & 255, b & 255) == (address, 0)
            self.selected[address] = c & 255
            op = ["page", address, c & 255]
        elif role in ("read_block", "read_word", "word", "block"):
            assert self.gate == 0 and self.selected[address] == (1 if row == 1 else 0)
            if role == "read_block":
                assert (b & 255, c & 255, d & 255) == (address, 0xcd, 4)
                code = self.case["raw"][row]
                head = self.case["headers"][row]
                data = struct.pack("<HH", head, code)
                buffer = self.alloc(4)
                self.m.put(buffer, data)
                self.m.put(a, struct.pack("<3Q", buffer, buffer + 4, buffer + 4))
                self.reg("rax", a)
                op = [role, address, 0xcd, data.hex()]
            elif role == "block":
                assert (a & 255, b & 255, d & 255) == (address, 0xcd, 4)
                start = self.u64(c)
                assert self.u64(c + 8) - start == 4
                op = [role, address, 0xcd, bytes(self.uc.mem_read(start, 4)).hex()]
            else:
                assert (a & 255, b & 255) == (address, 0x28)
                word = self.case["word28"] if role == "read_word" else c & 0xffff
                if role == "read_word":
                    self.reg("eax", word)
                op = [role, address, 0x28, word]
        else:
            raise ValueError(f"Unexpected callback {role}")
        self.transfers.append([self.phase, row, *op])

    def run(self, case, images):
        self.case, self.stopped, self.row, self.phase = case, None, None, None
        self.heap, self.gate = 0x60640000, 2
        self.requests, self.getter_calls, self.returns, self.transfers, self.edit_getters, self.scaled = [], [], [], [], [], []
        self.text, self.parents, self.selected, self.unrelated = {}, {}, {}, []
        self.qt_count, self.refresh_started, self.message = 0, False, []
        self.visible = list(case.get("prior", ["prior-" + s for s in LABELS]))
        self.address = (0xa0, 0xb0 if case["alternate"] else 0xa4, 0xb0 if case["alternate"] else 0xa4,
                        0xb4 if case["alternate"] else 0xa8)
        for member, blob in images.items():
            parent, chip = self.alloc(16), self.alloc(len(blob))
            self.parents[member] = parent
            self.m.put(PANEL + member, ptr(parent))
            self.m.put(parent + 4, struct.pack("<I", 0x781 if member == 0x30 else 0x789))
            self.m.put(parent + 8, ptr(chip))
            self.m.put(chip, blob)
        self.m.put(self.base + self.s["gnr"], struct.pack("<I", int(case["gnr"])))
        start = self.s["button" if case["action"] == "apply" else "panel"]
        self.reg("rcx" if self.pe else "rdi", PANEL)
        self.reg("rsp", STACK + 0xfc8)
        self.m.put(STACK + 0xfc8, ptr(STOP))
        self.uc.emu_start(self.base + start, STOP, count=48000)
        assert self.stopped or self.reg("rip") == STOP, hex(self.reg("rip"))
        return dict(getter_order=self.getter_calls, returns=self.returns, setters=self.qt_count, displayed=self.visible,
                    notice=self.message, requested=self.requests, exchanges=self.transfers, scaled=self.scaled,
                    edit_getters=[hex(a) for a in self.edit_getters], boundary=self.stopped or "returned")


def verify(case, got, previous):
    """Compare every observed fixed transfer, read level, scaled intermediate, and Qt boundary."""
    alternate, gnr = case["alternate"], case["gnr"]
    first, second = (0xb0, 0xb4) if alternate else (0xa4, 0xa8)
    addresses = (0xa0, first, first, second)
    transfers, calls, reads, scaled, texts = [], [], [], [], []

    def append(phase, row, *items):
        transfers.extend([phase, row, *event] for event in items)

    def select(row):
        return ["page", addresses[row], int(row == 1)]

    if case["action"] == "apply":
        entries = dict(zip(EDIT_OFFSETS, range(4)))
        for off in (*EDIT_OFFSETS[:2], *OCP_EDITS[:2], *EDIT_OFFSETS[2:], *OCP_EDITS[2:]):
            texts.append(hex(off))
            if off not in entries or not case["edits"][entries[off]]:
                continue
            row = entries[off]
            texts.append(hex(off))
            value = int(case.get("second_edits", case["edits"])[row])
            calls.append([row, value])
            address = addresses[row]
            append("apply", row, ["gate", 0], select(row))
            if row == 0 and not gnr:
                code = int(A0_SLOPES[value - 1] * 256 / 5)
                append("apply", row, ["block", address, 0xcd, struct.pack("<BBH", 1, 7, code).hex()],
                       ["block", address, 0xcd, "00000000"])
            else:
                words = (GNR_WORDS, PAGE1_WORDS, PAGE0_WORDS, PAGE0_WORDS)[row]
                append("apply", row, ["word", address, 0x28, words[value - 1]])
            append("apply", row, ["gate", 2])

    for i, (address, raw, header) in enumerate(zip(addresses, case["raw"], case["headers"], strict=True)):
        is_word = i == 0 and gnr
        append("read", i, ["gate", 0], select(i))
        if is_word:
            value = level(case["word28"], GNR_FLOORS)
            append("read", i, ["read_word", address, 0x28, case["word28"]], ["gate", 2])
        else:
            slope = min(19.98, raw * 5 / 256)
            scaled.append([i, slope])
            value = level(raw, FLOORS)
            append("read", i, ["block", address, 0xcd, "00070000"],
                   ["read_block", address, 0xcd, struct.pack("<HH", header, raw).hex()],
                   ["block", address, 0xcd, "00000000"], ["gate", 2])
            if i == 0 and value == 8:
                append("read", i, ["gate", 0], select(i), ["read_word", address, 0x28, case["word28"]])
                if case["word28"] == 0xd013:
                    append("read", i, ["gate", 2])
                    value = 7
        reads.append(value)
    nset = 0 if case.get("cut_ocp") else case.get("cut_after_setters", 19)
    state = [str(new) if ordinal <= nset else old for new, old, ordinal in zip(reads, previous, PUBLISH)]
    boundary = "before-final-OCP-return" if case.get("cut_ocp") else (
        "before-next-setter" if "cut_after_setters" in case else "returned")
    expected = dict(getter_order=list(range(4)), returns=reads, setters=nset, displayed=state, scaled=scaled,
                    notice=["Write", "Applied!"] if case["action"] == "apply" else [], requested=calls,
                    exchanges=transfers, edit_getters=texts, boundary=boundary)
    for field, wanted in expected.items():
        assert got[field] == wanted, (case["name"], field, got[field], wanted)


def sample(name, **changes):
    case = dict(name=name, action="refresh", alternate=False, gnr=True,
                raw=[10, 75, 52, 36], headers=[0x7731, 0x1503, 0xbb24, 0xe601],
                word28=0xc83d, edits=["", "", "", ""])
    case.update(changes)
    return case


def cases():
    # Each of the four CD paths sees every boundary on both sides. Include high bits and cap transitions.
    raw_domain = sorted({0, 1, 255, 256, 1022, 1023, 1024, 0x1000, 0x8000, 0xffff,
                         *(v + delta for v in FLOORS for delta in (-1, 0, 1))})
    for i, val in enumerate(raw_domain):
        yield sample(f"cd-boundary-{val}", gnr=False, alternate=bool(i & 1),
                     raw=[raw_domain[(i + j * 5) % len(raw_domain)] for j in range(4)])
    for i, v in enumerate(sorted({0, 0xffff, *(v + d for v in GNR_FLOORS for d in (-1, 0, 1))})):
        yield sample(f"a0-word-boundary-{v}", word28=v, alternate=bool(i & 1))
    for i, extra in enumerate((0xd012, 0xd013, 0xd014)):
        yield sample(f"a0-low-secondary-word-{extra:x}", gnr=False, raw=[i * 5, 89, 49, 20], word28=extra)
    for r in (False, True):
        for alternate in (False, True):
            yield sample(f"changed-CD-reply-headers-{int(r)}-{int(alternate)}", gnr=r, alternate=alternate,
                         raw=[11, 89, 74, 10], headers=[0, 0, 0, 0])
            yield sample(f"complement-CD-reply-headers-{int(r)}-{int(alternate)}", gnr=r, alternate=alternate,
                         raw=[11, 89, 74, 10], headers=[0xffff, 0xffff, 0xffff, 0xffff])
    for mask in range(16):
        yield sample(f"four-edit-mask-{mask}", action="apply", gnr=bool(mask & 1), alternate=bool(mask & 2),
                     edits=[str(i + 2) if mask & (1 << i) else "" for i in range(4)])
    for i in range(8):
        for gnr in (False, True):
            for alternate in (False, True):
                edits = [str((i + k) % 8 + 1) for k in range(4)]
                yield sample(f"all-levels-{i + 1}-{int(gnr)}-{int(alternate)}", action="apply",
                             alternate=alternate, gnr=gnr, edits=edits)
        # An explicit simulated independent CD observation equal to the earlier encoding, including A0 quantization.
        code = int(A0_SLOPES[i] * 256 / 5)
        yield sample(f"a0-encoded-value-observed-{i + 1}", action="apply", gnr=False,
                     raw=[code, 90, 50, 21], edits=[str(i + 1), "", "", ""])
    yield sample("second-edit-reads", action="apply", alternate=True, gnr=False,
                 edits=["1", "2", "3", "4"], second_edits=["  +08 ", "07", "+6", "00005"])
    for action in ("refresh", "apply"):
        yield sample(f"{action}-stops-at-final-ocp", action=action, alternate=True, gnr=False,
                     edits=["1", "2", "3", "4"], cut_ocp=True)
        for n in (0, 6, 7, 8, 9, 10, 11, 12, 18):
            yield sample(f"{action}-after-setter-{n}", action=action, alternate=True, gnr=False,
                         edits=["1", "2", "3", "4"], cut_after_setters=n)


def source_rows(image, machine):
    md = machine.md
    spec = machine.s
    pcs = {*spec["getters"], *spec["setters"], *spec["writers"], *spec["anchors"],
           spec["button"], spec["panel"], spec["notice"], spec["ocp_final"], spec["after_apply"]}
    ui_ops = {}
    start_name, start_caption = (0xd67820, 0xd66c20) if machine.pe else (0xa39770, 0xa382f0)
    for start, end in ((start_name, max(spec["names"]) + 24), (start_caption, start_name)):
        ui_ops.update({ins.address: ins for ins in md.disasm(image.read(start, end - start), start)})
    def at(pc):
        return next(md.disasm(image.read(pc, 15), pc, count=1))
    def literal(pc, expected):
        op = at(pc)
        assert op.mnemonic == "lea" and op.operands[1].mem.base == X86_REG_RIP
        rva = pc + op.size + op.operands[1].mem.disp
        assert image.read(rva, len(expected) + 1) == expected.encode("ascii") + b"\0"
        return rva

    names = {}
    for name, off, pc in zip((*LABELS, *EDITS), (*LABEL_OFFSETS, *EDIT_OFFSETS), spec["names"], strict=True):
        # setupUi first stores the new QObject, then creates its Qt objectName.
        window = ((k, ui_ops[k]) for k in range(pc - 18, pc) if k in ui_ops)
        stores = [k for k, op in window if op.mnemonic == "mov" and len(op.operands) == 2
                  and op.operands[0].type == X86_OP_MEM and op.operands[0].mem.disp == off
                  and op.reg_name(op.operands[0].mem.base) == ("r14" if machine.pe else "rbx")
                  and op.operands[0].size == 8]
        assert len(stores) == 1, (name, stores)
        names[name] = dict(offset=hex(off), store_rva=hex(stores[0]), name_reference=hex(pc),
                           literal_rva=hex(literal(pc, name)))
        pcs.update([pc, stores[0]])
    caption_refs = ((0xd66c82, 0xd66cc1, 0xd674b9, 0xd674fb) if machine.pe else
                    (0xa3837e, 0xa383ca, 0xa38d5c, 0xa38da5))
    for i, (pc, cap) in enumerate(zip(caption_refs, CAPTIONS)):
        names[LABELS[i]]["caption"] = cap
        names[LABELS[i]]["caption_reference"] = hex(pc)
        names[LABELS[i]]["caption_literal_rva"] = hex(literal(pc, cap))
        stores = [k for k in range(pc-26, pc) if k in ui_ops and (op := ui_ops[k]).mnemonic == "mov"
                  and len(op.operands) == 2 and op.operands[1].type == X86_OP_MEM
                  and op.operands[1].mem.disp == LABEL_OFFSETS[i] and op.operands[1].size == 8
                  and op.reg_name(op.operands[1].mem.base) == ("rdi" if machine.pe else "rbx")]
        assert len(stores) == 1, (cap, stores)
        names[LABELS[i]]["caption_receiver_load"] = hex(stores[0])
        pcs.update([pc, stores[0]])
    marks = []
    for pc in sorted(pcs):
        ins = at(pc)
        marks.append(dict(rva=hex(pc), bytes=ins.bytes.hex(), instruction=f"{ins.mnemonic} {ins.op_str}".rstrip()))
    functions = []
    for name, (start, size) in machine.spans.items():
        dyn = machine.coverage[name]
        assert dyn and all(start <= p < start + size for p in dyn), name
        functions.append(dict(name=name, rva=hex(start), size=size, sha256=digest(image.read(start, size)),
                              distinct_executed_instructions=len(dyn), executed_instructions=sum(dyn.values())))
    return dict(sha256=digest(image.data), image_base=hex(image.base), instructions=marks, spans=functions,
                widgets=names, getter_calls=[hex(v) for v in spec["getters"]], setter_calls=[hex(v) for v in spec["setters"]],
                writer_calls=[hex(v) for v in spec["writers"]], final_ocp_call=hex(spec["ocp_final"]),
                notice_call=hex(spec["notice"]), secondary_refresh_call=hex(spec["after_apply"]))


def qt_imports(image):
    import pefile
    with pefile.PE(data=image.data, fast_load=True) as pe:
        pe.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_IMPORT"]])
        imports = {imp.address - image.base: (mod.dll.decode(), imp.name.decode() if imp.name else None)
                   for mod in pe.DIRECTORY_ENTRY_IMPORT for imp in mod.imports}
    expected = {"uint": ("Qt5Core.dll", "?toUInt@QString@@QEBAIPEA_NH@Z"),
                "number": ("Qt5Core.dll", "?number@QString@@SA?AV1@HH@Z"),
                "edit": ("Qt5Widgets.dll", "?text@QLineEdit@@QEBA?AVQString@@XZ"),
                "set": ("Qt5Widgets.dll", "?setText@QLabel@@QEAAXAEBVQString@@@Z")}
    result = {}
    for role, (dll, symbol) in expected.items():
        iat = PE["imports"][role]
        assert imports[iat] == (dll, symbol)
        result[role] = dict(iat=hex(iat), dll=dll, symbol=symbol)
    return result


@contextmanager
def elf_path(args):
    if args.elf:
        yield args.elf
        return
    folder = args.scratch or ROOT / ".tmp-codex/r7-21_c_w890/tmp"
    folder.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=folder) as temp:
        target = Path(temp) / "octool.elf"
        with ZipFile(args.linux_zip) as archive, archive.open("octool-linux/octool") as src, target.open("wb") as dest:
            shutil.copyfileobj(src, dest)
        yield target


def build(args):
    if not __debug__:
        raise RuntimeError("Enable Python assertions to run the original comparisons")
    with elf_path(args) as path:
        sources = [R4["Source"]("elf", path.read_bytes()), R4["Source"]("windows", args.windows.read_bytes())]
        qt_path = args.qt_core or args.windows.with_name("Qt5Core.dll")
        machines = [Board(sources[0], ELF, QT["OriginalQt"](path), DECIMAL["ElfDecimalNumber"](path)),
                    Board(sources[1], PE, WIN_PARSER(qt_path), DECIMAL["PeDecimalNumber"](qt_path))]
        objects = [{alt: m.controller(alt) for alt in (False, True)} for m in machines]
        counts, ledger, witnesses = Counter(), [], []
        prior = ["prior-" + name for name in LABELS]
        def run(case, include=False):
            wanted_prior = case.get("prior", prior)
            runs = [m.run(case, images[case["alternate"]]) for m, images in zip(machines, objects)]
            for v in runs:
                verify(case, v, wanted_prior)
            assert runs[0] == runs[1], case["name"]
            row = runs[0]
            counts["distinct_scenario_inputs"] += 1
            counts[case["action"] + "_entries"] += 2
            counts["panel_refresh_invocations"] += 2
            counts["bounded_observation_stops"] += 2 * (row["boundary"] != "returned")
            counts["completed_panels"] += 2 * (row["boundary"] == "returned")
            counts["nested_loadline_getters"] += 2 * len(row["returns"])
            counts["ordinary_level_writer_invocations"] += 2 * len(row["requested"])
            counts["controller_boundary_exchanges"] += 2 * len(row["exchanges"])
            counts["checked_mapped_qt_labels"] += 2 * sum(p <= row["setters"] for p in PUBLISH)
            counts["scaled_CD_intermediates"] += 2 * len(row["scaled"])
            counts["model_result_fields_compared"] += 2 * len(row)
            ledger.append(dict(input=case, observations_sha256=digest(encoded(row))))
            if include:
                witnesses.append(dict(input=case, observed=row))
            return row
        for case in cases():
            run(case, include=case["name"] in ("a0-low-secondary-word-d012", "a0-low-secondary-word-d013",
                "a0-word-boundary-51309", "all-levels-1-1-1", "second-edit-reads", "apply-stops-at-final-ocp",
                "a0-encoded-value-observed-1", "a0-encoded-value-observed-2"))
        chain1 = run(sample("chain-first", alternate=True, raw=[1, 11, 36, 90], word28=0xc820))
        chain2 = run(sample("chain-second-final-ocp-cut", gnr=False, raw=[55, 1, 89, 65535],
                            word28=0xd013, cut_ocp=True, prior=chain1["displayed"]))
        chain3 = run(sample("chain-third-two-LL-setters", gnr=False, raw=[55, 1, 89, 65535],
                            word28=0xd013, cut_after_setters=8, prior=chain2["displayed"]))
        assert chain1["displayed"] == chain2["displayed"] and chain3["displayed"][:2] != chain2["displayed"][:2]
        src = {image.name: source_rows(image, m) for image, m in zip(sources, machines)}
        assert machines[0].parsed == machines[1].parsed
        assert machines[0].formatter.rendered == machines[1].formatter.rendered == {v: str(v) for v in range(1, 9)}
        qt_s = machines[1].formatter.image
        qt_evidence = dict(sha256=digest(qt_s.data), image_base=hex(qt_s.base), tool_exe_imports=qt_imports(sources[1]),
                           uint_export=dict(rva="0xb68a0", entry_bytes=machines[1].parser.entry_bytes),
                           decimal_export=dict(rva=hex(machines[1].formatter.rva),
                                               size=machines[1].formatter.size,
                                               sha256=digest(qt_s.read(machines[1].formatter.rva, machines[1].formatter.size))))
        counts["native_target_constructor_sequences"] = sum(map(len, objects))
        counts["distinct_original_Qt_uint_conversions"] = sum(len(m.parsed) for m in machines)
        counts["distinct_original_Qt_level_formatters"] = sum(len(m.formatter.rendered) for m in machines)
        counts["original_replays"] = sum(counts[name] for name in ("refresh_entries", "apply_entries",
            "native_target_constructor_sequences", "distinct_original_Qt_uint_conversions", "distinct_original_Qt_level_formatters"))
        counts["original_instructions_in_reported_spans"] = sum(f["executed_instructions"] for source in src.values() for f in source["spans"])
        counts["source_function_spans"] = sum(len(s["spans"]) for s in src.values())
        counts["source_instruction_windows"] = sum(len(s["instructions"]) for s in src.values())
        return dict(schema="octool.r7.w890-c.original.v1", platform="W890", track="C", baseline="ef08469",
                    hardware_accessed=False, counts=dict(counts), sources=src, windows_qt=qt_evidence, rows=[
                        dict(caption=cap, label=label, edit=edit, parent_member=hex(owner), page=int(i == 1),
                             getter_ordinal=12+i, setter_ordinal=pub) for i, (cap, label, edit, owner, pub)
                        in enumerate(zip(CAPTIONS, LABELS, EDITS, MEMBERS, PUBLISH))],
                    readback=dict(cd_word="unsigned little-endian reply bytes 2 and 3; two header bytes ignored",
                        slope="min(19.98, raw * 5 / 256), in binary64; intermediate is verified in both images",
                        strict_slope_thresholds=[1.74,1.45,1,.97,.7,.4,.2], cd_inclusive_floors=list(FLOORS),
                        a0_gnr_word28_inclusive_floors=list(GNR_FLOORS), a0_non_gnr_low_raw_max=10,
                        a0_non_gnr_secondary="With constructed byte +208 zero, an ordinary CD level 8 checks word 28 on page zero. D013 yields 7 and restores the gate. Another word yields 8, with no gate restore in this extra getter tail. The next row closes the gate normally.",
                        publish="All five EC byte results, six voltage getters, four load-line getters and four OCP getters precede the first Qt setter. Read levels are independent of any requested Apply values."),
                    ordinary_apply=dict(range=[1,8], page0_words=list(PAGE0_WORDS), page1_words=list(PAGE1_WORDS),
                        a0_gnr_words=list(GNR_WORDS), a0_non_gnr_requested_slopes=list(A0_SLOPES),
                        a0_non_gnr_cd_words=[int(x * 256 / 5) for x in A0_SLOPES],
                        behavior="Empty edit skips. A nonempty first read triggers a second QLineEdit::text and QString::toUInt(nullptr,10) on that second text. The four OCP edits are blank in this capture. The modal Write / Applied! boundary precedes the same independent refresh.",
                        qt_uint_inputs=machines[0].parsed), inputs_and_observation_digests=ledger, examples=witnesses,
                    legacy_quirk={
                        "w890_board_a0_low_ll_extra_read_can_leave_gate_closed":
                            "With GNR clear and normal A0 mode, CD values 0..10 request an additional 0x28 word. Only 0xd013 restores this getter's extra gate, then returns 7. Other ordinary sampled words return 8 with the gate still closed until the following row handles its own gate.",
                        "w890_board_a0_ll_quantization_changes_levels_one_and_two":
                            "With GNR clear, valid levels 1 and 2 select slopes 1.75 and 1.46. Integer encoding truncates to 89 and 74. Supplying those codes independently on CD readback publishes levels 2 and 3."},
                    previous_display_chain=[dict(displayed=r["displayed"], boundary=r["boundary"], emitted_setters=r["setters"])
                                            for r in (chain1, chain2, chain3)],
                    baseline_comparison="R5 motherboard OCP and R6 voltage captures replaced these four load-line readers with supplied callback values. The independent w890_vrm_module has different widgets, buttons and controller state.",
                    limits="Only levels 1..8 and blank edits. Supplied GNR flag, probe outcome, normal four-byte replies and independent word 28. No native application, bus, driver, or hardware. ELF target initialization executes the R6 constructor replay. PE executes the board target-construction and address-switch slice from d659b1. All four load-line numeric strings use the pinned Qt edition's original parser and formatter. QObject storage, vector storage and unrelated getters and their display formatting are mock boundaries. Actual device calibration, persistence and freshness remain unverified.",
                    count_scope="Original replays count external refresh/button starts, target constructor sequences and distinct per-edition Qt parses/formats. The panel refresh reached from Apply is counted separately as nested, and ordinary transfer calls and intermediate values have their own counts. Instruction visits cover only the listed spans. The ELF constructor and per-edition Qt routines execute outside those counts.")


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--elf", type=Path)
    ap.add_argument("--linux-zip", type=Path, default=ROOT / "dist/octool-linux.zip")
    ap.add_argument("--windows", type=Path, default=ROOT.parent / "octool-windows/Tool.exe")
    ap.add_argument("--qt-core", type=Path, help="pinned Qt5Core.dll next to Tool.exe by default")
    ap.add_argument("--scratch", type=Path)
    mode = ap.add_mutually_exclusive_group(required=True)
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    args = ap.parse_args()
    result = build(args)
    raw = (json.dumps(result, indent=2, ensure_ascii=False) + "\n").encode("utf-8")
    if args.output:
        args.output.write_bytes(raw)
    else:
        assert args.check.read_bytes().replace(b"\r\n", b"\n") == raw, "Archived W890-C report differs"
    print(json.dumps(result["counts"], sort_keys=True))


if __name__ == "__main__":
    main()

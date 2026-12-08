#!/usr/bin/env python3
"""Replay W790 mainboard FAON and EHV editors and independent voltage readbacks."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import struct
import zipfile

from capstone import Cs, CS_ARCH_X86, CS_MODE_64
import pefile
from unicorn import Uc, UC_ARCH_X86, UC_HOOK_CODE, UC_MODE_64
from unicorn import x86_const as x86


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
BASE = runpy.run_path(str(HERE / "replay-board-w790.py"))
Image, Replay, require, u64 = (BASE[key] for key in ("Image", "Replay", "require", "u64"))
OriginalQt = runpy.run_path(str(HERE / "replay-tr5-qt-loadline-input.py"))["OriginalQt"]
PE = 0x140000000
STACK, PANEL, UI, WIDGETS, TLS, STOP = (BASE[k] for k in ("STACK", "PANEL", "UI", "WIDGETS", "TLS", "STOP"))
HEAP, STRINGS = 0x60400000, 0x60402000
CONTROLLERS = {0xbe: PANEL + 0x500, 0xbc: PANEL + 0x600}
RAILS = ("vcore", "fivra", "faon", "ehv")
ROUTES = ((0xbe, 0), (0xbe, 1), (0xbc, 0), (0xbc, 1))
LABELS = {0x50: "label_8", 0x90: "label_9", 0x58: "label_10", 0x88: "label_11"}
EDIT_WIDGETS = {0x28: "lineEdit_3", 0x30: "lineEdit_4"}
ROWS = {
    "faon": {"caption": "FAON_1.0v_In", "edit": "lineEdit_3", "value": "label_10",
             "row": 2, "page": 0, "base_mv": 250, "quantum_mv": 5, "pe_caller_limit_mv": 1800},
    "ehv": {"caption": "EHV_1.8v_In", "edit": "lineEdit_4", "value": "label_11",
            "row": 3, "page": 1, "base_mv": 500, "quantum_mv": 10, "pe_caller_limit_mv": 2800},
}
FUNCTIONS = {
    "elf": {"qt_metacall": (0xa7c570, 0x5d), "apply": (0xa2d180, 0x8f2), "refresh": (0xa2c390, 0x949),
            "read_vcore": (0x3c8170, 0x19d), "read_fivra": (0x3c84b0, 0x1a0),
            "read_faon": (0x3c7fd0, 0x199), "read_ehv": (0x3c8310, 0x1a0)},
    "pe": {"qt_metacall": (0xda2770, 0x47), "apply": (0xd5b490, 0x4fc), "refresh": (0xd5b990, 0x526),
           "read_vcore": (0x43e040, 0x218), "read_fivra_or_ehv": (0x43ca00, 0x218),
           "read_faon": (0x43de20, 0x216)},
}
# Each half-open slice ends before any write command or data payload is constructed.
GRID = {"elf": ((0x3c68a3, 0x3c68bf), (0x3c6676, 0x3c6692)),
        "pe": ((0x44e9f9, 0x44ea11), (0x44d6a9, 0x44d6c2))}
CALLER = {"elf": ((0xa2d30f, 0xa2d314), (0xa2d394, 0xa2d399)),
          "pe": ((0xd5b5cf, 0xd5b5dc), (0xd5b635, 0xd5b640))}
CTOR = {"elf": ((0x3b6da0, 0x13), (0x3b7e80, 0x13)),
        "pe": ((0x3f4700, 0xe), (0x3f4270, 0xe))}
ORIGINAL_NAMES = {
    "elf": ((0xa28708, "lineEdit_3"), (0xa28782, "lineEdit_4"), (0xa28a0e, "label_10"),
            (0xa28d93, "label_11"), (0xa2733a, "FAON_1.0v_In"), (0xa27389, "EHV_1.8v_In"),
            (0xa28f6e, "pushButton"), (0xa27617, "Apply"), (0xa272ad, "MV")),
    "pe": ((0xd5cc6b, "lineEdit_3"), (0xd5ccea, "lineEdit_4"), (0xd5cf84, "label_10"),
           (0xd5d2c3, "label_11"), (0xd5bf9f, "FAON_1.0v_In"), (0xd5bfde, "EHV_1.8v_In"),
           (0xd5d47e, "pushButton"), (0xd5c1e5, "Apply"), (0xd5bf21, "MV")),
}
# ELF VAs and PE RVAs with meaning verified against the corresponding slot or setupUi.
ANCHORS = {
    "elf": {"board_ctor_vrm1528": (0xa2cdb9, 9), "first_apply_jump": (0xa7c5c0, 5),
            "faon_edit_identity": (0xa286ff, 16), "ehv_edit_identity": (0xa28779, 16),
            "faon_label_identity": (0xa28a05, 16), "ehv_label_identity": (0xa28d87, 19),
            "faon_ehv_read_calls": (0xa2c450, 24), "faon_grid_row2_col1": (0xa28a69, 21),
            "ehv_grid_row3_col1": (0xa28df4, 21), "faon_edit_object": (0xa2d2f0, 16),
            "ehv_edit_object": (0xa2d375, 16), "faon_reader_result": (0x3c80e6, 24),
            "ehv_reader_result": (0x3c8429, 28), "faon_publish": (0xa2c633, 20),
            "ehv_publish": (0xa2c679, 23)},
    "pe": {"board_ctor_vrm1528": (0xd5ad6f, 10), "first_apply_jump": (0xda27ac, 5),
           "faon_edit_identity": (0xd5cc63, 15), "ehv_edit_identity": (0xd5cce2, 15),
           "faon_label_identity": (0xd5cf7c, 15), "ehv_label_identity": (0xd5d2b8, 18),
           "faon_ehv_read_calls": (0xd5ba41, 21), "faon_grid_row2_col1": (0xd5cfc7, 22),
           "ehv_grid_row3_col1": (0xd5d306, 25), "faon_caller_limit": (0xd5b597, 6),
           "ehv_caller_limit": (0xd5b4ca, 5), "faon_reader_result": (0x43df90, 27),
           "ehv_reader_result": (0x43cb70, 29), "faon_publish": (0xd5bbb8, 36),
           "ehv_publish": (0xd5bbeb, 39)},
}
QT_ELF = {0xddc6d0: "text", 0x14317a0: "uint", 0x142ec90: "ascii", 0xe97a60: "notice",
          0x1431cd0: "integer", 0x1431e90: "double", 0xdd6610: "label", 0xddc840: "set-edit"}
QT_PE = {0xf89a98: "text", 0xf87a10: "noop", 0xf876f8: "uint", 0xf89948: "noop",
         0xf876f0: "size", 0xf89998: "noop", 0xf879e0: "ascii", 0xf89938: "notice",
         0xf89940: "noop", 0xf875f0: "double", 0xf87718: "integer", 0xf89a90: "set-edit",
         0xf8a178: "label"}
SOURCE_IDS = {"elf": BASE["ELF_SHA"], "pe": BASE["PE_SHA"]}


class ZipMember:
    def __init__(self, path):
        with zipfile.ZipFile(path) as archive:
            self.data = archive.read("octool-linux/octool")

    def read_bytes(self):
        return self.data


class WindowsQtUnsigned:
    """Invoke the original Windows Qt unsigned parser with synthetic TLS errno storage."""

    def __init__(self, path):
        raw = path.read_bytes()
        require(digest(raw) == BASE["QT_SHA"], "unexpected Windows Qt5Core.dll hash")
        self.cpu = Uc(UC_ARCH_X86, UC_MODE_64)
        with pefile.PE(data=raw, fast_load=True) as dll:
            dll.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY[name] for name in
                                       ("IMAGE_DIRECTORY_ENTRY_IMPORT", "IMAGE_DIRECTORY_ENTRY_EXPORT")])
            image_base = dll.OPTIONAL_HEADER.ImageBase
            export = next(s for s in dll.DIRECTORY_ENTRY_EXPORT.symbols if s.name == b"?toUInt@QString@@QEBAIPEA_NH@Z")
            require(export.address == 0xb68a0, "unexpected QString::toUInt export RVA")
            self.entry = image_base + export.address
            self.entry_bytes = dll.get_data(export.address, 16).hex()
            image = dll.get_memory_mapped_image()
            self.cpu.mem_map(image_base, (len(image) + 4095) & ~4095)
            self.cpu.mem_write(image_base, image)
            errno_iat, = [imp.address for mod in dll.DIRECTORY_ENTRY_IMPORT for imp in mod.imports if imp.name == b"_errno"]
        self.cpu.mem_map(STACK, 0x10000)
        self.descriptor, self.text, self.stack = STACK + 0x1000, STACK + 0x1800, STACK + 0x8ff8
        self.errno, stub = STACK + 0x700, STACK + 0x480
        self.cpu.mem_write(errno_iat, u64(stub))
        self.cpu.mem_write(stub, b"\x48\xb8" + u64(self.errno) + b"\xc3")
        self.cpu.mem_write(self.descriptor, u64(self.text))

    def convert(self, text):
        data = text.encode("utf-16-le")
        require(len(data) <= 128, "fixed Windows Qt input exceeds the inline replay buffer")
        self.cpu.mem_write(self.text, struct.pack("<iiQq", -1, len(data) // 2, 0, 24) + data + bytes(2))
        self.cpu.mem_write(self.errno, bytes(4))
        self.cpu.mem_write(self.stack, u64(STOP))
        for name, value in (("rsp", self.stack), ("rcx", self.descriptor), ("rdx", 0), ("r8d", 10)):
            self.cpu.reg_write(reg(name), value)
        self.cpu.emu_start(self.entry, STOP, count=100000)
        require(self.cpu.reg_read(reg("rip")) == STOP, "original Windows QString::toUInt did not return")
        return self.cpu.reg_read(reg("eax"))


def reg(name):
    return getattr(x86, "UC_X86_REG_" + name.upper())


def digest(raw):
    return hashlib.sha256(raw).hexdigest()


def number_from_reply(data, rail):
    code = int.from_bytes(data[2:4], "little") & 0xfff
    base, step = (250, 5) if rail == "faon" else (500, 10)
    return 0 if not code else base + (code - 1) * step


class Board:
    """Execute both original slots with immutable read replies and abstract setters."""

    def __init__(self, image, abi, qt):
        self.image, self.abi, self.qt = image, abi, qt
        self.win = abi == "pe"
        self.slide = PE if self.win else 0
        self.machine = Replay()
        self.cpu = self.machine.cpu
        self.qt_calls = 0
        self.args = ("rcx", "rdx", "r8", "r9") if self.win else ("rdi", "rsi", "rdx", "rcx")
        self.machine.put(HEAP, bytes(0x4000))
        for address, length in FUNCTIONS[abi].values():
            self.load(address, length)
        for start, end in GRID[abi]:
            self.load(start, end - start)
        self.cpu.mem_write(PANEL + 0x48, u64(UI))
        for offset in range(0, 0x248, 8):
            self.cpu.mem_write(UI + offset, u64(WIDGETS + offset))
        for (device, obj), (at, size), offset in zip(CONTROLLERS.items(), CTOR[abi], (0x30, 0x38)):
            self.load(at, size)
            self.set(self.args[0], obj)
            self.machine.run(at + self.slide, at + self.slide + size)
            require(bytes(self.cpu.mem_read(obj + 4, 1))[0] == device, "controller constructor identity")
            self.cpu.mem_write(PANEL + offset, u64(obj))
        self.connect()
        at = self.slide + FUNCTIONS[abi]["refresh"][0]
        self.cpu.hook_add(UC_HOOK_CODE, lambda *_: self.events.append(["refresh"]), begin=at, end=at)

    def load(self, address, size):
        at = address + self.slide
        self.machine.put(at, self.image.read(at, size))

    def get(self, name):
        return self.cpu.reg_read(reg(name))

    def set(self, name, value):
        self.cpu.reg_write(reg(name), value)

    def connect(self):
        if self.win:
            self.load(0x4520ab8, 8)
            hooks = {0x44e9a0: "set-faon", 0x44d650: "set-ehv", 0x28e4f0: "page",
                     0x28e1d0: "read-request", 0x28d7c0: "reply", 0xe51c2c: "allocate",
                     0x4d75e0: "gate", 0xe51c68: "noop", 0xe52030: "noop"}
            unused_readers = (0x28db10, 0x43da90, 0x438410, 0x436cf0, 0x4382f0, 0x436bd0,
                              0x439350, 0x439810, 0x28f060, 0x28ee70)
            for i, (iat, op) in enumerate(QT_PE.items()):
                stub = TLS + 0x100 + 16 * i
                self.machine.put(self.slide + iat, u64(stub))
                self.hook(stub, op)
        else:
            self.load(0x168d7c8, 20)  # qt_static_metacall method table
            hooks = {0x3c6870: "set-faon", 0x3c6640: "set-ehv", 0x3a4770: "page",
                     0x3a4e80: "read-request", 0x3a55f0: "reply", 0x14c6b0: "allocate",
                     0x3b71d0: "hold", 0x3b7220: "release", 0x3b82b0: "hold", 0x3b8300: "release",
                     0x14a2a0: "noop", 0xe96ab0: "noop", 0xd2d610: "noop", 0xe93cd0: "noop",
                     **QT_ELF}
            unused_readers = (0x3a4180, 0x3b9440, 0x3b73f0, 0x3b7490, 0x3b84d0, 0x3b8570,
                              0x3b75d0, 0x3b7620, 0x3b86c0, 0x3b8710, 0x3a51e0, 0x3a52b0)
        for address, op in hooks.items():
            self.hook(self.slide + address, op)
        for address in unused_readers:
            self.hook(self.slide + address, "unrelated-read")

    def hook(self, address, name):
        self.machine.hook(address, lambda *_, name=name: self.external(name))

    def intern(self, text):
        if text not in self.strings:
            address = STRINGS + 32 * len(self.strings)
            require(address < STRINGS + 4096, "mock QString capacity")
            self.strings[text], self.reverse[address] = address, text
            self.cpu.mem_write(address, struct.pack("<ii", -1, len(text.encode("utf-16-le")) // 2))
        return self.strings[text]

    def qtext(self, address):
        return self.reverse[struct.unpack("<Q", self.cpu.mem_read(address, 8))[0]]

    def external(self, op):
        a, b, c, d = (self.get(r) for r in self.args)
        if op in ("noop", "set-edit"):
            return
        if op == "text":
            dest, widget = (b, a) if self.win else (a, b)
            name = EDIT_WIDGETS.get(widget - WIDGETS)
            text = self.form.get(name, "")
            self.cpu.mem_write(dest, u64(self.intern(text)))
            self.set("rax", dest)
        elif op == "uint":
            require((b, c & 0xffffffff) == (0, 10), "QString::toUInt arguments")
            text = self.qtext(a)
            value = self.qt.convert(text)
            self.qt_calls += 1
            self.events.append(["decimal", text, value])
            self.set("eax", value)
        elif op == "ascii":
            self.set("rax", self.intern(self.image.read(a, b).decode("ascii")))
        elif op == "notice":
            self.events.append(["notice", self.qtext(b), self.qtext(c)])
        elif op in ("integer", "double"):
            text = str(b & 0xffffffff) if op == "integer" else "unrelated-clock"
            self.cpu.mem_write(a, u64(self.intern(text)))
            self.set("rax", a)
        elif op == "label":
            if a - WIDGETS in LABELS:
                self.events.append(["label", LABELS[a - WIDGETS], self.qtext(b)])
        elif op == "size":
            self.set("rax", a)
        elif op in ("set-faon", "set-ehv"):
            rail = op.removeprefix("set-")
            require(a == CONTROLLERS[0xbc], "wrong controller object for " + rail)
            self.events.append(["suppressed-setter", rail, b & 0xffffffff])
        elif op == "unrelated-read":
            self.set("rax", 0)
            self.set("xmm0", 0)
        elif op == "allocate":
            require(a == 4, "unexpected read request allocation")
            self.set("rax", HEAP)
        elif op in ("hold", "release", "gate"):
            if op == "gate":
                require((b & 255, c & 255, d & 255) in ((0, 4, 0), (0, 4, 2)), "EC read scope")
                self.held = (d & 255) == 0
            else:
                self.held = op == "hold"
        elif op == "page":
            require(self.held and (b & 255) == 0, "read page select")
            self.route = (a & 255, c & 255)
            require(self.route in ROUTES, "unknown read route")
        elif op == "read-request":
            start, stop = struct.unpack("<QQ", self.cpu.mem_read(c, 16))
            require(self.held and self.pending is None and self.route[0] == (a & 255) and
                    (b & 255, d & 255, stop - start) == (0xcd, 4, 4),
                    "invalid read request")
            require(bytes(self.cpu.mem_read(start, 4)) == bytes.fromhex("00000020"), "voltage read selector")
            self.pending = self.route
        elif op == "reply":
            require(self.held and self.pending == self.route and
                    (b & 255, c & 255, d & 255) == (self.route[0], 0xcd, 4), "read-response binding")
            index = ROUTES.index(self.route)
            data = self.replies[index]
            ptr = HEAP + 0x100
            self.cpu.mem_write(ptr, data)
            self.cpu.mem_write(a, struct.pack("<QQQ", ptr, ptr + 4, ptr + 4))
            self.set("rax", a)
            self.events.append(["read", RAILS[index], data.hex()])
            self.pending = None
        else:
            raise ValueError(f"unhandled replay dependency: {op}")

    def grid(self, rail, mv):
        # Only the ordinary editor corpus enters this arithmetic window.
        low, high = (950, 1100) if rail == "faon" else (1700, 1900)
        require(low <= mv <= high, "outside the fixed ordinary arithmetic window")
        start, end = GRID[self.abi][rail == "ehv"]
        self.set("ebx", mv)
        self.machine.run(self.slide + start, self.slide + end)
        return self.get("ecx" if self.win else "eax")

    def caller_value(self, rail, value):
        # End at the call instruction. The clamp samples never enter a controller.
        start, end = CALLER[self.abi][rail == "ehv"]
        machine = Replay()
        machine.put(self.slide + start, self.image.read(self.slide + start, end - start))
        machine.cpu.mem_write(PANEL + 0x38, u64(CONTROLLERS[0xbc]))
        for name, initial in (("eax", value), ("ebx", value), ("rdi", PANEL),
                              ("r13", CONTROLLERS[0xbc]), ("esi", 2800), ("r14d", 1800)):
            machine.cpu.reg_write(reg(name), initial)
        machine.run(self.slide + start, self.slide + end)
        return machine.cpu.reg_read(reg("edx" if self.win else "esi"))

    def run(self, case):
        self.form = case["edits"]
        self.replies = tuple(bytes.fromhex(raw) for raw in case["readbacks"])
        require(len(self.replies) == 4 and all(len(raw) == 4 for raw in self.replies), "four fixed four-byte captures")
        self.events, self.strings, self.reverse = [], {}, {}
        self.held, self.pending, self.route = False, None, None
        self.set(self.args[0], PANEL)
        self.set(self.args[1], 0)  # QMetaObject::InvokeMetaMethod
        self.set(self.args[2], {"refresh": 0, "apply": 1}[case["action"]])
        self.machine.run(self.slide + FUNCTIONS[self.abi]["qt_metacall"][0])
        require(not self.held and self.pending is None, "read transactions ended")
        events = list(self.events)
        grid = {e[1]: self.grid(e[1], e[2]) for e in events if e[0] == "suppressed-setter"}
        return {"events": events, "pre_transport_grid_indices": grid}


def replies(faon, ehv, vcore=0x82, fivra=0x87, headers=(0xba, 0xc6, 0x31, 0x58)):
    return [(bytes((header, 255 - header)) + struct.pack("<H", word)).hex()
            for header, word in zip(headers, (vcore, fivra, faon, ehv))]


def scenarios():
    default = replies(0xb091, 0xe083)
    cases = []
    def add(name, action, form=None, data=None):
        cases.append({"name": name, "action": action, "edits": form or {}, "readbacks": data or default})
    add("refresh-independent", "refresh")
    add("refresh-same-code-different-scales", "refresh", data=replies(0xd083, 0x5083))
    add("refresh-zero-faon", "refresh", data=replies(0xf000, 0x7083))
    add("refresh-zero-ehv", "refresh", data=replies(0xa091, 0x4000))
    add("refresh-cross-byte", "refresh", data=replies(0xe101, 0x8090))
    add("refresh-only-header-changed", "refresh", data=replies(0xb091, 0xe083, headers=(1, 2, 3, 4)))
    add("refresh-neighbor-readbacks-changed", "refresh", data=replies(0xb091, 0xe083, 0xea84, 0x1081))
    add("apply-empty", "apply")
    add("apply-both-rounded", "apply", {"lineEdit_3": "1004", "lineEdit_4": "1809"})
    add("apply-same-edit-changed-replies", "apply", {"lineEdit_3": "1004", "lineEdit_4": "1809"},
        replies(0x809d, 0xf08b))
    add("apply-qt-padding", "apply", {"lineEdit_3": " +01000 ", "lineEdit_4": "\t01800 "})
    for rail, start, quantum in (("faon", 995, 5), ("ehv", 1790, 10)):
        for delta in range(2 * quantum + 1):
            name = ROWS[rail]["edit"]
            add(f"{rail}-normal-{start + delta}", "apply", {name: str(start + delta)})
    return sorted(cases, key=lambda case: case["name"])


def expected(case):
    wanted, grid = [], {}
    if case["action"] == "apply":
        for rail, row in ROWS.items():
            text = case["edits"].get(row["edit"], "")
            if text:
                decimal = int(text)
                wanted.extend((["decimal", text, decimal], ["suppressed-setter", rail, decimal]))
                grid[rail] = 1 + (decimal - row["base_mv"]) // row["quantum_mv"]
        wanted.append(["notice", "Write", "Applied!"])
    wanted.append(["refresh"])
    wanted.extend(["read", rail, data] for rail, data in zip(RAILS, case["readbacks"]))
    wanted.extend(["label", name, str(number_from_reply(bytes.fromhex(data), rail))]
                  for name, data, rail in zip(LABELS.values(), case["readbacks"], RAILS))
    return {"events": wanted, "pre_transport_grid_indices": grid}


def evidence(image, abi):
    slide = PE if abi == "pe" else 0
    dis = Cs(CS_ARCH_X86, CS_MODE_64)
    spans = {}
    for name, (at, length) in sorted(FUNCTIONS[abi].items()):
        raw = image.read(slide + at, length)
        spans[name] = {"address": hex(at), "size": length, "sha256": digest(raw)}
    anchors = dict(ANCHORS[abi])
    for i, rail in enumerate(ROWS):
        for group, coordinates in (("grid", GRID), ("caller", CALLER)):
            first, stop = coordinates[abi][i]
            anchors[rail + "_" + group] = (first, stop - first)
    for name, (at, size) in zip(("neighbor_ctor_prefix", "target_ctor_prefix"), CTOR[abi]):
        anchors[name] = (at, size)
    strings = {}
    for at, label in ORIGINAL_NAMES[abi]:
        ins = image.read(slide + at, 7)
        require(ins[1] == 0x8d and ins[2] & 0xc7 == 5, "RIP-relative UI name")
        target = at + 7 + struct.unpack_from("<i", ins, 3)[0]
        require(image.read(slide + target, len(label) + 1) == label.encode() + b"\x00", "original Qt text " + label)
        strings[label] = {"instruction": hex(at), "literal": hex(target), "bytes": ins.hex()}
    result = {}
    for name, (at, size) in sorted(anchors.items()):
        raw = image.read(slide + at, size)
        ops = list(dis.disasm(raw, slide + at))
        require(sum(i.size for i in ops) == size, f"incomplete instruction window: {abi} {name}")
        result[name] = {"address": hex(at), "size": size, "bytes": raw.hex(), "sha256": digest(raw),
                        "instructions": [{"address": hex(i.address - slide), "opcode": i.mnemonic,
                                          "operands": i.op_str, "bytes": i.bytes.hex()} for i in ops]}
    return {"sha256": SOURCE_IDS[abi], "coordinate": "RVA" if slide else "ELF VA",
            "functions": spans, "instruction_windows": result, "ui_names": strings}


def investigate(elf_path, windows_path, qt_core_path=None):
    elf = Image(elf_path, SOURCE_IDS["elf"])
    pe = Image(windows_path, SOURCE_IDS["pe"])
    qt_pe = WindowsQtUnsigned(qt_core_path or windows_path.with_name("Qt5Core.dll"))
    boards = {"elf": Board(elf, "elf", OriginalQt(elf_path)), "pe": Board(pe, "pe", qt_pe)}
    cases = scenarios()
    require(len(cases) == len({c["name"] for c in cases}), "duplicate fixture name")
    checked = []
    for case in cases:
        reference = expected(case)
        observed = {abi: board.run(case) for abi, board in boards.items()}
        for abi, result in observed.items():
            require(result == reference, f"{abi} {case['name']} {result} expected {reference}")
        checked.append({"input": case, "observed_both_abis": observed["elf"]})
    caller = []
    for rail, row in ROWS.items():
        for value in range(row["pe_caller_limit_mv"] - 1, row["pe_caller_limit_mv"] + 2):
            output = {abi: board.caller_value(rail, value) for abi, board in boards.items()}
            require(output == {"elf": value, "pe": min(value, row["pe_caller_limit_mv"])}, "numeric caller limit")
            caller.append({"rail": rail, "decimal": value, "at_writer_call": output})
    analyses = {abi: evidence(image, abi) for abi, image in (("elf", elf), ("pe", pe))}
    napply = sum(x["action"] == "apply" for x in cases)
    grids = sum(len(row["observed_both_abis"]["pre_transport_grid_indices"]) for row in checked)
    return {
        "platform": "W790", "track": "R7 A", "hardware_accessed": False, "baseline_commit": "ef08469",
        "panel": "w790_mb", "controls": ROWS, "controller": {"class": "vrm1528", "board_offset": "0x38", "address": "0xbc"},
        "originals": analyses, "legacy_quirk": ["w790_mb_numeric_caller_limits_differ_by_os", "applied_after_discard"],
        "windows_qt": {"file": "Qt5Core.dll", "sha256": BASE["QT_SHA"], "export": "QString::toUInt",
                       "rva": "0xb68a0", "entry_bytes": qt_pe.entry_bytes, "mocked_import": "_errno"},
        "method": "Original Qt method dispatch, full mainboard Apply and Refresh, four voltage readers, widget call sites and "
                  "separate setter arithmetic slices run in Unicorn. Fixed four-byte read captures are supplied by "
                  "an immutable in-memory provider. The two target setters stop at entry as suppressed events. "
                  "An independent execution of the normal, pre-payload arithmetic verifies each grid index. "
                  "Unrelated readers and Qt widget side effects are mocked. Each ABI runs its own pinned "
                  "QString::toUInt implementation for the ordinary decimal corpus. The cap-only probes end immediately "
                  "before the original writer call. Source names and Qt fields use statically linked original bytes.",
        "counts": {"paired_panel_inputs": len(cases), "original_qt_metacall": 2 * len(cases),
                   "original_top_level_apply": 2 * napply,
                   "original_top_level_refresh": 2 * (len(cases) - napply), "original_nested_refresh": 2 * napply,
                   "original_target_readers": 2 * 2 * len(cases), "original_neighbor_readers": 2 * 2 * len(cases),
                   "original_ctor_prefixes": 4, "original_grid_slices": 2 * grids,
                   "original_qt_unsigned_conversions": {abi: board.qt_calls for abi, board in boards.items()},
                   "original_caller_cap_slices": 2 * len(caller), "model_comparisons": 2 * len(cases),
                   "original_writes_sent": 0},
        "readback": "Both fixed 0xcd read replies use little-endian bytes 2 and 3; mask 0xfff. Zero displays 0. "
                    "A nonzero code displays base_mv + (code - 1) * quantum_mv. Labels follow the reply even after Apply.",
        "ordinary_edit": "A nonempty ordinary decimal edit results in one target call. FAON precedes EHV. "
                         "For the near-nominal corpus the original pre-payload index is "
                         "1 + trunc((mV - base_mv) / quantum_mv). The index stays constant within a step.",
        "limits": ["Only the read transaction is materialized. Voltage-changing side effects remain suppressed.",
                   "The numeric cap probes observe the original caller. Physical acceptance, settling time and "
                   "correlation between an edit and a later board reading require hardware measurements.",
                   "The physical meaning of unused reply flags and header bytes is unresolved."],
        "caller_boundary_only": caller, "cases": checked,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", nargs="?", type=Path, help="unpacked pinned ELF; defaults to the original ZIP member")
    parser.add_argument("--linux-zip", type=Path, default=ROOT / "dist/octool-linux.zip")
    parser.add_argument("--windows", type=Path, default=ROOT.parent / "octool-windows/Tool.exe")
    parser.add_argument("--qt-core", type=Path, help="pinned Windows Qt5Core.dll; defaults to the Tool.exe directory")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    args = parser.parse_args()
    result = investigate(args.elf or ZipMember(args.linux_zip), args.windows, args.qt_core)
    payload = (json.dumps(result, indent=2, ensure_ascii=True) + "\n").encode()
    if args.output:
        args.output.write_bytes(payload)
    if args.check:
        require(args.check.read_bytes() == payload, "archived W790 A evidence differs")
    print(json.dumps(result["counts"], sort_keys=True))


if __name__ == "__main__":
    main()

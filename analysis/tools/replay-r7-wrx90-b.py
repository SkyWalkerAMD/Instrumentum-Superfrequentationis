#!/usr/bin/env python3
"""Replay OCTool 1506's two RW ECRAM viewers using named, fixed read-only page captures."""

import argparse
import hashlib
import json
from pathlib import Path
import runpy
import struct
import zipfile

from capstone import Cs, CS_ARCH_X86, CS_MODE_64
from unicorn import UC_HOOK_CODE
from unicorn import x86_const as x86


TOOLS = Path(__file__).resolve().parent
ROOT = TOOLS.parents[1]
SHARED = runpy.run_path(str(TOOLS / "replay-board-w790.py"))
R3 = runpy.run_path(str(TOOLS / "replay-wrx90-tmc.py"))
Image, Replay, require, u64 = (SHARED[k] for k in ("Image", "Replay", "require", "u64"))
STACK, PANEL, UI, WIDGETS, QDATA, STOP = (SHARED[k] for k in ("STACK", "PANEL", "UI", "WIDGETS", "QDATA", "STOP"))
PE = 0x140000000
CACHE, REQUESTED = 0x454e490, 0x454e480
NAMES = {0: "initial", 2: "board-control", 3: "tmc-storage"}
GRID, VALUE, BANK, VBAR, HBAR = (WIDGETS + k for k in (0x10, 0x20, 0x38, 0x50, 0x58))
TEXT, VTABLE, CTYPE = 0x60100000, QDATA + 0x200, QDATA + 0x300


def digest(data):
    return hashlib.sha256(data).hexdigest()


class Member:
    def __init__(self, archive):
        self.archive = archive

    def read_bytes(self):
        with zipfile.ZipFile(self.archive) as archive:
            return archive.read("octool-linux/octool")


class Machine:
    """Execute pinned code windows, with all callback destinations in synthetic memory."""

    def __init__(self, image, base):
        self.image, self.base = image, base
        self.m = Replay()
        self.cpu = self.m.cpu
        self.imports = 0

    def reg(self, name):
        return self.cpu.reg_read(getattr(x86, "UC_X86_REG_" + name))

    def set(self, name, value):
        self.cpu.reg_write(getattr(x86, "UC_X86_REG_" + name), value)

    def put(self, addr, data):
        self.m.put(addr, data)

    def word(self, addr, size=8):
        return int.from_bytes(self.cpu.mem_read(addr, size), "little")

    def code(self, start, end):
        self.put(self.base + start, self.image.read(self.base + start, end - start))

    def before(self, rva, fn):
        addr = self.base + rva
        self.cpu.hook_add(UC_HOOK_CODE, lambda *_: fn(), begin=addr, end=addr)

    def call(self, rva, fn):
        self.m.hook(self.base + rva, lambda *_: fn())

    def imported(self, iat, fn):
        addr = 0x60200000 + 16 * self.imports
        self.imports += 1
        self.put(self.base + iat, u64(addr))
        self.m.hook(addr, lambda *_: fn())

    def go(self, rva):
        self.set("RIP", self.base + rva)

    def start(self, rva, end, budget=300000):
        self.set("RSP", STACK + 0xec8)
        self.put(STACK + 0xec8, u64(STOP))
        self.cpu.emu_start(self.base + rva, self.base + end, count=budget)

    def win_string(self, addr, data):
        require(len(data) < 16, "expected inline MSVC string")
        self.put(addr, data.ljust(16, b"\0") + struct.pack("<QQ", len(data), 15))

    def win_data(self, addr):
        length = self.word(addr + 16)
        require(length <= 3000, "unexpected fixed grid string size")
        data = self.word(addr) if self.word(addr + 24) >= 16 else addr
        return bytes(self.cpu.mem_read(data, length))

    def elf_string(self, addr, data):
        require(len(data) < 16, "expected inline GNU string")
        self.put(addr, struct.pack("<QQ", addr + 16, len(data)) + data.ljust(16, b"\0"))


def fixed_page(bank):
    require(bank in NAMES, "unrecognized capture")
    return bytes((n + (0x11, 0, 0x56, 0xa7)[bank]) & 255 for n in range(256))


def grid_text(page):
    """Independent plain-text display oracle for the bounded 256-byte capture."""
    require(len(page) == 256, "expected a complete page")
    lines = [" " * 8 + "".join(f"{i:02X}".rjust(10) for i in range(16))]
    for start in range(0, 256, 16):
        lines.append(f"{start:02X}".ljust(8) + "".join(f"0x{x:02X}".rjust(10) for x in page[start:start + 16]))
    return "\n".join(lines) + "\n"


class Viewer(Machine):
    def __init__(self, image, base, digits, row_labels):
        super().__init__(image, base)
        self.digits = digits
        self.row_labels = row_labels
        self.replies = {}
        self.put(PANEL + (0x70 if base else 0x48), u64(UI))
        for offset, ptr in ((0, VALUE), (0x10, GRID), (0x38, BANK)):
            self.put(UI + offset, u64(ptr))
        self.put(PANEL + 0x30, b"\x01")
        self.edit = "old value"
        self.browser = "previous complete grid"

    def reset(self, bank, vertical, horizontal):
        require(bank in NAMES, "unknown capture view")
        self.bank, self.current_scroll = bank, [vertical, horizontal]
        self.events, self.chunks, self.cells, self.selects = [], [], [], []
        self.replies.clear()

    def qt(self, action):
        windows = bool(self.base)
        first = self.reg("RCX" if windows else "RDI")
        second = self.reg("RDX" if windows else "RSI")
        if action in ("vertical", "horizontal"):
            require(first == GRID, "scrollbar from wrong widget")
            self.events.append(action)
            self.set("RAX", VBAR if action == "vertical" else HBAR)
        elif action in ("get", "restore"):
            require(first in (VBAR, HBAR), "invalid scrollbar")
            axis = (VBAR, HBAR).index(first)
            if action == "get":
                self.set("EAX", self.current_scroll[axis])
            else:
                self.current_scroll[axis] = second
            self.events.append([action, "vh"[axis], self.current_scroll[axis]])
        elif action == "edit":
            require(first == VALUE, "wrong early value field")
            self.edit = self.replies[second]
            self.events.append(["lineEdit_2", self.edit, len(self.cells)])
        elif action == "browser":
            require(first == GRID and len(self.cells) == 256, "premature grid publication")
            self.browser = self.replies[second]
            self.current_scroll = [0, 0]  # make restoration distinguishable at the Qt boundary
            self.events.append(["textBrowser", len(self.cells)])
        elif action == "process":
            require(first == 0, "unexpected event flags")
            self.events.append(["processEvents", first])
        else:
            raise AssertionError(action)

    def emit(self, data, width, left):
        require(width in (8, 10), "unexpected original grid column width")
        text = data.decode("ascii")
        self.chunks.append(text.ljust(width) if left else text.rjust(width))


class LinuxViewer(Viewer):
    def __init__(self, image, digits, row_labels):
        super().__init__(image, 0, digits, row_labels)
        self.code(0x698c20, 0x699c9a)
        self.code(0xa77f50, 0xa77fa0)
        self.code(0x164d23d, 0x164d240)  # original cell prefix
        self.code(0x17d3055, 0x17d3057)  # original top-left blank
        self.put(VTABLE - 24, u64(0x30))
        self.put(CTYPE + 0x38, b"\x01")
        self.put(CTYPE + 0x43, b"\n")
        qt = {0xdb94a0: "vertical", 0xdb95c0: "horizontal", 0xdbe6e0: "get", 0xdbe6f0: "restore",
              0xddc840: "edit", 0xe3da70: "browser", 0x150f3d0: "process"}
        for rva, name in qt.items():
            self.call(rva, lambda n=name: self.qt(n))
        for rva, fn in {0xddc6d0: self.bank_text, 0x14317a0: self.parse, 0xa7da00: self.select,
                        0xa7d8f0: self.read, 0x36fdd0: self.hex_value, 0x14bf50: self.insert,
                        0x14dc60: lambda: None, 0x14da80: self.append, 0x14d310: self.newline,
                        0x14d0d0: lambda: None, 0x142ee50: self.from_utf8}.items():
            self.call(rva, fn)
        # C++ stream lifetime / locale objects are synthetic. Preserve the real column width,
        # alignment, prefix construction, cell and row loops, Qt field gate and publication.
        for rva, fn in {0x698ccb: self.stream, 0x69901b: lambda: self.go(0x699038),
                        0x699038: self.row, 0x69960d: lambda: self.go(0x699734),
                        0x69974f: self.stream_result}.items():
            self.before(rva, fn)

    def bank_text(self):
        require(self.reg("RSI") == BANK, "wrong bank edit")
        self.put(self.reg("RDI"), u64(QDATA))

    def parse(self):
        require(self.reg("EDX") == 16, "bank parsing radix")
        self.put(self.reg("RSI"), b"\x01")
        self.set("EAX", self.bank)

    def select(self):
        require(self.reg("ECX") == 255 and self.reg("EDX") == self.bank, "unexpected selector")
        self.selects.append(self.bank)

    def read(self):
        offset = self.reg("RCX")
        require(offset == len(self.cells) < 256, "unexpected sequential capture index")
        if offset == self.limit:
            self.cpu.emu_stop()
            return
        self.cells.append(self.page[offset])
        self.set("EAX", self.page[offset])

    def hex_value(self):
        value = self.reg("ESI")
        self.elf_string(self.reg("RDI"), self.digits[value].encode())

    def stream(self):
        frame = self.reg("RBP")
        self.set("R12", frame - 0x340)
        self.put(frame - 0x340, u64(VTABLE))
        self.put(frame - 0x250 + 0x30, u64(CTYPE))
        self.go(0x698eff)

    def insert(self):
        stream = self.reg("RDI") + self.word(VTABLE - 24)
        self.emit(bytes(self.cpu.mem_read(self.reg("RSI"), self.reg("RDX"))),
                  self.word(stream + 16), bool(self.word(stream + 24, 4) & 0x20))

    def row(self):
        frame = self.reg("RBP")
        start = self.word(frame - 0x3d0) - 16
        self.elf_string(frame - 0x3b0, self.row_labels[start].encode())
        self.put(frame - 0x3c8, u64(frame - 0x370))
        self.put(frame - 0x3d8, u64(frame - 0x380))
        self.set("R13", frame - 0x360)
        self.set("R14", frame - 0x390)
        self.go(0x6993bb)

    def append(self):
        addr, source, size = self.reg("RDI"), self.reg("RSI"), self.reg("RDX")
        data = bytes(self.cpu.mem_read(self.word(addr), self.word(addr + 8)))
        self.elf_string(addr, data + bytes(self.cpu.mem_read(source, size)))

    def newline(self):
        require(self.reg("ESI") == 10, "expected newline from stream locale")
        self.chunks.append("\n")
        self.set("RAX", self.reg("RDI"))

    def stream_result(self):
        data = "".join(self.chunks).encode()
        self.put(TEXT, data)
        self.set("RBX", TEXT)
        self.set("EDX", len(data))
        self.go(0x6997d9)

    def from_utf8(self):
        addr = self.reg("RDI")
        self.replies[addr] = bytes(self.cpu.mem_read(self.reg("RSI"), self.reg("EDX"))).decode()
        self.put(addr, u64(QDATA))

    def refresh(self, bank, page, limit, v, h):
        require(len(page) == 256 and 0 <= limit <= 256, "fixed captured page")
        self.reset(bank, v, h)
        self.page, self.limit = page, limit
        for reg, value in (("RDI", PANEL), ("ESI", 0), ("EDX", 0)):
            self.set(reg, value)
        self.start(0xa77f50, 0x699866)
        require(self.reg("RIP") == (0x699866 if limit == 256 else 0xa7d8f0), "unexpected ELF endpoint")
        require(bytes(self.cells) == page[:limit] and self.word(PANEL + 0x44, 4) == bank, "ELF read or cache")


class WindowsViewer(Viewer):
    def __init__(self, image, digits, row_labels):
        super().__init__(image, PE, digits, row_labels)
        for start, end in ((0xd9c1e0, 0xd9c211), (0xcb44d0, 0xcb4f90), (0x217670, 0x21767f),
                           (0x238e60, 0x238e72), (0xf8ca80, 0xf8ca82), (0x4520ab8, 0x4520ac0)):
            self.code(start, end)
        self.put(VTABLE, bytes(16))
        self.width_call = 0x60201000
        self.m.hook(self.width_call, lambda *_: self.apply_width())
        qt = {0xf89870: "vertical", 0xf89868: "horizontal", 0xf89880: "get", 0xf89878: "restore",
              0xf89a90: "edit", 0xf89818: "browser", 0xf87578: "process"}
        for rva, name in qt.items():
            self.imported(rva, lambda n=name: self.qt(n))
        for iat, fn in {0xf89a98: self.bank_text, 0xf876f8: self.parse, 0xf87a10: lambda: None,
                        0xf86ac8: self.manipulator, 0xf865e8: self.newline, 0xf876e8: self.from_std}.items():
            self.imported(iat, fn)
        for rva, fn in {0x4e38c0: self.hex_value, 0xe50af2: self.setw, 0x048850: self.insert,
                        0x047730: self.blank, 0xe52b70: self.copy}.items():
            self.call(rva, fn)
        for rva, fn in {0xcb454e: self.stream, 0xcb46fe: self.row, 0xcb4a07: self.observe,
                        0xcb4ce6: lambda: self.go(0xcb4d32), 0xcb4d6d: self.stream_result}.items():
            self.before(rva, fn)

    def bank_text(self):
        require(self.reg("RCX") == BANK, "wrong bank widget")
        self.put(self.reg("RDX"), u64(QDATA))
        self.set("RAX", self.reg("RDX"))

    def parse(self):
        require(self.reg("R8D") == 16, "unexpected radix")
        self.put(self.reg("RDX"), b"\x01")
        self.set("EAX", self.bank)

    def stream(self):
        self.set("R13", PE)
        self.set("RDI", 1)
        self.put(self.reg("RBP") - 0x80, u64(VTABLE))
        self.go(0xcb45d8)

    def manipulator(self):
        target = self.reg("RDX")
        require(target in (PE + 0x217670, PE + 0x238e60), "unexpected stream manipulator")
        # Both original MSVC functions return to the caller after applying the alignment flag.
        self.set("RIP", target)

    def setw(self):
        self.put(self.reg("RCX"), u64(self.width_call) + u64(self.reg("EDX")))
        self.set("RAX", self.reg("RCX"))

    def apply_width(self):
        self.width = self.reg("EDX")

    def insert(self):
        addr, size = self.reg("RDX"), self.reg("R8")
        require(size in (1, 2, 4), "fixed output token length")
        self.emit(bytes(self.cpu.mem_read(addr, size)), self.width, bool(self.word(self.reg("RCX") + 24, 4) & 0x40))

    def blank(self):
        self.set("R8", 1)
        self.insert()

    def newline(self):
        require(self.reg("RDX") == PE + 0x4a590, "expected endl callback")
        self.chunks.append("\n")

    def row(self):
        self.win_string(self.reg("RBP") + 0x190, self.row_labels[self.reg("EBX")].encode())
        self.set("EDI", 0)
        self.go(0xcb49a1)

    def observe(self):
        offset = self.reg("R15")
        require(offset == len(self.cells) < 256 and self.reg("R13") == PE, "shared view index")
        self.cells.append(self.word(PE + CACHE + offset, 1))

    def hex_value(self):
        value = self.reg("EDX")
        if self.reg("RCX") == self.reg("RBP") + 0x1f0:
            require(self.cells[-1] == value, "cached byte passed to formatter")
        self.win_string(self.reg("RCX"), self.digits[value].encode())
        self.set("RAX", self.reg("RCX"))

    def copy(self):
        require(self.reg("R8") == 2, "unexpected cell digit count")
        self.put(self.reg("RCX"), bytes(self.cpu.mem_read(self.reg("RDX"), 2)))

    def stream_result(self):
        data = "".join(self.chunks).encode()
        self.put(TEXT, data)
        self.put(self.reg("RBP") + 0x1d0, struct.pack("<QQQQ", TEXT, 0, len(data), len(data)))
        self.go(0xcb4e0b)

    def from_std(self):
        dest = self.reg("RCX")
        self.replies[dest] = self.win_data(self.reg("RDX")).decode()
        self.put(dest, u64(QDATA))
        self.set("RAX", dest)

    def refresh(self, bank, buffer, v, h):
        require(len(buffer) == 256, "expected single captured front buffer")
        self.reset(bank, v, h)
        self.put(PE + REQUESTED, bytes(2))
        self.put(PE + CACHE, buffer)
        for reg, value in (("RCX", PANEL), ("EDX", 0), ("R8D", 0)):
            self.set(reg, value)
        self.start(0xd9c1e0, 0xcb4ea6)
        require(self.reg("RIP") == PE + 0xcb4ea6 and self.word(PE + REQUESTED, 2) == bank,
                "PE endpoint or submitted selector")
        require(bytes(self.cells) == buffer, "PE viewer did not consume the entire existing buffer in order")


class WindowsProducer(Machine):
    """Replay the bounded worker loop; selector and read functions consume fixed fixtures only."""

    def __init__(self, image):
        super().__init__(image, PE)
        self.code(0xcb4f90, 0xcb5048)
        self.call(0x4d3ef0, self.read)
        self.call(0x4d85a0, self.select)

    def read(self):
        offset = self.reg("EDX")
        require(self.reg("RCX") == PANEL + 0x12 and offset == self.reads < 256, "sequential worker read")
        if self.reads == self.limit:
            self.cpu.emu_stop()
            return
        self.set("EAX", self.page[offset])
        self.reads += 1

    def select(self):
        require(self.reg("RCX") == PANEL + 0x12 and self.reg("DL") == 255 and self.reg("R8") == self.bank,
                "expected named bank selection")
        self.selections.append(self.bank)

    def capture(self, previous, requested, limit):
        require(previous in NAMES and requested in NAMES and 0 <= limit <= 256, "invalid fixed capture")
        self.page, self.bank, self.limit = fixed_page(requested), requested, limit
        self.reads, self.selections = 0, []
        self.put(PE + CACHE, fixed_page(previous))
        self.put(PE + REQUESTED, struct.pack("<H", requested))
        self.put(PE + 0x44fa818, b"\x01")
        self.put(PANEL + 0x10, struct.pack("<H", previous))
        self.set("RCX", PANEL)
        self.start(0xcb4f90, 0xcb501c)
        require(self.reg("RIP") == PE + (0xcb501c if limit == 256 else 0x4d3ef0), "worker slice endpoint")
        data = bytes(self.cpu.mem_read(PE + CACHE, 256))
        require(self.reads == limit and data == self.page[:limit] + fixed_page(previous)[limit:],
                "writer prefix / previous suffix")
        require(self.selections == ([] if previous == requested else [requested]), "worker selector cache")
        return data


def native_windows_digits(image):
    machine = Machine(image, PE)
    machine.code(0x4e39da, 0x4e3ab0)
    machine.imported(0xf8aa80, lambda: machine.set("EAX", ord(chr(machine.reg("ECX")).upper())))
    frame = STACK + 0x400
    digits = []
    for value in range(256):
        machine.win_string(frame + 0x30, format(value, "x").encode())
        machine.win_string(UI, b"")
        for reg, val in (("RBP", frame), ("RDI", UI), ("RSI", 0)):
            machine.set(reg, val)
        machine.start(0x4e39da, 0x4e3ab0)
        data = machine.win_data(UI)
        require(machine.reg("RIP") == PE + 0x4e3ab0 and data == f"{value:02X}".encode(), "PE digits")
        digits.append(data.decode())
    return digits


def native_row_labels(image, base):
    machine = Machine(image, base)
    if base:
        machine.code(0x4e3720, 0x4e38b4)
        machine.code(0x4520ab8, 0x4520ac0)
        machine.imported(0xf8aa80, lambda: machine.set("EAX", ord(chr(machine.reg("ECX")).upper())))
    else:
        machine.code(0x36faa0, 0x36fc10)
        machine.call(0x14a4f0, lambda: machine.set("EAX", ord(chr(machine.reg("EDI")).upper())))

        def empty_string():
            require(machine.reg("RSI") == machine.reg("RDX"), "row helper expected empty construction")
            machine.elf_string(machine.reg("RDI"), b"")

        machine.call(0x36d310, empty_string)
    result = {}
    for row in range(0, 256, 16):
        digits = format(row, "x").encode()
        if base:
            machine.win_string(UI, digits)
            machine.set("RCX", PANEL)
            machine.set("RDX", UI)
            machine.start(0x4e3720, 0x4e3889)
            data = machine.win_data(PANEL)
        else:
            machine.elf_string(UI, digits)
            machine.set("RDI", PANEL)
            machine.set("RSI", UI)
            machine.start(0x36faa0, STOP)
            data = bytes(machine.cpu.mem_read(machine.word(PANEL), machine.word(PANEL + 8)))
        require(machine.reg("RIP") == (PE + 0x4e3889 if base else STOP) and data == f"{row:02X}".encode(),
                "row label helper")
        result[row] = data.decode()
    return result


def publication(v, h):
    return ["vertical", ["get", "v", v], "horizontal", ["get", "h", h], ["textBrowser", 256],
            "vertical", ["restore", "v", v], "horizontal", ["restore", "h", h], ["processEvents", 0]]


def witness(name, viewer, expected_page, before_edit, pending, expected_prefix):
    v, h = viewer.current_scroll
    finished = pending is None
    expected_events = list(expected_prefix)
    if finished:
        expected_events += publication(v, h)
        require(viewer.browser == grid_text(expected_page), "grid text differs from independent oracle")
    require(viewer.events == expected_events, "wrong observed Qt call order")
    require(viewer.edit == (expected_prefix[0][1] if expected_prefix else before_edit), "wrong Value Hex")
    data = viewer.browser.encode()
    return dict(case=name, selected=NAMES[viewer.bank], cells=len(viewer.cells), cell_sha256=digest(bytes(viewer.cells)),
                grid_published=finished, pending_offset=pending, first_value_after=viewer.edit,
                first_value_armed=bool(viewer.word(PANEL + 0x30, 1)), grid_bytes=len(data),
                grid_sha256=digest(data), scroll_after=[v, h], events=viewer.events)


def scenarios(elf, pe, elf_path):
    linux_digits = [cell[2:] for cell in R3["native_hex_cells"](elf_path)]
    windows_digits = native_windows_digits(pe)
    require(linux_digits == windows_digits, "edition byte formatting differs")
    linux = LinuxViewer(elf, linux_digits, native_row_labels(elf, 0))
    windows = WindowsViewer(pe, windows_digits, native_row_labels(pe, PE))
    producer = WindowsProducer(pe)
    cases = {"linux": [], "windows": []}
    for index, (bank, limit, armed, label) in enumerate((
            (0, 0, True, "initial page has no available byte"), (0, 1, True, "one byte before first complete grid"),
            (0, 256, False, "complete after early Value Hex"), (2, 110, False, "new page still pending"),
            (2, 256, False, "completed board-control page"), (3, 255, False, "last TMC page byte pending"),
            (3, 256, False, "completed TMC page"), (0, 256, False, "return to the initial page"))):
        old_grid, old_edit = linux.browser, linux.edit
        require(bool(linux.word(PANEL + 0x30, 1)) == armed, "initial field gate")
        # Simulate a user editing the standalone value after the original one-shot update.
        if index == 3:
            old_edit = linux.edit = "7E"
        previous_bank = linux.word(PANEL + 0x44, 4)
        page = fixed_page(bank)
        v, h = 10 + index * 3, 2 + index * 7
        linux.refresh(bank, page, limit, v, h)
        require(linux.current_scroll == [v, h] and linux.selects == ([] if bank == previous_bank else [bank]),
                "ELF original widget position / named selection")
        if limit < 256:
            require(linux.browser == old_grid, "incomplete Linux sweep replaced the existing text")
        early = [["lineEdit_2", linux_digits[page[0]], 1]] if armed and limit else []
        row = witness(label, linux, page, old_edit, None if limit == 256 else limit, early)
        row["selector_changes"] = linux.selects
        cases["linux"].append(row)
    for index, (previous, requested, limit) in enumerate((
            (0, 0, 256), (0, 2, 0), (0, 2, 1), (0, 2, 16), (2, 3, 110), (2, 3, 111), (2, 3, 255),
            (2, 3, 256), (3, 3, 256))):
        if index == 1:
            windows.edit = "6A"
        old_edit = windows.edit
        page = producer.capture(previous, requested, limit)
        v, h = 70 - 3 * index, 1 + 7 * index
        windows.refresh(requested, page, v, h)
        require(windows.current_scroll == [v, h], "PE scroll restoration")
        early = [["lineEdit_2", windows_digits[page[0]], 1]] if index == 0 else []
        row = witness(f"{NAMES[previous]} to {NAMES[requested]}, {limit} producer bytes",
                      windows, page, old_edit, None, early)
        row.update(worker_selections=producer.selections, previous=NAMES[previous], producer_bytes=limit,
                   sample_6d_70=list(page[0x6d:0x71]))
        cases["windows"].append(row)
    return cases


ELF_SPANS = (
    ("MainWindow::on_actionRW_ECRAM_triggered", 0x8e6ee0, 0x8e6f41),
    ("Ui_rw_ecram::retranslateUi", 0x697970, 0x697bd2),
    ("Ui_rw_ecram::setupUi", 0x697be0, 0x69845d),
    ("rw_ecram::rw_ecram", 0x698460, 0x698641),
    ("rw_ecram::qt_static_metacall, index zero path", 0xa77f50, 0xa77f75),
    ("rw_ecram::refreshit", 0x698c20, 0x699c9a),
    ("row string-to-two-digit formatter", 0x36faa0, 0x36fc10),
    ("cell integer-to-two-digit formatter", 0x36fdd0, 0x37032b),
)
PE_SPANS = (
    ("MainWindow RW ECRAM menu slot", 0xbe1720, 0xbe1773),
    ("rw_ecram setup and translation", 0xcb5050, 0xcb5722),
    ("rw_ecram constructor", 0xcb3fa0, 0xcb4151),
    ("rw_ecram normal timer dispatch", 0xd9c1e0, 0xd9c211),
    ("rw_ecram GUI refresh", 0xcb44d0, 0xcb4f90),
    ("rw_ecram_Reader_Thread bounded sweep", 0xcb4f90, 0xcb5048),
    ("row string-to-two-digit formatter", 0x4e3720, 0x4e38b4),
    ("cell integer-to-two-digit formatter", 0x4e38c0, 0x4e3b68),
    ("left format manipulator", 0x217670, 0x21767f),
    ("right format manipulator", 0x238e60, 0x238e72),
)
ELF_PCS = (0x8e6efd, 0xa77f70, 0x69848d, 0x69849e, 0x6984e4, 0x698551, 0x698582,
           0x6985a6, 0x6985b7, 0x6985bc, 0x697cba, 0x697dff, 0x697ec0, 0x697edf, 0x697eee,
           0x698c62, 0x698c72, 0x698cac, 0x698cc3, 0x698f1a, 0x698f7b, 0x698fc7,
           0x699048, 0x69922b, 0x699300, 0x6993d6, 0x699450, 0x699453, 0x699462, 0x699479,
           0x6994a8, 0x6994aa, 0x6994ed, 0x699507, 0x69953e, 0x699554, 0x6995a3, 0x699416,
           0x699734, 0x699743, 0x6997f3, 0x6997fb, 0x699800, 0x69980c, 0x699814, 0x699819,
           0x699828, 0x699841, 0x69985a, 0x69985f, 0x699861)
PE_PCS = (0xbe173a, 0xcb3fdc, 0xcb4017, 0xcb400d, 0xcb4048, 0xcb4093, 0xcb40ca, 0xcb40e5,
          0xcb410d, 0xcb411e, 0xcb4127, 0xcb4133, 0xcb419f, 0xcb510a, 0xcb5237, 0xcb52e4,
          0xcb52f3, 0xcb5557, 0xd9c20b, 0xcb451e, 0xcb4529, 0xcb453c, 0xcb45ec, 0xcb4630,
          0xcb46d5, 0xcb48c4, 0xcb49b5, 0xcb4a07, 0xcb4a17, 0xcb4a1d, 0xcb4b44, 0xcb4bd7,
          0xcb4be2, 0xcb4bfe, 0xcb4c10, 0xcb4c66, 0xcb4d36, 0xcb4d3d, 0xcb4e26, 0xcb4e2f,
          0xcb4e35, 0xcb4e41, 0xcb4e4a, 0xcb4e50, 0xcb4e61, 0xcb4e7c, 0xcb4e97, 0xcb4e9d,
          0xcb4ea0, 0xcb4fc3, 0xcb4fd0, 0xcb4fd7, 0xcb4feb, 0xcb4ff7, 0xcb5000, 0xcb5007,
          0xcb500e, 0xcb5014, 0xcb501a, 0xcb5025)
ELF_LITERALS = {0x697983: "rw_ecram", 0x6979f6: "Offset Hex", 0x697a40: "Value Hex", 0x697ad4: "Bank Hex",
                0x697cbe: "lineEdit_2", 0x697e09: "textBrowser", 0x697e83: "Courier 10 Pitch",
                0x69817a: "lineEdit_3", 0x6984ee: "RW IOPort", 0x698537: "0", 0x698595: "1refreshit()",
                0x69859c: "2timeout()", 0x6994e6: "0x"}
PE_LITERALS = {0xcb509b: "rw_ecram", 0xcb5603: "Offset Hex", 0xcb5642: "Value Hex", 0xcb56c0: "Bank Hex",
               0xcb5113: "lineEdit_2", 0xcb5241: "textBrowser", 0xcb52ac: "Courier New", 0xcb5561: "lineEdit_3",
               0xcb4079: "RW ECRAM", 0xcb40b0: "0", 0xcb40ee: "1refreshit()", 0xcb40fd: "2timeout()",
               0xd9c19e: "rw_ecram_Reader_Thread"}


def source_evidence(image, base, spans, pcs, literals):
    dis = Cs(CS_ARCH_X86, CS_MODE_64)
    routines = []
    for name, start, end in spans:
        data = image.read(base + start, end - start)
        routines.append(dict(function=name, rva=hex(start), size=len(data), sha256=digest(data)))
    instructions = []
    for pc in sorted(set(pcs) | literals.keys()):
        inst = next(dis.disasm(image.read(base + pc, 15), pc, count=1))
        row = dict(rva=hex(pc), bytes=inst.bytes.hex(), instruction=f"{inst.mnemonic} {inst.op_str}".rstrip())
        if pc in literals:
            require(inst.mnemonic == "lea" and len(inst.bytes) == 7, "RIP-relative text reference")
            rel = struct.unpack_from("<i", inst.bytes, 3)[0]
            target = pc + inst.size + rel
            data = literals[pc].encode() + b"\0"
            require(image.read(base + target, len(data)) == data, "original text literal")
            row.update(literal=literals[pc], literal_rva=hex(target))
        instructions.append(row)
    return dict(file="Tool.exe" if base else "octool-linux/octool", sha256=digest(image.data),
                functions=sorted(routines, key=lambda r: int(r["rva"], 16)), instructions=instructions)


def build(elf_path, windows_path):
    elf = Image(elf_path, SHARED["ELF_SHA"])
    pe = Image(windows_path, SHARED["PE_SHA"])
    evidence = {"elf": source_evidence(elf, 0, ELF_SPANS, ELF_PCS, ELF_LITERALS),
                "windows": source_evidence(pe, PE, PE_SPANS, PE_PCS, PE_LITERALS)}
    for rva, target in ((0x1080ef8, 0xcb4f90), (0x1080ea8, 0xd9c190)):
        require(pe.read(PE + rva, 8) == u64(PE + target), "PE reader vtable mapping")
    require(pe.read(PE + 0x44fa818, 2) == b"\x01\x01", "PE file worker flags")
    evidence["windows"]["data_windows"] = [
        dict(rva=hex(rva), bytes=pe.read(PE + rva, size).hex(), role=role) for rva, size, role in
        ((0x1080ef8, 8, "reader thread run slot"), (0x1080ea8, 8, "reader Qt class identification slot"),
         (0x44fa818, 2, "file-initialized reader run / stopped bytes"))]
    cases = scenarios(elf, pe, elf_path)
    sample = grid_text(fixed_page(3))
    return dict(
        schema="octool.r7.wrx90-b-original.v1", platform="Pro WS WRX90E-SAGE SE", track="B",
        panel="CPU / RW ECRAM", baseline="ef08469", hardware_accessed=False,
        compared_baseline="R3 recovered the Linux bank scan, caching and two TMC cells. Its replay stopped "
                          "at the grid setter and skipped the one-shot Value Hex assignment and scrollbar state. "
                          "R6 WRX90E B covered the tr5_mb2 FCH clock panel.",
        originals=evidence,
        capture_scope={"named_pages": {str(k): v for k, v in NAMES.items()},
                       "bytes_per_page": 256,
                       "labels": "Project names for three permitted captures. Original Bank Hex is a line edit.",
                       "inputs": {v: digest(fixed_page(k)) for k, v in NAMES.items()}},
        original_behavior={
            "entry": "CPU / RW ECRAM opens a separate viewer. Linux title is RW IOPort. Windows title is RW ECRAM.",
            "initial": "Both constructors arm the first-value flag and set lineEdit_3 (Bank Hex) to the literal 0. "
                       "Both wire timeout() to refreshit() and start the timer at 2000 ms. PE also starts its reader.",
            "linux": "The pass compares the parsed selector with the cached selector, then synchronously consumes "
                     "the 256 bytes in order. A paused read leaves the previous complete textBrowser text visible.",
            "windows": "The GUI submits the requested selector at RVA 0x454e480, then reads the existing 256-byte "
                       "buffer at RVA 0x454e490. The worker checks for a bank change at the start of its sweep, "
                       "stores each reply immediately and revisits the selector after 256 replies. A UI refresh "
                       "between worker bytes can publish the new prefix and the previous suffix.",
            "value": "The first byte of the first available scan sets Value Hex (lineEdit_2, UI +0) to two uppercase "
                     "digits and clears the flag. Subsequent ordinary refreshes retain any existing edit, even on "
                     "bank changes. This setter can precede the first completed Linux grid.",
            "grid": "The header and each of 16 rows have 168 ASCII characters and a trailing LF. The row label "
                    "is left aligned in eight columns and the sixteen entries are right aligned in ten. Header "
                    "labels are 00..0F, row labels 00,10,..F0 and each cell uses 0x and two uppercase digits.",
            "qt": "QTextBrowser at UI+0x10 saves vertical then horizontal slider values. QTextEdit::setText is "
                  "followed by vertical then horizontal setValue and processEvents(0). Both scrollbar policies are "
                  "2 (AlwaysOn). Setup requests Courier 10 Pitch, 8 pt on ELF and Courier New on PE.",
        },
        example={"source_named_page": "tmc-storage", "header": sample.splitlines()[0],
                 "row_60": sample.splitlines()[7], "trailing_lf": sample.endswith("\n"),
                 "bytes": len(sample), "sha256": digest(sample.encode())},
        evidence_method="Unicorn starts both original Qt routers at normal index zero and runs the native read "
                        "loops, width/align instructions, cell prefix formation, one-shot edit and scrollbar calls. "
                        "Original integer and row helpers replay digit padding and casing on each edition. "
                        "C++ streams/short strings, toupper, canonical selection input, Qt widgets and the "
                        "read-only named page provider are modeled boundaries. No original is run as a process. "
                        "Windows worker prefixes execute its real scalar load/call/store/count loop in isolation.",
        scenarios=cases,
        counts=dict(elf_viewer_refreshes=len(cases["linux"]), windows_viewer_refreshes=len(cases["windows"]),
                    windows_worker_sweeps_or_prefixes=len(cases["windows"]),
                    elf_cells_observed=sum(c["cells"] for c in cases["linux"]),
                    windows_cells_observed=sum(c["cells"] for c in cases["windows"]),
                    windows_worker_bytes_stored=sum(c["producer_bytes"] for c in cases["windows"]),
                    complete_widget_publications=sum(c["grid_published"] for rows in cases.values() for c in rows),
                    original_integer_formatter_inputs_per_edition=256, original_row_formatter_inputs_per_edition=16,
                    image_spans=sum(len(v["functions"]) for v in evidence.values()),
                    instruction_windows=sum(len(v["instructions"]) for v in evidence.values()),
                    literal_references=len(ELF_LITERALS) + len(PE_LITERALS)),
        outstanding=["Real board EC content and timing, GUI thread scheduling and hardware response latency.",
                     "The captured Windows prefix is one controlled worker/GUI interleaving. Actual scheduling "
                     "can change bytes while a GUI sweep is already in progress.",
                     "Qt rendering metrics, scrolling clamp ranges and event-loop reentrancy are outside these "
                     "widget-call boundaries. FCH clock callback provenance remains a separate R6 question."])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--linux-zip", type=Path, default=ROOT / "dist/octool-linux.zip")
    parser.add_argument("--elf", type=Path)
    parser.add_argument("--windows", type=Path, default=ROOT.parent / "octool-windows/Tool.exe")
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    args = parser.parse_args()
    result = build(args.elf or Member(args.linux_zip), args.windows)
    encoded = (json.dumps(result, indent=2, ensure_ascii=False) + "\n").encode()
    if args.output:
        args.output.write_bytes(encoded)
    else:
        require(args.check.read_bytes().replace(b"\r\n", b"\n") == encoded, "archived WRX90E B replay differs")
    print(json.dumps(result["counts"], sort_keys=True))


if __name__ == "__main__":
    main()

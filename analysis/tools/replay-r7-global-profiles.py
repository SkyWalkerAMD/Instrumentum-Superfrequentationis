#!/usr/bin/env python3
"""Replay the original CPU Functions / CCX Profiles editor using two in-memory file dialogs."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import struct
import zipfile

from capstone import Cs, CS_ARCH_X86, CS_MODE_64
from capstone.x86 import X86_OP_IMM, X86_OP_MEM, X86_REG_RIP
import pefile
from unicorn import Uc, UC_ARCH_X86, UC_MODE_64
from unicorn import x86_const as x86


TOOLS = Path(__file__).resolve().parent
ROOT = TOOLS.parents[1]
BASE = runpy.run_path(str(TOOLS / "replay-board-w790.py"))
QT = runpy.run_path(str(TOOLS / "replay-tr5-first-apply-fields.py"))
require, u64 = BASE["require"], BASE["u64"]
NAMES = tuple(f"cx{i}" for i in range(16))
OFFSETS = (0x5c8, 0x5d8, 0x5e8, 0x5f8, 0x600, 0x628, 0x618, 0x5b0,
           0x538, 0x540, 0x548, 0x560, 0x568, 0x588, 0x580, 0x520)
PE_BASE = 0x140000000
STACK, PANEL, UI, WIDGET, VECTOR, ARENA, STUB = (0x65000000 + 0x10000*i for i in range(7))
STOP = BASE["STOP"]
WINDOWS = {
    "elf": {"save": (0x765f00, 0x766f89), "load": (0x765670, 0x765ef6),
            "metacall": (0xa67400, 0xa67787), "metacall_entry": (0xa67790, 0xa677b1),
            "method_table": (0x166f808, 0x166f8d0), "saved_path_init": (0x76182d, 0x761842),
            "amd_menu_action": (0x8e5490, 0x8e54e5), "dialog_title_and_tab": (0x76189e, 0x7618e3),
            "qlineedit_default": (0xddc650, 0xddc6c6), "shared_null": (0x181cb00, 0x181cb18),
            "visibility_suffix": (0x7637c8, 0x763b1f)},
    "pe": {"save": (0x654250, 0x654cdf), "load": (0x648e50, 0x6494e2),
           "metacall": (0xd8eab0, 0xd8eda8), "method_table": (0xd8ef44, 0xd8f010),
           "saved_path_init": (0x641c00, 0x641c0d), "amd_menu_action": (0xbdbfe0, 0xbdc032),
           "dialog_title_and_tab": (0x641e0c, 0x641e4f)},
}
SETUP = {"elf": (0x73f050, 0x74bcd1), "pe": (0x65b9c0, 0x66805d)}
SLOT = {"save": 11, "load": 12}
ELF_APIS = {
    0x1517890: "translate", 0x142ec90: "ascii", 0x142ee50: "utf8",
    0xe7c740: "save_dialog", 0xe7c310: "load_dialog", 0x1484ac0: "file_ctor",
    0x142b8d0: "assign", 0x14853a0: "open", 0x1576e30: "stream_ctor",
    0xddc6d0: "get_edit", 0x1576280: "write_string", 0x1576590: "write_literal",
    0x4e6070: "noop", 0x1487a90: "flush", 0x1488420: "close",
    0x15749a0: "stream_dtor", 0x1484880: "file_dtor", 0xe97a60: "notice",
    0x5077a0: "vector_grow", 0x1575490: "at_end", 0x1575c70: "read_line",
    0x1431730: "signed_decimal", 0xddc840: "set_edit", 0x14a2a0: "noop",
    0xddc4f0: "edit_with_initial_text", 0x1532bc0: "set_name", 0xd2b8d0: "hide",
    0x14c6b0: "menu_allocate", 0x761670: "menu_constructor", 0xd3fdc0: "show",
    0xd356f0: "attribute", 0xd33800: "set_title", 0xe46320: "select_tab",
}
PE_APIS = {
    "?tr@QMetaObject@@": "translate", "?fromAscii_helper@QString@@": "ascii",
    "?getSaveFileName@QFileDialog@@": "save_dialog", "?getOpenFileName@QFileDialog@@": "load_dialog",
    "??0QFile@@": "file_ctor", "??4QString@@": "assign", "?open@QFile@@": "open",
    "??0QTextStream@@": "stream_ctor", "?text@QLineEdit@@": "get_edit",
    "??6QTextStream@@QEAAAEAV0@AEBVQString@@@Z": "write_string",
    "??6QTextStream@@QEAAAEAV0@PEBD@Z": "write_literal", "??1QString@@": "noop",
    "?flush@QFileDevice@@": "flush", "?close@QFileDevice@@": "close",
    "??1QTextStream@@": "stream_dtor", "??1QFile@@": "file_dtor", "?information@QMessageBox@@": "notice",
    "?atEnd@QTextStream@@": "at_end", "?readLine@QTextStream@@": "read_line",
    "?toInt@QString@@": "signed_decimal", "?setText@QLineEdit@@": "set_edit",
    "??0QLineEdit@@QEAA@PEAVQWidget@@@Z": "edit_default", "?setObjectName@QObject@@": "set_name",
    "?fromUtf8@QString@@SA?AV1@PEBDH@Z": "utf8", "??0QString@@QEAA@XZ": "default_string",
    "?show@QWidget@@": "show", "?setAttribute@QWidget@@": "attribute",
    "?setWindowTitle@QWidget@@": "set_title", "?setCurrentIndex@QTabWidget@@": "select_tab",
}


def digest(value):
    return hashlib.sha256(value).hexdigest()


def register(name):
    return getattr(x86, "UC_X86_REG_" + name.upper())


class FixedBytes:
    def __init__(self, data):
        self.data = data

    def read_bytes(self):
        return self.data


class WindowsSignedQt:
    """Use the DLL's QString constructor and signed conversion with a synthetic CRT errno."""
    def __init__(self, path):
        raw = path.read_bytes()
        require(digest(raw) == BASE["QT_SHA"], "unexpected Qt5Core.dll")
        self.cpu = Uc(UC_ARCH_X86, UC_MODE_64)
        with pefile.PE(data=raw, fast_load=True) as dll:
            dll.parse_data_directories(directories=[0, 1])
            base = dll.OPTIONAL_HEADER.ImageBase
            mapped = dll.get_memory_mapped_image()
            self.cpu.mem_map(base, (len(mapped) + 4095) & ~4095)
            self.cpu.mem_write(base, mapped)
            exports = {s.name: s.address for s in dll.DIRECTORY_ENTRY_EXPORT.symbols}
            self.ctor, self.parser = (base + exports[name] for name in
                                     (b"??0QString@@QEAA@XZ", b"?toInt@QString@@QEBAHPEA_NH@Z"))
            require((self.ctor-base, self.parser-base) == (0x4190, 0xb5ff0), "Qt exports")
            errno_iat, = [s.address for lib in dll.DIRECTORY_ENTRY_IMPORT for s in lib.imports if s.name == b"_errno"]
        self.cpu.mem_map(STACK, 65536)
        self.descriptor, self.string, self.errno = STACK+0x1000, STACK+0x1100, STACK+0x1800
        self.cpu.mem_write(errno_iat, u64(STACK+0x1700))
        self.cpu.mem_write(STACK+0x1700, b"\x48\xb8" + u64(self.errno) + b"\xc3")
        self.invoke(self.ctor)
        self.default_data = int.from_bytes(self.cpu.mem_read(self.descriptor, 8), "little")
        require(bytes(self.cpu.mem_read(self.default_data, 8)) == struct.pack("<ii", -1, 0), "Qt default string")
        self.cpu.mem_write(self.descriptor, u64(self.string))

    def invoke(self, pc):
        stack, end = STACK+0x8ff8, STACK+0x800
        self.cpu.mem_write(stack, u64(end))
        for name, value in (("rcx", self.descriptor), ("rdx", 0), ("r8d", 10), ("rsp", stack)):
            self.cpu.reg_write(register(name), value)
        self.cpu.emu_start(pc, end, count=100000)
        require(self.cpu.reg_read(register("rip")) == end, "original Qt call did not return")

    def integer(self, text, signed):
        require(signed, "only the signed parser belongs to CCX Profiles")
        raw = text.encode("utf-16-le")
        require(len(raw) < 240, "witness exceeds inline Qt conversion storage")
        self.cpu.mem_write(self.string, struct.pack("<iiQQ", -1, len(raw)//2, 0, 24) + raw + bytes(2))
        self.cpu.mem_write(self.errno, bytes(4))
        self.invoke(self.parser)
        return struct.unpack("<i", struct.pack("<I", self.cpu.reg_read(register("eax"))))[0]


class Original:
    def __init__(self, kind, data):
        self.kind = kind
        self.base = PE_BASE if kind == "pe" else 0
        self.image = BASE["Image"](data, BASE["PE_SHA" if self.base else "ELF_SHA"])
        self.decoder = Cs(CS_ARCH_X86, CS_MODE_64)
        self.decoder.detail = True
        self.iat = {}
        if self.base:
            with pefile.PE(data=self.image.data, fast_load=True) as pe:
                pe.parse_data_directories(directories=[1])
                for lib in pe.DIRECTORY_ENTRY_IMPORT:
                    for imp in lib.imports:
                        name = (imp.name or b"").decode("ascii")
                        for prefix, operation in PE_APIS.items():
                            if name.startswith(prefix):
                                self.iat[imp.address-self.base] = operation
                                break

    def bytes(self, begin, end):
        return self.image.read(self.base+begin, end-begin)

    def rows(self, begin, end):
        return list(self.decoder.disasm(self.bytes(begin, end), begin))

    def fingerprint(self, begin, end):
        return {"rva": hex(begin), "bytes": end-begin, "sha256": digest(self.bytes(begin, end))}

    def literal(self, address):
        return self.bytes(address, address+120).split(b"\0", 1)[0]

    def call(self, ins):
        if ins.mnemonic != "call":
            return None
        op = ins.operands[0]
        if op.type == X86_OP_MEM and op.mem.base == X86_REG_RIP:
            return self.iat.get(ins.address + ins.size + op.mem.disp)
        if op.type == X86_OP_IMM:
            if op.imm == 0xddc650 and self.kind == "elf":
                return "edit_default"
            return ELF_APIS.get(op.imm) if self.kind == "elf" else None
        return None

    def layout(self):
        field_names = set(NAMES) | {"load_profile", "save_profile"}
        found = {}
        rows = self.rows(*SETUP[self.kind])
        for i, ins in enumerate(rows):
            if ins.mnemonic != "lea" or ins.operands[-1].type != X86_OP_MEM:
                continue
            mem = ins.operands[-1].mem
            if mem.base != X86_REG_RIP:
                continue
            raw = self.literal(ins.address + ins.size + mem.disp)
            name = raw.decode("ascii", errors="replace")
            if name not in field_names:
                continue
            store = next(r for r in reversed(rows[i-7:i]) if r.mnemonic == "mov" and
                         r.operands[0].type == X86_OP_MEM and
                         r.reg_name(r.operands[0].mem.base) == ("rsi" if self.base else "rbx"))
            off = store.operands[0].mem.disp
            end = next(r for r in rows[i+1:i+12] if self.call(r) == "set_name")
            ctor = None
            if name in NAMES:
                ctor = next(r.address for r in reversed(rows[i-22:i]) if self.call(r) == "edit_default")
                require(off == OFFSETS[NAMES.index(name)] - (16 if self.base else 0), "wrong editor membership")
            require(name not in found, "repeated field identity")
            found[name] = (off, ctor, store.address, ins.address, end.address+end.size)
        require(set(found) == field_names, "unresolved CCX form object")
        return found


def logical_lines(text):
    if not text:
        return []
    lines = text.split("\n")
    if not lines[-1]:
        lines.pop()
    return [line[:-1] if line.endswith("\r") else line for line in lines]


class Editor(BASE["Replay"]):
    """Only selected original slots, their two dispatch cases and form slices are executable."""
    def __init__(self, source, qt):
        super().__init__()
        self.src, self.qt = source, qt
        self.win = bool(source.base)
        self.fields = source.layout()
        self.widget_names = {WIDGET + 128*i: name for i, name in enumerate(NAMES)}
        self.member = PANEL + (0x1110 if self.win else 0x1020)
        self.put(STACK, bytes(0x10000))
        self.put(PANEL, bytes(0x2000))
        self.put(UI, bytes(0x1000))
        self.put(WIDGET, bytes(0x2000))
        self.put(VECTOR, bytes(0x1000))
        self.put(ARENA, bytes(0x10000))
        self.put(PANEL + (0x10f8 if self.win else 0x1008), u64(UI))
        self.put(UI, u64(UI+0x800))
        for start, end in WINDOWS[source.kind].values():
            self.map_source(start, end)
        if self.win:
            for index, (iat, op) in enumerate(sorted(source.iat.items())):
                addr = STUB + 16*index
                self.put(source.base+iat, u64(addr))
                self.install(addr, op)
            self.install(source.base+0x2a2290, "vector_grow")
            self.install(source.base+0xe51c68, "noop")
            self.install(source.base+0xe51c2c, "menu_allocate")
            self.install(source.base+0x641a70, "menu_constructor")
        else:
            for addr, op in ELF_APIS.items():
                self.install(addr, op)
        self.ptrs = {}
        self.cursor = ARENA
        self.texts = {}

    def map_source(self, begin, end):
        self.put(self.src.base+begin, self.src.bytes(begin, end))

    def install(self, address, operation):
        self.hook(address, lambda _mu, _pc, _size, _data: self.boundary(operation))

    def get(self, reg):
        return self.cpu.reg_read(register(reg))

    def set(self, reg, value):
        self.cpu.reg_write(register(reg), value)

    def word(self, addr):
        return int.from_bytes(self.cpu.mem_read(addr, 8), "little")

    def args(self, count):
        regs = ("rcx", "rdx", "r8", "r9") if self.win else ("rdi", "rsi", "rdx", "rcx", "r8", "r9")
        return [self.get(regs[i]) if i < len(regs) else self.word(self.get("rsp") + 8*(i+1 if self.win else i-5))
                for i in range(count)]

    def intern(self, text):
        if text not in self.ptrs:
            raw = text.encode("utf-16-le")
            data = struct.pack("<iiQQ", -1, len(raw)//2, 0, 24) + raw + bytes(2)
            addr = self.cursor
            self.cursor += (len(data)+7) & ~7
            require(self.cursor <= ARENA+65536, "QString arena exhausted")
            self.cpu.mem_write(addr, data)
            self.ptrs[text] = addr
        return self.ptrs[text]

    def qtext(self, obj):
        ptr = self.word(obj)
        _, size, _, off = struct.unpack("<iiQQ", self.cpu.mem_read(ptr, 24))
        return bytes(self.cpu.mem_read(ptr+off, size*2)).decode("utf-16-le") if size else ""

    def literal(self, arg):
        return self.src.literal(arg-self.src.base).decode()

    def output(self, addr, text):
        self.cpu.mem_write(addr, u64(self.intern(text)))
        return addr

    def boundary(self, op):
        a, b, c = self.args(3)
        result = 0
        if op in {"noop", "file_dtor", "stream_dtor", "stream_ctor"}:
            pass
        elif op == "vector_grow":
            # Provision capacity for all 16 ordinary editor pointers on the first insertion.
            require(self.word(a) == 0 and self.word(a+8) == 0, "unexpected second allocation")
            self.cpu.mem_write(VECTOR, u64(self.word(c)))
            self.cpu.mem_write(a, struct.pack("<QQQ", VECTOR, VECTOR+8, VECTOR+128))
            result = VECTOR
        elif op == "translate":
            result = self.output(b if self.win else a, self.literal(c))
        elif op == "ascii":
            text = self.literal(a)
            require(len(text.encode()) == b, "ASCII literal length")
            result = self.intern(text)
        elif op == "utf8":
            result = self.output(a, self.literal(b))
        elif op in {"save_dialog", "load_dialog"}:
            dest, parent, title, suggested, file_filter, selected_filter, flags = self.args(7)
            require(parent == PANEL and not selected_filter and not flags, "unexpected file dialog arguments")
            self.events.append(["dialog", self.qtext(title), self.qtext(suggested), self.qtext(file_filter)])
            result = self.output(dest, self.path)
        elif op == "file_ctor":
            self.filename = self.qtext(b)
            self.events.append(["file", self.filename])
        elif op == "assign":
            require(a == self.member, "unexpected string assignment")
            result = self.output(a, self.qtext(b))
            self.events.append(["remember", self.qtext(a)])
        elif op == "open":
            result = bool(self.filename and self.allowed and
                          (b == 0x12 or (b == 0x11 and self.filename in self.files)))
            self.events.append(["open", b, result])
            if result and b == 0x11:
                self.remaining = iter(logical_lines(self.files[self.filename]))
                self.next_line = next(self.remaining, None)
            elif result:
                self.written = []
        elif op == "get_edit":
            dest, widget = (b, a) if self.win else (a, b)
            name = self.widget_names[widget]
            self.reads.append(name)
            result = self.output(dest, self.texts[name])
        elif op in {"write_string", "write_literal"}:
            self.written.append(self.qtext(b) if op == "write_string" else self.literal(b))
            result = a
        elif op == "at_end":
            result = self.next_line is None
        elif op == "read_line":
            require(c == 0 and self.next_line is not None, "readLine arguments")
            result = self.output(b if self.win else a, self.next_line)
            self.next_line = next(self.remaining, None)
        elif op == "signed_decimal":
            require(not b and c == 10, "QString::toInt arguments")
            text = self.qtext(a)
            result = self.qt.integer(text, True)
            self.conversions.append([text, result])
        elif op == "set_edit":
            name, text = self.widget_names[a], self.qtext(b)
            self.texts[name] = text
            self.edits.append([name, text])
        elif op == "notice":
            _, title, body, buttons, default = self.args(5)
            require(a == PANEL, "notice parent")
            self.events.append(["notice", self.qtext(title), self.qtext(body), buttons, default])
        elif op == "flush":
            self.events.append(["flush", self.flush_ok])
            result = self.flush_ok
        elif op == "close":
            if self.action == "save":
                self.files[self.filename] = "".join(self.written)
            self.events.append(["close"])
        elif op in {"edit_with_initial_text", "edit_default"}:
            name = self.widget_names[a]
            self.texts[name] = "" if self.win else self.qtext(b)
            result = a
        elif op == "set_name":
            name = self.qtext(b)
            require(self.widget_names[a] == name, "wrong object or field name during initialization")
            self.initialized.append(name)
        elif op == "default_string":
            result = self.output(a, "")
        elif op == "hide":
            require(b == 1, "unexpected visibility operation")
            self.hidden.append(a)
        elif op == "menu_allocate":
            require(a == (0x1118 if self.win else 0x1028), "CPU Functions object size")
            result = PANEL
        elif op in {"menu_constructor", "show", "attribute"}:
            require(a == PANEL, "wrong CPU Functions instance")
            if op == "menu_constructor":
                require(not b, "CPU Functions has an unexpected parent")
            self.menu.append([op, b, bool(c)] if op == "attribute" else [op])
            result = PANEL
        elif op == "set_title":
            require(a == PANEL, "window title owner")
            self.title = self.qtext(b)
        elif op == "select_tab":
            require(a == UI+0x800, "tab widget owner")
            self.initial_tab = b
        else:
            raise AssertionError(op)
        self.set("rax", int(result) & 0xffffffffffffffff)

    def execute(self, begin, end, registers=()):
        for name, value in registers:
            self.set(name, value)
        start = self.src.base+begin
        stop = self.src.base+end if end is not None else STOP
        self.cpu.emu_start(start, stop, count=16000)
        require(self.get("rip") == stop, f"unexpected control flow in {self.src.kind} at {self.get('rip'):#x}")

    def initialize(self):
        self.initialized = []
        sp = STACK+0x7ff8
        self.menu = []
        self.cpu.mem_write(sp, u64(STOP))
        self.execute(WINDOWS[self.src.kind]["amd_menu_action"][0], None, (("rsp", sp),))
        require(self.menu == [["menu_constructor"], ["show"], ["attribute", 0x4c, True],
                              ["attribute", 0x37, True]], "AMD action did not construct and show the panel")
        for widget, name in self.widget_names.items():
            off, start, _, _, end = self.fields[name]
            self.map_source(start, end)
            self.cpu.mem_write(sp, u64(widget))
            regs = (("rcx", widget), ("rdx", UI), ("rsi", UI), ("rbx", widget), ("rbp", STACK+0x3000)) if self.win else (
                ("rdi", widget), ("rsi", UI), ("rbx", UI), ("rbp", STACK+0x3000))
            self.execute(start, end, (("rsp", sp), *regs))
            require(self.word(UI+off) == widget and self.texts[name] == "", "initial field value")
        require(self.initialized == list(NAMES), "incomplete editor initialization")
        begin, end = WINDOWS[self.src.kind]["saved_path_init"]
        regs = (("rsi", PANEL),) if self.win else (("rbp", PANEL),)
        self.execute(begin, end, (("rsp", sp), *regs))
        require(self.qtext(self.member) == "", "initial saved path")
        self.execute(*WINDOWS[self.src.kind]["dialog_title_and_tab"], (("rsp", sp), *regs))
        require((self.title, self.initial_tab) == ("CPU Functions", 0), "initial title/tab")
        return {"amd_menu_events": self.menu, "window_title": self.title, "tab_index_at_initial_selection": self.initial_tab,
                "editor_count": len(self.initialized), "initial_text": "", "initial_save_path": "",
                "qt_default_boundary": "original ELF QLineEdit default delegates to the original shared-null QString" if not self.win
                else "PE calls imported QLineEdit(QWidget*) with a mock default; the original Qt5Core default QString was replayed separately"}

    def visibility(self):
        if self.win:
            return []
        observations = []
        for n in (2, 8, 10, 14):
            self.hidden = []
            # Distinguish adjacent caption and editor pointers for the original setHidden calls.
            for off in range(0x510, 0x630, 8):
                if not self.word(UI+off):
                    self.put(UI+off, u64(WIDGET+0x1000+off))
            self.execute(0x7637c8, 0x763cb7, (("rsp", STACK+0x7ff8), ("rbp", PANEL), ("r13d", n)))
            hidden = [self.widget_names[w] for w in self.hidden if w in self.widget_names]
            require(hidden == list(reversed(NAMES[n:])) and len(self.hidden) == 2*len(hidden), "editor/label visibility")
            observations.append({"constructor_count_operand": n, "hidden_editors_in_order": hidden,
                                 "hidden_editor_and_label_calls": len(self.hidden)})
        return observations

    def run_action(self, kind, path, allowed, flush_ok):
        self.action, self.path, self.allowed, self.flush_ok = kind, path, allowed, flush_ok
        self.events, self.edits, self.conversions, self.reads = [], [], [], []
        sp = STACK+0x7ff8
        self.cpu.mem_write(sp, u64(STOP))
        if self.win:
            entry = WINDOWS["pe"]["metacall"][0]
            regs = (("rcx", PANEL), ("edx", 0), ("r8d", SLOT[kind]), ("r9", 0))
        else:
            entry = WINDOWS["elf"]["metacall_entry"][0]
            regs = (("rdi", PANEL), ("esi", 0), ("edx", SLOT[kind]), ("rcx", 0))
        self.execute(entry, None, (("rsp", sp), *regs))
        return {"events": self.events, "field_reads": self.reads, "signed_conversions": self.conversions,
                "field_writes": self.edits, "last_save_path": self.qtext(self.member),
                "editor_text": [self.texts[n] for n in NAMES], "files": dict(sorted(self.files.items()))}


def fixtures():
    empty = [""] * 16
    seeded = [str(4000+i) for i in range(16)]
    mixed = ["", "0", "  +0042 ", "-7", "3.5", "000", "auto", "2147483647",
             "-2147483648", "4100", "0x10", "4 1", "+0", " ", "8", "１５"]
    return [
        ("new-form-save-and-reopen", empty, {}, [("save", "blank.sav", True), ("load", "blank.sav", True)]),
        ("all-sixteen-positions", empty, {"sixteen.sav": "\n".join(seeded)},
         [("load", "sixteen.sav", True), ("save", "copy.sav", True)]),
        ("selected-path-then-both-cancels", seeded, {}, [("save", "custom.sav", True), ("load", "", True),
                                                         ("save", "", True), ("load", "custom.sav", True)]),
        ("failed-open-with-nonempty-path", seeded, {}, [("save", "denied.sav", False), ("load", "missing.sav", True)]),
        ("existing-rejected-load", seeded, {"kept.sav": "12\n"}, [("load", "kept.sav", False)]),
        ("existing-file-overwrite", mixed, {"profile.sav": "outdated\n"}, [("save", "profile.sav", True)]),
        ("flush-error-at-mock-device", mixed, {}, [("save", "flush.sav", True, False)]),
        ("short-file-and-empty-file", seeded, {"short.sav": "0\r\n -0042 \r\n", "empty.sav": ""},
         [("load", "short.sav", True), ("load", "empty.sav", True)]),
        ("save-and-load-into-same-edits", mixed, {}, [("save", "mixed.sav", True), ("load", "mixed.sav", True)]),
        ("load-into-different-edits", seeded, {"mixed.sav": "\n".join(mixed)+"\n"}, [("load", "mixed.sav", True)]),
        ("decimal-spelling", seeded, {"syntax.sav": "\n".join(
            ["+0001", "-0", "0", "", "text", "1.25", "0x10", "  -17  ", "2147483647",
             "-2147483648", "2147483648", "-2147483649", "\u00a07\u3000", "\u22128", "７", "21"])+"\n"},
         [("load", "syntax.sav", True)]),
        ("independent-default-filename", mixed, {"second.sav": "123"}, [
            ("save", "first.sav", True), ("load", "second.sav", True), ("save", "third.sav", True)]),
    ]


def model(kind, path, allowed, flush_ok, texts, files, last):
    """Independent expected observations for the ordinary, bounded form fixtures."""
    saving = kind == "save"
    success = bool(path and allowed and (saving or path in files))
    events = [["dialog", "Save Profile" if saving else "Load Profile", "profile.sav", "Profiles (*.sav)"],
              ["file", path]]
    if saving:
        events.append(["remember", path])
        last = path
    events.append(["open", 0x12 if saving else 0x11, success])
    gets, parsed, sets = [], [], []
    if not success:
        events.append(["notice", ".." if saving else "Error", "File not saved" if saving else "Profile not loaded",
                       0x400, 0])
    elif saving:
        for name, value in zip(NAMES, texts):
            gets.extend([name]*(2 if value else 1))
        files[path] = "".join((value or "0")+"\n" for value in texts)
        events.extend([["flush", flush_ok], ["close"]])
    else:
        for i, line in enumerate(logical_lines(files[path])):
            value = QT["model_integer"](line, True)
            parsed.append([line, value])
            if value:
                sets.append([NAMES[i], line])
                texts[i] = line
        events.append(["close"])
    return {"events": events, "field_reads": gets, "signed_conversions": parsed, "field_writes": sets,
            "last_save_path": last, "editor_text": list(texts), "files": dict(sorted(files.items()))}


def evidence(source, editor):
    kind = source.kind
    rows = {}
    for name, (off, start, store, literal, end) in editor.fields.items():
        rows[name] = {"member_offset": hex(off), "name_load": hex(literal), "member_store": hex(store),
                      "binding": source.fingerprint(start if start is not None else store, end)}
    caption_sites = {"elf": {"page": 0x73cb24, "load": 0x73c923, "save": 0x73c957,
                             "action_object": 0x8e0b8d, "action_caption": 0x8de5a7,
                             "perf_bias_default": 0x73c2f9, "perf_bias_tab": 0x73c5ca},
                     "pe": {"page": 0x65a415, "load": 0x65a149, "save": 0x65a191,
                            "action_object": 0xbe7a49, "action_caption": 0xbe5d1d,
                            "perf_bias_default": 0x659829, "perf_bias_tab": 0x659ca5}}[kind]
    labels = {"page": "CCX Profiles", "load": "Load Profile", "save": "Save Profile", "action_object": "AMDcpu",
              "action_caption": "AMD", "perf_bias_default": "Defaults", "perf_bias_tab": "Perf Bias"}
    captions = {}
    for name, pc in caption_sites.items():
        ins, = source.rows(pc, pc+7)
        require(ins.mnemonic == "lea" and ins.operands[-1].mem.base == X86_REG_RIP, "caption load")
        addr = pc+7+ins.operands[-1].mem.disp
        value = source.literal(addr).decode()
        require(value == labels[name], "unexpected caption")
        captions[name] = {"value": value, "code": source.fingerprint(pc, pc+7),
                          "string": source.fingerprint(addr, addr+len(value)+1)}
    return {"sha256": digest(source.image.data), "address_unit": "ELF virtual address" if not source.base else "PE RVA",
            "coordinates": {name: source.fingerprint(*bounds) for name, bounds in WINDOWS[kind].items()},
            "widget_bindings": dict(sorted(rows.items())), "captions": captions}


def build(args):
    if args.elf:
        elf_input = args.elf
    else:
        with zipfile.ZipFile(args.linux_zip) as archive:
            elf_input = FixedBytes(archive.read("octool-linux/octool"))
    originals, results, by_edition = {}, {}, {}
    parsers = {"elf": QT["OriginalQt"](elf_input), "pe": WindowsSignedQt(args.qt_core)}
    for kind, path in (("elf", elf_input), ("pe", args.windows)):
        source = Original(kind, path)
        editor = Editor(source, parsers[kind])
        init = editor.initialize()
        visible = editor.visibility()
        originals[kind] = evidence(source, editor)
        count = {"amd_menu_runs": 1, "title_and_initial_tab_slices": 1,
                 "form_field_binding_slices": len(editor.initialized), "saved_path_init_slices": 1,
                 "visibility_suffix_runs": len(visible), "save_slots": 0, "load_slots": 0,
                 "qt_signed_conversions": 0, "ui_set_text_calls": 0, "ui_text_getters": 0,
                 "model_action_comparisons": 0, "cross_edition_action_comparisons": 0}
        for name, initial, seeded_files, actions in fixtures():
            editor.files = dict(seeded_files)
            editor.texts = dict(zip(NAMES, initial))
            editor.output(editor.member, "")
            expected_text, expected_files, remembered = list(initial), dict(seeded_files), ""
            observations = []
            for action, selected, allowed, *flush_state in actions:
                flush_ok = flush_state[0] if flush_state else True
                observed = editor.run_action(action, selected, allowed, flush_ok)
                expected = model(action, selected, allowed, flush_ok, expected_text, expected_files, remembered)
                for key in expected:
                    require(observed[key] == expected[key], f"{kind} {name} {key}: {observed[key]!r} vs {expected[key]!r}")
                remembered = expected["last_save_path"]
                count[action+"_slots"] += 1
                count["qt_signed_conversions"] += len(observed["signed_conversions"])
                count["ui_set_text_calls"] += len(observed["field_writes"])
                count["ui_text_getters"] += len(observed["field_reads"])
                count["model_action_comparisons"] += 1
                observations.append(observed)
            case = {"initial_editor_text": initial, "initial_files": seeded_files, "actions": actions,
                    "observations": observations}
            if kind == "elf":
                results[name] = case
            else:
                require(results[name] == case, f"PE and ELF differ in {name}")
                count["cross_edition_action_comparisons"] += len(observations)
        by_edition[kind] = {"initialization": init, "visibility": visible, "counts": count}
    windows_parser = parsers["pe"]
    return {"schema": "octool.r7.global-ccx-profile-evidence.v1", "baseline": "ef0846966ca380b03d87546c1da618b506dde429",
            "surface": "AMD menu action / CPU Functions / CCX Profiles", "operation_ids": SLOT, "field_order": list(NAMES),
            "source_artifacts": originals,
            "windows_qt_core": {"sha256": BASE["QT_SHA"], "signed_conversion_rva": "0xb5ff0", "default_ctor_rva": "0x4190",
                                "default_shared_data_rva": hex(windows_parser.default_data-0x180000000)},
            "behavior": [
                "Save and Load open independent QFileDialogs. Both offer profile.sav with filter Profiles (*.sav) on every invocation.",
                "Save assigns the selected path to the instance before trying to open it. Load leaves that stored path alone.",
                "Save requests WriteOnly|Text (0x12); empty edits emit 0, other edits emit their original spelling. All 16 rows have a trailing logical LF.",
                "Load requests ReadOnly|Text (0x11). Each input line advances the field position. A nonzero signed decimal conversion publishes the unmodified line. Missing, zero, and unparseable rows retain their previous edits.",
                "An empty selection reaches QFile::open. A failed save displays the informational title '..' and body 'File not saved'; a failed load displays 'Error' and 'Profile not loaded'. Both request button 0x400 and no default override.",
                "The save slot calls QFileDevice::flush, then close, then the stream destructor. A false mock flush return still reaches close without a notice. Mock output records the logical stream text.",
                "Constructor visibility can hide editor/label pairs. The save/load slots enumerate all 16 controls without consulting visibility.",
            ],
            "baseline_comparison": {"paths": ["gui/core/board_panel.cpp", "gui/intelmemorypanel.cpp", "gui/amdpmpanel.cpp"],
                                    "observation": "The baseline board capture parser consumes schema-tagged JSON; Intel memory snapshot Save uses QSaveFile and returns on an empty selection; AMD PM opens snapshots or raw telemetry. Those capture formats do not implement this positional editor file."},
            "execution": by_edition, "fixture_count": len(results), "fixtures": results,
            "boundaries": {"hardware_accessed": False, "private_profiles_read": False, "originals_executed_natively": False,
                           "native": "Original x86-64 Qt dispatch and complete original save/load slots, plus signed QString conversion on each edition. All external I/O and widget state stay in memory.",
                           "initialization": "Field-binding islands end at QObject::setObjectName. The ELF parser and constructor data are original; PE QLineEdit(QWidget*) is an import boundary. The visibility runs enter a bounded ELF constructor suffix with a supplied count. Global platform identification, complete constructor execution and board-to-count routing remain unresolved.",
                           "model": "Qt file dialogs, file open/status, stream I/O and widgets are in-memory stand-ins. The stored value is logical text; OS codecs, physical line endings, delayed I/O errors and filesystem durability were not verified. The selected fixture files contain at most 16 logical lines.",
                           "defaults": "Verified defaults are empty new editors, the empty last-save path, suggested filename, and empty-to-zero save behavior. A CCX Profiles reset-to-defaults action is unresolved. The Defaults radio on the separate Perf Bias tab has a different owner.",
                           "scope": "CCX Profiles only. Other controls' profiles, device application, and startup auto-restore remain unverified."}}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", type=Path)
    parser.add_argument("--linux-zip", type=Path, default=ROOT / "dist/octool-linux.zip")
    parser.add_argument("--windows", type=Path, default=ROOT.parent / "octool-windows/Tool.exe")
    parser.add_argument("--qt-core", type=Path)
    choice = parser.add_mutually_exclusive_group(required=True)
    choice.add_argument("--output", type=Path)
    choice.add_argument("--check", type=Path)
    args = parser.parse_args()
    args.qt_core = args.qt_core or args.windows.with_name("Qt5Core.dll")
    report = build(args)
    encoded = (json.dumps(report, ensure_ascii=False, indent=2)+"\n").encode()
    if args.check:
        require(args.check.read_bytes() == encoded, "archived CCX profile report differs")
    else:
        args.output.write_bytes(encoded)
    print(json.dumps({kind: value["counts"] for kind, value in report["execution"].items()}, sort_keys=True))


if __name__ == "__main__":
    main()

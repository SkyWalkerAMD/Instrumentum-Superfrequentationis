#!/usr/bin/env python3
"""Replay original OCTool presentation paths and Qt dialog/close decisions with an in-memory event loop."""

import argparse
from collections import Counter
from dataclasses import dataclass
import hashlib
import json
from pathlib import Path
import runpy
import struct
from zipfile import ZipFile

import pefile
from unicorn import Uc, UC_ARCH_X86, UC_HOOK_CODE, UC_MODE_64
from unicorn import x86_const


TOOLS = Path(__file__).resolve().parent
ROOT = TOOLS.parents[1]
ORIGINAL = runpy.run_path(str(TOOLS / "check-r4-evidence.py"))
QTWIDGETS_SHA = "9e38324e796eb66200498dbfdcda8ac92f92155a9accdc6c97f92f475ea4c8c2"
PANEL, CHILD, PRIVATE, DATA, REF, VTABLE, BUTTONS, BUTTON, LIST, OTHER, APP = (
    0x60000000 + 0x1000 * i for i in range(11))
STACK, TLS, HEAP, STUB, STOP = 0x61008000, 0x62000000, 0x63000000, 0x64000000, 0x65000000
OK, CANCEL = 0x400, 0x400000

# Half-open original ranges. Board cases enter after numeric operations and stop
# after the call that disposes of their local box. No board operation is mapped.
RANGES = {
    "elf": {
        "intel dispatch": (0xa6eb90, 0xa6ec91), "secondary window": (0x847060, 0x8470b5),
        "secondary closeEvent": (0x6ade90, 0x6ade95),
        "W790 dispatch": (0xa7c570, 0xa7c5cd), "W790 prefix": (0xa2d180, 0xa2d1af),
        "W890 dispatch": (0xa7c910, 0xa7c975), "W890 prefix": (0xa3f9d0, 0xa3f9fe),
        "TR5 dispatch": (0xa797a0, 0xa797fd), "TR5 prefix": (0x9c8480, 0x9c84be),
        "TR5 title local": (0x9c8889, 0x9c888e), "TR5 body local": (0x9c892f, 0x9c8934),
        "TR5 message local": (0x9c8992, 0x9c8997),
        "profile picker and failure": (0x855e00, 0x856030),
        "W790 notice": (0xa2d696, 0xa2d74f), "W890 notice": (0xa3fe68, 0xa3ff21),
        "TR5 fallback notice": (0x9c89e2, 0x9c8a96),
        "information wrapper": (0xe97a60, 0xe97a7a), "modal helper": (0xe97830, 0xe97a5e),
        "QWidget close": (0xd3d420, 0xd3d446), "Qt close helper": (0xd3d0e0, 0xd3d3f3),
    },
    "windows": {
        "intel dispatch": (0xd93e30, 0xd93ed0), "secondary window": (0x7f5ce0, 0x7f5d32),
        "secondary closeEvent": (0x1d1bc0, 0x1d1bc3),
        "W790 dispatch": (0xda2770, 0xda27b7), "W790 prefix": (0xd5b490, 0xd5b4ac),
        "W890 dispatch": (0xda29f0, 0xda2a3c), "W890 prefix": (0xd65c00, 0xd65c19),
        "TR5 dispatch": (0xd9db40, 0xd9db87), "TR5 prefix": (0xce03c0, 0xce03dd),
        "profile picker and failure": (0x7f0fc0, 0x7f114c), "profile return": (0x7f2ec9, 0x7f2f08),
        "W790 notice": (0xd5b86b, 0xd5b90b), "W890 notice": (0xd65f4d, 0xd65fed),
        "TR5 fallback notice": (0xce08ba, 0xce0972),
    },
    "qtwidgets": {
        "information wrapper": (0x212bd0, 0x212bf6), "modal helper": (0x214bf0, 0x214da6),
        "QWidget close": (0x3b7d0, 0x3b7de), "Qt close helper": (0x3b7f0, 0x3bae1),
    },
}
ANCHORS = {
    "elf": {
        "W790 panel and stack local": 0xa2d1a7, "W890 panel and stack local": 0xa3f9f6,
        "TR5 panel": 0x9c848d, "TR5 title reference": 0x9c8889, "TR5 body reference": 0x9c892f,
        "TR5 local": 0x9c8992, "secondary constructor": 0x84707d, "secondary attribute tail": 0x8470b0,
        "file picker": 0x855ec3, "file failure": 0x855f62, "profile success boundary": 0x856030,
        "modal with distinct parent": 0xa3fec8, "modal constructor": 0xe9787e, "modal exec": 0xe97951,
        "deferred deletion": 0xd3d3de,
    },
    "windows": {
        "W790 panel in RDI": 0xd5b4a5, "W890 panel in RDI": 0xd65c12, "TR5 panel in RDI": 0xce03da,
        "secondary constructor": 0x7f5cfa, "secondary constructor vtable": 0x50dbc9,
        "secondary attribute tail": 0x7f5d2c, "file picker": 0x7f107c, "file failure": 0x7f10ca,
        "profile success boundary": 0x7f114c, "modal with distinct parent": 0xd65fbe,
    },
    "qtwidgets": {"modal constructor": 0x214c67, "modal exec": 0x214d24, "deferred deletion": 0x3ba61},
}
BOARD = {
    "w790-apply": ("W790 notice", "w790_mb", 0xa2c390, 0xd5b990),
    "w890-apply": ("W890 notice", "w890_mb", 0xa3e080, 0xd66680),
    "tr5-fallback-apply": ("TR5 fallback notice", "tr5_mb", 0x9c63d0, 0xce1390),
}
CASES = {name: ("acknowledge", "hold", "exec-minus-one", "refresh-pending") for name in BOARD}
CASES["w890-apply"] += ("hold-then-acknowledge",)
CASES["intel-load-profile"] = ("cancel", "unavailable", "selected", "cancel-hold", "picker-pending",
                              "cancel-then-acknowledge")
CASES["intel-xoc"] = ("open", "accepted", "ignored", "last-window", "ignore-then-accept")
# Class, static metaobject, optional jump table and table width in the two builds.
ROUTES = {
    "intel_ctl": ("intel", 0x1c1e800, 0x450a3c0, 0x1678e50, 0xd93ed0, 80),
    "w790_mb": ("W790", 0x1c2ce00, 0x451ca80, 0x168d7c8, None, 20),
    "w890_mb": ("W890", 0x1c2d2c0, 0x451cdb0, 0x168dc88, 0xda2a3c, 24),
    "tr5_mb": ("TR5", 0x1c29ea0, 0x45176f0, 0x168a048, None, 20),
}
SLOTS = {
    "w790-apply": "on_pushButton_clicked", "w890-apply": "on_pushButton_2_clicked",
    "tr5-fallback-apply": "on_pushButton_2_clicked", "intel-xoc": "on_pushButton_9_clicked",
    "intel-load-profile": "on_pushButton_12_clicked",
}


def check(condition, detail):
    if not condition:
        raise ValueError(detail)


def hash_bytes(data):
    return hashlib.sha256(data).hexdigest()


def metadata(src, owner):
    start = ROUTES[owner][2 if src.base else 1]
    _, strings, data, call = struct.unpack("<4Q", src.read(start, 32))
    strings, data = strings - src.base, data - src.base

    def label(index):
        addr = strings + 24 * index
        _, size, _, _, delta = struct.unpack("<iIIIq", src.read(addr, 24))
        return src.read(addr + delta, size).decode()

    header = struct.unpack("<14I", src.read(data, 56))
    check(label(header[1]) == owner, f"{owner} QMetaObject class name")
    expected = {SLOTS[entrance] for entrance in CASES
                if (BOARD[entrance][1] if entrance in BOARD else "intel_ctl") == owner}
    methods = {}
    for idx in range(header[4]):
        record = struct.unpack("<5I", src.read(data + 4 * header[5] + 20 * idx, 20))
        name = label(record[0])
        if name in expected:
            methods[name] = idx
    check(methods.keys() == expected, f"{owner} selected metacall entries")
    return {"metaobject_rva": hex(start), "dispatcher_rva": hex(call-src.base), "methods": methods}


def imports(src):
    pe = pefile.PE(data=src.data, fast_load=True)
    pe.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_IMPORT"]])
    result = {item.address-src.base: item.name.decode() for dll in pe.DIRECTORY_ENTRY_IMPORT
              for item in dll.imports if item.name}
    pe.close()
    return result


def intel_controls(src):
    rows = [
        ("pushButton_9", "XOC", 0x7fbd62, 0x7fbd6f, 0x7f781f, 0x7f7831, 0x7f7853),
        ("pushButton_12", "Load Profile", 0x801fe2, 0x801fef, 0x7f8acf, 0x7f8ae1, 0x7f8b03),
    ] if src.base else [
        ("pushButton_9", "XOC", 0x83dc71, 0x83dc7d, 0x838dfb, 0x838e10, 0x838e22),
        ("pushButton_12", "Load Profile", 0x83df81, 0x83df8d, 0x838fb8, 0x838fc5, 0x838fd7),
    ]
    output = {}
    for name, caption, store, name_ref, load, text_ref, setter in rows:
        write, read = src.read(store, 7), src.read(load, 7)
        check(write[1] == 0x89 and read[1] == 0x8b and write[3:] == read[3:], "Ui widget member")
        for reference, text in ((name_ref, name), (text_ref, caption)):
            raw = src.read(reference, 7)
            check(raw[1] == 0x8d and raw[2] & 0xc7 == 5, "literal LEA")
            rva = reference+7+struct.unpack_from("<i", raw, 3)[0]
            check(src.read(rva, len(text)+1) == text.encode()+b"\0", "control literal")
        output[name] = {"caption": caption, "ui_member": hex(int.from_bytes(read[3:], "little")),
                        "setup_store": hex(store), "object_name_rva": hex(name_ref),
                        "retranslate_load": hex(load), "caption_rva": hex(text_ref), "set_text_call": hex(setter)}
    output["connect_slots_by_name_call"] = hex(0x802e74 if src.base else 0x843a02)
    return output


@dataclass(frozen=True)
class Case:
    edition: str
    entrance: str
    response: str


class Replay:
    """Only selected UI ranges and typed synthetic boundaries are executable."""
    def __init__(self, case, sources, tables, meta):
        self.case, self.tables = case, tables
        self.pe = case.edition == "windows"
        self.app = sources[case.edition]
        self.qt = sources["qtwidgets"] if self.pe else self.app
        self.uc = Uc(UC_ARCH_X86, UC_MODE_64)
        self.pages, self.hooks, self.allowed, self.observers = set(), {}, [], {}
        self.events, self.pc, self.known_strings = [], Counter(), {}
        self.next_stub, self.next_string = STUB, HEAP
        self.name = BOARD[case.entrance][1] if case.entrance in BOARD else "intel_ctl"
        self.meta = meta[self.name]
        self.temporary = self.dialog = self.file = 0
        self.pending = None
        self.outcome = None
        self.put(PANEL, bytes(0xc000))
        self.put(STACK-0x7000, bytes(0xe000))
        self.put(TLS, bytes(0x1000))
        self.set("fs_base", TLS)
        self.put(STOP, b"\x90")
        self.uc.hook_add(UC_HOOK_CODE, self.step)

    def put(self, addr, data):
        for page in range(addr & ~4095, (addr+len(data)+4095) & ~4095, 4096):
            if page not in self.pages:
                self.uc.mem_map(page, 4096)
                self.pages.add(page)
        self.uc.mem_write(addr, data)

    def u64(self, addr):
        return int.from_bytes(self.uc.mem_read(addr, 8), "little")

    def write64(self, addr, n):
        self.put(addr, struct.pack("<Q", n))

    def u32(self, addr):
        return int.from_bytes(self.uc.mem_read(addr, 4), "little")

    def write32(self, addr, n):
        self.put(addr, struct.pack("<I", n & 0xffffffff))

    def reg(self, name):
        return self.uc.reg_read(getattr(x86_const, "UC_X86_REG_" + name.upper()))

    def set(self, name, value):
        self.uc.reg_write(getattr(x86_const, "UC_X86_REG_" + name.upper()), value)

    def arg(self, idx):
        names = ("rcx", "rdx", "r8", "r9") if self.pe else ("rdi", "rsi", "rdx", "rcx", "r8", "r9")
        if idx < len(names):
            return self.reg(names[idx])
        return self.u64(self.reg("rsp") + (8*(idx+1) if self.pe else 8*(idx-5)))

    def step(self, uc, addr, _size, _):
        if addr in self.hooks:
            fn = self.hooks[addr]
            value = fn()
            if value is not None:
                self.set("rax", value)
            return
        for src, low, high in self.allowed:
            if low <= addr < high:
                self.pc[(src.name, addr-src.base)] += 1
                if addr in self.observers:
                    self.observers[addr]()
                return
        raise ValueError(f"outside mapped original presentation instructions at {addr:#x}")

    def span(self, src, key):
        start, end = RANGES[src.name][key]
        self.put(src.base+start, src.read(start, end-start))
        self.allowed.append((src, src.base+start, src.base+end))

    def data(self, src, addr, size):
        self.put(src.base+addr, src.read(addr, size))

    def stub(self, addr, fn):
        self.put(addr, b"\xc3")
        self.hooks[addr] = fn

    def direct(self, src, rva, fn):
        self.stub(src.base+rva, fn)

    def external(self, src, fragment, fn=None, original=None):
        matches = [rva for rva, method in self.tables[src.name].items() if method.startswith(fragment)]
        check(len(matches) == 1, f"expected one {fragment} import in {src.name}: {matches}")
        target = original
        if target is None:
            target = self.next_stub
            self.next_stub += 16
            self.stub(target, fn)
        self.write64(src.base+matches[0], target)

    def emit(self, kind, **fields):
        self.events.append(dict(kind=kind, **fields))

    def end(self, why):
        self.outcome = why
        self.uc.emu_stop()

    def suspend(self, boundary, reply):
        self.emit("suspend", boundary=boundary)
        self.pending = (boundary, reply)
        self.uc.emu_stop()

    def run(self, pc, end=STOP):
        # A scripted reply resumes the same CPU at its waiting callback. The
        # synthetic RET returns into the original caller on its original stack.
        for _ in range(3):
            self.uc.emu_start(pc, end, count=5000)
            if self.pending is None:
                check(self.outcome or self.reg("rip") == end, f"instruction cap before {end:#x}")
                return
            boundary, reply = self.pending
            self.pending = None
            pc = self.reg("rip")
            original = self.hooks[pc]

            def resume():
                self.hooks[pc] = original
                self.emit("resume", boundary=boundary)
                return reply()

            self.hooks[pc] = resume
        raise ValueError("unexpected extra presentation suspension")

    def stack(self):
        self.set("rsp", STACK-8)
        self.write64(STACK-8, STOP)

    def string(self, value):
        ptr = self.next_string
        self.next_string += 256
        self.put(ptr, struct.pack("<iI", -1, len(value)))
        self.known_strings[ptr] = value
        return ptr

    def text(self, ptr):
        return self.known_strings[self.u64(ptr)]

    def ascii(self):
        ptr, size = self.arg(0), self.arg(1)
        return self.string(self.app.read(ptr-self.app.base, size).decode("ascii"))

    def translate(self):
        receiver, out = (self.arg(0), self.arg(1)) if self.pe else (self.arg(1), self.arg(0))
        check(receiver == self.app.base+int(self.meta["metaobject_rva"], 16), "translation owner")
        check(self.arg(3) == 0 and self.arg(4) & 0xffffffff == 0xffffffff, "translation arguments")
        raw = self.app.read(self.arg(2)-self.app.base, 64).split(b"\0", 1)[0]
        self.write64(out, self.string(raw.decode("ascii")))
        return out

    def file_picker(self):
        result, parent, title, path, filt = (self.arg(i) for i in range(5))
        check(parent == PANEL and self.arg(5) == 0 and self.arg(6) & 0xffffffff == 0, "picker arguments")
        self.emit("file-picker", parent=self.name, title=self.text(title), initial=self.text(path),
                  filter=self.text(filt), options=0, selected_filter_output=False)
        if self.case.response == "picker-pending":
            self.end("waiting-for-file-picker")
            return

        def reply():
            selected = "" if self.case.response.startswith("cancel") else "fixture.pro"
            self.write64(result, self.string(selected))
            self.emit("file-picker-return", selected=selected)
            return result

        if self.case.response == "cancel-then-acknowledge":
            self.suspend("file-picker", reply)
        else:
            return reply()

    def file_ctor(self):
        self.file = self.arg(0)
        self.file_path = self.text(self.arg(1))
        return self.file

    def file_open(self):
        check(self.arg(0) == self.file, "QFile identity")
        mode = self.arg(1) & 0xffffffff
        check(mode == 0x11, "QIODevice ReadOnly|Text")
        result = self.case.response == "selected"
        self.emit("file-open", selected=self.file_path, mode=mode, returned=result)
        return int(result)

    def temp_ctor(self):
        self.temporary = self.arg(0)
        check(self.arg(1) == 0 and self.temporary != PANEL, "parentless caller-local box")
        self.emit("temporary-box-construct", parent=None)
        return self.temporary

    def size_ctor(self):
        ptr = self.arg(0)
        self.put(ptr, struct.pack("<II", self.arg(1), self.arg(2)))
        return ptr

    def base_size(self):
        check(self.arg(0) == self.temporary, "setBaseSize receiver")
        width, height = (struct.unpack("<II", self.uc.mem_read(self.arg(1), 8)) if self.pe
                         else (self.arg(1), self.arg(2)))
        self.emit("set-base-size", receiver="temporary-box", width=width, height=height)

    def refresh(self):
        check(self.arg(0) == PANEL, "refresh receiver")
        self.emit("refresh-enter", receiver=self.name)
        if self.case.response == "refresh-pending":
            self.end("waiting-for-refresh")
        else:
            self.emit("refresh-return", receiver=self.name)

    def temp_dtor(self):
        check(self.arg(0) == self.temporary, "original temporary destroyed")
        self.emit("temporary-box-destroy")

    def info_entry(self):
        parent, title, body, mask, default = (self.arg(i) for i in range(5))
        check(parent == PANEL and parent != self.temporary, "information parent identity")
        check(mask == OK and default & 0xffffffff == 0, "original requested buttons")
        self.emit("information", parent=self.name, title=self.text(title), body=self.text(body),
                  buttons=mask, default_request=default & 0xffffffff)

    def modal_ctor(self):
        self.dialog, icon, title, body, buttons, parent, flags = (self.arg(i) for i in range(7))
        check(self.dialog not in (PANEL, self.temporary) and parent == PANEL and buttons == 0, "actual modal")
        self.write64(self.dialog+8, PRIVATE)
        self.write64(PRIVATE+(0x268 if self.pe else 0x258), BUTTONS)
        self.emit("modal-construct", parent=self.name, icon=icon, title=self.text(title),
                  body=self.text(body), window_flags=flags & 0xffffffff)
        return self.dialog

    def add_button(self):
        check(self.arg(0) == BUTTONS, "button box identity")
        self.emit("add-button", button=self.arg(1))
        return BUTTON

    def role(self):
        check((self.arg(0), self.arg(1)) == (BUTTONS, BUTTON), "button-role receiver")
        return 0  # AcceptRole for the single modeled OK button.

    def set_default(self):
        check((self.arg(0), self.arg(1)) == (self.dialog, BUTTON), "effective default")
        self.emit("set-default-button", button=OK)

    def exec_dialog(self):
        check(self.arg(0) == self.dialog, "exec target is the actual modal")
        self.emit("modal-exec")
        if self.case.response in ("hold", "cancel-hold"):
            self.end("waiting-for-notice")
            return

        def reply():
            rc = -1 if self.case.response == "exec-minus-one" else 1
            self.emit("modal-exec-return", result=rc)
            if rc == -1:
                return 0xffffffff
            self.write64(PRIVATE+(0x290 if self.pe else 0x280), BUTTON)
            return rc

        if self.case.response in ("cancel-then-acknowledge", "hold-then-acknowledge"):
            self.suspend("information", reply)
        else:
            return reply()

    def standard_button(self):
        check((self.arg(0), self.arg(1)) == (BUTTONS, BUTTON), "clicked button")
        return OK

    def modal_dtor(self):
        check(self.arg(0) == self.dialog, "destroy actual modal before caller resumes")
        self.emit("modal-destroy")

    def bind_modal(self):
        s = self.qt
        self.span(s, "information wrapper")
        self.span(s, "modal helper")
        info, _ = RANGES[s.name]["information wrapper"]
        self.observers[s.base+info] = self.info_entry
        # At both normal return paths the original helper places its button in EAX.
        self.observers[s.base+(0x212bf5 if self.pe else 0xe979ba)] = (
            lambda: self.emit("information-return", button=self.reg("eax")))
        for elf, win, fn in (
            (0xe97580, 0x210dd0, self.modal_ctor), (0xe1b300, 0x181d50, self.add_button),
            (0xe19fa0, 0x181fd0, self.role), (0xe955f0, 0x213cd0, self.set_default),
            (0xe67bb0, 0x1dd150, self.exec_dialog), (0xe1a110, 0x183640, self.standard_button),
            (0xe66390, 0x1dc4d0, self.modal_dtor),
        ):
            self.direct(s, win if self.pe else elf, fn)
        if self.pe:
            self.external(self.app, "?information@QMessageBox", original=s.base+info)
            self.external(s, "?qt_qFindChild_helper", lambda: BUTTONS)
            self.external(s, "??0QString@@QEAA@XZ", lambda: self.arg(0))
            self.external(s, "??1QString@@", lambda: None)
        else:
            self.data(s, 0x181cb00, 24)
            self.direct(s, 0x152d6f0, lambda: BUTTONS)

    def bind_application(self):
        if self.pe:
            self.external(self.app, "?fromAscii_helper", self.ascii)
            self.external(self.app, "??1QString@@", lambda: None)
        else:
            self.direct(self.app, 0x142ec90, self.ascii)
        self.bind_modal()

    def board(self):
        name, _, elf_refresh, win_refresh = BOARD[self.case.entrance]
        app = self.app
        self.span(app, name)
        self.bind_application()
        self.direct(app, win_refresh if self.pe else elf_refresh, self.refresh)
        if self.pe:
            for prefix, fn in (("??0QMessageBox@@QEAA@PEAVQWidget", self.temp_ctor),
                               ("??0QSize@@QEAA@HH", self.size_ctor), ("?setBaseSize@QWidget", self.base_size),
                               ("??1QMessageBox@@", self.temp_dtor)):
                self.external(app, prefix, fn)
        else:
            self.direct(app, 0xe96ab0, self.temp_ctor)
            self.direct(app, 0xd2d610, self.base_size)
            self.direct(app, 0xe93cd0, self.temp_dtor)
        prefix = ROUTES[self.name][0] + " prefix"
        self.span(app, prefix)
        self.dispatch(app.base+RANGES[app.name][prefix][1])
        if not self.pe and self.name == "tr5_mb":
            for local in ("TR5 title local", "TR5 body local", "TR5 message local"):
                self.span(app, local)
                start, end = RANGES[app.name][local]
                self.run(start, end)
        self.emit("presentation-slice", receiver=self.name)
        begin, end = RANGES[app.name][name]
        self.run(app.base+begin, app.base+end)
        self.outcome = self.outcome or "presentation-complete"

    def dispatch(self, end=STOP):
        slot = SLOTS[self.case.entrance]
        label, _, _, elf_table, pe_table, table_size = ROUTES[self.name]
        self.span(self.app, label+" dispatch")
        table = pe_table if self.pe else elf_table
        if table is not None:
            self.data(self.app, table, table_size)
        method = self.meta["methods"][slot]
        self.emit("dispatch", owner=self.name, slot=slot, method=method)
        self.stack()
        for r, value in zip(("rcx", "rdx", "r8", "r9") if self.pe else ("rdi", "rsi", "rdx", "rcx"),
                            (PANEL, 0, method, LIST)):
            self.set(r, value)
        self.run(self.app.base+int(self.meta["dispatcher_rva"], 16), end)

    def load_profile(self):
        self.bind_application()
        app = self.app
        self.span(app, "profile picker and failure")
        if self.pe:
            self.span(app, "profile return")
        for elf, name, fn in (
            (0x1517890, "?tr@QMetaObject", self.translate), (0xe7c310, "?getOpenFileName", self.file_picker),
            (0x1484ac0, "??0QFile@@QEAA@AEBVQString", self.file_ctor), (0x14853a0, "?open@QFile", self.file_open),
            (0x1484880, "??1QFile@@", lambda: self.emit("file-destroy")),
        ):
            if self.pe:
                self.external(app, name, fn)
            else:
                self.direct(app, elf, fn)
        if not self.pe:
            self.direct(app, 0x4e6070, lambda: None)
        self.direct(app, 0x7f114c if self.pe else 0x856030,
                    lambda: self.end("selected-file-continuation"))
        self.dispatch()
        self.outcome = self.outcome or "slot-returned"

    def child_alloc(self):
        self.emit("allocate-child", bytes=self.arg(0))
        return CHILD

    def child_ctor(self):
        check((self.arg(0), self.arg(1)) == (CHILD, 0), "secondary constructor and parent")
        self.emit("construct-child", widget="adl_xoc", parent=None)
        return CHILD

    def child_show(self):
        check(self.arg(0) == CHILD, "secondary show receiver")
        self.emit("show", widget="adl_xoc")

    def attribute(self):
        widget, attr, enabled = self.arg(0), self.arg(1), self.arg(2) & 255
        check(widget == CHILD and attr in (55, 76) and enabled == 1, "secondary attribute arguments")
        # Qt high attributes are grouped by 32. Populate just the two observed
        # flags in the fixed close fixture, leaving all other attributes clear.
        off = (0x1b0 if self.pe else 0x1a0) + 4*(attr//32-1)
        self.write32(PRIVATE+off, self.u32(PRIVATE+off) | (1 << (attr%32)))
        self.emit("set-attribute", widget="adl_xoc", attribute=attr, enabled=True)

    def send_close(self):
        check(self.arg(0) == CHILD, "close receiver")
        self.close_event = self.arg(1)
        self.put(self.close_event+0x12, bytes([4 if self.accept else 0]))
        self.emit("close-event", accepted=self.accept)
        # The delivery callback forwards the same QWidget/QCloseEvent arguments
        # to the original derived virtual. Its RET resumes the Qt caller.
        offset = 0xf0 if self.pe else 0x108
        self.set("rip", self.u64(self.u64(CHILD)+offset))

    def received_close(self):
        accepted = bool(self.uc.mem_read(self.close_event+0x12, 1)[0] & 4)
        check(accepted == self.accept, "derived closeEvent preserves the supplied event's acceptance")
        self.emit("close-handler-return", receiver="adl_xoc", accepted=accepted)

    def top_levels(self):
        self.write64(self.arg(0), LIST)
        self.emit("enumerate-top-level", other_visible=self.case.response != "last-window")
        return self.arg(0)

    def bind_close(self):
        qt = self.qt
        self.span(qt, "QWidget close")
        self.span(qt, "Qt close helper")
        self.span(self.app, "secondary closeEvent")
        self.write64(PRIVATE+8, CHILD)
        self.write64(CHILD+8, PRIVATE)
        self.write64(CHILD+0x28, DATA)
        self.write64(CHILD, VTABLE)
        offset = 0xf0 if self.pe else 0x108
        original_vptr = 0xffe700 if self.pe else 0x1c0ffb8
        original_handler = struct.unpack("<Q", self.app.read(original_vptr+offset, 8))[0]
        check(original_handler == self.app.base+RANGES[self.app.name]["secondary closeEvent"][0],
              "adl_xoc virtual closeEvent")
        self.write64(VTABLE+offset, original_handler)
        self.observers[qt.base+(0x3b8e8 if self.pe else 0xd3d188)] = self.received_close
        self.write64(VTABLE+(0x58 if self.pe else 0x68), STUB+0x800)
        self.stub(STUB+0x800, self.hide_child)
        self.write32(REF, 8)
        self.write32(REF+4, 1)
        self.write32(LIST, -1)
        self.write32(LIST+0xc, int(self.case.response != "last-window"))
        self.write64(LIST+0x10, OTHER)
        self.write64(OTHER+8, OTHER+0x100)
        self.write64(OTHER+0x28, OTHER+0x400)
        self.write32(OTHER+0x100+(0x1b4 if self.pe else 0x1a4), 0x1000)
        self.write32(OTHER+0x400+8, 1 << 15)
        self.write64(APP+8, APP+0x100)
        if self.pe:
            for name, fn in (("?getAndRef@ExternalRefCountData", lambda: REF),
                             ("?parent@QObject@@", lambda: 0), ("??0QCloseEvent@@", lambda: self.arg(0)),
                             ("?sendEvent@QCoreApplication", self.send_close),
                             ("?isAccepted@QEvent", lambda: int(bool(self.uc.mem_read(self.arg(0)+0x12, 1)[0] & 4))),
                             ("??1QCloseEvent@@", lambda: None),
                             ("?size@QListData", lambda: self.u32(LIST+0xc)), ("?at@QListData", lambda: LIST+0x10),
                             ("?emitLastWindowClosed", lambda: self.emit("last-window-closed")),
                             ("?instance@QCoreApplication", lambda: APP),
                             ("?get@QObjectPrivate@@SAPEAV1@PEAV", lambda: APP+0x100),
                             ("?maybeQuit", lambda: self.emit("maybe-quit")),
                             ("?deleteLater@QObject", self.delete_later)):
                self.external(qt, name, fn)
            self.direct(qt, 0x1cb80, self.top_levels)
        else:
            for addr, fn in (
                (0x13fdf90, lambda: REF), (0x104e170, lambda: None), (0x104b260, lambda: None),
                (0x150f400, self.send_close), (0xd0ce80, self.top_levels),
                (0x102fa80, lambda: self.emit("last-window-closed")),
                (0x1512fd0, lambda: self.emit("maybe-quit")), (0x152da30, self.delete_later),
            ):
                self.direct(qt, addr, fn)
            self.write64(0x1cc3120, APP)

    def hide_child(self):
        check((self.arg(0), self.arg(1)) == (CHILD, 0), "setVisible(false)")
        self.emit("hide", widget="adl_xoc")

    def delete_later(self):
        check(self.arg(0) == CHILD, "deleteLater receiver")
        self.emit("delete-later", widget="adl_xoc")

    def secondary(self):
        self.span(self.app, "secondary window")
        self.direct(self.app, 0xe51c2c if self.pe else 0x14c6b0, self.child_alloc)
        self.direct(self.app, 0x50db90 if self.pe else 0x6ae510, self.child_ctor)
        if self.pe:
            self.external(self.app, "?show@QWidget", self.child_show)
            self.external(self.app, "?setAttribute@QWidget", self.attribute)
        else:
            self.direct(self.app, 0xd3fdc0, self.child_show)
            self.direct(self.app, 0xd356f0, self.attribute)
        self.dispatch()
        self.emit("secondary-slot-return")
        if self.case.response != "open":
            self.bind_close()
            decisions = (False, True) if self.case.response == "ignore-then-accept" else (self.case.response != "ignored",)
            for self.accept in decisions:
                self.stack()
                self.set("rcx" if self.pe else "rdi", CHILD)
                self.run(self.qt.base + RANGES[self.qt.name]["QWidget close"][0])
                accepted = self.reg("eax") & 255
                check(accepted == int(self.accept), "return of QWidget::close")
                bit = self.u32(PRIVATE+(0x1b0 if self.pe else 0x1a0)) & (1 << 23)
                self.emit("close-return", accepted=bool(accepted), delete_on_close_remaining=bool(bit))
        self.outcome = "slot-returned"

    def execute(self):
        if self.case.entrance in BOARD:
            self.board()
        elif self.case.entrance == "intel-load-profile":
            self.load_profile()
        else:
            self.secondary()
        return {"outcome": self.outcome, "events": self.events}


def load_inputs(args):
    if args.elf:
        elf = args.elf.read_bytes()
    else:
        with ZipFile(args.linux_zip) as archive:
            elf = archive.read("octool-linux/octool")
    source = ORIGINAL["Source"]
    sources = {"elf": source("elf", elf), "windows": source("windows", args.windows.read_bytes()),
               "qtwidgets": source("qtwidgets", (args.qt_widgets or args.windows.with_name("Qt5Widgets.dll"))
                                   .read_bytes(), QTWIDGETS_SHA)}
    tables = {k: imports(s) for k, s in sources.items() if k != "elf"}
    meta = {k: {owner: metadata(sources[k], owner) for owner in ROUTES} for k in ("elf", "windows")}
    return sources, tables, meta


def validate(case, result, method):
    names = [event["kind"] for event in result["events"]]
    response = case.response
    hold = response in ("hold", "cancel-hold")
    modal = ["information", "modal-construct", "add-button", "set-default-button", "modal-exec"]
    if response in ("hold-then-acknowledge", "cancel-then-acknowledge"):
        modal += ["suspend", "resume"]
    if not hold:
        modal += ["modal-exec-return", "modal-destroy", "information-return"]
    if case.entrance in BOARD:
        expected = ["dispatch", "presentation-slice", "temporary-box-construct", "set-base-size"] + modal
        outcome = "waiting-for-notice" if hold else "presentation-complete"
        if not hold:
            expected.append("refresh-enter")
            if response == "refresh-pending":
                outcome = "waiting-for-refresh"
            else:
                expected.extend(("refresh-return", "temporary-box-destroy"))
    elif case.entrance == "intel-load-profile":
        expected = ["dispatch", "file-picker"]
        if response == "cancel-then-acknowledge":
            expected += ["suspend", "resume"]
        if response == "picker-pending":
            outcome = "waiting-for-file-picker"
        else:
            expected += ["file-picker-return", "file-open"]
            if response == "selected":
                outcome = "selected-file-continuation"
            else:
                expected += modal
                outcome = "waiting-for-notice" if hold else "slot-returned"
                if not hold:
                    expected.append("file-destroy")
    else:
        outcome = "slot-returned"
        expected = ["dispatch", "allocate-child", "construct-child", "show", "set-attribute",
                    "set-attribute", "secondary-slot-return"]
        if response in ("ignored", "ignore-then-accept"):
            expected += ["close-event", "close-handler-return", "close-return"]
        if response not in ("open", "ignored"):
            expected += ["close-event", "close-handler-return", "hide", "enumerate-top-level"]
            if response == "last-window":
                expected += ["last-window-closed", "maybe-quit"]
            expected += ["delete-later", "close-return"]
    check((names, result["outcome"]) == (expected, outcome), (case, names, result["outcome"], expected, outcome))
    by_type = {e["kind"]: e for e in result["events"]}
    pauses = [(e["kind"], e["boundary"]) for e in result["events"] if e["kind"] in ("suspend", "resume")]
    held = (["file-picker", "information"] if response == "cancel-then-acknowledge" else
            ["information"] if response == "hold-then-acknowledge" else [])
    check(pauses == [(kind, b) for b in held for kind in ("suspend", "resume")], "same-frame resume order")
    owner = BOARD[case.entrance][1] if case.entrance in BOARD else "intel_ctl"
    if "information" in names:
        title, body = ("Write", "Applied!") if case.entrance in BOARD else ("Error", "Profile not loaded")
        check(by_type["information"] == dict(kind="information", parent=owner, title=title, body=body,
                                              buttons=OK, default_request=0), "notice")
        check(by_type["modal-construct"] == dict(kind="modal-construct", parent=owner, title=title, body=body,
                                                  icon=1, window_flags=0x103), "actual modal arguments")
        check(by_type["add-button"]["button"] == by_type["set-default-button"]["button"] == OK, "OK")
    if "information-return" in names:
        check(by_type["information-return"]["button"] == (CANCEL if response == "exec-minus-one" else OK),
              "observed standard button")
    if "set-base-size" in names:
        check(by_type["set-base-size"] == dict(kind="set-base-size", receiver="temporary-box", width=600, height=600),
              "base size applies to caller-local box")
    if "file-picker" in names:
        check(by_type["file-picker"] == dict(kind="file-picker", parent=owner, title="Load Profile",
                                             initial="profile.pro", filter="Profiles (*.pro)", options=0,
                                             selected_filter_output=False), "file dialog labels/parent")
    if "dispatch" in names:
        check(by_type["dispatch"]["method"] == method, "original method number")
    if "set-attribute" in names:
        attributes = [e["attribute"] for e in result["events"] if e["kind"] == "set-attribute"]
        check(attributes == [76, 55], "show before WA_QuitOnClose and WA_DeleteOnClose")
        check(by_type["allocate-child"]["bytes"] == (0x1040 if case.edition == "windows" else 0x1058),
              "edition-specific secondary allocation")
    for event in result["events"]:
        if event["kind"] == "close-return":
            check(event["accepted"] != event["delete_on_close_remaining"], "one-shot deferred deletion")


def compare_pair(elf, windows):
    def normalize(result):
        return [({k: v for k, v in event.items() if k != "bytes"}
                 if event["kind"] == "allocate-child" else event) for event in result["events"]]
    check(elf["outcome"] == windows["outcome"] and normalize(elf) == normalize(windows),
          "ELF/PE ordered presentation traces differ")


def build(args):
    sources, tables, meta = load_inputs(args)
    windows = sources["windows"]
    # The PE constructor installs its primary vptr. Follow the on-disk MSVC
    # CompleteObjectLocator and TypeDescriptor attached to that exact vftable.
    ins = windows.read(0x50dbc9, 7)
    check(ins[:3] == bytes.fromhex("488d05"), "primary vptr address")
    vtable = 0x50dbc9 + 7 + struct.unpack_from("<i", ins, 3)[0]
    locator = int.from_bytes(windows.read(vtable-8, 8), "little")-windows.base
    signature, _, _, type_rva, _, self_rva = struct.unpack("<6I", windows.read(locator, 24))
    check(signature == 1 and self_rva == locator, "MSVC locator")
    typename = windows.read(type_rva+16, 48).split(b"\0", 1)[0].decode()
    check(typename == ".?AVadl_xoc@@", "matching Windows child RTTI")
    traces, totals = [], Counter()
    pcs = Counter()
    for entrance, responses in CASES.items():
        for response in responses:
            results = {}
            for edition in ("elf", "windows"):
                case = Case(edition, entrance, response)
                machine = Replay(case, sources, tables, meta[edition])
                result = machine.execute()
                validate(case, result, machine.meta["methods"][SLOTS[entrance]])
                results[edition] = result
                pcs.update(machine.pc)
                totals["original_scenarios"] += 1
                totals["typed_events_all_editions"] += len(result["events"])
            compare_pair(results["elf"], results["windows"])
            totals["paired_cases"] += 1
            traces.append({"entrance": entrance, "response": response, **results["elf"],
                           **({"windows_child_allocation": results["windows"]["events"][1]["bytes"]}
                              if entrance == "intel-xoc" else {})})
    evidence = {}
    for name, src in sources.items():
        ranges = {}
        for tag, (start, end) in RANGES[name].items():
            data = src.read(start, end-start)
            visits = {addr: n for (owner, addr), n in pcs.items() if owner == name and start <= addr < end}
            ranges[tag] = {"rva": hex(start), "size": len(data), "span_sha256": hash_bytes(data),
                           "unique_instructions_visited": len(visits), "instructions_executed": sum(visits.values())}
        evidence[name] = {"sha256": hash_bytes(src.data), "base": hex(src.base), "ranges": ranges,
                          "anchors": {tag: {"rva": hex(a), "bytes": src.read(a, 12).hex()}
                                      for tag, a in ANCHORS[name].items()}}
    totals.update(original_instruction_visits=sum(pcs.values()), unique_original_instructions=len(pcs),
                  numeric_backend_calls=0, physical_file_opens=0)
    return {
        "schema": "octool.r7.global-dialogs.v1", "baseline": "ef08469", "hardware_accessed": False,
        "sources": evidence, "qt_metaobjects": meta,
        "intel_controls": {name: intel_controls(sources[name]) for name in ("elf", "windows")},
        "secondary_pe_rtti": {"constructor_rva": "0x50db90", "primary_vtable_rva": hex(vtable),
                              "locator_rva": hex(locator), "type_descriptor_rva": hex(type_rva), "type": typename},
        "totals": dict(totals), "cases": traces,
        "scope": [
            "Original caller instructions and original Qt modal/close helpers execute in Unicorn. Qt widget creation, button roles/clicks, event delivery, top-level list, file results and refresh results are typed process-local fixtures.",
            "All five entrances execute their edition's Qt static metacall from the original QMetaObject. Each board runs its original slot prologue and message tail, skipping the intervening numerical work. The ELF TR5 replay executes the three original stack-local address calculations needed by its tail. The refresh body is a typed boundary.",
            "The board completion boundary follows destruction of the local caller box. Selecting an available profile stops at the first successful-open continuation before parsing.",
            "The shared trace lists ELF events. Every PE event and outcome is compared in order, with the secondary widget's actual allocation size recorded separately.",
            "Hold keeps a modeled synchronous boundary pending. Scripted cancel-then-acknowledge resumes the same emulated CPU and original stack across both a picker and its follow-up message. An exec result of -1 exercises Qt's Cancel return on the OK-only notice.",
            "The returned visible child is a separate top-level QWidget with a null constructor parent. The virtual closeEvent from its original vtable preserves the acceptance supplied by mock event delivery. Accepted closes call deleteLater. Actual event-queue destruction, painting, native chooser appearance, process exit and physical hardware are unverified.",
        ],
        "delta_from_r6": [
            "Measured the identity and lifetime of the 600-by-600 caller-local box separately from the actual modal child of the board.",
            "Connected the two original information wrappers to their bundled Qt modal helper. Traced default OK, synchronous exec, return mapping and temporary destruction relative to refresh.",
            "Replayed Intel Controls cancellation through attempted QFile open, parented information notice and slot return. Verified open, ignore, accepted close and last-window notification order for the nested ADL XOC widget.",
        ],
    }


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--elf", type=Path)
    p.add_argument("--linux-zip", type=Path, default=ROOT/"dist/octool-linux.zip")
    p.add_argument("--windows", type=Path, default=ROOT.parent/"octool-windows/Tool.exe")
    p.add_argument("--qt-widgets", type=Path, help="bundled Qt5Widgets.dll, defaults to the file beside Tool.exe")
    group = p.add_mutually_exclusive_group(required=True)
    group.add_argument("--output", type=Path)
    group.add_argument("--check", type=Path)
    group.add_argument("--trace", choices=tuple(CASES), help="print one original typed trace")
    p.add_argument("--edition", choices=("elf", "windows"), default="elf")
    p.add_argument("--response")
    args = p.parse_args()
    if args.trace:
        response = args.response or CASES[args.trace][0]
        if response not in CASES[args.trace]:
            p.error("response must be one of " + ", ".join(CASES[args.trace]))
        sources, tables, meta = load_inputs(args)
        case = Case(args.edition, args.trace, response)
        machine = Replay(case, sources, tables, meta[case.edition])
        result = machine.execute()
        validate(case, result, machine.meta["methods"][SLOTS[args.trace]])
        print(json.dumps({"edition": case.edition, "entrance": args.trace, "response": response, **result}, indent=2))
        return
    result = build(args)
    encoded = (json.dumps(result, indent=2, ensure_ascii=False, sort_keys=True)+"\n").encode()
    if args.check:
        check(json.loads(args.check.read_bytes()) == result, "archived presentation evidence")
    else:
        args.output.write_bytes(encoded)
    print(json.dumps(result["totals"], sort_keys=True))


if __name__ == "__main__":
    main()

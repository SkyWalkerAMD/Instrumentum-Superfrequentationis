#!/usr/bin/env python3
"""Replay the independent RW ECRAM window's ordinary lifecycle in the pinned OCTool 1506 images."""

import argparse
from collections import Counter
from copy import deepcopy
from pathlib import Path
import hashlib
import json
import runpy
import struct

from capstone import Cs, CS_ARCH_X86, CS_MODE_64
from unicorn import UC_HOOK_CODE


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
GRID = runpy.run_path(str(HERE / "replay-r7-wrx90-b.py"))
Machine, Member, Image, require, u64 = (GRID[n] for n in ("Machine", "Member", "Image", "require", "u64"))
STACK, STOP, PE = (GRID[n] for n in ("STACK", "STOP", "PE"))
CAPTURE_EVENT = 0x60700000
QT_DLL_BASE = 0x180000000
RUN, FINISHED = 0x44fa818, 0x44fa819
SPECS = {
    "elf": {
        "menu": (0x8e6ee0, 0x8e6f35), "constructor": (0x698460, 0x6985db),
        "setup": (0x697be0, 0x698235), "translate": (0x697970, 0x697b23),
        "close": (0x698c10, 0x698c15), "dispatch": (0xa77f50, 0xa77f95),
        "deleting_destructor": (0x6986d0, 0x6986eb), "destructor": (0x698650, 0x6986b5),
        "QTimer_constructor": (0x153a470, 0x153a4a8), "QTimer_start": (0x153a500, 0x153a555),
        "QTimer_timerEvent": (0x1539f10, 0x1539fad), "QTimer_deleting_destructor": (0x153a080, 0x153a0bc),
        "accepted_close_attribute_test": (0xd3d1ed, 0xd3d209), "accepted_close_deleteLater": (0xd3d3d0, 0xd3d3ee),
    },
    "pe": {
        "menu": (0xbe1720, 0xbe1773), "constructor": (0xcb3fa0, 0xcb4151),
        "setup": (0xcb5050, 0xcb5722), "close": (0x1d1bc0, 0x1d1bc3),
        "dispatch": (0xd9c1e0, 0xd9c211), "deleting_destructor": (0xcb4160, 0xcb41fd),
        "QTimer_deleting_wrapper": (0x500ac0, 0x500af5),
        "QTimer_event_import_thunk": (0xe507a2, 0xe507a8),
        "reader_entry": (0xcb4f90, 0xcb4fd0), "reader_after_sweep": (0xcb501c, 0xcb5048),
    },
}
QT_DLL = {
    "QTimer_constructor": (0x1f6080, 0x1f60b6), "QTimer_start": (0x1f69a0, 0x1f6a00),
    "QTimer_timerEvent": (0x1f6ba0, 0x1f6c03), "QTimer_destructor": (0x1f60c0, 0x1f60fe),
}
QT_DLL_IMPORTS = {0xf87908: "QTimer_constructor", 0xf878f8: "QTimer_start",
                  0xf87868: "QTimer_timerEvent", 0xf87900: "QTimer_destructor"}
QT_DLL_CALLBACKS = {0x1e83c0: "timerCtor", 0x1f3a30: "startTimer", 0x1ea340: "emitTimeout",
                    0x1f0430: "killTimer", 0x1e8a30: "timerDtor"}
ELF_CALLBACKS = {
    0x14c6b0: "allocate", 0x14a2a0: "release", 0xd44660: "QWidget", 0xddc650: "QLineEdit",
    0xdd5570: "QLabel", 0xe42920: "QTextBrowser", 0xe17140: "QPushButton",
    0x152d570: "objectName", 0x142ee50: "utf8", 0x142ec90: "ascii", 0x1532bc0: "setObjectName",
    0x150f900: "translate", 0xd33800: "setTitle", 0xdd6610: "setText", 0xdbb0c0: "setText",
    0xddc840: "setText", 0xd38d60: "resize", 0xd396b0: "geometry", 0x10d41d0: "QFont",
    0x10d4aa0: "fontPoints", 0x10d49b0: "fontFamily", 0xd33330: "setFont",
    0xdb93a0: "scrollVertical", 0xdb94c0: "scrollHorizontal", 0x1533c10: "autoConnect",
    0x10d4130: "noop", 0x15385e0: "timerCtor", 0xa7da00: "initialBank", 0x1535bb0: "connect",
    0x152e2f0: "noop", 0x1532cf0: "startTimer", 0x1532a90: "emitTimeout",
    0xd3fdc0: "show", 0xd356f0: "attribute", 0x1531040: "disconnect", 0x1532e80: "killTimer",
    0x1537cd0: "timerDtor", 0xd3d6d0: "widgetDtor", 0x698c20: "gridBoundary", 0x152da30: "deleteLater",
}
PE_IMPORTS = {
    0xf8a238: "QWidget", 0xf89aa8: "QLineEdit", 0xf8a1a0: "QLabel", 0xf8a4b0: "QTextBrowser",
    0xf8a1b0: "QPushButton", 0xf87980: "objectName", 0xf879e8: "utf8", 0xf879e0: "ascii",
    0xf87978: "setObjectName", 0xf87918: "translate", 0xf8a228: "setTitle", 0xf8a178: "setText",
    0xf8a200: "setText", 0xf89a90: "setText", 0xf8a210: "resize", 0xf87910: "QRect",
    0xf8a208: "geometry", 0xf87fd0: "QFont", 0xf87fc8: "fontFamily", 0xf89af0: "setFont",
    0xf89170: "scrollVertical", 0xf89168: "scrollHorizontal", 0xf87a40: "autoConnect",
    0xf87ff8: "noop", 0xf87a10: "noop", 0xf87670: "threadCtor",
    0xf87970: "connect", 0xf87a38: "noop", 0xf87658: "startThread",
    0xf896b0: "show", 0xf89698: "attribute", 0xf87968: "disconnect",
    0xf87668: "threadDtor", 0xf8a230: "widgetDtor",
}
PE_CALLBACKS = {0xe51c2c: "allocate", 0xe51c68: "release", 0x4d85a0: "initialBank", 0xcb44d0: "gridBoundary"}
ANCHORS = {
    "elf": (0x8e6efd, 0x8e6f05, 0x8e6f17, 0x8e6f30, 0x69848d, 0x6984d4, 0x6984e4, 0x698508, 0x698551,
            0x6985a6, 0x6985bc, 0x698c14, 0xa77f70, 0xa77f82, 0xd3d1f8, 0xd3d3e4, 0x698685, 0x698696,
            0x6986a7, 0x6986b0, 0x1539f2e, 0x1539f81, 0x153a09a),
    "pe": (0xbe173a, 0xbe1745, 0xbe1756, 0xbe176c, 0xcb3fdc, 0xcb4007, 0xcb4048, 0xcb4062, 0xcb4093,
           0xcb40ca, 0xcb410d, 0xcb4127, 0xcb4133, 0x1d1bc0, 0xd9c1ff, 0xd9c20b, 0xcb4199,
           0xcb419f, 0xcb41b7, 0xcb41c3, 0xcb41cc, 0xcb41d5, 0xcb4f96, 0xcb4fa0, 0xcb4fa9,
           0xcb501c, 0xcb5025, 0xcb503b, 0xe507a2),
    "qt_core": (0x1f6089, 0x1f60a9, 0x1f69f2, 0x1f6bac, 0x1f6bb1, 0x1f6bf8, 0x1f60e4),
}


def digest(data):
    return hashlib.sha256(data).hexdigest()


def qt_enums(image):
    """Read the pinned ELF's Qt namespace enums, including widget attributes and timer type."""
    table, strings = 0x18c0900, 0x18c3780
    words = struct.unpack("<2971I", image.read(table, 11884))
    def qt_name(index):
        row = strings + 24 * index
        size = int.from_bytes(image.read(row + 4, 4), "little")
        rel = int.from_bytes(image.read(row + 16, 8), "little", signed=True)
        return image.read(row + rel, size).decode("ascii")
    result = {"WidgetAttribute": {}, "TimerType": {}}
    for i in range(words[8]):
        pos = words[9] + i * 5
        name, _, _, count, offset = words[pos:pos + 5]
        enum = qt_name(name)
        if enum in result:
            for j in range(count):
                key, value = words[offset + 2*j:offset + 2*j + 2]
                if (enum == "WidgetAttribute" and value in (55, 76)) or (enum == "TimerType" and value == 1):
                    result[enum][value] = qt_name(key)
    require(result == {"WidgetAttribute": {55: "WA_DeleteOnClose", 76: "WA_QuitOnClose"},
                       "TimerType": {1: "CoarseTimer"}}, "Qt enum records")
    return result


class Lifecycle(Machine):
    """One process image, separate synthetic window objects, controlled Qt deliveries and worker boundaries."""

    def __init__(self, image, edition, attributes, qt_dll):
        super().__init__(image, PE if edition == "pe" else 0)
        self.edition, self.attributes = edition, attributes
        self.regs = ("RCX", "RDX", "R8", "R9") if self.base else ("RDI", "RSI", "RDX", "RCX", "R8", "R9")
        self.spec = SPECS[edition]
        self.where, self.executed, self.calls = {}, Counter(), Counter()
        self.dis = Cs(CS_ARCH_X86, CS_MODE_64)
        for name, (start, end) in self.spec.items():
            self.code(start, end)
            code = image.read(self.base + start, end - start)
            decoded = list(self.dis.disasm(code, start))
            require(sum(intr.size for intr in decoded) == len(code), f"incomplete instruction window {name}")
            for intr in decoded:
                self.where[intr.address] = name
        self.cpu.hook_add(UC_HOOK_CODE, self.count)
        self.events, self.forms = [], []
        self.live, self.allocations = {}, {}
        self.children, self.strings, self.fonts, self.workers = {}, {}, {}, {}
        self.literals = {}
        self.ordinal, self.next_obj, self.current = 0, 0x61000000, None
        self.now = 0
        if self.base:
            for slot, op in PE_IMPORTS.items():
                self.imported(slot, lambda name=op: self.qt(name))
            for name, (start, end) in QT_DLL.items():
                code = qt_dll.read(QT_DLL_BASE + start, end - start)
                self.put(QT_DLL_BASE + start, code)
                decoded = list(self.dis.disasm(code, QT_DLL_BASE + start))
                require(sum(intr.size for intr in decoded) == len(code), f"incomplete Qt window {name}")
                for intr in decoded:
                    self.where[intr.address - self.base] = "Qt5Core." + name
            for slot, name in QT_DLL_IMPORTS.items():
                self.put(self.base + slot, u64(QT_DLL_BASE + QT_DLL[name][0]))
            for dest, op in QT_DLL_CALLBACKS.items():
                self.m.hook(QT_DLL_BASE + dest, lambda *_, name=op: self.qt(name))
            for (addr, size) in ((RUN, 2), (0xffba68, 8), (0xffba80, 8), (0x1080f20, 8), (0x1080ff8, 8), (0x1080ef8, 8)):
                self.code(addr, addr + size)
        else:
            for addr, size in ((0x1c27cc0, 8), (0x1c27bd8, 8), (0x1c6d9e0, 8), (0x1c6d9f8, 8), (0x17dd0b8, 8)):
                self.code(addr, addr + size)
        for addr, op in (PE_CALLBACKS if self.base else ELF_CALLBACKS).items():
            self.call(addr, lambda name=op: self.qt(name))
        self.before(self.spec["close"][0], self.visit_close)

    def count(self, _cpu, addr, _size, _ctx):
        pc = addr - self.base
        if pc in self.where:
            self.executed[pc] += 1

    def event(self, kind, *values):
        self.events.append([self.current["id"], kind, *values])

    def string(self, address):
        text = self.image.read(address, 32).split(b"\0", 1)[0].decode("ascii")
        require(text and len(text) < 32, "unterminated original literal")
        self.literals[address-self.base] = text
        return text

    def qt_data(self, text):
        if text not in self.strings:
            ptr = 0x62000000 + len(self.strings) * 0x100
            self.put(ptr, struct.pack("<iI", -1, len(text)))
            self.strings[text] = ptr
        return self.strings[text]

    def qstring(self, addr):
        value = self.word(addr)
        return next(text for text, ptr in self.strings.items() if ptr == value)

    def write_string(self, addr, text):
        self.put(addr, u64(self.qt_data(text)))
        self.set("RAX", addr)

    def qt(self, op):
        first, second, third, fourth = (self.reg(r) for r in self.regs[:4])
        self.calls[op] += 1
        w = self.current
        if op == "noop":
            return
        if op == "allocate":
            p = self.next_obj
            self.next_obj += 0x100
            require(0 < first <= 0x80, "unexpected allocation")
            self.put(p, bytes(first))
            self.allocations[p] = first
            self.set("RAX", p)
        elif op == "release":
            require(self.allocations.pop(first) == second, "sized delete")
            if first == w["ui"]:
                self.event("releaseUi", second)
            elif first == w["object"]:
                self.event("releaseWindow", second)
            else:
                require(first == w["timer"], "unexpected explicit allocation release")
                self.event("releaseTimer", second)
        elif op in ("QWidget", "QLineEdit", "QLabel", "QTextBrowser", "QPushButton"):
            if op == "QWidget":
                require(second == third == 0, "viewer must have null QWidget parent and default flags")
                w["object"] = first
                self.live[first] = w
                if not self.base:
                    private = 0x64000000 + self.ordinal * 0x1000
                    self.put(first + 8, u64(private))
                    self.put(private + 0x1a0, struct.pack("<I", 0x10))
                self.event("constructTopLevel", self.allocations[first])
            else:
                require(second == w["object"], "control parent")
            self.children[first] = {"type": op}
        elif op == "objectName":
            target, out = (first, second) if self.base else (second, first)
            self.write_string(out, self.children[target].get("name", ""))
        elif op == "utf8":
            literal = self.string(second)
            require(third & 0xffffffff in (len(literal), 0xffffffff), "UTF8 input length")
            self.write_string(first, literal)
        elif op == "ascii":
            literal = self.string(first)
            require(second == len(literal), "ASCII input length")
            self.set("RAX", self.qt_data(literal))
        elif op == "translate":
            require(self.string(second) == "rw_ecram", "translation context")
            self.write_string(first, self.string(third))
        elif op == "setObjectName":
            self.children[first]["name"] = self.qstring(second)
        elif op in ("setText", "setTitle"):
            text = self.qstring(second)
            self.children[first]["text"] = text
            if op == "setTitle":
                self.event("title", text)
        elif op == "resize":
            w["size"] = [second, third] if self.base else list(struct.unpack("<ii", self.cpu.mem_read(second, 8)))
        elif op == "QRect":
            height = self.word(self.reg("RSP") + 0x28, 4)
            self.put(first, struct.pack("<4i", second, third, second + fourth - 1, third + height - 1))
            self.set("RAX", first)
        elif op == "geometry":
            x, y, right, bottom = struct.unpack("<4i", self.cpu.mem_read(second, 16))
            self.children[first]["geometry"] = [x, y, right - x + 1, bottom - y + 1]
        elif op == "QFont":
            self.fonts[first] = {}
        elif op in ("fontFamily", "fontPoints"):
            self.fonts[first][op] = self.qstring(second) if op == "fontFamily" else second
        elif op == "setFont":
            self.children[first]["font"] = dict(self.fonts[second])
        elif op in ("scrollHorizontal", "scrollVertical"):
            self.children[first][op] = second
        elif op == "autoConnect":
            require(first == w["object"], "autoConnect owner")
            self.event("connectSlotsByName")
        elif op == "initialBank":
            if self.base:
                require(first == w["object"] + 0x40 and second & 255 == 255 and third == 0, "initial named bank")
            else:
                require(self.reg("RCX") == 255 and self.reg("EDX") == 0, "initial named bank")
            self.event("initialBankMock", 0)
        elif op == "timerCtor":
            require(second == (0 if self.base else w["object"]), "timer parent")
            w["timer"] = first
            self.event("constructTimer", "unparented" if second == 0 else "viewer")
        elif op in ("connect", "disconnect"):
            if op == "connect" and self.base:
                sender, signal, receiver = second, third, fourth
                slot = self.word(self.reg("RSP") + 0x28)
                mode = self.word(self.reg("RSP") + 0x30, 4)
            elif op == "connect":
                sender, signal, receiver, slot, mode = second, third, fourth, self.reg("R8"), self.reg("R9")
            else:
                sender, signal, receiver, slot, mode = first, second, third, fourth, 0
            require(sender == w["timer"] and receiver == w["object"] and self.string(signal) == "2timeout()"
                    and self.string(slot) == "1refreshit()" and mode == 0, "timeout connection identity or type")
            w["connected"] = op == "connect"
            self.event(op, "timeout()", "refreshit()")
        elif op == "startTimer":
            require(first == w["timer"] and second == 2000 and w["connected"], "start interval or connection")
            require(third == 1, "timer type")
            self.set("EAX", w["id"])
            w["interval"], w["next"] = second, self.now + second
            self.event("startTimer", second)
        elif op == "emitTimeout":
            require(first == w["timer"] and third == 0, "QTimer signal")
            w["emitted"] += 1
        elif op == "gridBoundary":
            require(first == w["object"] and w["connected"], "delivery to inactive receiver")
            w["ticks"] += 1
            self.event("refreshBoundary", self.now)
        elif op == "killTimer":
            require(first == w["timer"] and second == w["id"], "timer deregistration")
            self.event("killTimer")
        elif op == "timerDtor":
            require(first == w["timer"] and not w["connected"], "destroy connected timer")
            w["next"] = None
            self.event("destroyTimer")
        elif op in ("threadCtor", "startThread", "threadDtor"):
            require(first == w["object"] + 0x50, "embedded reader object")
            if op == "threadCtor":
                require(second == 0, "thread QObject parent")
            elif op == "startThread":
                require(second == 7, "reader startup priority")
            else:
                require(first not in self.workers, "worker must be quiescent for this simulated schedule")
            self.event(op, *([second] if op == "startThread" else []))
        elif op == "show":
            require(first == w["object"], "show target")
            w["visible"] = True
            self.event("show")
        elif op == "attribute":
            require(first == w["object"] and w["visible"] and third & 255 == 1, "attribute after show")
            w["attributes"].append(second)
            if not self.base and second == 55:
                ptr = self.word(first + 8) + 0x1a0
                self.put(ptr, struct.pack("<I", self.word(ptr, 4) | (1 << (second - 32))))
            self.event("attribute", second, self.attributes[second])
        elif op == "deleteLater":
            require(first == w["object"], "QObject deferred-delete receiver")
            self.event("deleteLaterFromELFCloseHelper")
        elif op == "widgetDtor":
            require(first == w["object"] and not w["connected"], "QWidget destruction order")
            self.event("destroyWidget")
        else:
            raise ValueError("unexpected Qt callback " + op)

    def execute(self, pc, end=STOP):
        self.cpu.emu_start(pc, end, count=3000)
        require(self.reg("RIP") == end, f"unexpected endpoint after {pc:#x}")

    def invoke(self, addr, args, stack=STACK + 0x1e08, end=STOP):
        self.put(stack - 2048, bytes(2304))
        self.put(stack, u64(STOP))
        self.set("RSP", stack)
        for reg, arg in zip(self.regs, args):
            self.set(reg, arg)
        self.execute(addr, end)

    def virtual_target(self, obj, offset):
        return self.word(self.word(obj) + offset)

    def open(self):
        self.ordinal += 1
        w = {"id": self.ordinal, "visible": False, "ticks": 0, "emitted": 0, "attributes": []}
        self.current = w
        self.invoke(self.base + self.spec["menu"][0], [0])
        obj = w["object"]
        w["ui"] = self.word(obj + (0x70 if self.base else 0x48))
        require(self.word(obj + (0x78 if self.base else 0x50)) == w["timer"], "timer pointer")
        require(self.word(obj + 0x30, 1) == 1 and w["attributes"] == [76, 55], "default gate or attributes")
        w["controls"] = [self.word(w["ui"] + i) for i in range(0, 64, 8)]
        source = self.children[obj]
        controls = [deepcopy(self.children[p]) for p in w["controls"]]
        for control in controls:
            if control["type"] == "QLineEdit":
                control.setdefault("text", "")
        form = dict(name=source["name"], title=source["text"], size=w["size"], first_value_armed=True,
                    controls=controls, children_shown_with_parent=len(controls))
        expected_names = ["lineEdit_2", "label", "textBrowser", "label_2", "pushButton_2", "lineEdit", "label_3", "lineEdit_3"]
        require(form["name"] == "rw_ecram" and form["size"] == [1387, 811]
                and [row["name"] for row in controls] == expected_names
                and [row.get("text", "") for row in controls] == ["", "Offset Hex", "", "Value Hex", "Write", "", "Bank Hex", "0"],
                "constructor defaults")
        require(not self.forms or self.forms[0] == form, "reopen changed form")
        self.forms.append(form)
        if self.base:
            self.start_worker(w)
        return w

    def start_worker(self, w):
        worker = w["object"] + 0x50
        target = self.virtual_target(worker, 0x58)
        require(target == self.base + 0xcb4f90, "thread run vtable slot")
        run = self.word(self.base + RUN, 1)
        self.invoke(target, [worker], stack=0x63000000 + w["id"] * 0x2000,
                    end=(self.base + 0xcb4fd0 if run else STOP))
        require(self.word(self.base + FINISHED, 1) == int(not run), "worker gate outcome")
        self.event("readerAtSweep" if run else "readerReturnedWithoutSweep", run)
        if run:
            self.workers[worker] = self.cpu.context_save()

    def visit_close(self):
        self.event("closeEvent")

    def timer_event(self, w, timer_id):
        self.current = w
        timer = w["timer"]
        self.put(CAPTURE_EVENT + (0x18 if self.base else 0x14), struct.pack("<I", timer_id))
        previous = w["emitted"]
        self.invoke(self.virtual_target(timer, 0x30 if self.base else 0x38), [timer, CAPTURE_EVENT])
        expected = int(timer_id == w["id"])
        require(w["emitted"] == previous + expected, "native QTimer event ID or signal")
        if not expected:
            self.event("otherTimerIdIgnored")

    def advance(self, elapsed):
        target = self.now + elapsed
        while True:
            times = [w["next"] for w in self.live.values() if w["next"] is not None]
            if not times or min(times) > target:
                break
            self.now = min(times)
            for w in self.live.values():
                if w["next"] != self.now:
                    continue
                self.timer_event(w, w["id"])
                self.invoke(self.base + self.spec["dispatch"][0], [w["object"], 0, 0, CAPTURE_EVENT])
                w["next"] += w["interval"]
        self.now = target

    def edit(self, w):
        names = {self.children[p]["name"]: self.children[p] for p in w["controls"]}
        for name, text in (("lineEdit_3", "2"), ("lineEdit", "10"), ("lineEdit_2", "9A")):
            names[name]["text"] = text
        self.current = w
        self.event("editFieldsInQtModel", "2", "10", "9A")

    def close(self, w, via_meta=False):
        self.current = w
        obj = w["object"]
        close_slot = 0xf0 if self.base else 0x108
        virtual = self.virtual_target(obj, close_slot)
        require(virtual == self.base + self.spec["close"][0], "real closeEvent vtable slot")
        marker = bytes(range(32))
        self.put(CAPTURE_EVENT, marker)
        if via_meta:
            argv = CAPTURE_EVENT + 0x100
            self.put(argv + 8, u64(argv + 0x20))
            self.put(argv + 0x20, u64(CAPTURE_EVENT))
            self.invoke(self.base + self.spec["dispatch"][0], [obj, 0, 2, argv])
        else:
            self.invoke(virtual, [obj, CAPTURE_EVENT])
        require(self.cpu.mem_read(CAPTURE_EVENT, 32) == marker and w["connected"], "closeEvent altered marker or connection")
        w["visible"] = False
        self.event("acceptedCloseInQtModel")
        if self.base:
            self.event("deferredDeleteScheduledInQtModel")
        else:
            self.set("R12", obj)
            queued = self.calls["deleteLater"]
            self.invoke(0xd3d1ed, [], end=0xd3d209)
            require(self.calls["deleteLater"] == queued + 1 and self.word(self.word(obj + 8) + 0x1a0, 4) == 0x10,
                    "accepted ELF close did not clear delete-on-close and queue the object")
        target = self.virtual_target(obj, 0x18 if self.base else 0x20)
        require(target == self.base + self.spec["deleting_destructor"][0], "deleting destructor vtable slot")
        if self.base:
            self.invoke(target, [obj, 1], end=self.base + 0xcb41a6)
            require(self.word(self.base + RUN, 1) == 0, "destructor did not clear the shared run byte")
            self.event("clearSharedRun")
            gui_context = self.cpu.context_save()
            # A controlled, quiescent handoff: the captured sweep is complete. The reader's
            # own post-sweep test and epilogue run before the mocked QThread destructor.
            for worker, worker_context in self.workers.items():
                self.current = self.live[worker - 0x50]
                self.cpu.context_restore(worker_context)
                self.execute(self.base + 0xcb501c)
                require(self.word(self.base + FINISHED, 1) == 1, "reader did not announce completion")
                self.event("readerFinishedAfterMockSweep")
            self.workers.clear()
            self.current = w
            self.cpu.context_restore(gui_context)
            self.execute(self.base + 0xcb41a6)
        else:
            self.invoke(target, [obj])
        require(w["next"] is None and obj not in self.allocations, "viewer was not fully released")
        del self.live[obj]


def sessions(image, edition, attributes, qt_dll):
    processes, scenarios = [], []
    for case in ("close-reopen", "two-windows", "close-before-first-timeout"):
        m = Lifecycle(image, edition, attributes, qt_dll)
        processes.append(m)
        first = m.open()
        m.timer_event(first, first["id"] + 40)
        m.advance(1999)
        require(first["ticks"] == 0, "early timer delivery")
        if case == "close-before-first-timeout":
            m.close(first)
            m.advance(1)
            second = m.open()
            m.advance(1999)
            require((first["ticks"], second["ticks"]) == (0, 0), "earliest reopen deadline")
            m.close(second, via_meta=True)
            m.advance(4001)
            require(not m.live and not m.workers and not m.calls["gridBoundary"], "cancelled deadlines")
            scenarios.append(dict(name=case, final_simulated_ms=m.now, ticks=[0, 0], events=m.events))
            continue
        m.advance(1)
        require(first["ticks"] == 1, "first deadline")
        m.edit(first)
        if case == "close-reopen":
            m.advance(2000)
            m.close(first)
            m.advance(4000)
            require(first["ticks"] == 2, "post-close delivery")
            second = m.open()
            m.advance(2000)
            require(second["ticks"] == 1, "reopened timer")
        else:
            m.advance(750)
            second = m.open()
            require(first["object"] != second["object"] and first["timer"] != second["timer"]
                    and set(first["controls"]).isdisjoint(second["controls"]), "fresh window identity")
            m.advance(1250)
            require((first["ticks"], second["ticks"]) == (2, 0), "staggered deadlines")
            m.advance(750)
            require((first["ticks"], second["ticks"]) == (2, 1), "independent timers")
            m.close(first)
            m.advance(2000)
            require((first["ticks"], second["ticks"]) == (2, 2) and second["visible"], "surviving window")
        m.close(second, via_meta=True)
        m.advance(4000)
        require(not m.live and not m.workers, "teardown did not quiesce")
        if m.base:
            states = [row[1] for row in m.events if row[1] in ("readerAtSweep", "readerReturnedWithoutSweep")]
            require(states == ["readerAtSweep", "readerReturnedWithoutSweep" if case == "close-reopen" else "readerAtSweep"],
                    "shared run gate across windows")
        scenarios.append(dict(name=case, final_simulated_ms=m.now, ticks=[first["ticks"], second["ticks"]],
                              events=m.events))
    return processes, scenarios


def instructions(image, base, addresses, executions, counter_offset=0):
    decoder = Cs(CS_ARCH_X86, CS_MODE_64)
    rows = []
    for addr in addresses:
        instruction = next(decoder.disasm(image.read(base + addr, 15), base + addr, count=1))
        require(executions[addr + counter_offset] > 0, f"unreached instruction {addr:#x}")
        rows.append(dict(rva=hex(addr), bytes=instruction.bytes.hex(), mnemonic=instruction.mnemonic,
                         operands=instruction.op_str, executions=executions[addr + counter_offset]))
    return rows


def pe_timer_bindings(image, qt_dll):
    """Join the executable's selected IAT names to the exact bundled DLL's export records."""
    import pefile
    pe = pefile.PE(data=image.data, fast_load=True)
    qt = pefile.PE(data=qt_dll.data, fast_load=True)
    pe.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_IMPORT"]])
    qt.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_EXPORT"]])
    require((pe.OPTIONAL_HEADER.ImageBase, qt.OPTIONAL_HEADER.ImageBase) == (PE, QT_DLL_BASE), "image bases")
    imports = {item.address - PE: item.name for mod in pe.DIRECTORY_ENTRY_IMPORT if mod.dll.lower() == b"qt5core.dll"
               for item in mod.imports}
    exports = {item.name: item.address for item in qt.DIRECTORY_ENTRY_EXPORT.symbols if item.name}
    bindings = {}
    for slot, key in sorted(QT_DLL_IMPORTS.items()):
        name = imports[slot]
        require(exports[name] == QT_DLL[key][0], "Qt import/export name mismatch")
        bindings[hex(slot)] = dict(symbol=name.decode("ascii"), qt_core_rva=hex(exports[name]))
    pe.close()
    qt.close()
    return bindings


def evidence(image, runs, qt_dll):
    first = runs[0]
    executions = sum((m.executed for m in runs), Counter())
    spans = {}
    for name, (lo, hi) in first.spec.items():
        code = image.read(first.base + lo, hi-lo)
        starts = [pc for pc in sorted(executions) if first.where[pc] == name]
        require(starts, f"unexecuted source span {name}")
        spans[name] = dict(rva=hex(lo), length=len(code), sha256=digest(code),
                           executed=sum(executions[pc] for pc in starts), distinct_instruction_starts=len(starts))
    literals = {hex(addr): dict(text=text, bytes=image.read(first.base+addr, len(text)+1).hex())
                for addr, text in sorted(first.literals.items())}
    if first.base:
        data = {"worker_run_and_finished_initial": (RUN, 2), "widget_deleting_destructor": (0x1080f20, 8),
                "widget_closeEvent": (0x1080ff8, 8), "QTimer_deleting_destructor": (0xffba68, 8),
                "QThread_run": (0x1080ef8, 8), "QTimer_event_import_thunk": (0xffba80, 8)}
    else:
        data = {"widget_deleting_destructor": (0x1c27bd8, 8), "widget_closeEvent": (0x1c27cc0, 8),
                "QTimer_deleting_destructor": (0x1c6d9e0, 8), "QTimer_timerEvent": (0x1c6d9f8, 8),
                "QTimer_initial_id_and_interval": (0x17dd0b8, 8)}
    data = {name: dict(rva=hex(addr), bytes=image.read(first.base+addr, size).hex()) for name,(addr,size) in data.items()}
    result = dict(sha256=digest(image.data), code=spans, literal_references=literals, data=data,
                  instructions=instructions(image, first.base, ANCHORS[first.edition], executions))
    if first.base:
        qt_spans = {}
        for name, (lo, hi) in QT_DLL.items():
            code = qt_dll.read(QT_DLL_BASE + lo, hi - lo)
            starts = [pc for pc in sorted(executions) if first.where[pc] == "Qt5Core." + name]
            require(starts, f"unexecuted Windows Qt range {name}")
            qt_spans[name] = dict(rva=hex(lo), length=len(code), sha256=digest(code),
                                  executed=sum(executions[pc] for pc in starts), distinct_instruction_starts=len(starts))
        qt_instructions = instructions(qt_dll, QT_DLL_BASE, ANCHORS["qt_core"], executions, QT_DLL_BASE - PE)
        result["bundled_qt_core"] = dict(sha256=digest(qt_dll.data), code=qt_spans,
                                         bindings=pe_timer_bindings(image, qt_dll), instructions=qt_instructions)
    return result


def build(elf_input, pe_input, qt_core):
    shared = GRID["SHARED"]
    images = {"elf": Image(elf_input, shared["ELF_SHA"]), "pe": Image(pe_input, shared["PE_SHA"])}
    require(images["pe"].read(PE + RUN, 2) == b"\x01\x01", "initial reader run/completion flags")
    qt_dll = Image(qt_core, shared["QT_SHA"])
    enums = qt_enums(images["elf"])
    results, counts = {}, {}
    for edition, image in images.items():
        runs, cases = sessions(image, edition, enums["WidgetAttribute"], qt_dll)
        sources = evidence(image, runs, qt_dll)
        calls = sum((m.calls for m in runs), Counter())
        app_spans = list(sources["code"].values())
        qt_spans = list(sources.get("bundled_qt_core", {}).get("code", {}).values())
        require(all(m.forms[0] == runs[0].forms[0] for m in runs), "default form differs between processes")
        results[edition] = dict(source=sources, opening_form=runs[0].forms[0], scenarios=cases)
        counts[edition] = dict(process_sequences=len(runs), original_menu_opens=calls["show"],
                               original_close_handlers=sum(row[1] == "closeEvent" for c in cases for row in c["events"]),
                               original_deleting_destructors=calls["widgetDtor"], original_timer_slot_routes=calls["gridBoundary"],
                               matched_native_timer_events=calls["emitTimeout"],
                               unmatched_native_timer_events=sum(row[1] == "otherTimerIdIgnored" for c in cases for row in c["events"]),
                               reader_starts=calls["startThread"], worker_post_sweep_returns=sum(
                                   row[1] == "readerFinishedAfterMockSweep" for c in cases for row in c["events"]),
                               pinned_executable_instruction_executions=sum(v["executed"] for v in app_spans),
                               bundled_qt_dll_instruction_executions=sum(v["executed"] for v in qt_spans),
                               original_instruction_executions=sum(v["executed"] for v in app_spans + qt_spans),
                               original_distinct_instruction_starts=sum(v["distinct_instruction_starts"] for v in app_spans + qt_spans),
                               code_spans=len(app_spans) + len(qt_spans), original_literal_addresses=len(sources["literal_references"]),
                               anchored_instruction_windows=len(sources["instructions"]) + len(sources.get("bundled_qt_core", {}).get("instructions", [])),
                               native_accepted_close_deleteLater_calls=calls["deleteLater"],
                               named_children_per_form=len(runs[0].forms[0]["controls"]))
    elf, pe = [results[k]["opening_form"] for k in ("elf", "pe")]
    require(elf["title"] == "RW IOPort" and pe["title"] == "RW ECRAM", "edition title")
    for l, w in zip(elf["controls"], pe["controls"]):
        require({k:v for k,v in l.items() if k != "font"} == {k:v for k,v in w.items() if k != "font"},
                "layout, caption or scroll policy differs")
    require(elf["controls"][2]["font"] == {"fontFamily":"Courier 10 Pitch","fontPoints":8}
            and pe["controls"][2]["font"] == {"fontFamily":"Courier New"}, "browser font")
    return dict(schema="octool.r7.wrx90.d.v1", platform="WRX90E", track="D", baseline="ef08469",
                action="ecram-viewer-lifecycle", hardware_accessed=False,
                originals={"elf":"dist/octool-linux.zip!octool-linux/octool", "pe":"../octool-windows/Tool.exe",
                           "bundled_qt_core":"../octool-windows/Qt5Core.dll"},
                baseline_comparison="R6 WRX90E B ends at a different motherboard panel. R7 inventory identified the "
                    "independent action and R7 B owns page publication. This report covers the window lifetime around that view.",
                evidence_method="Native x86-64 application control flow runs in isolated Unicorn memory. Both QTimer "
                    "implementations run their own construction, start, matching/nonmatching event tests and destruction. "
                    "The accepted-close ELF Qt suffix clears its delete-on-close bit and calls deleteLater on the viewer. "
                    "Windows timer imports are bound to its bundled Qt5Core.dll by matching IAT and export symbols. QObject registration/cancellation/signal "
                    "delivery, Qt object storage, fonts, translation fallback, visibility and scheduling are modeled. "
                    "Refresh returns at its entry. The bank callback and PE worker page body are opaque fixture boundaries.",
                lifecycle_facts=[
                    "The separate action always allocates a top-level viewer. Its eight child widgets share the viewer parent. "
                    "The form title is set twice. Offset and Value start at the QLineEdit default, Bank is explicitly 0.",
                    "Both menus call show before setting WA_QuitOnClose and WA_DeleteOnClose. Each window connects its own "
                    "2000 ms repeating CoarseTimer. ELF passes the viewer as timer parent. PE passes a null parent and starts an embedded QThread at priority 7.",
                    "Both closeEvent implementations return with the opaque event unchanged. Their deleting destructors "
                    "disconnect the same timeout/refresh pair, explicitly delete the timer, and release the form before the QWidget destructor.",
                    "The PE file initializes its shared run and completion bytes to 1,1. Reader entry clears completion; "
                    "the deleting destructor clears run. The ordinary menu and constructor leave run clear on reopen: "
                    "the new reader returns with completion set before the first sweep, while the new timer can still route refreshes.",
                    "In the simulated two-window sequence, both PE readers take the same process-global run gate. Both Qt timers "
                    "are independent. The surviving viewer continues receiving timer callbacks after the first one closes.",
                ],
                qt_enum_source={"image":"elf","qt_meta_data_Qt":"0x18c0900","qt_meta_stringdata_Qt":"0x18c3780",
                                "values":{kind: {str(k): v for k, v in sorted(values.items())} for kind, values in enums.items()}},
                counts=counts, results=results,
                limits=["The exact worker exit time on a live Windows event loop was not measured. The harness explicitly "
                        "finishes every pending synthetic sweep before its mocked QThread destructor. The executable's "
                        "destructor contains no explicit thread wait between its run-byte store and QThread destruction.",
                        "Visible children follow the modeled normal top-level show; compositor timing, installed fonts, "
                        "translation catalogs, delayed event delivery and real close/deferred-delete timing remain unmeasured.",
                        "The shared runner flag is followed only along these menu, reader and destructor routes. Other application "
                        "operations are outside the reopen observation. Grid contents, physical EC state and the Write action are outside this track."],
                new_quirk_ids=["rw_ecram_windows_reopen_keeps_reader_stopped"])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", type=Path)
    parser.add_argument("--linux-zip", type=Path, default=ROOT / "dist/octool-linux.zip")
    parser.add_argument("--windows", type=Path, default=ROOT.parent / "octool-windows/Tool.exe")
    parser.add_argument("--qt-core", type=Path, help="bundled Qt5Core.dll; defaults to its location beside Tool.exe")
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    args = parser.parse_args()
    result = build(args.elf or Member(args.linux_zip), args.windows, args.qt_core or args.windows.with_name("Qt5Core.dll"))
    output = (json.dumps(result, indent=2, ensure_ascii=False) + "\n").encode("utf-8")
    if args.output:
        args.output.write_bytes(output)
    else:
        require(args.check.read_bytes().replace(b"\r\n", b"\n") == output, "archived viewer lifecycle replay differs")
    print(json.dumps(result["counts"], sort_keys=True))


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Compare the fixed Windows and Linux tr5_mb second Apply and its nested Qt refresh."""

import argparse
from collections import Counter
import hashlib
import json
from pathlib import Path
import runpy
import struct
from zipfile import Path as ZipPath, ZipFile

from capstone import Cs, CS_ARCH_X86, CS_MODE_64
from capstone.x86_const import X86_OP_MEM, X86_REG_RIP
from unicorn import UC_HOOK_CODE
from unicorn import x86_const as x86


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
COMMON = runpy.run_path(str(HERE / "replay-board-w790.py"))
QT = runpy.run_path(str(HERE / "replay-r7-w790-a.py"))
Image, Replay, require, u64 = (COMMON[k] for k in ("Image", "Replay", "require", "u64"))
STACK, PANEL, UI, WIDGETS, STOP = (COMMON[k] for k in ("STACK", "PANEL", "UI", "WIDGETS", "STOP"))
BASE = 0x140000000
HEAP, HOOKS = 0x61000000, 0x62000000
EDITS = tuple(f"lineEdit_{n}" for n in (8, 9, 10, 11, 13, 14, 15, 18))
OUTPUTS = tuple(f"label_{n}" for n in (20, 21, 22, 23, 27, 30, 32, 37))
PUBLISH = tuple(OUTPUTS[n] for n in (0, 1, 2, 5, 6, 3, 4, 7))
OCP_INDICES = (2, 3, 5, 7)
OFFSET_CONTROLS = ("label_47", "label_48", "label_49")
VALUES = ("2", "3", "110", "120", "7", "130", "5", "140")
CAPTURED = {
    "local-A.ll1": 2, "local-A.ll2": 3, "local-B.ll1": 7, "local-B.ll2": 4,
    "primary.ocp1": 211, "primary.ocp2": 222, "secondary.ocp1": 233,
    "secondary.ocp2": 244, "secondary.ll2": 6, "auxiliary.ll2": 5,
    "auxiliary.ocp2": 255, "third.ll": 8, "third.ocp1": 266,
}
OBJECTS = {"primary": HEAP + 0x1000, "secondary": HEAP + 0x2000,
           "auxiliary": HEAP + 0x3000, "third": HEAP + 0x4000}
CONFIG = {
    "pe": dict(base=BASE, meta=0xd9db40, meta_size=0x47, gates=(0xce0436, 0xce04af, 0xce0555,
               0xce05d7, 0xce0685, 0xce06fc, 0xce077e, 0xce0829), ui=0x150, flag=0x30,
               objects=(0x38, 0x40, 0x50, 0x48), presence=(0xce00ad, 0xce00f8), ctor_this="RDI",
               apply=0xce03c0, refresh=0xce1390, refresh_call=0xce0961),
    "elf": dict(base=0, meta=0xa797a0, meta_size=0x5d, gates=(0x9c84ee, 0x9c8582, 0x9c8623,
                0x9c86bb, 0x9c8769, 0x9c87fd, 0x9c8898, 0x9c893e), ui=0xf8, flag=0xf0,
                objects=(0x30, 0x38, 0x40, 0x50), presence=(0x9c71c0, 0x9c71ec), ctor_this="RBP",
                apply=0x9c8480, refresh=0x9c63d0, refresh_call=0x9c8a89),
}
# Only these external interfaces can execute. The application calls its original
# nested refresh; no controller, bus, MMIO, driver or EC implementation is mapped.
PE_IMPORTS = {
    0xf89a98: "text", 0xf876f8: "uint", 0xf87a10: "destroy-string", 0xf89948: "message-ctor",
    0xf876f0: "size", 0xf89998: "set-size", 0xf879e0: "ascii", 0xf89938: "modal",
    0xf89940: "message-dtor", 0xf875f0: "number-double", 0xf87718: "number-int",
    0xf89a90: "set-edit", 0xf8a178: "set-label", 0xf89690: "set-checked", 0xf89990: "hide",
}
PE_CALLS = {
    0x28edd0: "probe", 0x28f390: "clock-step", 0x3f4d40: "local-ctor", 0x3f9120: "local-dtor",
    0x448900: "put-ll1", 0x447790: "put-ll2", 0x4481a0: "put-ll", 0x254f90: "put-ll2",
    0x4489d0: "put-ocp1", 0x449180: "put-ocp2", 0x255af0: "put-double-ocp2", 0x42ceb0: "follow-up",
    0x28f060: "clock1", 0x28ee70: "clock0", 0x438df0: "get-ll1", 0x4374d0: "get-ll2",
    0x22c180: "get-ll2", 0x22c900: "get-ocp2", 0x437890: "get-ll", 0x438ea0: "get-ocp1",
    0x439550: "get-ocp2", 0x4d2d70: "enable",
    **dict.fromkeys((0x43da80, 0x43c380, 0x22d900, 0x22d510), "voltage"),
    0x43aa30: "offset1", 0x43a090: "offset2", 0x22d040: "offset1",
    **dict.fromkeys((0x28db10, 0x4d75e0), "other"),
}
ELF_CALLS = {
    0x3a3cb0: "probe", 0x3a50a0: "clock-step", 0xd2b8d0: "hide",
    0x3b3dc0: "local-ctor", 0x3b41d0: "local-dtor", 0xddc6d0: "text", 0x14317a0: "uint",
    0xe96ab0: "message-ctor", 0xd2d610: "set-size", 0x142ec90: "ascii", 0xe97a60: "modal",
    0xe93cd0: "message-dtor", 0x1431e90: "number-double", 0x1431cd0: "number-int",
    0xddc840: "set-edit", 0xdd6610: "set-label", 0xdbc390: "set-checked",
    0x3ad6f0: "put-ll1", 0x3ad760: "put-ll2", 0x431a10: "put-ll", 0x235b10: "put-ll2",
    0x3c0830: "put-ocp1", 0x3c0be0: "put-ocp2", 0x235a60: "put-double-ocp2",
    0x3a52b0: "clock1", 0x3a51e0: "clock0", 0x3ad020: "get-ll1", 0x3ad0d0: "get-ll2",
    0x3cc950: "get-ll2", 0x29e310: "get-ll2", 0x2359e0: "get-ocp2", 0x432770: "get-ll",
    0x3bff40: "get-ocp1", 0x3c0230: "get-ocp2", 0x4b2920: "enable",
    **dict.fromkeys((0x3ce3a0, 0x3cc420, 0x29de00, 0x235950), "voltage"),
    0x3cd240: "offset1", 0x3cd790: "offset2", 0x29e020: "offset1",
    **dict.fromkeys((0x4b2950, 0x3a4180), "other"),
}
SITES = {
    "pe": {
        "slot_2_dispatch": (0xd9db77,), "presence_and_visibility": (0xce00af, 0xce00d0, 0xce00e3, 0xce00eb, 0xce00f4),
        "apply_local_selectors": (0xce03f8, 0xce03fb, 0xce041a, 0xce041d),
        "edit_15_gate_own_or_other": (0xce0777, 0xce077e, 0xce07ad, 0xce07b3, 0xce07ba, 0xce07dd, 0xce07e4),
        "parent_followups": (0xce05bd, 0xce0764), "modal_then_refresh": (0xce093c, 0xce0961),
        "refresh_local_B_ll2_without_6c": (0xce1624, 0xce1629),
        "ocp_getter_calls_with_6c": (0xce15e2, 0xce15fe, 0xce1645, 0xce165d),
        "ocp_getter_calls_without_6c": (0xce161b, 0xce1638, 0xce1645, 0xce165d),
        "offset_publications": (0xce18e6, 0xce190b, 0xce1926, 0xce194b),
        "ocp_publications": (0xce1a0b, 0xce1a49, 0xce1acb, 0xce1b4a),
    },
    "elf": {
        "slot_2_dispatch": (0xa797f8,), "presence_and_visibility": (0x9c71c5, 0x9c73b4, 0x9c73c9, 0x9c71dc, 0x9c71e5),
        "apply_local_selectors": (0x9c84c6, 0x9c84df),
        "edit_15_gate_own_or_other": (0x9c8898, 0x9c88cb, 0x9c88ec, 0x9c8b85, 0x9c8b93),
        "modal_then_refresh": (0x9c8a3b, 0x9c8a89), "refresh_parent_B_ll2_without_6c": (0x9c6d15, 0x9c6d1d),
        "ocp_getter_calls_with_6c": (0x9c6635, 0x9c664f, 0x9c665c, 0x9c6675),
        "ocp_getter_calls_without_6c": (0x9c6d10, 0x9c6d2a, 0x9c665c, 0x9c6675),
        "offset_publications": (0x9c699e, 0x9c69b0, 0x9c69eb, 0x9c69fd),
        "ocp_publications": (0x9c6ae4, 0x9c6b31, 0x9c6bcb, 0x9c6c65),
    },
}


def check(actual, expected, label):
    if actual != expected:
        raise AssertionError((label, actual, expected))


def digest(raw):
    return hashlib.sha256(raw).hexdigest()


def double_bits(value):
    return struct.unpack("<Q", struct.pack("<d", value))[0]


def from_bits(value):
    return struct.unpack("<d", u64(value & ((1 << 64) - 1)))[0]


def selected_sources(build, sixc):
    return ["local-A.ll1", "auxiliary.ll2" if sixc else "local-A.ll2", "primary.ocp1",
            "auxiliary.ocp2" if sixc else "primary.ocp2", "local-B.ll1", "secondary.ocp1",
            "third.ll" if sixc else ("local-B.ll2" if build == "pe" else "secondary.ll2"),
            "third.ocp1" if sixc else "secondary.ocp2"]


def make_evidence(image, build, inventory):
    base = CONFIG[build]["base"]
    meta = inventory["original"][build]
    decoder = Cs(CS_ARCH_X86, CS_MODE_64)
    decoder.detail = True
    spans = {k: meta["entries"][k]["function"] for k in ("constructor", "second_apply", "refresh")}
    spans.update({k: meta[k] for k in ("setup", "retranslate")})
    c = CONFIG[build]
    dispatch = image.read(base + c["meta"], c["meta_size"])
    spans["static_metacall"] = {"rva": hex(c["meta"]), "size": len(dispatch), "sha256": digest(dispatch)}
    for label, row in spans.items():
        at = int(row["rva"], 16) + base
        check(digest(image.read(at, row["size"])), row["sha256"], label)
    names = {}
    for label in ("setup", "retranslate"):
        row = spans[label]
        at = int(row["rva"], 16) + base
        refs = []
        for ins in decoder.disasm(image.read(at, row["size"]), at):
            if ins.mnemonic != "lea":
                continue
            for op in ins.operands:
                if op.type == X86_OP_MEM and op.mem.base == X86_REG_RIP:
                    ref = ins.address + ins.size + op.mem.disp
                    try:
                        literal = image.read(ref, 64).split(b"\0", 1)[0].decode("ascii")
                    except (ValueError, UnicodeError):
                        continue
                    refs.append((ins.address - base, literal))
        names[label] = refs
    controls = {}
    chosen = set(EDITS + OUTPUTS + OFFSET_CONTROLS + ("d1_5", "d1_6", "label_45", "checkBox"))
    for obj in inventory["objects"]:
        if obj["object"] not in chosen:
            continue
        caption = obj.get("caption")
        item = {"offset": obj["offset"]}
        for section, suffix, literal in (("setup", "setObjectName", obj["object"]),
                                         ("retranslate", "setCaption", caption)):
            if literal is None:
                continue
            call = int(obj[build + "_" + suffix], 16)
            # GCC can retain a caption pointer in a callee-saved register across
            # several rows. The inventory ran retranslateUi and recorded its actual
            # widget argument. setObjectName's own literal is always nearby.
            start = call - 100 if section == "setup" else int(spans[section]["rva"], 16)
            hits = [pc for pc, text in names[section] if start <= pc < call and text == literal]
            require(hits, f"did not find {literal!r} before {call:#x}")
            item[suffix] = [hex(hits[-1]), hex(call)]
        if caption:
            item["caption"] = caption
        controls[obj["object"]] = item
    check(set(controls), chosen, "all control identities")
    instructions = {}
    for group, addresses in SITES[build].items():
        items = []
        for rva in addresses:
            ins = next(decoder.disasm(image.read(base + rva, 15), base + rva, count=1))
            items.append({"rva": hex(rva), "hex": ins.bytes.hex(), "instruction": f"{ins.mnemonic} {ins.op_str}"})
        instructions[group] = items
    return spans, controls, instructions


class Window:
    def __init__(self, image, build, inventory, qt):
        self.image, self.build = image, build
        self.qt = qt
        self.pe = build == "pe"
        self.c = CONFIG[build]
        self.base = self.c["base"]
        self.m = Replay()
        self.cpu = self.m.cpu
        self.spans, self.controls, self.sites = make_evidence(image, build, inventory)
        self.names = {WIDGETS + int(w["offset"], 16): w["object"] for w in inventory["objects"]
                      if w.get("offset")}
        self.code_counts = Counter()
        self.helper_counts = Counter()
        for label in ("constructor", "second_apply", "refresh", "static_metacall"):
            row = self.spans[label]
            va = self.base + int(row["rva"], 16)
            self.m.put(va, image.read(va, row["size"]))
            self.cpu.hook_add(UC_HOOK_CODE, self.instruction, begin=va, end=va + row["size"] - 1)
        if not self.pe:
            self.m.put(0x168a048, image.read(0x168a048, 20))
        for widget in self.names:
            self.m.put(UI + widget - WIDGETS, u64(widget))
        self.m.put(PANEL + self.c["ui"], u64(UI))
        for i, addr in enumerate(OBJECTS.values()):
            self.m.put(PANEL + self.c["objects"][i], u64(addr))
        self.m.put(HEAP, bytes(0x5000))
        self.callbacks = {}
        for rva, meaning in (PE_CALLS if self.pe else ELF_CALLS).items():
            self.callbacks[self.base + rva] = meaning
        if self.pe:
            for n, (iat, meaning) in enumerate(PE_IMPORTS.items()):
                addr = HOOKS + 16 * n
                self.m.put(self.base + iat, u64(addr))
                self.callbacks[addr] = meaning
        for addr in self.callbacks:
            self.m.hook(addr, self.external)
        self.by_data, self.by_text = {}, {}

    def reg(self, name):
        return self.cpu.reg_read(getattr(x86, "UC_X86_REG_" + name))

    def set(self, name, value):
        self.cpu.reg_write(getattr(x86, "UC_X86_REG_" + name), value)

    def qword(self, address):
        return struct.unpack("<Q", self.cpu.mem_read(address, 8))[0]

    def string(self, text):
        if text not in self.by_text:
            require(len(self.by_text) < 128, "synthetic immutable QString pool")
            address = HEAP + 0x8000 + 96 * len(self.by_text)
            content = text.encode("utf-16-le")
            self.m.put(address, struct.pack("<iiQQ", -1, len(content) // 2, 0, 24) + content + b"\0\0")
            self.by_text[text], self.by_data[address] = address, text
        return self.by_text[text]

    def text(self, qstring):
        return self.by_data[self.qword(qstring)]

    def return_string(self, out, text):
        self.m.put(out, u64(self.string(text)))
        self.set("RAX", out)

    def mark(self, name):
        if name == self.hold:
            self.stopped = name
            self.cpu.emu_stop()
            return True
        return False

    def instruction(self, _uc, pc, _size, _data):
        rva = pc - self.base
        self.code_counts[rva] += 1
        if rva == self.c["refresh"]:
            self.trace.append(["refresh", self.entry])
            self.locals = []
        elif rva == self.c["apply"]:
            self.trace.append(["apply"])
        elif rva == self.c["refresh_call"]:
            self.entry = "after-modal"

    def role(self, address):
        if address in self.locals:
            return ("local-A", "local-B")[self.locals.index(address)]
        return {v: k for k, v in OBJECTS.items()}[address]

    def endpoint(self, address, operation):
        role = self.role(address)
        source = role + "." + operation
        local = self.cpu.mem_read(address + 8, 1)[0] if role.startswith("local-") else None
        return source, local

    def external(self, _uc, pc, _size, _data):
        name = self.callbacks[pc]
        self.helper_counts[name] += 1
        stack = self.reg("RSP")
        ret = self.qword(stack) - self.base
        a, b, c, d = [self.reg(r) for r in (("RCX", "RDX", "R8", "R9") if self.pe else
                                            ("RDI", "RSI", "RDX", "RCX"))]
        if name == "text":
            widget, out = (a, b) if self.pe else (b, a)
            field = self.names[widget]
            site = ret - (6 if self.pe else 5)
            if site in self.c["gates"]:
                self.field = field
                self.trace.append(["gate", field])
            self.last_source = field
            self.return_string(out, self.edits[field])
        elif name == "uint":
            check((b, c), (0, 10), "unconditional decimal conversion")
            value = self.qt.convert(self.text(a))
            self.trace.append(["convert", self.field, self.last_source, value])
            self.set("EAX", value)
        elif name == "local-ctor":
            self.locals.append(a)
            require(len(self.locals) <= 2, "two normal stack-local controllers per operation")
        elif name.startswith("put-"):
            method = name.removeprefix("put-")
            value = int(from_bits(self.reg("XMM1" if self.pe else "XMM0"))) if method == "double-ocp2" else b
            source, local = self.endpoint(a, method.removeprefix("double-"))
            if self.mark("before-request:" + self.field):
                return
            self.trace.append(["request", self.field, source, value, local])
            if self.accepted_ocp is not None and self.field in self.accepted_ocp:
                self.samples[source] = value  # Only the owned mock changes state.
            self.set("EAX", self.reply)
        elif name == "follow-up":
            self.trace.append(["parent-follow-up", self.field, self.role(a)])
            self.set("EAX", self.reply)
        elif name.startswith("get-"):
            source, local = self.endpoint(a, name.removeprefix("get-"))
            if self.mark("before-read:" + source):
                return
            self.trace.append(["read", source, self.samples[source], local])
            self.set("EAX", self.samples[source])
        elif name == "modal":
            label, body = self.text(b), self.text(c)
            default_button = self.cpu.mem_read(stack + 0x28, 4) if self.pe else u64(self.reg("R8"))[:4]
            check((a, d, bytes(default_button)), (PANEL, 0x400, bytes(4)), "modal parent and buttons")
            self.trace.append(["modal", label, body])
            if self.mark("modal-open"):
                return
            self.set("EAX", 0x400)
        elif name == "ascii":
            value = self.image.read(a, b).decode("ascii")
            self.set("RAX", self.string(value))
        elif name in ("number-double", "number-int"):
            if name == "number-double":
                fmt, precision = (c & 255, d) if self.pe else (b, c)
                check((fmt, precision), (ord("g"), 6), "Qt clock format")
                value = format(from_bits(self.reg("XMM1" if self.pe else "XMM0")), ".6g")
            else:
                check(c, 10, "Qt integer base")
                value = str(struct.unpack("<i", struct.pack("<I", b & 0xffffffff))[0])
            self.return_string(a, value)
        elif name in ("set-edit", "set-label", "set-checked"):
            widget = self.names[a]
            value = bool(b & 255) if name == "set-checked" else self.text(b)
            if self.mark("before-publish:" + widget):
                return
            self.trace.append(["publish", widget, value])
            self.state[widget] = value
        elif name in ("clock1", "clock0"):
            self.set("XMM0", double_bits(101.5 if name == "clock1" else 99.25))
        elif name == "enable":
            if self.mark("before-enable"):
                return
            check((b & 255, c & 255), (0x5d, 2), "enable index and bank")
            self.set("EAX", 8 if self.enabled else 0)
        elif name == "hide":
            check(b & 255, 1, "setHidden(true)")
            self.hidden.append(self.names[a])
        elif name == "probe":
            self.set("EAX", int({0xd2: self.d2, 0x6c: self.sixc}[a & 255]))
        elif name == "size":
            check((b, c), (600, 600), "QSize for message box")
            self.set("RAX", a)
        elif name == "voltage":
            self.set("EAX", 1000)
        elif name in ("offset1", "offset2"):
            role = self.role(a)
            offsets = {"offset1": {"primary": 5, "secondary": 35, "auxiliary": 10},
                       "offset2": {"primary": 10, "secondary": 15, "third": 25}}
            self.set("EAX", offsets[name][role])
        elif name == "other":
            self.set("EAX", 0)
        elif name not in ("set-size", "destroy-string", "message-ctor", "message-dtor",
                          "local-dtor", "clock-step"):
            raise AssertionError(name)

    def invoke(self, start, stop, registers):
        for reg, value in registers.items():
            self.set(reg, value)
        sp = STACK + 0xfc8
        self.set("RSP", sp)
        self.m.put(sp, u64(STOP))
        self.cpu.emu_start(self.base + start, stop, count=6000)
        if not self.stopped:
            check(self.reg("RIP"), stop, "original UI instruction boundary")

    def visibility(self, d2, sixc):
        self.stopped, self.d2, self.sixc, self.hidden = None, d2, sixc, []
        self.m.put(PANEL + self.c["flag"], b"\0")
        start, end = self.c["presence"]
        self.invoke(start, self.base + end, {self.c["ctor_this"]: PANEL})
        check(self.cpu.mem_read(PANEL + self.c["flag"], 1)[0], int(sixc), "0x6c probe result")
        check(self.hidden, [] if d2 else ["label_45", "d1_6"], "D2-dependent hidden controls")
        return list(self.hidden)

    def run(self, *, sixc, d2, mask, slot=2, reply=1, hold=None, samples=None, enabled=True, prior=None,
            accepted_ocp=None, inputs=VALUES):
        self.sixc, self.d2, self.reply, self.hold, self.enabled = sixc, d2, reply, hold, enabled
        self.edits = {k: v if mask & 1 << n else "" for n, (k, v) in enumerate(zip(EDITS, inputs))}
        self.samples = dict(CAPTURED if samples is None else samples)
        self.accepted_ocp = accepted_ocp
        self.stopped, self.trace, self.locals = None, [], []
        self.state = dict(prior) if prior is not None else {
            field: "previous" for field in (*OUTPUTS, *OFFSET_CONTROLS, "d1_5", "d1_6", "checkBox")}
        self.state.update(self.edits)
        self.entry = "explicit" if slot == 0 else "button"
        check(self.cpu.mem_read(PANEL + self.c["flag"], 1)[0], int(sixc), "constructor branch")
        regs = ("RCX", "RDX", "R8") if self.pe else ("RDI", "RSI", "RDX")
        self.invoke(self.c["meta"], STOP, dict(zip(regs, (PANEL, 0, slot))))
        check(self.stopped, hold, "requested checkpoint reached")
        check({k: self.state[k] for k in EDITS}, self.edits, "all eight edits retain their text")
        return list(self.trace), dict(self.state)


def kind(trace, name):
    return [row[1:] for row in trace if row[0] == name]


def check_complete(window, trace, state, mask, sixc, explicit=False):
    read_sources = selected_sources(window.build, sixc)
    # Linux's absent-0x6c write uses the local B object even though the read uses its persistent parent.
    write_sources = list(read_sources)
    if not sixc:
        write_sources[6] = "local-B.ll2"
    active = [i for i in range(8) if mask & 1 << i]
    conversions, requests = [], []
    for i in active:
        source = 4 if i == 6 and not sixc else i
        value = int(window.edits[EDITS[source]])
        conversions.append([EDITS[i], EDITS[source], value])
        requests.append([EDITS[i], write_sources[i], value])
    if explicit:
        check(kind(trace, "apply") + kind(trace, "modal") + kind(trace, "gate") + kind(trace, "request"),
              [], "slot 0 refresh is independent of edits and modal")
    else:
        check(kind(trace, "gate"), [[field] for field in EDITS], "each edit gate in order")
        check(kind(trace, "convert"), conversions, "conversion source for each nonempty gate")
        check([r[:3] for r in kind(trace, "request")], requests, "typed request operands")
        check(kind(trace, "parent-follow-up"), [[EDITS[i], ("primary" if i == 2 else "secondary")]
              for i in active if window.pe and i in (2, 5)], "two Windows parent follow-ups")
        check(kind(trace, "modal"), [["Write", "Applied!"]], "ordinary modal")
        pos = trace.index(["modal", "Write", "Applied!"])
        check(trace[pos + 1], ["refresh", "after-modal"], "return from modal then enter nested refresh")
        require(not kind(trace[:pos], "read") and not kind(trace[:pos], "publish"), "pre-modal widget update")
    reads = kind(trace, "read")
    check([r[0] for r in reads], [read_sources[i] for i in (0, 1, 3, 6, 7, 2, 4, 5)],
          "load-line/OCP read order")
    for row in reads + [r[1:] for r in kind(trace, "request")]:
        source, _, addr = row
        if source.startswith("local-"):
            local = (0xac, 0xb0) if window.pe and sixc else (0x88, 0xa0)
            check(addr, local[int(source.startswith("local-B"))], "original local controller selector")
    publications = kind(trace, "publish")
    check(publications[:2], [["d1_5", "101.5"], ["d1_6", "99.25"]], "both clock edits")
    check(len(publications), 23, "two clock, twenty label and one checkbox calls")
    check([r[0] for r in publications[-9:]], [*PUBLISH, "checkBox"], "second-section publication order")
    check(publications[-11:-9], [["label_47", "25" if sixc else "15"],
          ["label_47" if window.pe else "label_49", "35"]], "two preceding offset publications")
    check(state["label_48"], "previous", "unused offset display")
    check(state["label_49"], "previous" if window.pe else "35", "caption retained or replaced")
    check([state[k] for k in OUTPUTS], [str(window.samples[s]) for s in read_sources], "independent label readbacks")
    check(state["checkBox"], window.enabled, "checkbox")
    read_indices = [n for n, row in enumerate(trace) if row[0] == "read"]
    pub_indices = [n for n, row in enumerate(trace) if row[0] == "publish"]
    require(pub_indices[1] < min(read_indices) <= max(read_indices) < pub_indices[2], "sample/publication ordering")


def summarize_state(state):
    return {k: state[k] for k in ("d1_5", "d1_6", *PUBLISH, "checkBox")}


def pe_parent_followup(image):
    # On the two installed 0x781 wrappers the normal branch delegates twice to the
    # child. Only an inert vtable with two callbacks is mapped. End at the common
    # dispatcher exit, before its CRT epilogue; no child implementation is present.
    start, exit_rva = 0x42ceb0, 0x42d6be
    init = 0x3f1d40
    code = image.read(BASE + start, 0x42d329 + 5 - start)
    machine = Replay()
    machine.put(BASE + start, code)
    machine.put(BASE + exit_rva, b"\x90")
    cookie = BASE + 0x42cebb + 7 + struct.unpack_from("<i", image.read(BASE + 0x42cebb, 7), 3)[0]
    machine.put(cookie, bytes(8))
    machine.put(BASE + init, image.read(BASE + init, 9))
    parent, child, vtable = PANEL, UI, WIDGETS
    observed = []
    for i, offset in enumerate((0xa8, 0xb0)):
        stub = HOOKS + i * 16
        machine.put(vtable + offset, u64(stub))

        def record(cpu, _pc, _size, _unused, member=offset):
            check(cpu.reg_read(x86.UC_X86_REG_RCX), child, "fixed child receiver")
            observed.append(hex(member))

        machine.hook(stub, record)
    machine.put(parent + 8, u64(child))
    machine.put(child, u64(vtable))
    evidence = []
    for field, site in (("lineEdit_10", 0xce0107), ("lineEdit_14", 0xce0128)):
        # Each caller's MOV EDX,imm32 and the original wrapper constructor's
        # three field-initialization instructions establish the inspected type.
        machine.put(BASE + site, image.read(BASE + site, 5))
        machine.run(BASE + site, BASE + site + 5)
        machine.cpu.reg_write(x86.UC_X86_REG_RCX, parent)
        machine.run(BASE + init, BASE + init + 9)
        type_id = struct.unpack("<I", machine.cpu.mem_read(parent + 4, 4))[0]
        check(type_id, 0x781, "type installed by normal persistent wrapper constructor")
        observed.clear()
        machine.cpu.reg_write(x86.UC_X86_REG_RCX, parent)
        machine.run(BASE + start, BASE + exit_rva)
        check(observed, ["0xa8", "0xb0"], "normal parent follow-up dispatch")
        evidence.append({"field": field, "constructor_type_site": hex(site), "receiver_type": hex(type_id),
                         "virtual_member_offsets": list(observed)})
    return {"dispatcher": hex(start), "verified_endpoint": hex(exit_rva),
            "fixed_parent_constructor_store": "0x3f1d46", "dispatch_calls": ["0x42d316", "0x42d323"],
            "source_span_sha256": digest(code), "source_span_bytes": len(code),
            "independent_dispatch_executions": len(evidence), "rows": evidence}


def run_suite(window):
    counts = Counter()
    visibility, full, checkpoints, repeats, mask_rows, mixed, decimal = [], [], [], [], [], [], []
    for sixc in (False, True):
        for d2 in (False, True):
            hidden = window.visibility(d2, sixc)
            visibility.append({"d2": d2, "sixc": sixc, "hidden": hidden})
            counts["original_constructor_presence_slices"] += 1
            for mask in range(256):
                # Exercise every mask that supplies a normal decimal value to every high-level
                # request. The alias's empty-source conversion falls outside this witness set.
                if (not sixc and mask & 64 and not mask & 16) or bool(mask & 1) != d2:
                    continue
                trace, state = window.run(sixc=sixc, d2=d2, mask=mask, enabled=bool(mask & 2))
                check_complete(window, trace, state, mask, sixc)
                counts["complete_button_mask_cases"] += 1
                counts["mask_case_conversions"] += len(kind(trace, "convert"))
                mask_rows.append([sixc, d2, mask, trace])

            trace, state = window.run(sixc=sixc, d2=d2, mask=255)
            check_complete(window, trace, state, 255, sixc)
            counts["complete_all_eight_witnesses"] += 1
            full.append({"sixc": sixc, "d2": d2, "hidden": hidden, "edits": window.edits,
                         "trace": trace, "readback": summarize_state(state)})
            other_trace, other_state = window.run(sixc=sixc, d2=d2, mask=255, reply=0)
            check((trace, state), (other_trace, other_state), "two statuses at the mocked request boundary")
            counts["zero_status_button_witnesses"] += 1
            # Real UI-only pauses. Nothing at the intercepted call executes after a checkpoint.
            for point in ("before-request:lineEdit_14", "modal-open", "before-read:secondary.ocp1",
                          "before-publish:label_23", "before-enable"):
                partial, snapshot = window.run(sixc=sixc, d2=d2, mask=255, hold=point)
                before = {"before-request:lineEdit_14": next(r for r in trace if r[:2] == ["request", "lineEdit_14"]),
                          "modal-open": ["modal", "Write", "Applied!"],
                          "before-read:secondary.ocp1": next(r for r in trace if r[:2] == ["read", "secondary.ocp1"]),
                          "before-publish:label_23": next(r for r in trace if r[:2] == ["publish", "label_23"]),
                          "before-enable": trace[-1]}[point]
                length = trace.index(before) + int(point == "modal-open")
                check(partial, trace[:length], "prefix at UI observation boundary")
                expected = {k: "previous" for k in (*OUTPUTS, "d1_5", "d1_6", "checkBox")}
                expected.update(kind(partial, "publish"))
                check(summarize_state(snapshot), summarize_state(expected), "state retained at checkpoint")
                checkpoints.append({"sixc": sixc, "d2": d2, "point": point,
                                    "second_section_published": [r[0] for r in kind(partial, "publish") if r[0] in OUTPUTS],
                                    "state": summarize_state(snapshot)})
                counts["button_checkpoint_executions"] += 1
            changed = {k: v + 10 if "ocp" in k else v for k, v in CAPTURED.items()}
            later, changed_state = window.run(sixc=sixc, d2=d2, mask=255, slot=0, samples=changed,
                                              enabled=False, prior=state)
            check_complete(window, later, changed_state, 255, sixc, True)
            repeats.append({"sixc": sixc, "d2": d2, "changed_labels": [
                k for k in PUBLISH if state[k] != changed_state[k]], "readback": summarize_state(changed_state)})
            counts["explicit_refresh_executions"] += 1
            if d2:
                texts = ("02", " +003", "\t110", "00120", " +0007 ", "+0130", "05", "140\t")
                formatted, formatted_state = window.run(sixc=sixc, d2=d2, mask=255, inputs=texts)
                check_complete(window, formatted, formatted_state, 255, sixc)
                decimal.append({"sixc": sixc, "edits": window.edits,
                                "original_qstring_results": kind(formatted, "convert")})
                counts["ordinary_formatted_decimal_button_executions"] += 1
                for subset in range(16):
                    accepted = [EDITS[i] for bit, i in enumerate(OCP_INDICES) if (1 << bit) & subset]
                    stream, feedback = window.run(sixc=sixc, d2=d2, mask=255, accepted_ocp=accepted)
                    check_complete(window, stream, feedback, 255, sixc)
                    sources = selected_sources(window.build, sixc)
                    expected = [VALUES[i] if EDITS[i] in accepted else str(CAPTURED[sources[i]]) for i in OCP_INDICES]
                    observed = [feedback[OUTPUTS[i]] for i in OCP_INDICES]
                    check(observed, expected, "typed OCP subset feedback")
                    mixed.append({"sixc": sixc, "mock_accepts": accepted, "ocp_values_in_layout_order": observed})
                    counts["mock_ocp_subset_button_executions"] += 1
    for group, anchors in window.sites.items():
        for ins in anchors:
            require(int(ins["rva"], 16) in window.code_counts, f"static anchor {group}/{ins['rva']} was never reached")
    return {
        "source_sha256": digest(window.image.data), "spans": window.spans, "controls": window.controls,
        "instruction_sites": window.sites, "presence": visibility, "all_eight": full,
        "checkpoints": checkpoints, "explicit_refresh": repeats, "mock_ocp_subsets": mixed,
        "formatted_decimal_inputs": decimal,
        "complete_mask_trace_sha256": digest(json.dumps(mask_rows, separators=(",", ":")).encode()),
        "counts": {**dict(counts), "original_qstring_toUInt_calls": window.helper_counts["uint"],
                   "original_unique_instruction_addresses": len(window.code_counts),
                   "original_instruction_visits": sum(window.code_counts.values()),
                   "mock_boundary_invocations": sum(window.helper_counts.values())},
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", type=Path, help="extracted fixed ELF, otherwise read the bundled ZIP member")
    parser.add_argument("--windows", type=Path, default=ROOT.parent / "octool-windows" / "Tool.exe")
    parser.add_argument("--qt-core", type=Path, help="fixed Windows Qt5Core.dll next to Tool.exe by default")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--output", type=Path)
    mode.add_argument("--verify", type=Path)
    args = parser.parse_args()
    inventory = json.loads((ROOT / "docs/validation/r7-trx50-inventory.json").read_text())["panels"]["tr5_mb"]
    if args.elf:
        elf = Image(args.elf, COMMON["ELF_SHA"])
        elf_qt = QT["OriginalQt"](args.elf)
    else:
        with ZipFile(ROOT / "dist/octool-linux.zip") as archive:
            source = ZipPath(archive, "octool-linux/octool")
            elf = Image(source, COMMON["ELF_SHA"])
            elf_qt = QT["OriginalQt"](source)
    pe = Image(args.windows, COMMON["PE_SHA"])
    pe_qt = QT["WindowsQtUnsigned"](args.qt_core or args.windows.with_name("Qt5Core.dll"))
    report = {
        "schema": "octool.r7.trx50-c.v1", "platform": "TRX50", "track": "C", "hardware_accessed": False,
        "baseline": "ef0846966ca380b03d87546c1da618b506dde429", "window": "tr5_mb",
        "method": "Fixed original Qt metacalls, complete second Apply and nested or explicit complete refresh in Unicorn. "
                  "A constructor slice executes both visibility/presence probes. Mock immutable Qt strings and "
                  "typed independent LL/OCP getter replies. Both editions execute their own original QString::toUInt "
                  "at every conversion. Board instruction counts exclude the numeric library and mock boundaries.",
        "scope": "Normal nonempty decimal operands and omitted edits. Stopping an original UI at a named checkpoint "
                 "represents an observation boundary. Qt, external controller operations, driver status, device timing "
                 "and electrical behavior require separate evidence.",
        "source_paths": {"elf": "dist/octool-linux.zip!octool-linux/octool", "pe": "../octool-windows/Tool.exe"},
        "numeric_converters": {"elf": {"rva": "0x14317a0", "sha256": COMMON["ELF_SHA"]},
                               "pe": {"file": "../octool-windows/Qt5Core.dll", "rva": "0xb68a0",
                                      "sha256": COMMON["QT_SHA"], "entry_hex": pe_qt.entry_bytes}},
        "windows_parent_followup": pe_parent_followup(pe),
        "legacy_quirks": {
            "cross_build_reconfirmation": ["tr5_fallback_ll2_reads_other_edit"],
            "linux_only_scope_clarified": ["tr5_fallback_loadline_uses_fixed_88_a0"],
            "new_witnesses": ["tr5_fallback_pe_local_ll_addresses_follow_6c",
                              "tr5_fallback_vddio_ll_readback_object_differs_by_os",
                              "tr5_fallback_pe_last_offset_overwrites_label_47"],
        },
        "readback_inputs": CAPTURED,
        "findings": [
            "Both builds ask all eight edit gates in layout order. Without 0x6c, lineEdit_15 is its own gate but "
            "the decimal conversion reads lineEdit_13. With 0x6c, both reads use lineEdit_15.",
            "The PE picks 0xac/0xb0 for its two local LL controller objects with 0x6c, and 0x88/0xa0 otherwise. "
            "The ELF always uses 0x88/0xa0 for those locals. These are object selectors, not observed physical traffic.",
            "Without 0x6c the PE reads label_32 (VDDIO LL) through its second stack-local LL2 reader, "
            "while the ELF uses the persistent secondary parent's LL2 reader. Distinct capture replies display 4 and 6.",
            "Only the PE button invokes the follow-up helper at RVA 0x42ceb0 immediately after populated "
            "lineEdit_10 and lineEdit_14 requests. Its normal parent type 0x781 calls child members +0xa8 and "
            "+0xb0 in that order. Display updates occur during refresh.",
            "Even an empty button input reaches the Write / Applied! modal. Both builds then enter refresh, "
            "publish CLK1 and CLK0, sample the eight LL/OCP values before the first QLabel publication, "
            "publish the second section as 20,21,22,30,32,23,27,37 and end with Enable. The input edits retain their text.",
            "With D2 missing the original constructor hides label_45 (CLK0) and d1_6. The hidden d1_6 still receives "
            "its new value. Independent slot 0 rereads all four OCP inputs without a modal or an edit request.",
            "Immediately before the LL/OCP section, the PE publishes the rail offset (15 or 25) to label_47 and "
            "then overwrites that same control with the secondary offset (35). The ELF publishes the latter to "
            "label_49, the Core1 Offset caption. Both builds leave the adjacent label_48 unchanged.",
        ],
        "editions": {build: run_suite(Window(image, build, inventory, qt))
                     for build, image, qt in (("elf", elf, elf_qt), ("pe", pe, pe_qt))},
    }
    output = json.dumps(report, indent=2, ensure_ascii=False) + "\n"
    if args.verify:
        check(report, json.loads(args.verify.read_text(encoding="utf-8")), "saved replay evidence")
    elif args.output:
        args.output.write_bytes(output.encode("utf-8"))
    else:
        print(output, end="")
    if args.output or args.verify:
        print(json.dumps({k: v["counts"] for k, v in report["editions"].items()}, sort_keys=True))


if __name__ == "__main__":
    main()

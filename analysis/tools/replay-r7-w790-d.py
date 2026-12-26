#!/usr/bin/env python3
"""Replay the W790 motherboard Apply BCLK slot and a separately requested refresh."""

import argparse
from collections import Counter
from contextlib import contextmanager
from dataclasses import dataclass
import hashlib
import json
import math
from pathlib import Path
import runpy
import shutil
import struct
import tempfile
import zipfile

import pefile
from unicorn import Uc, UC_ARCH_X86, UC_HOOK_CODE, UC_MODE_64
from unicorn import x86_const as x86


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
DIALOG = runpy.run_path(str(HERE / "replay-r6-w790-a.py"))
BASE, NUMBERS = DIALOG["COMMON"], DIALOG["TIMING"]
bits, dbl, check = (DIALOG[key] for key in ("bits", "dbl", "check"))
PANEL, UI, WIDGETS, HEAP, STACK, STUB, STOP = (
    DIALOG[key] for key in ("PANEL", "UI", "WIDGETS", "HEAP", "STACK", "STUB", "STOP"))
PE = DIALOG["PE_BASE"]
CLOCKS = ("CLK1", "CLK0")
WIDGET = {0x1f0: "d1_5", 0x1f8: "d1_6"}
METHODS = {"apply": 3, "refresh": 0}

# ELF symbol sizes and PE runtime-function boundaries, except the PE leaf Qt dispatch.
FUNCTIONS = {
    "elf": {"metacall": (0xa7c570, 0x5d), "apply": (0xa2ce90, 0x2d9), "refresh": (0xa2c390, 0x949),
            "CLK1": (0x3a52b0, 0xc8), "CLK0": (0x3a51e0, 0xc8)},
    "pe": {"metacall": (0xda2770, 0x47), "apply": (0xd5b2f0, 0x193), "refresh": (0xd5b990, 0x526),
           "CLK1": (0x28f060, 0xee), "CLK0": (0x28ee70, 0xee), "timer": (0x506d20, 0x5d)},
}
READ_RETURN = {
    "elf": {0xa2ceff: "CLK1", 0xa2cf0a: "CLK0", 0xa2c4e5: "CLK1", 0xa2c53c: "CLK0"},
    "pe": {0xd5b350: "CLK1", 0xd5b358: "CLK0", 0xd5baca: "CLK1", 0xd5bb08: "CLK0"},
}
SINKS = {"elf": {0x3a5a40: "CLK1", 0x3a5d70: "CLK0"}, "pe": {0x28f620: "CLK1", 0x28f3d0: "CLK0"}}
NAMES = {
    "elf": {0xa2a4e8: "pushButton_7", 0xa27bc9: "Apply BCLK", 0xa2a583: "label_48", 0xa27c18: "CLK0",
            0xa2a61e: "label_49", 0xa27c67: "CLK1", 0xa2a6b7: "d1_5", 0xa2a750: "d1_6"},
    "pe": {0xd5ea31: "pushButton_7", 0xd5c689: "Apply BCLK", 0xd5eac9: "label_48", 0xd5c6cb: "CLK0",
           0xd5eb5a: "label_49", 0xd5c70d: "CLK1", 0xd5ebf6: "d1_5", 0xd5ec84: "d1_6"},
}
WINDOWS = {
    "elf": {"dispatch_apply": (0xa7c598, 5), "read_both_before_setting": (0xa2cefa, 16),
            "clk1_increment": (0xa2cf38, 32), "clk1_decrement": (0xa2d000, 32),
            "clk1_equal_skip": (0xa2cfe0, 8), "clk0_blank_test": (0xa2cfb8, 9),
            "clk0_increment": (0xa2d0e0, 26), "clk0_final_tailcall": (0xa2d124, 14),
            "clk1_publish": (0xa2c4fd, 23), "clk0_publish": (0xa2c554, 23)},
    "pe": {"dispatch_apply": (0xda27a2, 5), "read_both_before_setting": (0xd5b34b, 13),
           "clk1_increment": (0xd5b370, 23), "clk1_decrement": (0xd5b3a0, 23),
           "clk1_equal_skip": (0xd5b390, 7), "clk0_blank_test": (0xd5b3f4, 4),
           "clk0_increment": (0xd5b42e, 29), "clk0_final": (0xd5b451, 8),
           "clk1_publish": (0xd5bae5, 19), "clk0_publish": (0xd5bb27, 19)},
}
TIMER_IAT = {0xf86328: "CreateWaitableTimerW", 0xf86320: "SetWaitableTimer",
             0xf861d8: "WaitForSingleObject", 0xf861c8: "CloseHandle"}
STEP_RVA = {"elf": [(0x1626090, 0.1)], "pe": [(0xfedcf0, 0.1), (0x1042480, -0.1)]}
GEOMETRY = {
    # offset, Linux QRect construction, PE QRect constructor arguments, expected x/y/w/h
    "pushButton_7": (0x1d8, (0xa2a523, 0xa2a549), (0xd5ea5a, 0xd5ea7d), (330, 180, 81, 31)),
    "label_48": (0x1e0, (0xa2a5be, 0xa2a5e4), (0xd5eaf2, 0xd5eb15), (320, 230, 61, 21)),
    "label_49": (0x1e8, (0xa2a659, 0xa2a67f), (0xd5eb83, 0xd5eba6), (320, 140, 61, 21)),
    "d1_5": (0x1f0, (0xa2a6f2, 0xa2a718), (0xd5ec1f, 0xd5ec42), (360, 140, 71, 21)),
    "d1_6": (0x1f8, (0xa2a78b, 0xa2a7b1), (0xd5ecad, 0xd5ecd2), (360, 230, 71, 21)),
}


def sha(data):
    return hashlib.sha256(data).hexdigest()


def canonical(value):
    return json.dumps(value, ensure_ascii=True, separators=(",", ":"), sort_keys=True, allow_nan=False).encode()


def reg(name):
    return getattr(x86, "UC_X86_REG_" + name.upper())


@dataclass(frozen=True)
class DividerSample:
    integer: int
    fraction_word: int

    @property
    def mhz(self):
        return (10000 << 28) / ((self.integer << 28) + self.fraction_word)

    def byte_reply(self, index):
        return self.integer if index == 4 else self.fraction_word.to_bytes(4, "big")[index]

    def record(self):
        return {"integer": self.integer, "fraction_word": f"0x{self.fraction_word:08x}"}


NOMINAL = DividerSample(100, 0)
FRACTION_A = DividerSample(99, 0x0c000000)
FRACTION_B = DividerSample(100, 0x0643210f)
FRACTION_C = DividerSample(99, 0x0ab4c216)
SAMPLES = {
    "nominal": (NOMINAL, NOMINAL),
    "split": (FRACTION_A, FRACTION_B),
    "swapped": (FRACTION_B, FRACTION_A),
    "changed-clk1": (FRACTION_C, FRACTION_B),
    "changed-clk0": (FRACTION_A, FRACTION_C),
}


class WindowsQtNumbers:
    """Run the two pinned Qt5Core exports with in-memory CRT calls used by this corpus."""

    def __init__(self, path):
        data = path.read_bytes()
        check(sha(data), BASE["QT_SHA"], "original Qt5Core.dll")
        self.cpu = Uc(UC_ARCH_X86, UC_MODE_64)
        self.stack, self.stop, self.desc = 0x60220ff8, 0x60240000, 0x60250000
        self.cpu.mem_map(0x60200000, 0x80000)
        self.imports = Counter()
        self.exports = {"?toDouble@QString@@QEBANPEA_N@Z": 0xb5c30, "?number@QString@@SA?AV1@NDH@Z": 0xaed40}
        crt = {"_dtest", "memmove", "memcpy", "ceil", "strncmp", "malloc", "realloc", "free"}
        with pefile.PE(data=data, fast_load=True) as dll:
            dll.parse_data_directories(directories=[0, 1])
            self.base = dll.OPTIONAL_HEADER.ImageBase
            mapped = dll.get_memory_mapped_image()
            self.cpu.mem_map(self.base, (len(mapped) + 4095) & ~4095)
            self.cpu.mem_write(self.base, mapped)
            exports = {item.name.decode(): item.address for item in dll.DIRECTORY_ENTRY_EXPORT.symbols if item.name}
            for name, address in self.exports.items():
                check(exports[name], address, name)
            index = 0
            for module in dll.DIRECTORY_ENTRY_IMPORT:
                for entry in module.imports:
                    if not entry.name or entry.name.decode() not in crt:
                        continue
                    stub = 0x60200000 + index * 16
                    index += 1
                    self.cpu.mem_write(entry.address, struct.pack("<Q", stub))
                    self.cpu.mem_write(stub, b"\xc3")
                    self.cpu.hook_add(UC_HOOK_CODE, self.crt, entry.name.decode(), begin=stub, end=stub)

    def get(self, name):
        return self.cpu.reg_read(reg(name))

    def put(self, name, value):
        self.cpu.reg_write(reg(name), value)

    def qword(self, address):
        return struct.unpack("<Q", self.cpu.mem_read(address, 8))[0]

    def crt(self, cpu, _pc, _size, name):
        self.imports[name] += 1
        a, b, count = (self.get(key) for key in ("rcx", "rdx", "r8"))
        if name in ("memmove", "memcpy"):
            check(count <= 4096, True, "Qt bounded copy")
            if count:
                cpu.mem_write(a, bytes(cpu.mem_read(b, count)))
            self.put("rax", a)
        elif name == "_dtest":
            exponent = (self.qword(a) >> 52) & 0x7ff
            check(0 < exponent < 0x7ff, True, "Qt normal finite CRT classification")
            self.put("eax", 0xffff)  # _FINITE, returned as a signed short.
        elif name == "ceil":
            self.put("xmm0", bits(math.ceil(dbl(self.get("xmm0")))))
        elif name == "strncmp":
            check(count <= 64, True, "Qt bounded token compare")
            left, right = (bytes(cpu.mem_read(p, count)).split(b"\0")[0] for p in (a, b))
            self.put("eax", ((left > right) - (left < right)) & 0xffffffff)
        elif name == "free":
            if a:
                self.allocations.pop(a)
        else:
            count = b if name == "realloc" else a
            check(count <= 4096, True, "Qt bounded allocation")
            dest = self.heap
            self.heap += (count + 31) & ~15
            check(self.heap <= 0x60280000, True, "Qt private heap")
            if name == "realloc" and a:
                length = min(count, self.allocations.pop(a))
                if length:
                    cpu.mem_write(dest, bytes(cpu.mem_read(a, length)))
            self.allocations[dest] = count
            self.put("rax", dest)

    def invoke(self, rva):
        self.heap, self.allocations = 0x60260000, {}
        self.cpu.mem_write(self.stack, struct.pack("<Q", self.stop))
        self.put("rsp", self.stack)
        self.put("rcx", self.desc)
        self.cpu.emu_start(self.base + rva, self.stop, count=500000)
        check(self.get("rip"), self.stop, "Qt export returned")

    def parse(self, text):
        raw = text.encode("utf-16-le")
        check(len(raw) <= 128, True, "ordinary edit")
        string = self.desc + 0x100
        self.cpu.mem_write(self.desc, struct.pack("<Q", string))
        self.cpu.mem_write(string, struct.pack("<iiQQ", -1, len(raw) // 2, 0, 24) + raw + b"\0\0")
        self.put("rdx", 0)
        self.invoke(0xb5c30)
        return dbl(self.get("xmm0"))

    def format(self, value):
        self.put("xmm1", bits(value))
        self.put("r8d", ord("g"))
        self.put("r9d", 6)
        self.invoke(0xaed40)
        string = self.qword(self.desc)
        length = struct.unpack("<I", self.cpu.mem_read(string + 4, 4))[0]
        check(length <= 32, True, "formatted QString length")
        return bytes(self.cpu.mem_read(string + self.qword(string + 16), length * 2)).decode("utf-16-le")


class ClockPanel(DIALOG["Dialog"]):
    def __init__(self, image, abi, parse, formatter):
        self.abi = abi
        super().__init__(image, abi == "pe", parse, None, formatter)
        self.args = ("rcx", "rdx", "r8", "r9") if self.win else ("rdi", "rsi", "rdx", "rcx")
        self.put64(PANEL + 0x48, UI)
        self.putreg("fpcw", 0x037f)
        self.operations = Counter()
        self.entries = Counter()
        self.instructions = {name: Counter() for name in FUNCTIONS[abi]}
        for name, (rva, length) in FUNCTIONS[abi].items():
            address = self.base + rva
            self.uc.hook_add(UC_HOOK_CODE, self.observe, name, begin=address, end=address + length - 1)
        for rva, name in READ_RETURN[abi].items():
            address = self.base + rva
            self.uc.hook_add(UC_HOOK_CODE, self.read_return, name, begin=address, end=address)
        for rva, name in SINKS[abi].items():
            self.bind(self.base + rva, "sink_" + name)
        if self.win:
            for index, (iat, name) in enumerate(TIMER_IAT.items()):
                stub = STUB + 0x400 + index * 16
                self.put64(PE + iat, stub)
                self.bind(stub, name)
            self.put64(PE + 0xf8a178, STUB + 0x480)
            self.bind(STUB + 0x480, "label")
            unrelated = (0x43e040, 0x43ca00, 0x43de20, 0x43da90, 0x438410, 0x436cf0,
                         0x4382f0, 0x436bd0, 0x439350, 0x439810)
        else:
            self.bind(BASE["LABEL_TEXT"], "label")
            self.bind(0x14c0a0, "usleep")
            unrelated = BASE["VRM"]
        self.bind(self.base + (0x28db10 if self.win else 0x3a4180), "read_byte")
        for rva in unrelated:
            self.bind(self.base + rva, "neighbour")

    def observe(self, _cpu, pc, _size, name):
        rva = pc - self.base
        self.instructions[name][rva] += 1
        if rva != FUNCTIONS[self.abi][name][0]:
            return
        self.entries[name] += 1
        if name in METHODS:
            check(self.phase, name, "independent Qt method")
            self.events.append([name])
        elif name in CLOCKS:
            check(self.active, None, "previous clock helper returned")
            self.active = name
            self.read_count, self.selected = 0, False
        elif name == "timer":
            check(self.timer_state, "idle", "timer state at entry")
            self.delay(self.get("rcx"))
            self.timer_state = "create"

    def read_return(self, _cpu, _pc, _size, name):
        check((self.active, self.selected, self.read_count), (name, True, 5), "complete captured divider")
        measured = dbl(self.get("xmm0"))
        check(measured, self.samples[CLOCKS.index(name)].mhz, "original divider computation")
        self.events.append(["read_mhz", name, measured])
        self.active = None

    def delay(self, amount):
        check(amount, 10000, "ordinary step delay, microseconds")
        self.operations["requested_delays"] += 1
        self.events.append(["delay_us", amount])

    def timer_import(self, name, a, b, c, d):
        token = 0x7080
        self.operations[name] += 1
        if name == "CreateWaitableTimerW":
            check((self.timer_state, a, b, c), ("create", 0, 1, 0), name)
            self.putreg("rax", token)
            self.timer_state = "set"
        elif name == "SetWaitableTimer":
            due = struct.unpack("<q", self.uc.mem_read(b, 8))[0]
            check((self.timer_state, a, due, c, d), ("set", token, -100000, 0, 0), name)
            self.putreg("eax", 1)
            self.timer_state = "wait"
        elif name == "WaitForSingleObject":
            check((self.timer_state, a, b & 0xffffffff), ("wait", token, 0xffffffff), name)
            self.putreg("eax", 0)
            self.timer_state = "close"
        else:
            check((self.timer_state, a), ("close", token), name)
            self.putreg("eax", 1)
            self.timer_state = "idle"

    def external(self, uc, pc, size, name):
        a, b, c, d = (self.get(r) for r in self.args)
        if name == "select":
            check((self.active in CLOCKS, self.selected, a & 255, b & 255, c & 255),
                  (True, False, 0xd2, 0xfd, 1), "known clock read selector")
            self.selected = True
            self.operations["read_selectors"] += 1
        elif name == "read_byte":
            if self.active is None:
                check((self.phase, a & 255, b & 255 in (1, 2, 3)), ("refresh", 0x22, True), "adjacent EC read")
                self.putreg("eax", 0)
                return
            last = 0xf0 if self.active == "CLK1" else 0xe0
            expected_register = (0xe7, 0xe6, 0xe5, 0xe4, last)[self.read_count]
            check((self.selected, a & 255, b & 255), (True, 0xd2, expected_register), "fixed read field")
            sample = self.samples[CLOCKS.index(self.active)]
            self.putreg("eax", sample.byte_reply(self.read_count))
            self.read_count += 1
            self.operations["captured_clock_bytes"] += 1
        elif name.startswith("sink_"):
            value = dbl(self.get("xmm0"))
            check(98 <= value <= 102, True, "bounded abstract clock request")
            self.events.append(["request_mhz", name[5:], value])
            self.operations["suppressed_setters"] += 1
        elif name == "text":
            offset = (a if self.win else b) - WIDGETS
            self.last_edit = WIDGET[offset]
            self.events.append(["text", self.last_edit, self.texts[offset]])
            super().external(uc, pc, size, name)
        elif name == "to_double":
            check(b, 0, "QString::toDouble(nullptr)")
            value = self.decimal(self.strings[self.u64(a)])
            self.putreg("xmm0", bits(value))
            self.events.append(["parse_mhz", self.last_edit, value])
            self.operations["original_qt_double_parses"] += 1
        elif name == "number":
            mode, precision = (c & 255, d & 0xffffffff) if self.win else (b & 255, c & 0xffffffff)
            check((mode, precision), (ord("g"), 6), "original clock QString format")
            value = dbl(self.get("xmm1" if self.win else "xmm0"))
            super().external(uc, pc, size, name)
            self.events.append(["format_g6", value, self.strings[self.u64(a)]])
            self.operations["original_qt_g6_formats"] += 1
        elif name == "set_edit":
            offset, text = a - WIDGETS, self.strings[self.u64(b)]
            self.events.append(["publish", WIDGET[offset], text])
            self.texts[offset] = text
            self.operations["clock_edit_publications"] += 1
        elif name == "usleep":
            self.delay(a)
        elif name in TIMER_IAT.values():
            self.timer_import(name, a, b, c, d)
        elif name == "neighbour":
            self.putreg("eax", 0)
        elif name == "pow":
            check((dbl(self.get("xmm0")), dbl(self.get("xmm1"))), (2.0, 28.0), "divider scale")
            super().external(uc, pc, size, name)
        elif name != "label":
            super().external(uc, pc, size, name)

    def run(self, case):
        self.texts = dict(zip(WIDGET, case["edits"]))
        self.timer_state, self.active = "idle", None
        result = []
        for self.phase, sample_id in case["actions"]:
            self.samples = SAMPLES[sample_id]
            self.events, self.strings, self.next = [], {}, HEAP
            self.putreg(self.args[0], PANEL)
            self.putreg(self.args[1], 0)
            self.putreg(self.args[2], METHODS[self.phase])
            self.putreg("rsp", STACK - 0x108)
            self.put64(STACK - 0x108, STOP)
            self.uc.emu_start(self.base + FUNCTIONS[self.abi]["metacall"][0], STOP, count=12000)
            check(self.get("rip"), STOP, "Qt method returned")
            check((self.active, self.timer_state), (None, "idle"), "complete read and timer")
            result.append({"events": self.events, "form_on_return": {WIDGET[k]: v for k, v in self.texts.items()}})
        return result


def expected(case):
    form = dict(zip(WIDGET.values(), case["edits"]))
    result = []
    for action, sample_id in case["actions"]:
        pair = SAMPLES[sample_id]
        current = [sample.mhz for sample in pair]
        events = [[action]]
        if action == "refresh":
            for clock, widget, value in zip(CLOCKS, WIDGET.values(), current):
                text = format(value, ".6g")
                events.extend((["read_mhz", clock, value], ["format_g6", value, text], ["publish", widget, text]))
                form[widget] = text
        else:
            target = float(form["d1_5"])
            events.extend((["text", "d1_5", form["d1_5"]], ["parse_mhz", "d1_5", target]))
            events.extend(["read_mhz", clock, value] for clock, value in zip(CLOCKS, current))
            for clock, value in zip(CLOCKS, current):
                if clock == "CLK0":
                    text = form["d1_6"]
                    events.append(["text", "d1_6", text])
                    if not text:
                        continue
                    target = float(text)
                    events.extend((["text", "d1_6", text], ["parse_mhz", "d1_6", target]))
                elif value == target:
                    continue
                increment = 0.1 if target > value else -0.1
                while ((value < target) if increment > 0 else (clock == "CLK1" and value > target)):
                    events.extend((["request_mhz", clock, value], ["delay_us", 10000]))
                    value += increment
                events.append(["request_mhz", clock, target])
        result.append({"events": events, "form_on_return": dict(form)})
    return result


def scenarios():
    for first in ("99.75", "99.95", "100", "100.05", "100.2", "100.25"):
        for second in ("", "99.75", "99.95", "100", "100.05", "100.2"):
            yield {"id": f"nominal-{first}-{second or 'blank'}", "edits": [first, second],
                   "actions": [["apply", "nominal"]]}
    for prior in ("split", "swapped"):
        for first, second in (("  +0100.125 ", "1.0005e2"), ("1.0025e2", "\t99.775 "),
                              ("99.875", ""), ("100.25", "99.75")):
            yield {"id": f"{prior}-{first.strip()}-{second.strip() or 'blank'}", "edits": [first, second],
                   "actions": [["apply", prior]]}
    for field, reading in (("both", "swapped"), ("clk1", "changed-clk1"), ("clk0", "changed-clk0"),
                           ("neither", "split")):
        yield {"id": f"explicit-refresh-{field}", "edits": ["100.25", "99.75"],
               "actions": [["apply", "split"], ["refresh", reading]]}
    for reading in SAMPLES:
        yield {"id": f"refresh-only-{reading}", "edits": ["100.1", "99.95"], "actions": [["refresh", reading]]}
    yield {"id": "repeated-apply", "edits": ["100.2", "99.75"],
           "actions": [["apply", "nominal"], ["apply", "nominal"]]}
    yield {"id": "refresh-then-apply-rounded-edits", "edits": ["100.25", "99.75"],
           "actions": [["refresh", "split"], ["apply", "split"]]}


def widget_geometry(image, abi):
    # These short setupUi fragments tie an identified field to its own rectangle.
    base = PE if abi == "pe" else 0
    machine = BASE["Replay"]()
    cpu = machine.cpu
    frame = PANEL + 0x400
    cpu.reg_write(reg("rbp"), frame)
    if abi == "pe":
        at = PE + 0xd5c988  # setupUi's xor ebx,ebx; EBX remains zero through these rectangles.
        machine.put(at, image.read(at, 2))
        machine.run(at, at + 2)
        cpu.reg_write(reg("r14"), UI)
    else:
        cpu.reg_write(reg("rbx"), UI)
        cpu.reg_write(reg("r12"), frame - 0x50)
    result = {}
    for name, (offset, elf_fragment, pe_fragment, rectangle) in GEOMETRY.items():
        site = next(rva for rva, literal in NAMES[abi].items() if literal == name)
        store = site - (11 if abi == "pe" else 12)
        opcode = bytes.fromhex("4989be" if abi == "pe" else "4c89bb")
        check(image.read(base + store, 7), opcode + struct.pack("<I", offset), "original named widget store")
        cpu.mem_write(UI + offset, struct.pack("<Q", WIDGETS + offset))
        start, end = pe_fragment if abi == "pe" else elf_fragment
        machine.put(base + start, image.read(base + start, end - start))
        machine.run(base + start, base + end)
        check(cpu.reg_read(reg("rdi")), WIDGETS + offset, "rectangle recipient")
        if abi == "pe":
            x, y, width = (cpu.reg_read(reg(register)) for register in ("edx", "r8d", "r9d"))
            height = struct.unpack("<I", cpu.mem_read(cpu.reg_read(reg("rsp")) + 0x20, 4))[0]
            actual = (x, y, width, height)
        else:
            x, y, right, bottom = struct.unpack("<4i", cpu.mem_read(cpu.reg_read(reg("rsi")), 16))
            actual = (x, y, right - x + 1, bottom - y + 1)
        check(actual, rectangle, "original Qt form rectangle")
        result[name] = {"ui_offset": hex(offset), "store_rva": hex(store), "geometry_rva": hex(start),
                        "geometry_end_exclusive": hex(end), "rectangle_xywh": list(actual)}
    return result


def source_details(image, abi):
    base = PE if abi == "pe" else 0

    def span(rva, size):
        address = base + rva
        offset = next(off + address - va for va, length, off in image.segments
                      if va <= address and address + size <= va + length)
        raw = image.read(address, size)
        return {"rva": hex(rva), "file_offset": hex(offset), "size": size, "sha256": sha(raw)}

    names = {}
    for site, name in NAMES[abi].items():
        ins = image.read(base + site, 7)
        check((ins[1], ins[2] & 0xc7), (0x8d, 5), "Qt widget RIP-relative reference")
        rva = site + 7 + struct.unpack_from("<i", ins, 3)[0]
        check(image.read(base + rva, len(name) + 1), name.encode() + b"\0", "Qt original widget name")
        names[name] = {"reference_rva": hex(site), "text_rva": hex(rva)}
    for rva, value in STEP_RVA[abi]:
        check(image.read(base + rva, 8), struct.pack("<d", value), "original binary64 step")
    if abi == "elf":
        table = 0x168d7c8
        dispatch = [hex(table + delta) for delta in struct.unpack("<5i", image.read(table, 20))]
        check((dispatch[0], dispatch[3]), ("0xa7c5b8", "0xa7c598"), "refresh and Apply BCLK dispatch")
    else:
        with pefile.PE(data=image.data, fast_load=True) as pe:
            pe.parse_data_directories(directories=[1])
            imports = {i.address - base: i.name.decode() for mod in pe.DIRECTORY_ENTRY_IMPORT for i in mod.imports if i.name}
            for iat, name in TIMER_IAT.items():
                check(imports[iat], name, "original timer import")
            for iat, name in ((0xf87678, "?toDouble@QString@@QEBANPEA_N@Z"),
                              (0xf875f0, "?number@QString@@SA?AV1@NDH@Z")):
                check(imports[iat], name, "Qt number import")
    return {"sha256": sha(image.data), "image_base": hex(base), "widget_geometry": widget_geometry(image, abi),
            "functions_replayed": {name: span(rva, size) for name, (rva, size) in FUNCTIONS[abi].items()},
            "abstract_setter_entries": {name: hex(rva) for rva, name in SINKS[abi].items()},
            "instruction_windows": {name: {**span(rva, size), "bytes": image.read(base + rva, size).hex()}
                                    for name, (rva, size) in WINDOWS[abi].items()},
            "qt_references": names,
            "step_constants": [{"rva": hex(rva), "value": value, "bytes": image.read(base + rva, 8).hex()}
                               for rva, value in STEP_RVA[abi]]}


WITNESSES = {"nominal-100-blank", "nominal-100-100", "nominal-99.75-99.75", "nominal-100.2-100.2",
             "explicit-refresh-both", "refresh-then-apply-rounded-edits"}


def investigate(elf_path, pe_path, qt_path):
    elf = BASE["Image"](elf_path, BASE["ELF_SHA"])
    pe = BASE["Image"](pe_path, BASE["PE_SHA"])
    win_qt = WindowsQtNumbers(qt_path)
    panels = {"elf": ClockPanel(elf, "elf", NUMBERS["QtDouble"](elf_path),
                                NUMBERS["NUMBER"]["QtGeneralNumber"](elf_path)),
              "pe": ClockPanel(pe, "pe", win_qt.parse, win_qt.format)}
    cases, examples, event_count = [], {}, 0
    for case in scenarios():
        original = {abi: panel.run(case) for abi, panel in panels.items()}
        check(original["elf"], original["pe"], (case["id"], "ELF/PE full ordered trace"))
        for abi in panels:
            check(original[abi], expected(case), (case["id"], abi, "independent model"))
        trace = original["elf"]
        event_count += sum(len(action["events"]) for action in trace)
        record = {**case, "paired_trace_sha256": sha(canonical(trace))}
        cases.append(record)
        if case["id"] in WITNESSES:
            examples[case["id"]] = trace
    check(set(examples), WITNESSES, "all witness IDs")
    counts = {"paired_scenarios": len(cases), "paired_action_returns": sum(len(c["actions"]) for c in cases),
              "paired_ordered_events": event_count, "independent_model_checks": len(cases) * 2,
              "original_instructions": {}, "original_function_entries": {}, "typed_operations": {}}
    coverage = {}
    for abi, panel in panels.items():
        counts["original_function_entries"][abi] = dict(sorted(panel.entries.items()))
        counts["original_instructions"][abi] = sum(sum(hits.values()) for hits in panel.instructions.values())
        counts["typed_operations"][abi] = dict(sorted(panel.operations.items()))
        coverage[abi] = {name: {"distinct_instruction_addresses": len(hits), "executed_instructions": sum(hits.values())}
                         for name, hits in panel.instructions.items()}
    originals = {"elf": source_details(elf, "elf"), "pe": source_details(pe, "pe")}
    counts["original_widget_geometry_fragments"] = {abi: len(info["widget_geometry"]) for abi, info in originals.items()}
    return {
        "schema": "octool.r7.w790-bclk-original-replay.v1", "platform": "W790", "track": "R7 D",
        "baseline": "ef0846966ca380b03d87546c1da618b506dde429", "hardware_accessed": False,
        "scope": "w790_mb::on_pushButton_7_clicked (Apply BCLK) and separately invoked w790_mb::refresh.",
        "originals": {**originals,
                      "Qt5Core.dll": {"sha256": BASE["QT_SHA"], "export_rvas": {k: hex(v) for k, v in win_qt.exports.items()},
                                      "emulated_crt_calls": dict(sorted(win_qt.imports.items()))},
                      "elf_qt": {"toDouble_rva": "0x14318f0", "number_g6_rva": "0x1431e90"}},
        "widgets": {"pushButton_7": "Apply BCLK, Qt method 3", "d1_5": "CLK1, UI +0x1f0, label_49",
                    "d1_6": "CLK0, UI +0x1f8, label_48", "refresh": "Qt method 0"},
        "findings": [
            "The first edit is parsed with QString::toDouble(nullptr), then the slot reads CLK1 and CLK0 before any request. Each helper independently consumes E7/E6/E5/E4 and its integer tail (F0 for CLK1, E0 for CLK0).",
            "CLK1 equality skips its setter. Otherwise issue the initial captured frequency, step by binary64 +/-0.1 MHz with a 10,000 us delay request per intermediate call, and finish at the exact parsed target.",
            "After CLK1, test d1_6 text length. Empty text skips CLK0. Nonempty text is fetched again and parsed. A rising CLK0 follows the same upward ramp. A falling or equal CLK0 makes exactly one request at the target.",
            "Repeated binary64 additions can finish just below an apparent decimal endpoint. From 100 to 100.2, each upward ramp requests 100, 100.1, 100.19999999999999, then the exact parsed 100.2.",
            "Apply returns without showing a modal, requesting a new refresh or changing either edit. A separate method-0 refresh reads, formats and publishes CLK1 before reading CLK0. Both clock edits use their own Qt g/6 results.",
            "Explicitly re-applying g/6 display text can request a small correction. The exact binary64 value reconstructed from a divider may differ from the parsed six-significant-digit edit.",
        ],
        "method": "Hash-checked original x86-64 metacalls, slots, both divider readers, and Windows timer wrapper execute in Unicorn. Each platform runs its own pinned Qt parser and number formatter. Five setupUi fragments per build establish the button and both edit/label rectangles. Fixed synthetic divider captures supply five input bytes per helper. Both frequency setters are intercepted before their first instruction. Timers, adjacent non-clock reads and widget side effects use in-memory callbacks.",
        "limits": ["Only finite near-100 MHz edits and complete clock captures are in this corpus.",
                   "Physical programming, settling, wall-clock delay and readback after a physical write are unmeasured. The explicit refresh uses separately supplied captured data.",
                   "Instruction totals cover the named panel, reader and PE timer regions only. Qt exports are counted by invocation. Hardware transport and clock-writer bodies are outside this replay."],
        "samples": {name: {clock: sample.record() for clock, sample in zip(CLOCKS, pair)} for name, pair in SAMPLES.items()},
        "counts": counts, "function_coverage": coverage, "cases": cases, "paired_witness_traces": examples,
    }


@contextmanager
def original_elf(path, archive_path):
    if path is not None:
        yield path
        return
    # The original formatter takes a filesystem path. Keep default unpacking project-local.
    temp_root = ROOT / ".tmp-codex/r7-34_d_w790/tmp"
    temp_root.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="elf-", dir=temp_root) as folder:
        member = Path(folder) / "octool"
        with zipfile.ZipFile(archive_path) as archive, archive.open("octool-linux/octool") as source, member.open("wb") as out:
            shutil.copyfileobj(source, out)
        yield member


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("elf", nargs="?", type=Path, help="unpacked original ELF")
    ap.add_argument("--linux-zip", type=Path, default=ROOT / "dist/octool-linux.zip")
    ap.add_argument("--windows", type=Path, default=ROOT.parent / "octool-windows/Tool.exe")
    ap.add_argument("--qt-core", type=Path, help="original Qt5Core.dll (defaults to the Tool.exe directory)")
    output = ap.add_mutually_exclusive_group()
    output.add_argument("--output", type=Path)
    output.add_argument("--check", type=Path)
    args = ap.parse_args()
    with original_elf(args.elf, args.linux_zip) as elf:
        report = investigate(elf, args.windows, args.qt_core or args.windows.with_name("Qt5Core.dll"))
    payload = (json.dumps(report, ensure_ascii=True, indent=2, allow_nan=False) + "\n").encode()
    if args.check:
        if payload != args.check.read_bytes():
            raise SystemExit("W790 D archived report differs from replay")
    if args.output:
        args.output.write_bytes(payload)
    print(json.dumps(report["counts"], sort_keys=True))


if __name__ == "__main__":
    main()

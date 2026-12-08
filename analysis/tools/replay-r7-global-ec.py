#!/usr/bin/env python3
"""Replay fixed W790/W890 EC telemetry recordings through both original refresh slots."""
import argparse
from collections import Counter
from dataclasses import dataclass, FrozenInstanceError
import hashlib
import json
from pathlib import Path
import runpy
import struct
from zipfile import ZipFile

from capstone import Cs, CS_ARCH_X86, CS_MODE_64
import pefile
from unicorn import UC_HOOK_CODE
from unicorn import x86_const as x86


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
EVIDENCE = runpy.run_path(str(HERE / "check-r4-evidence.py"))
BASE = runpy.run_path(str(HERE / "replay-board-w790.py"))
Source, require = EVIDENCE["Source"], EVIDENCE["require"]
Replay = BASE["Replay"]
PANEL, UI, WIDGETS, STACK, QDATA, STOP = (BASE[k] for k in ("PANEL", "UI", "WIDGETS", "STACK", "QDATA", "STOP"))
MC_CONTROLLER = PANEL + 0x500
DISASM = Cs(CS_ARCH_X86, CS_MODE_64)

# The two PCH request tuples occur on both panels, with different display bindings.
REQUESTS = {
    "pch_1": (0x22, 1), "pch_2": (0x22, 2), "w790_vnn": (0x22, 3),
    "w890_vnn": (0x20, 3), "cpu_3v3": (0x20, 2), "pch_1v8": (0x20, 1), "mc_vccd": (0xc4, 0x4c),
}
ROWS = {
    "w790": (("pch_1", "PCH_V082", "label_13", 820), ("pch_2", "PCH_V105", "label_14", 1050),
             ("w790_vnn", "VNN Main", "label_16", 1020), ("mc_vccd", "MC_VCCD", "label_12", 1100)),
    "w890": (("pch_1", "PCH_V105", "label_14", 1050), ("pch_2", "PCH_V082", "label_13", 820),
             ("w890_vnn", "VNN Main", "label_16", 1020), ("cpu_3v3", "CPU 3.3V", "label_20", 3300),
             ("pch_1v8", "PCH_V18A", "label_22", 1800)),
}
PUBLISH = {"w790": ("mc_vccd", "pch_1", "pch_2", "w790_vnn"),
           "w890": ("pch_2", "pch_1", "w890_vnn", "cpu_3v3", "pch_1v8")}

# Function spans, read call sites and setter call sites use RVAs in both formats.
SPECS = {
    "elf": {
        "byte": (0x3a4180, 207), "word": (0x3a4250, 254), "join": (0x4b15c0, 16), "mc": (0x3b9440, 108),
        "setup": 0x4b2950, "read": 0x4b2920, "delay": 0x14c0a0,
        "status_calls": (0x3a420c, 0x3a42dc), "low_calls": (0x3a422a, 0x3a42fa), "high_call": 0x3a430b,
        "arm_calls": (0x3a41e2, 0x3a42b2), "setup_calls": (0x3a41bd, 0x3a41d1, 0x3a428d, 0x3a42a1),
        "mc_boundaries": (0x3b93a0, 0x3a4770, 0x3b93f0), "mc_calls": (0x3b944c, 0x3b945c, 0x3b948f),
        "mc_ctor_prefix": (0x3b8f70, 0x13), "mc_constants": (0x15cd138, 0x1626148),
        "w790": dict(panel=(0xa2c390, 2377), reads=(0xa2c3c4, 0xa2c3ef, 0xa2c41a, 0x3b946a),
                     ui=(0x200, 0x218, 0x230, 0x98), setters=(0xa2c96f, 0xa2c9b9, 0xa2ca03, 0xa2c6d5),
                     captions=(0xa27cb0, 0xa27d4d, 0xa27dea, 0xa27476), units=0xa272ad,
                     object_names=(0xa2a7eb, 0xa2a9ba, 0xa2ab89, 0xa28ed2),
                     neighbours=tuple(a for a in BASE["VRM"] if a != 0x3b9440) + (BASE["FD0"], BASE["FD1"])),
        "w890": dict(panel=(0xa3e080, 2565), reads=(0xa3e0b4, 0xa3e0df, 0xa3e10a, 0xa3e135, 0xa3e160),
                     ui=(0x158, 0xd8, 0xc0, 0xf8, 0xe8), setters=(0xa3e6a9, 0xa3e65f, 0xa3e6f3, 0xa3e73d, 0xa3e787),
                     captions=(0xa38adf, 0xa38638, 0xa38552, 0xa38773, 0xa386df), units=0xa38efe,
                     object_names=(0xa3b0d6, 0xa3a69b, 0xa3a4aa, 0xa3a92a, 0xa3a7df),
                     neighbours=(0x3ce3a0, 0x3cc420, 0x432770, 0x3cc950, 0x3bff40, 0x3c0230)),
    },
    "windows": {
        "byte": (0x28db10, 235), "word": (0x28df20, 291), "join": (0x4dd480, 12), "mc": (0x43da90, 199),
        "timer": (0x506d20, 93), "setup": 0x4d85a0, "read": 0x4d3ef0,
        "status_calls": (0x28dba7, 0x28dbca, 0x28dfb5, 0x28dfd9),
        "low_calls": (0x28dbdc, 0x28dfea), "high_call": 0x28dff8,
        "arm_calls": (0x28db99, 0x28dfa8), "setup_calls": (0x28db58, 0x28db7a, 0x28db8a, 0x28df6d, 0x28df8b, 0x28df9a),
        "mc_boundaries": (0x4d75e0, 0x28e4f0), "mc_calls": (0x43dad4, 0x43dae2, 0x43db32),
        "mc_ctor_prefix": (0x3f2a60, 0xe), "mc_constants": (0xf91298, 0xff2d30),
        "w790": dict(panel=(0xd5b990, 0x526), reads=(0xd5b9af, 0xd5b9dc, 0xd5ba04, 0x43daed),
                     ui=(0x200, 0x218, 0x230, 0x98), setters=(0xd5be28, 0xd5be5e, 0xd5be94, 0xd5bc42),
                     captions=(0xd5c74f, 0xd5c7d3, 0xd5c857, 0xd5c09b), units=0xd5bf21,
                     object_names=(0xd5ed1e, 0xd5eedc, 0xd5f09a, 0xd5d3e4),
                     neighbours=(0x43e040, 0x43ca00, 0x43de20, 0x438410, 0x436cf0, 0x4382f0,
                                 0x436bd0, 0x439350, 0x439810, 0x28f060, 0x28ee70)),
        "w890": dict(panel=(0xd66680, 0x59d), reads=(0xd6669f, 0xd666cc, 0xd666f4, 0xd6671c, 0xd66747),
                     ui=(0x140, 0xf0, 0xb8, 0x148, 0xe8), setters=(0xd66b59, 0xd66b23, 0xd66b8f, 0xd66bc5, 0xd66bfb),
                     captions=(0xd67225, 0xd66f91, 0xd66dc3, 0xd67267, 0xd66f4f), units=0xd67603,
                     object_names=(0xd68ff7, 0xd689a1, 0xd6852a, 0xd69097, 0xd688fd),
                     neighbours=(0x43da80, 0x43c380, 0x437890, 0x436760, 0x438ea0, 0x439550)),
    },
}
WIN_IMPORTS = {
    0xf86328: ("create", b"CreateWaitableTimerW"), 0xf86320: ("arm-timer", b"SetWaitableTimer"),
    0xf861d8: ("wait", b"WaitForSingleObject"), 0xf861c8: ("close", b"CloseHandle"),
    0xf87718: ("integer", b"?number@QString@@SA?AV1@HH@Z"), 0xf875f0: ("double", b"?number@QString@@SA?AV1@NDH@Z"),
    0xf87a10: ("noop", b"??1QString@@QEAA@XZ"), 0xf89a90: ("edit", b"?setText@QLineEdit@@QEAAXAEBVQString@@@Z"),
    0xf8a178: ("label", b"?setText@QLabel@@QEAAXAEBVQString@@@Z"),
}


def check(actual, expected, label):
    require(actual == expected, f"{label}: {actual!r} != {expected!r}")


def digest(data):
    return hashlib.sha256(data).hexdigest()


@dataclass(frozen=True)
class RecordedRead:
    status: bytes
    data: bytes

    def __post_init__(self):
        require(isinstance(self.status, bytes) and isinstance(self.data, bytes), "immutable recorded bytes required")
        require(len(self.status) <= 103 and len(self.data) <= 2, "record exceeds fixed observation size")


def fixtures(board):
    fields = tuple(row[0] for row in ROWS[board])
    defaults = dict(pch_1=b"\x83", pch_2=b"\x04", w790_vnn=b"\x82", w890_vnn=b"\x06",
                    cpu_3v3=b"\x80", pch_1v8=b"\x01", mc_vccd=b"\x7f\x14")
    initial = {k: RecordedRead(b"\x80", defaults[k]) for k in fields}
    monitored = {"pch_1", "mc_vccd"}
    yield "previous-refresh", {k: RecordedRead(b"\x80", b"\x00\x10" if k == "mc_vccd" else b"\x01")
                               for k in fields}, None
    yield "ordinary", initial, None
    for name, octet in (("negative-zero-payload", 0x80), ("all-bits-set-status-and-payload", 0xff)):
        yield name, {k: RecordedRead(bytes([octet]), bytes([octet]) * (2 if k == "mc_vccd" else 1))
                     for k in fields}, None
    for name, status in (
            ("ready-with-all-low-status-bits", b"\x9f"), ("short-busy-prefix", bytes((1, 0x7f, 0x80))),
            ("ready-at-poll-50", bytes(49) + b"\x80"), ("ready-at-poll-51", bytes(50) + b"\x9f\x80"),
            ("ready-at-poll-51-twice", (bytes(50) + b"\x80") * 2 + b"\x80"),
            ("ready-at-poll-52", bytes(51) + b"\xff"), ("busy-at-poll-52", bytes(52)),
            ("record-ends-before-first-status", b""), ("record-ends-after-reissue", bytes(50) + b"\x80")):
        samples = {k: RecordedRead(status if k in monitored else b"\x80", defaults[k]) for k in fields}
        yield name, samples, None
    for k in fields:
        yield "record-ends-before-data-" + k, {**initial, k: RecordedRead(b"\x80", b"")}, None
    yield "deadline-with-previous-latch-values", {
        k: RecordedRead(bytes(52), b"\x00\x10" if k == "mc_vccd" else b"\x01") if k in monitored else initial[k]
        for k in fields}, None
    yield "record-ends-between-PCH-setters", initial, "PCH_V105"
    if board == "w790":
        yield "word-record-ends-before-status", {**initial, "mc_vccd": RecordedRead(b"", defaults["mc_vccd"])}, None
        yield "word-record-ends-at-resubmission", {
            **initial, "mc_vccd": RecordedRead(bytes(50) + b"\x80", defaults["mc_vccd"])}, None
        yield "word-ends-after-low-byte", {**initial, "mc_vccd": RecordedRead(b"\x9f", b"\x7f")}, None
        yield "word-timeout-ends-after-low-byte", {**initial, "mc_vccd": RecordedRead(bytes(52), b"\x7f")}, None
        yield "word-decode-low-six-bits-only", {**initial, "mc_vccd": RecordedRead(b"\x80", b"\x40\x14")}, None
        yield "word-decode-next-count", {**initial, "mc_vccd": RecordedRead(b"\x80", b"\x80\x14")}, None


def oracle(recording, width):
    """Independent finite-state interpretation. Indexes here count completed status reads from one."""
    consumed, starts, sleeps = 0, 0, 0
    while True:
        starts += 1
        for index in range(1, 53):
            if consumed == len(recording.status):
                return [starts, consumed, sleeps, 0, None], "status"
            status = recording.status[consumed]
            consumed += 1
            if status & 0x80 or index == 52:
                break
            sleeps += 1
        if index != 51:
            break
    if len(recording.data) < width:
        return [starts, consumed, sleeps, len(recording.data), None], "data"
    return [starts, consumed, sleeps, width, int.from_bytes(recording.data, "little")], None


def millivolts(key, raw, base):
    if key == "mc_vccd":
        return base + (raw >> 6) * 5 // 4
    magnitude = raw & 127
    return base + 10 * (-magnitude if raw & 128 else magnitude)


class BoardRefresh:
    """Only fixed refresh/getter bodies execute. The read callbacks accept known call sites and fixture names."""

    def __init__(self, image, board):
        self.image, self.board = image, board
        self.s = SPECS[image.name]
        self.panel = self.s[board]
        self.windows = image.name == "windows"
        self.base = image.base
        self.machine = Replay()
        self.cpu = self.machine.cpu
        self.coverage = {}
        self.keys = [row[0] for row in ROWS[board]]
        self.names = {r[0]: r[1] for r in ROWS[board]}
        self.by_read = dict(zip(self.panel["reads"], self.keys))
        self.by_ui = dict(zip(self.panel["ui"], self.keys))
        self.by_setter = dict(zip(self.panel["setters"], self.keys))
        self.returns = {site + 5: key for site, key in self.by_read.items()}
        self.spans = {"refresh": self.panel["panel"], "byte": self.s["byte"]}
        if board == "w790":
            self.spans.update({k: self.s[k] for k in ("word", "join", "mc")})
            for pos in self.s["mc_constants"]:
                self.machine.put(self.base + pos, image.read(pos, 8))
            self.ptr(PANEL + 0x40, MC_CONTROLLER)
        if self.windows:
            self.spans["timer"] = self.s["timer"]
            self.machine.put(self.base + 0x4520ab8, image.read(0x4520ab8, 8))
        for role, (rva, length) in self.spans.items():
            at = self.base + rva
            self.machine.put(at, image.read(rva, length))
            self.coverage[role] = Counter()
            self.cpu.hook_add(UC_HOOK_CODE, self.original, role, begin=at, end=at + length - 1)
        if board == "w790":
            self.seed_mc_controller()
        self.ptr(PANEL + (0x48 if board == "w790" else 0x50), UI)
        for offset in range(0, 0x290, 8):
            self.ptr(UI + offset, WIDGETS + offset)
        for target in self.panel["neighbours"]:
            self.bind(self.base + target, "neighbour")
        for name in ("setup", "read"):
            self.bind(self.base + self.s[name], name)
        if board == "w790":
            for rva in self.s["mc_boundaries"]:
                self.bind(self.base + rva, "mc-boundary")
        if self.windows:
            for index, (rva, (name, _symbol)) in enumerate(WIN_IMPORTS.items()):
                stub = 0x60500000 + index * 16
                self.ptr(self.base + rva, stub)
                self.bind(stub, name)
            self.bind(self.base + 0xe52030, "noop")
        else:
            for name, addr in (("integer", BASE["QT_INT"]), ("double", BASE["QT_DOUBLE"]),
                               ("label", BASE["LABEL_TEXT"]), ("edit", BASE["EDIT_TEXT"]), ("delay", self.s["delay"])):
                self.bind(addr, name)

    def ptr(self, address, value):
        self.machine.put(address, struct.pack("<Q", value))

    def seed_mc_controller(self):
        rva, length = self.s["mc_ctor_prefix"]
        start = self.base + rva
        self.machine.put(start, self.image.read(rva, length))
        self.coverage["mc_ctor_prefix"] = Counter()
        self.cpu.hook_add(UC_HOOK_CODE, self.original, "mc_ctor_prefix", begin=start, end=start + length - 1)
        self.set("RSP", STACK + 0xfc8)
        self.set("RCX" if self.windows else "RDI", MC_CONTROLLER)
        self.cpu.emu_start(start, start + length, count=10)
        check(self.get("RIP"), start + length, "MC_VCCD constructor prefix")
        check(self.cpu.mem_read(MC_CONTROLLER + 4, 2), b"\xc4\x33", "MC_VCCD original address initialization")

    def get(self, name):
        return self.cpu.reg_read(getattr(x86, "UC_X86_REG_" + name))

    def set(self, name, value):
        self.cpu.reg_write(getattr(x86, "UC_X86_REG_" + name), value)

    def bind(self, at, name):
        self.machine.hook(at, lambda *_, name=name: self.external(name))

    def caller(self, size=5):
        return struct.unpack("<Q", self.cpu.mem_read(self.get("RSP"), 8))[0] - self.base - size

    def original(self, uc, address, size, role):
        pc = address - self.base
        self.coverage[role][pc] += 1
        if role in ("byte", "word") and pc == self.s[role][0]:
            key = self.by_read[self.caller()]
            check(key, self.keys[len(self.transactions)], "named read order")
            check((role == "word"), key == "mc_vccd", "return width")
            args = ("CL", "DL") if self.windows else ("DIL", "SIL")
            check(tuple(self.get(r) for r in args), REQUESTS[key], "fixed request identity")
            self.active = key
            self.transactions[key] = [0, 0, 0, 0, None]
        if pc in self.returns:
            key = self.returns[pc]
            check(key, self.active, "return destination")
            self.transactions[key][4] = self.get("AX" if key == "mc_vccd" else "AL")
            self.active = None
        if role == "timer" and pc == self.s["timer"][0]:
            check(self.get("RCX"), 100, "PE timer input")
            self.transactions[self.active][2] += 1

    def finish(self, cause):
        self.outcome = cause
        self.cpu.emu_stop()

    def external(self, name):
        if name == "noop":
            return
        if name == "neighbour":
            self.set("EAX", 41)
            self.set("XMM0", 0)
            return
        a, b, c = (self.get(r) for r in (("RCX", "RDX", "R8") if self.windows else ("RDI", "RSI", "RDX")))
        if name == "mc-boundary":
            index = self.s["mc_calls"].index(self.caller())
            check(index, len(self.mc_steps), "MC_VCCD read envelope order")
            if index == 1:
                check((a & 255, b & 255, c & 255), (0xc4, 0, 0x20), "MC_VCCD fixed page")
            elif self.windows:
                check((b & 255, c & 255, self.get("R9B")), (0, 4, index), "MC_VCCD read gate")
            else:
                check(a, MC_CONTROLLER, "MC_VCCD gate owner")
            self.mc_steps.append(("hold", "select-read-page", "restore")[index])
            return
        if name in ("integer", "double"):
            value = struct.unpack("<i", struct.pack("<I", b & 0xffffffff))[0]
            if name == "integer":
                check(c & 0xffffffff, 10, "QString decimal radix")
            self.text[a] = value if name == "integer" else None
            self.ptr(a, QDATA)
            self.set("RAX", a)
            return
        if name in ("label", "edit"):
            key = self.by_ui.get(a - WIDGETS)
            if key is not None:
                check(name, "label", "named widget class")
                check(self.by_setter[self.caller(6 if self.windows else 5)], key, "widget setter binding")
                if self.names[key] == self.cut_before:
                    self.finish("before-setter/" + self.names[key])
                    return
                self.published.append(key)
                self.display[key] = self.text[b]
            return
        trace = self.transactions[self.active]
        capture = self.records[self.active]
        if name == "setup":
            site = self.caller()
            require(site in self.s["setup_calls"] + self.s["arm_calls"], "unexpected read setup call")
            trace[0] += int(site in self.s["arm_calls"])
        elif name == "delay":
            check(a, 100, "ELF usleep argument")
            trace[2] += 1
        elif name == "create":
            check((a, b, c), (0, 1, 0), "simulated timer creation")
            self.set("RAX", 0x180)
        elif name == "arm-timer":
            due, = struct.unpack("<q", self.cpu.mem_read(b, 8))
            check((a, due, c), (0x180, -1000, 0), "one-shot relative PE timer")
            self.timer_arms += 1
            self.set("EAX", 1)
        elif name == "wait":
            check((a, b & 0xffffffff), (0x180, 0xffffffff), "simulated timer wait")
            self.set("EAX", 0)
        elif name == "close":
            check(a, 0x180, "simulated timer release")
            self.set("EAX", 1)
        else:
            check(name, "read", "unexpected external call")
            site = self.caller()
            if site in self.s["status_calls"]:
                seq, counter, port = capture.status, 1, "status"
            else:
                require(site in self.s["low_calls"] or site == self.s["high_call"], "unexpected payload callback")
                check(trace[3], int(site == self.s["high_call"]), "low byte precedes high byte")
                seq, counter, port = capture.data, 3, "data"
            index = trace[counter]
            if index == len(seq):
                self.finish(port + "/" + self.active)
                return
            trace[counter] += 1
            self.set("EAX", seq[index])

    def run(self, records, prior, cut_before):
        self.records, self.display, self.cut_before = records, prior.copy(), cut_before
        self.outcome, self.active, self.published = "returned", None, []
        self.transactions, self.text, self.timer_arms, self.mc_steps = {}, {}, 0, []
        stack = STACK + 0xfc8
        self.set("RSP", stack)
        self.ptr(stack, STOP)
        self.set("RCX" if self.windows else "RDI", PANEL)
        self.cpu.emu_start(self.base + self.panel["panel"][0], STOP, count=50000)
        if self.outcome == "returned":
            check(self.get("RIP"), STOP, "original refresh return")
        if self.windows:
            check(self.timer_arms, sum(t[2] for t in self.transactions.values()), "one relative timer per delay")
        return dict(outcome=self.outcome, transfers=self.transactions, mc_read_envelope=self.mc_steps,
                    published=self.published, mV=self.display)


def verify(result, board, samples, prior, cut_before):
    expected, new_values = {}, {}
    outcome = "returned"
    for key, _caption, _widget, base in ROWS[board]:
        trace, stop = oracle(samples[key], 2 if key == "mc_vccd" else 1)
        expected[key] = trace
        if stop:
            outcome = stop + "/" + key
            break
        new_values[key] = millivolts(key, trace[4], base)
    display, published = prior.copy(), []
    if outcome == "returned":
        captions = {r[0]: r[1] for r in ROWS[board]}
        for key in PUBLISH[board]:
            if captions[key] == cut_before:
                outcome = "before-setter/" + cut_before
                break
            display[key] = new_values[key]
            published.append(key)
    envelope = []
    if "mc_vccd" in expected:
        envelope = ["hold", "select-read-page"]
        if expected["mc_vccd"][4] is not None:
            envelope.append("restore")
    check(result, dict(outcome=outcome, transfers=expected, mc_read_envelope=envelope,
                       published=published, mV=display), "model/original")


def window(image, rva, count):
    raw = image.read(rva, count)
    insns = list(DISASM.disasm(raw, rva))
    check(sum(i.size for i in insns), count, "source window ends on original instruction")
    return {"rva": hex(rva), "bytes": raw.hex(),
            "instructions": [f"{i.address:#x} {i.mnemonic} {i.op_str}".rstrip() for i in insns]}


def literal(image, rva, expected):
    ins = image.read(rva, 7)
    require(ins[1] == 0x8d and ins[2] & 0xc7 == 5, "RIP-relative literal LEA")
    target = rva + len(ins) + struct.unpack_from("<i", ins, 3)[0]
    check(image.read(target, len(expected) + 1), expected.encode("ascii") + b"\0", "original UI literal")
    return {"site_rva": hex(rva), "literal_rva": hex(target), "value": expected}


def provenance(image):
    s = SPECS[image.name]
    shared = {k: s[k] for k in ("byte", "word", "join", "mc", "mc_ctor_prefix")}
    if image.name == "windows":
        shared["waitable_timer"] = s["timer"]
        with pefile.PE(data=image.data, fast_load=True) as pe:
            pe.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_IMPORT"]])
            imports = {imp.address - image.base: imp.name for mod in pe.DIRECTORY_ENTRY_IMPORT for imp in mod.imports}
        for rva, (_role, symbol) in WIN_IMPORTS.items():
            check(imports[rva], symbol, "original PE import")
        delay = {"helper_rva": "0x506d20", "timer_scale": window(image, 0x506d26, 14),
                 "iat": {hex(a): symbol.decode() for a, (_role, symbol) in WIN_IMPORTS.items() if a < 0xf87000},
                 "argument": 100, "relative_due_time_100ns": -1000}
    else:
        reloc, info, _ = struct.unpack("<QQq", image.read(0x1458a8, 24))
        check((reloc, info & 0xffffffff), (0x1c6f750, 7), "ELF PLT relocation")
        slot = 0x14c0a0 + 6 + struct.unpack("<i", image.read(0x14c0a2, 4))[0]
        check(slot, reloc, "ELF delay PLT/GOT binding")
        sym = 0x588 + (info >> 32) * 24
        string = 0x7848 + struct.unpack("<I", image.read(sym, 4))[0]
        check(image.read(string, 7), b"usleep\0", "original delay import")
        delay = {"plt": window(image, 0x14c0a0, 16), "rela_plt_rva": "0x1458a8", "got_rva": hex(slot),
                 "dynsym_rva": hex(sym), "dynstr_rva": hex(string), "symbol": "usleep", "argument_us": 100}
    boards = {}
    for board, rows in ROWS.items():
        p = s[board]
        shared[board + "_refresh"] = p["panel"]
        fields = []
        for idx, (key, caption, obj, base) in enumerate(rows):
            caller = p["reads"][idx]
            check(image.read(caller, 1), b"\xe8", "direct named EC read")
            target = caller + 5 + struct.unpack("<i", image.read(caller + 1, 4))[0]
            check(target, s["word" if key == "mc_vccd" else "byte"][0], "EC read helper target")
            fields.append(dict(capture=key, request_tuple=list(REQUESTS[key]), base_mV=base,
                               caption=literal(image, p["captions"][idx], caption),
                               object=literal(image, p["object_names"][idx], obj), ui_offset=hex(p["ui"][idx]),
                               read_call=window(image, caller, 5),
                               setter_call=window(image, p["setters"][idx], 6 if image.name == "windows" else 5)))
        boards[board] = {"unit": literal(image, p["units"], "MV"), "fields_in_read_order": fields}
    scale, base = [struct.unpack("<d", image.read(at, 8))[0] for at in s["mc_constants"]]
    check((scale, base), (1.25, 1100.0), "MC_VCCD conversion constants")
    anchors = ((0x3a4211, 9), (0x3a41f0, 13), (0x3a42e1, 9), (0x3a42c0, 13), (0x3b9476, 19)) if image.name == "elf" else (
        (0x28db65, 5), (0x28dbac, 9), (0x28df77, 5), (0x28dfba, 11), (0x43daf2, 11))
    return {"sha256": digest(image.data), "bytes": len(image.data), "base": hex(image.base), "boards": boards,
            "function_spans": {k: dict(rva=hex(rva), size=size, sha256=digest(image.read(rva, size)))
                               for k, (rva, size) in shared.items()},
            "completion_and_scale_windows": [window(image, rva, size) for rva, size in anchors],
            "mc_scale_and_offset": [{"rva": hex(at), "double": value} for at, value in zip(s["mc_constants"], (scale, base))],
            "delay": delay}


def recording_digest(samples):
    rows = {k: [v.status.hex(), v.data.hex()] for k, v in samples.items()}
    return digest(json.dumps(rows, sort_keys=True, separators=(",", ":")).encode())


def build(images):
    results, receipts, totals = {}, {}, Counter()
    for image in images:
        receipts[image.name] = provenance(image)
        distinct_addresses = set()
        for board in ROWS:
            machine = BoardRefresh(image, board)
            prior = {k: None for k in machine.keys}
            cases = {}
            for name, samples, cut_before in fixtures(board):
                result = machine.run(samples, prior, cut_before)
                verify(result, board, samples, prior, cut_before)
                if name == "previous-refresh":
                    prior = result["mV"].copy()
                cases[name] = {"recording_sha256": recording_digest(samples), **result}
                totals["original_refreshes"] += 1
                totals["named_reads_entered"] += len(result["transfers"])
                totals["named_reads_returned"] += sum(t[4] is not None for t in result["transfers"].values())
                totals["named_setters_observed"] += len(result["published"])
                totals["independent_case_checks"] += 1
                totals["returned_refreshes"] += int(result["outcome"] == "returned")
                totals["stopped_at_capture_or_setter_boundary"] += int(result["outcome"] != "returned")
                totals["requested_delays"] += sum(t[2] for t in result["transfers"].values())
            if board in results:
                check(cases, results[board], f"{board} ELF/PE normalized results")
                totals["cross_edition_case_pairs"] += len(cases)
            else:
                results[board] = cases
            counts = {role: {"original_instructions_executed": sum(by_pc.values()), "distinct_original_rvas": len(by_pc)}
                      for role, by_pc in machine.coverage.items()}
            receipts[image.name]["boards"][board]["executed_instruction_counts"] = counts
            totals["original_instructions_executed"] += sum(x["original_instructions_executed"] for x in counts.values())
            for by_pc in machine.coverage.values():
                distinct_addresses.update(by_pc)
        receipts[image.name]["distinct_executed_original_rvas"] = len(distinct_addresses)
    for name in sorted(results["w790"].keys() & results["w890"].keys()):
        for key in ("pch_1", "pch_2"):
            check(results["w790"][name]["transfers"].get(key), results["w890"][name]["transfers"].get(key),
                  "shared recording through two different board slots")
        totals["cross_board_PCH_case_pairs"] += 1
    for payload in (b"\x81", b"\x7f\x14"):
        # The immutable local recording rejects a modification before any original code can run.
        record = RecordedRead(b"\x80", payload)
        try:
            record.data = b""
        except FrozenInstanceError:
            check(record.data, payload, "denied local modification preserves the capture")
            totals["model_only_read_only_denials"] += 1
        else:
            raise AssertionError("recording allowed mutation")
    return {
        "schema": "octool.r7.global-ec.v1", "baseline_commit": "ef0846966ca380b03d87546c1da618b506dde429",
        "originals": receipts, "counts": dict(sorted(totals.items())), "hardware_accessed": False,
        "baseline_comparison": {
            "six-w790.json": "Original W790 byte projections and initial polling cases were already available.",
            "r6-w790-b-rea.json": "MC_VCCD conversion and immediate word prefixes were already available. This replay executes the word helper inside the matched original refresh and follows incomplete high bytes through the named read gate.",
            "r7-w890-b-rea.json": "Companion W890-B examines its five motherboard bytes in isolation. Here the two board slots share identical PCH transcripts and an independently checked delay ABI. All reported runs use the pinned originals.",
        },
        "transfer_columns": ["submissions", "status_bytes_consumed", "delay_calls", "payload_bytes_consumed", "returned_value"],
        "outcome_scope": "Status/data cutoffs stop at the next unavailable callback. Prior mV comes from the successful previous-refresh case. A native poll deadline can itself return and publish a payload.",
        "shared_behavior": [
            "Bit 7 of each status marks ready. Other bits can accompany ready. After 50 busy statuses, a ready 51st status resubmits and resets the per-attempt count. This can repeat.",
            "Both widths consume payload after 52 busy statuses and 51 delays. Bit 7 on the 52nd status also consumes payload without resubmission. One delay requests 100 microseconds, with no elapsed time measured.",
            "A byte returns the recorded low byte. A word consumes low then high and returns their unsigned little-endian value. Missing high data leaves the word unreturned. Payload contents and freshness depend on the recording.",
            "The same numeric register contents can reach an ordinary decimal QLabel after a deadline. A capture ending before the payload is observed preserves the prior label. No hardware freshness flag was established.",
        ],
        "board_behavior": {
            "w790": "PCH 0x22 command 1 feeds PCH_V082, command 2 feeds PCH_V105. VNN comes from 0x22. The separate MC_VCCD word feeds label_12 before both PCH setters. Its value is truncated to integer mV after 1100 + 1.25 * (unsigned_word >> 6). A missing status or high byte stops observation before the restore call and before the first named setter.",
            "w890": "PCH command 1 feeds PCH_V105, command 2 feeds PCH_V082. VNN comes from 0x20, which also supplies CPU 3.3V and PCH_V18A. PCH_V082 publishes first even though its byte was read second.",
            "byte_units": "Original form unit is MV. The named byte rows add or subtract 10 mV per low-seven-bit count from the field base. Bit 7 in a payload is its sign; bit 7 in a status is completion.",
        },
        "limits": [
            "Runs are independent application emulator invocations with named finite response recordings. Native EC hardware, firmware timing, payload freshness and physical rail voltage are unverified.",
            "This comparison covers named W790 and W890 motherboard fields. Other platform windows and controller families require their own call-site and unit evidence.",
            "EC read submission bookkeeping, the MC access envelope, unrelated getter results, Qt integer-to-text/setter effects, ELF usleep and Windows kernel timer APIs are callbacks. PE timer arithmetic and its four import call sites execute.",
            "Cases execute normal refresh paths and stop at finite observation boundaries. Model-only denials exercise the immutable local recording. No original hardware write operation is replayed.",
            "Coverage counts executed original instructions in registered spans. Repeated and distinct counts are per image and board. The same case is normalized across ELF and PE only after full equality is checked.",
        ],
        "cases": results,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", type=Path)
    parser.add_argument("--linux-zip", type=Path, default=ROOT / "dist/octool-linux.zip")
    parser.add_argument("--windows", type=Path, default=ROOT.parent / "octool-windows/Tool.exe")
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    args = parser.parse_args()
    if args.elf:
        elf = args.elf.read_bytes()
    else:
        with ZipFile(args.linux_zip) as archive:
            elf = archive.read("octool-linux/octool")
    report = build((Source("elf", elf), Source("windows", args.windows.read_bytes())))
    data = (json.dumps(report, ensure_ascii=False, indent=2) + "\n").encode()
    if args.check:
        check(digest(args.check.read_bytes()), digest(data), "archived EC report")
    else:
        args.output.write_bytes(data)
    print(json.dumps(report["counts"], sort_keys=True))


if __name__ == "__main__":
    main()

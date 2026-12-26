#!/usr/bin/env python3
"""Replay the original fallback TR5 power refresh and paged load-line transactions."""

import argparse
from collections import Counter, defaultdict
import hashlib
import itertools
import json
import math
from pathlib import Path
import runpy
import struct

from capstone import CS_ARCH_X86, CS_MODE_64, Cs
from unicorn import UC_HOOK_CODE
from unicorn import x86_const as x86


HERE = Path(__file__).resolve().parent
COMMON = runpy.run_path(str(HERE / "replay-board-w790.py"))
LOADLINE = runpy.run_path(str(HERE / "replay-r5-trx50-b.py"))
Image, Replay, u64 = (COMMON[k] for k in ("Image", "Replay", "u64"))
STACK, PANEL, UI, WIDGETS, QDATA, STOP = (COMMON[k] for k in ("STACK", "PANEL", "UI", "WIDGETS", "QDATA", "STOP"))
HEAP = 0x61000000
VTABLE = LOADLINE["FULL"]["VTABLE"]
FLAG = 0x1c7c641
STREAM = HEAP + 0x100
REFRESH = 0x9c63d0
VRM_CTOR = 0x3b3dc0
SET_ADDRESS = 0x3bda70
VCORE = 0x3ce3a0
OFFSET = 0x3cd240
LL0, LL1 = 0x3ad020, 0x3ad0d0
RD_BLOCK = 0x3a55f0
FNS = {
    "tr5_mb::qt_static_metacall": (0xa797a0, 0x5d),
    "tr5_mb::refresh": (REFRESH, 0xd22), "tr5_mb::constructor": (0x9c7100, 0x351),
    "VRM_PARENT::set_address": (SET_ADDRESS, 0x2e5), "vrm192c::vrm_setaddress": (0x3acc40, 9),
    "VRM_PARENT::rd_vcore": (VCORE, 9), "VRM_PARENT::rd_voltage": (0x3ce090, 0x30e),
    "VRM_PARENT::rd_offset": (OFFSET, 0x132), "vrm192c::rd_vcore": (0x3cb5b0, 0x26a),
    "vrm192c::rd_offset": (0x3c9a80, 0x242), "vrm192c::constructor": (VRM_CTOR, 0x404),
    "vrm192c::destructor": (0x3b41d0, 5), "vrm192c::stopec": (0x3acd20, 0x45),
    "vrm192c::startec": (0x3acd70, 0x48), "vrm192c::rd_ll_tr5": (LL0, 0xab),
    "vrm192c::rd_ll2_tr5": (LL1, 0xae), "Wr_ECSMB_Byte": (0x3a4770, 0x189),
    "Rd_ECSMB_Word": (0x3a4250, 0xfe), "comby::get_16bit": (0x4b15c0, 0x10),
    "Wr_ECSMB_Block": (0x3a4e80, 0x1d1), "Rd_ECSMB_Block": (RD_BLOCK, 0x177),
    "vector<byte>::assign": (0x3ae590, 0x122), "vector<byte>::grow": (0x28cdd0, 0x145),
}
MOCKS = {
    0x3a3cb0: "probe", 0x14c6b0: "allocate", 0x3becb0: "parent_ctor",
    0x3a52b0: "clock1", 0x3a51e0: "clock0", 0x1431e90: "format_clock",
    0xddc840: "edit", 0x1431cd0: "format_int", 0xdd6610: "label", 0xdbc390: "check",
    0x4b2950: "ec_write", 0x4b2920: "ec_read", 0x3a4180: "other_smb_byte",
    0x14a2a0: "release", 0x14c610: "copy", 0x14a460: "copy", 0x14daa0: "log2",
    0x14a360: "bounds", 0x14c0a0: "delay",
    **dict.fromkeys((0x14bf50, 0x14cc30, 0x14d310, 0x14d0d0), "ostream"),
    **dict.fromkeys((0x29de00, 0x29e020, 0x235950, 0x3cd790, 0x3cc420, 0x29e310,
                     0x2359e0, 0x432770, 0x3bff40, 0x3c0230, 0x3cc950), "other_vrm"),
}
SLOTS = {
    0x08: "d1_6", 0x30: "d1_5", 0x18: "checkBox",
    0xd0: "label_8", 0x110: "label_40", 0x200: "label_20", 0x208: "label_21", 0x220: "label_27",
}
NAME_LEAS = {0x9c29ab: "label_8", 0x9c2e13: "label_40", 0x9c3e7e: "label_20",
             0x9c3f0b: "label_21", 0x9c40b2: "label_27"}
LL_PHASES = {0x9c6613: "ll88p0", 0x9c6d08: "ll88p1", 0x9c666d: "lla0p0"}
DEFAULT_WORDS = {"88": [0xc8e1, 0xc801], "a0": [0xc81c, 0xc88c]}
FIXED_ADDRESS = "tr5_fallback_loadline_uses_fixed_88_a0"
PAIR_DISPLAY = "tr5_fallback_zero_offset_displays_out_of_range_vcore"
OLD_PAGE_WRITE = "tr5_loadline_refused_page_writes_old_page"


def check(actual, expected, label):
    if actual != expected:
        raise AssertionError((label, actual, expected))


def level(word):
    for number, low in enumerate((0xc8e1, 0xc8c3, 0xc8a7, 0xc88c, 0xc870, 0xc835, 0xc81c), 1):
        if word >= low:
            return number
    return 8


def signed32(value):
    return struct.unpack("<i", struct.pack("<I", value & 0xffffffff))[0]


def payload(q, offset, high=0):
    return {"vcore": (b"\x5a\xa5" + struct.pack("<H", (q & 0xfff) | (high << 12))).hex(),
            "offset": bytes((0xa5, 0x5a, offset & 255, 0x99)).hex()}


class PowerPanel:
    """Run Qt slot 0, including the selected VRM routines, up to original EC RAM accesses."""

    def __init__(self, image, cfg):
        self.cfg = cfg
        self.machine = Replay()
        self.cpu = self.machine.cpu
        self.next_alloc = HEAP + 0x1000
        self.machine.put(HEAP, bytes(0x6000))
        for start, n in FNS.values():
            self.machine.put(start, image.read(start, n))
        for start, n in ((VTABLE, 0x268), (0x168a048, 20), (0x1620a48, 8), (0x1620910, 8), (0x1620928, 8)):
            self.machine.put(start, image.read(start, n))
        self.machine.put(FLAG, bytes([cfg.get("flag", 0)]))
        self.machine.put(0x1c70b60, u64(STREAM))
        self.cpu.mem_write(STREAM, u64(STREAM + 0x100))
        self.cpu.mem_write(STREAM + 0xf0, u64(STREAM + 0x200))
        self.cpu.mem_write(STREAM + 0x238, b"\1")
        self.cpu.mem_write(STREAM + 0x243, b"\n")
        for address in MOCKS:
            self.machine.hook(address, self.external)
        for address in (VCORE, OFFSET, LL0, LL1, RD_BLOCK, VRM_CTOR):
            self.cpu.hook_add(UC_HOOK_CODE, self.enter_native, begin=address, end=address)
        self.cpu.mem_write(PANEL + 0xf8, u64(UI))
        self.cpu.mem_write(PANEL + 0x40, u64(HEAP + 0x800))
        self.cpu.mem_write(PANEL + 0x50, u64(HEAP + 0x900))
        for off in range(8, 0x290, 8):
            self.cpu.mem_write(UI + off, u64(WIDGETS + off))
        self.pages = {int(a, 16): v for a, v in cfg.get("initial_pages", {}).items()}
        self.words = cfg.get("words", DEFAULT_WORDS)
        self.frames = []
        self.state = {}
        self.phase = None
        self.outcome = None
        self.polls = Counter()
        self.attempts = Counter()
        self.active = None
        self.ec = defaultdict(int)
        self.ec[4, 0] = 0xa5
        self.events = []
        self.strings = {}
        self.updates = []
        self.probes = []
        self.parents = []

    def reg(self, name):
        return self.cpu.reg_read(getattr(x86, "UC_X86_REG_" + name))

    def qword(self, address):
        return struct.unpack("<Q", self.cpu.mem_read(address, 8))[0]

    def bypass(self, value=0):
        sp = self.reg("RSP")
        self.cpu.reg_write(x86.UC_X86_REG_RAX, value)
        self.cpu.reg_write(x86.UC_X86_REG_RIP, self.qword(sp))
        self.cpu.reg_write(x86.UC_X86_REG_RSP, sp + 8)

    def allocate(self, n):
        address = self.next_alloc
        self.next_alloc += (max(n, 1) + 15) & ~15
        if self.next_alloc > HEAP + 0x6000:
            raise RuntimeError("test allocation exceeds sandbox")
        return address

    def stop(self, outcome):
        self.outcome = outcome
        self.cpu.emu_stop()

    def enter_native(self, cpu, pc, size, _unused):
        caller = self.qword(self.reg("RSP"))
        if pc in (VCORE, OFFSET):
            if caller != {VCORE: 0x9c64b8, OFFSET: 0x9c64c4}[pc]:
                self.phase = None
                self.bypass(73)
                return
            self.phase = "vcore" if pc == VCORE else "offset"
        elif pc in (LL0, LL1):
            self.phase = LL_PHASES[caller]
        elif pc == VRM_CTOR:
            self.phase = None
        elif pc == RD_BLOCK and self.phase in self.cfg.get("abi_length", {}):
            # Deliberately supply a finite vector at this ABI boundary. The original
            # EC transport requests four bytes and blocks if any EC reply never arrives.
            length = self.cfg["abi_length"][self.phase]
            dest = self.reg("RDI")
            ptr = self.allocate(length)
            data = bytes.fromhex(self.cfg["reply"][self.phase])
            self.cpu.mem_write(ptr, (data + b"\x11" * length)[:length])
            self.cpu.mem_write(dest, struct.pack("<QQQ", ptr, ptr + length, ptr + length))
            self.events.append([self.phase, "injected-vector-length", length])
            self.bypass(dest)

    def ec_write(self, bank, index, value):
        self.ec[bank, index] = value
        if (bank, index) == (4, 0):
            if self.phase:
                self.events.append([self.phase, "ec-mode", value])
            return
        if bank != 0 or index != 0:
            return
        op = {6: "select", 9: "word", 10: "request", 11: "reply"}[value]
        addr, command = self.ec[0, 2], self.ec[0, 3]
        old = self.pages.get(addr, 0)
        if not self.phase:
            # The ephemeral vrm192c constructors select page zero on their own 0x80.
            check((op, addr, command), ("select", 0x80, 0), "local constructor page")
            self.pages[addr] = self.ec[0, 4]
            self.active = None
            return
        key = self.phase + "/" + op
        self.attempts[key] += 1
        serial = self.attempts[key]
        self.active = (key, serial, op, addr)
        frame = {"op": key, "issue": serial, "address": hex(addr), "page": old}
        if op == "select":
            check(command, 0, key)
            selected = self.ec[0, 4]
            refused = serial in self.cfg.get("refuse", {}).get(key, [])
            if not refused:
                self.pages[addr] = selected
            frame.update(requested=selected, accepted=not refused)
        elif op == "word":
            check(command, 0x28, key)
            frame["word"] = self.words[f"{addr:02x}"][old]
        else:
            check((command, self.ec[0, 0x24]), (0xcd, 4), key)
            if op == "request":
                frame["payload"] = bytes(self.ec[0, i] for i in range(4, 8)).hex()
        self.frames.append(frame)

    def ec_read(self, bank, index):
        if bank == 2 and index == 0x5d:
            self.phase = None
            return 0
        if bank != 0:
            return self.ec[bank, index]
        if self.active is None:
            check(index, 1, "constructor status")
            return 0x80
        key, serial, op, addr = self.active
        if index == 1:
            where = key + "/status"
        else:
            where = key + f"/{index - 4}"
        if self.cfg.get("wait") == where:
            self.stop("waiting " + where)
            return 0
        if index == 1:
            self.polls[key, serial] += 1
            timings = self.cfg.get("busy", {}).get(key, [])
            busy = timings[serial - 1] if serial <= len(timings) else 0
            return 0x1f if self.polls[key, serial] <= busy else 0x9f
        if op == "word":
            check(index in (4, 5), True, "load-line data byte")
            v = self.words[f"{addr:02x}"][self.pages.get(addr, 0)]
            return (v >> (8 * (index - 4))) & 0xff
        if op == "reply":
            return bytes.fromhex(self.cfg["reply"][self.phase])[index - 4]
        raise AssertionError((key, serial, index))

    def external(self, cpu, pc, size, _unused):
        name = MOCKS[pc]
        a, b, c, d = (self.reg(r) for r in ("RDI", "RSI", "RDX", "RCX"))
        value = 0
        if name == "probe":
            self.probes.append(a)
            value = int(self.cfg.get(f"probe{a:02x}", False))
        elif name == "parent_ctor":
            check(b, 0x781, "first two controller selectors")
            inner = self.allocate(0x210)
            self.cpu.mem_write(a + 4, struct.pack("<I", b) + u64(inner))
            self.cpu.mem_write(inner, u64(VTABLE) + b"\x80")
            self.parents.append((a, inner))
        elif name == "allocate":
            value = self.allocate(a)
        elif name == "copy":
            if c:
                self.cpu.mem_write(a, bytes(self.cpu.mem_read(b, c)))
            value = a
        elif name == "log2":
            number = struct.unpack("<d", u64(self.reg("XMM0") & ((1 << 64) - 1)))[0]
            cpu.reg_write(x86.UC_X86_REG_XMM0, struct.unpack("<Q", struct.pack("<d", math.log2(number)))[0])
        elif name == "bounds":
            check(signed32(b), 3, "vector::at index")
            self.stop("out_of_range " + self.phase)
        elif name in ("clock1", "clock0"):
            number = 102.0 if name == "clock1" else 100.0
            cpu.reg_write(x86.UC_X86_REG_XMM0, struct.unpack("<Q", struct.pack("<d", number))[0])
        elif name in ("format_clock", "format_int"):
            if name == "format_clock":
                check((b, c), (ord("g"), 6), "Qt clock precision")
                val = struct.unpack("<d", u64(self.reg("XMM0") & ((1 << 64) - 1)))[0]
                text = format(val, ".6g")
            else:
                check(c, 10, "Qt integer base")
                text = str(signed32(b))
            self.cpu.mem_write(a, u64(QDATA))
            self.strings[a] = text
            value = a
        elif name in ("edit", "label", "check"):
            off = a - WIDGETS
            control = SLOTS.get(off, hex(off))
            self.updates.append(control)
            self.state[control] = bool(b) if name == "check" else self.strings[b]
        elif name == "ec_write":
            self.ec_write(c & 255, b & 255, d & 255)
        elif name == "ec_read":
            value = self.ec_read(c & 255, b & 255)
        elif name == "other_vrm":
            self.phase = None
            value = 73
        elif name == "ostream":
            value = STREAM
        elif name == "delay":
            check(a, 100, "SMBus poll delay")
        elif name not in ("release", "other_smb_byte"):
            raise AssertionError(name)
        cpu.reg_write(x86.UC_X86_REG_RAX, value)

    def run(self, start, end=STOP):
        self.cpu.reg_write(x86.UC_X86_REG_RSP, STACK + 0xfc8)
        self.cpu.mem_write(STACK + 0xfc8, u64(STOP))
        self.cpu.emu_start(start, end, count=350000)
        if not self.outcome:
            check(self.reg("RIP"), end, "original completion")

    def execute(self):
        self.cpu.reg_write(x86.UC_X86_REG_RBP, PANEL)
        self.run(0x9c71d7, 0x9c7268)
        check(self.probes, [0x6c, 0x88, 0xa0], "panel constructor probes")
        addresses = [self.cpu.mem_read(inner + 8, 1)[0] for _, inner in self.parents]
        check(addresses, [0x88 if self.cfg.get("probe88") else 0x84,
                          0xa0 if self.cfg.get("probea0") else 0x90], "independent controller addresses")
        self.cpu.reg_write(x86.UC_X86_REG_RDI, PANEL)
        self.cpu.reg_write(x86.UC_X86_REG_RSI, 0)
        self.cpu.reg_write(x86.UC_X86_REG_RDX, 0)
        self.run(0xa797a0)
        for frame in self.frames:
            frame["polls"] = self.polls[(frame["op"], frame["issue"])]
        return {"constructor_addresses": list(map(hex, addresses)), "outcome": self.outcome or "returned",
                "clock_setters": self.updates[:2], "later_setters": len(self.updates[2:]),
                "visible": {name: self.state.get(name, "old " + name) for name in SLOTS.values()},
                "final_ec_mode": self.ec[4, 0], "frames": self.frames, "events": self.events}


class PagedApply(LOADLINE["WritePanel"]):
    """Use the original mb2 click, original EC port instructions and two physical pages per target."""

    def __init__(self, fixture, constants, config, scenario):
        super().__init__(fixture, constants, config, None, {}, 8)
        self.scenario = scenario
        self.target_pages = list(scenario["pages"])
        self.word_pages = [list(words) for words in scenario["words"]]
        self.issues = []
        self.serials = Counter()
        self.current_issue = None
        self.missing_polls = 0

    def output_byte(self, port, value):
        launched = (port == 0x62 and self.expect_data and self.command == 0x81 and
                    self.bank == 0 and self.index == 0)
        super().output_byte(port, value)
        if not launched or not self.window_initialized:
            return
        self.current_issue = None
        addr, reg = self.memory[0, 2], self.memory[0, 3]
        if addr not in self.addresses or (value, reg) not in ((6, 0), (8, 0x28), (9, 0x28)):
            return
        lane = self.addresses.index(addr)
        kind = ("w" if self.phase == "edit fields" else "r") + str(lane)
        key = kind + ("/page" if value == 6 else "/word")
        self.serials[key] += 1
        serial = self.serials[key]
        page = self.target_pages[lane]
        item = {"op": key, "issue": serial, "address": hex(addr), "page": page, "polls": 0}
        accepted = serial not in self.scenario.get("refuse", {}).get(key, [])
        if value == 6:
            wanted = self.memory[0, 4]
            check(wanted, 0, key)
            if accepted:
                self.target_pages[lane] = wanted
            item.update(requested=wanted, accepted=accepted)
        elif value == 8:
            word = self.memory[0, 4] + 256 * self.memory[0, 5]
            if accepted:
                self.word_pages[lane][page] = word
            item.update(word=word, accepted=accepted)
        else:
            item["word"] = self.word_pages[lane][page]
        self.current_issue = item
        self.issues.append(item)

    def input_byte(self, pc, port):
        current = self.current_issue
        if current and self.window_initialized:
            if (pc, port, self.bank, self.index) == (LOADLINE["OUTPUT_READY"], 0x66, 0, 5):
                if self.scenario.get("wait") == current["op"] + "/high":
                    self.missing_polls += 1
                    if self.missing_polls == 8:
                        self.stop("pending 0x28 high byte")
                    return 0
            if (pc, port, self.bank, self.index) == (LOADLINE["DATA"], 0x62, 0, 1):
                self.write_status = False
                current["polls"] += 1
                intervals = self.scenario.get("busy", {}).get(current["op"], [])
                i = current["issue"] - 1
                busy = intervals[i] if i < len(intervals) else 0
                return 0x1f if current["polls"] <= busy else 0x9f
        return super().input_byte(pc, port)

    def bus_value(self):
        addr, reg = self.smb_operation
        if reg == 0x28 and addr in self.addresses:
            lane = self.addresses.index(addr)
            return (self.word_pages[lane][self.target_pages[lane]] >> (8 * (self.index - 4))) & 255
        return super().bus_value()


def check_issues(sequence, phase, inputs, valid_ops):
    """Independently check status number 51, including repeated launches of the same request."""
    for op in valid_ops:
        key = phase + "/" + op
        intervals = inputs.get("busy", {}).get(key, [])
        expected = []
        i = 0
        while True:
            busy = intervals[i] if i < len(intervals) else 0
            expected.append(min(52, busy + 1))
            if busy != 50:
                break
            i += 1
        frames = [f for f in sequence if f["op"] == key]
        if frames and inputs.get("wait") != key + "/status":
            check([f["polls"] for f in frames], expected, key + " status polls and relaunches")


def validate_power(cfg, result):
    vis = result["visible"]
    check(result["clock_setters"], ["d1_5", "d1_6"], "clock slots precede power operations")
    check([vis["d1_5"], vis["d1_6"]], ["102", "100"], "both clocks published first")
    if cfg.get("wait"):
        expected_outcome = "waiting " + cfg["wait"]
    else:
        short = next((name for name in ("vcore", "offset") if cfg.get("abi_length", {}).get(name, 4) < 4), None)
        expected_outcome = "out_of_range " + short if short else "returned"
    check(result["outcome"], expected_outcome, "power result")
    pages = {int(k, 16): v for k, v in cfg["initial_pages"].items()}
    words = {}
    for frame in result["frames"]:
        phase, op = frame["op"].split("/")
        addr = int(frame["address"], 16)
        check(frame["page"], pages.get(addr, 0), phase + " physical page")
        expected_addr = 0xa0 if phase == "lla0p0" else 0x88
        if phase in ("vcore", "offset"):
            expected_addr = 0x88 if cfg.get("probe88") else 0x84
        check(addr, expected_addr, phase + " controller")
        if op == "select":
            check(frame["requested"], int(phase == "ll88p1"), "original requested page")
            refused = frame["issue"] in cfg.get("refuse", {}).get(frame["op"], [])
            check(frame["accepted"], not refused, phase)
            if not refused:
                pages[addr] = frame["requested"]
        elif op == "word":
            value = cfg["words"][f"{addr:02x}"][frame["page"]]
            check(frame["word"], value, phase + " physical word")
            words[phase] = value
        elif op == "request":
            first = {"vcore": "00000020", "offset": "00000030"}[phase]
            check(frame["payload"], first if frame["issue"] == 1 else "00000000", phase + " block payload")
    for phase in ("ll88p0", "ll88p1", "lla0p0"):
        check_issues(result["frames"], phase, cfg, ("select", "word"))
    if expected_outcome != "returned":
        check(result["later_setters"], 0, "power and load-line labels remain old")
        check(result["final_ec_mode"], 0, "interrupted gate remains stopped")
        for key in ("label_8", "label_40", "label_20", "label_21", "label_27", "checkBox"):
            check(vis[key], "old " + key, "retained " + key)
        return
    q = int.from_bytes(bytes.fromhex(cfg["reply"]["vcore"])[2:4], "little") & 0xfff
    step = 10 if cfg.get("flag") else 5
    voltage = step * (49 + q) if q else 0
    offset = int.from_bytes(bytes.fromhex(cfg["reply"]["offset"])[2:3], "little", signed=True) * step
    expected_v, expected_off = (voltage, 0) if 751 <= voltage <= 2299 or offset == 0 else (0, offset)
    check([vis["label_8"], vis["label_40"]], list(map(str, (expected_v, expected_off))), "Vcore/offset pair")
    check(result["later_setters"], 21, "twenty labels and checkbox")
    check(vis["label_20"], str(level(words["ll88p0"])), "first fallback load-line")
    check(vis["label_27"], str(level(words["lla0p0"])), "second fallback load-line")
    expected_ll1 = 73 if cfg.get("probe6c") else level(words["ll88p1"])
    check(vis["label_21"], str(expected_ll1), "6c feature branch")
    check(result["final_ec_mode"], 2, "last gate restored")


def verify_mb2(elf):
    fixture, constants, _ = LOADLINE["source"](elf)
    sample = LOADLINE["FULL"]["SAMPLE"]
    levels = LOADLINE["APPLY"]["LEVELS"]
    rows = []
    words = [[0xc8e1, 0xc8c3], [0xc835, 0xc81c]]

    def trial(name, alt=False, **changes):
        scenario = {"pages": [1, 1], "words": words, **changes}
        config = {**sample, "d2_present": True, "alt_vrm": alt, "loadline_words": [v[0] for v in words],
                  "fields": {0x1c0: "4", 0x1c8: "8"}, "reject": []}
        panel = PagedApply(fixture, constants, config, scenario)
        panel.click()
        addr = [0xac, 0xb0] if alt else [0x88, 0xa0]
        check(list(panel.addresses), addr, "mb2 lane binding")
        expected_pages = list(scenario["pages"])
        expected_words = [v.copy() for v in words]
        refreshed = []
        for frame in panel.issues:
            phase, op = frame["op"].split("/")
            lane = int(phase[1])
            index = expected_pages[lane]
            check((frame["address"], frame["page"]), (hex(addr[lane]), index), "mb2 actual page")
            accepted = frame["issue"] not in scenario.get("refuse", {}).get(frame["op"], [])
            if op == "page":
                if accepted:
                    expected_pages[lane] = 0
            elif phase.startswith("w"):
                word = levels[(4, 8)[lane] - 1]
                check(frame["word"], word, "original level encoding")
                if accepted:
                    expected_words[lane][index] = word
            else:
                check(frame["word"], expected_words[lane][index], "mb2 readback from page")
                if frame["issue"] == 1:
                    refreshed.append(lane)
        check(panel.word_pages, expected_words, "both words of both targets")
        check(panel.target_pages, expected_pages, "persistent addresses")
        requested_wait = scenario.get("wait")
        check(panel.outcome, "pending 0x28 high byte" if requested_wait else "returned", "post-modal refresh")
        check(panel.mode_at_notice, 2, "original Applied modal before refresh")
        for phase in ("w0", "w1", "r0", "r1"):
            check_issues(panel.issues, phase, scenario, ("page", "word"))
        offsets = dict(zip(LOADLINE["FULL"]["NAMES"], LOADLINE["FULL"]["OFFSETS"]))
        labels = [panel.values[offsets[n]] for n in ("label_20", "label_27")]
        if requested_wait:
            check(labels, ["previous label_20", "previous label_27"], "old labels after displayed notice")
        else:
            check(refreshed, [0, 1], "both original readbacks")
            check(labels, [str(level(v[p])) for v, p in zip(expected_words, expected_pages)], "two load-line labels")
        rows.append({"case": name, "alt_vrm": alt, "input": scenario, "frames": panel.issues,
                     "actual_words": panel.word_pages, "final_pages": panel.target_pages, "labels": labels,
                     "ec_mode_at_notice": panel.mode_at_notice, "visible_before_wait": [x[0] for x in panel.updates],
                     "outcome": panel.outcome})

    for alt in (False, True):
        for write0, write1, read0, read1 in itertools.product((False, True), repeat=4):
            denied = {k: [1] for k, reject in zip(("w0/page", "w1/page", "r0/page", "r1/page"),
                                                  (write0, write1, read0, read1)) if reject}
            trial("mb2 independent page acceptance", alt, refuse=denied)
        for key in ("w0/page", "w0/word", "r0/page", "r0/word"):
            for intervals in ([49], [50, 0], [50, 50, 0], [51], [52]):
                trial("mb2 polling " + key, alt, busy={key: intervals},
                      refuse={"w0/page": [1], key: [1]})
        for key in ("r0/word", "r1/word"):
            trial("mb2 missing high byte " + key, alt, refuse={"w0/page": [1], "w1/page": [1]},
                  wait=key + "/high")
    return rows


def power_cases(image):
    rows, traces = [], []
    indexed = {}

    def trial(name, **changes):
        config = {"reply": payload(125, -1), "initial_pages": {"88": 1, "a0": 1},
                  "words": DEFAULT_WORDS, **changes}
        result = PowerPanel(image, config).execute()
        validate_power(config, result)
        trace = {k: result.pop(k) for k in ("frames", "events")}
        fingerprint = json.dumps(trace, sort_keys=True)
        if fingerprint not in indexed:
            indexed[fingerprint] = len(traces)
            traces.append(trace)
        rows.append({"case": name, "input": changes, "trace": indexed[fingerprint], **result})

    for p88, pa0, p6c in itertools.product((False, True), repeat=3):
        trial("independent 6c, 88 and a0 constructor probes", probe88=p88, probea0=pa0, probe6c=p6c)
    for flag in (0, 1, 0xff):
        for q in (0, 1, 25, 26, 27, 100, 101, 102, 180, 181, 410, 411, 4095):
            for off in (0, 1, 127, 128, 255):
                trial("encoded Vcore and signed offset", flag=flag, reply=payload(q, off, (q + off) % 16))
    for phase in ("vcore", "offset"):
        for n in range(7):
            trial("four-byte consumer ABI boundary", abi_length={phase: n})
        for point in ("select/status", "request/status", "reply/status",
                      "reply/0", "reply/1", "reply/2", "reply/3"):
            trial("missing EC reply", wait=f"{phase}/{point}")
    for refuse_p0, refuse_p1, refuse_a0 in itertools.product((False, True), repeat=3):
        refused = {p + "/select": [1] for p, fail in zip(("ll88p0", "ll88p1", "lla0p0"),
                   (refuse_p0, refuse_p1, refuse_a0)) if fail}
        for old88, olda0 in itertools.product((0, 1), repeat=2):
            trial("distinct words and independent page acceptance", refuse=refused,
                  initial_pages={"88": old88, "a0": olda0})
    for phase in ("ll88p0", "ll88p1", "lla0p0"):
        for reason in ("select/status", "word/status", "word/0", "word/1"):
            trial("load-line wait after both clock setters", wait=phase + "/" + reason)
        for op in ("select", "word"):
            key = phase + "/" + op
            for intervals in ([49], [50, 0], [50, 50, 0], [51], [52]):
                trial("original SMBus status branch", busy={key: intervals}, refuse={phase + "/select": [1]})
    for v in (0, 0xc81b, 0xc81c, 0xc834, 0xc835, 0xc86f, 0xc870, 0xc88b, 0xc88c,
              0xc8a6, 0xc8a7, 0xc8c2, 0xc8c3, 0xc8e0, 0xc8e1, 0xffff):
        trial("0x28 word thresholds", words={"88": [v, v ^ 0xffff], "a0": [v ^ 0xffff, v]})
    return rows, traces


def startup_flag_cases(image):
    """Execute the MainWindow branch setting the coefficient flag, keeping vendor reads in memory."""
    rows = []
    for vendor, initial, gnr in ((0x1022, 0, 1), (0x1002, 0, 1), (0x1022, 255, 0),
                                 (0x8086, 0, 1), (0x8086, 1, 0), (0xffff, 1, 0)):
        machine = Replay()
        cpu = machine.cpu
        for addr, n in ((0x8e4267, 0x29), (0x4b9e10, 32), (0x378ba0, 36)):
            machine.put(addr, image.read(addr, n))
        machine.put(FLAG, bytes([initial]))
        seen = []

        def read_pci(uc, pc, size, unused):
            idx = uc.reg_read(x86.UC_X86_REG_EDX)
            check(uc.reg_read(x86.UC_X86_REG_ECX), 0, "root BDF")
            check(idx in (0, 2), True, "vendor or device")
            seen.append(["pci-word", idx])
            uc.reg_write(x86.UC_X86_REG_EAX, vendor if idx == 0 else 0)

        def is_gnr(uc, pc, size, unused):
            seen.append(["isit_gnr_sp", gnr])
            uc.reg_write(x86.UC_X86_REG_EAX, gnr)

        machine.hook(0x3ac820, read_pci)
        machine.hook(0x390410, is_gnr)
        amd = vendor in (0x1002, 0x1022)
        endpoint = 0x8e4348 if amd else 0x8e4290
        machine.run(0x8e4267, endpoint)
        result = cpu.mem_read(FLAG, 1)[0]
        check(result, initial if amd else gnr, "GNR flag after vendor dispatch")
        check(seen, [["pci-word", 0]] if amd else [["pci-word", 0], ["pci-word", 2], ["isit_gnr_sp", gnr]],
              "startup source order")
        rows.append({"vendor": hex(vendor), "initial_byte": initial, "simulated_gnr_result": gnr,
                     "observed_calls": seen, "exit_rva": hex(endpoint), "flag_after": result})
    return rows


def flag_symbol(image):
    data = image.data
    base = struct.unpack_from("<Q", data, 40)[0]
    stride, count = struct.unpack_from("<HH", data, 58)
    sections = [struct.unpack_from("<IIQQQQIIQQ", data, base + i * stride) for i in range(count)]
    symtab, = [h for h in sections if h[1] == 2]
    record = 0x1d68218
    check((record - symtab[4]) % symtab[9], 0, "pinned ELF64_Sym alignment")
    name_offset, info, _, section, address, size = struct.unpack_from("<IBBHQQ", data, record)
    string_start = sections[symtab[6]][4] + name_offset
    name = data[string_start:data.index(0, string_start)].decode("ascii")
    check((name, section, address, size, info, sections[section][1]),
          ("GLOBAL_IS_GNR_SP", 30, FLAG, 1, 0x11, 8), "one-byte global in ELF SHT_NOBITS")
    return {"name": name, "rva": hex(address), "size": size, "section": "SHT_NOBITS",
            "initial_byte": 0, "symbol_file_offset": hex(record), "symbol_record": data[record:record + 24].hex(),
            "name_file_offset": hex(string_start)}


def source_evidence(image):
    anchors = {
        "coefficient-flag-startup": (0x8e4267, 0x8e426e, 0x4b9e1c, 0x4b9e21, 0x4b9e24,
                                     0x8e4282, 0x8e4287, 0x8e428e, 0x8e4348),
        "constructor": (0x9c71d7, 0x9c71e5, 0x9c71f6, 0x9c7206, 0x9c7228, 0x9c7238,
                        0x9c723e, 0x9c7248, 0x9c7258, 0x9c725e, 0x9c7380, 0x9c7390, 0x3bdd28, 0x3acc44),
        "first-power-pair": (0xa797e8, 0x9c642b, 0x9c6481, 0x9c64af, 0x9c64b3, 0x9c64bf,
                             0x3ce2c4, 0x3cd2d4, 0x9c64ca, 0x9c64d1, 0x9c64d6, 0x9c64dc,
                             0x9c64e4, 0x9c6fc0, 0x9c6695, 0x9c66ae, 0x9c68f8, 0x9c6904, 0x9c6916),
        "complete-and-truncated-blocks": (0x3cb5f2, 0x3cb5fc, 0x3cb5fe, 0x3cb601, 0x3cb611,
                                        0x3cb643, 0x3cb68a, 0x3cb703, 0x3cb707, 0x3cb70d, 0x3cb729,
                                        0x3cb730, 0x3cb734, 0x3cb73a, 0x3cb754, 0x3cb760, 0x3cb7ef,
                                        0x3c9aa9, 0x3c9aff, 0x3c9b33, 0x3c9ba9, 0x3c9bad, 0x3c9bb3,
                                        0x3c9bbf, 0x3c9c70, 0x3c9c82, 0x3c9c89, 0x3c9c97,
                                        0x3a56d4, 0x3a570c, 0x3a572f),
        "fixed-loadline-devices": (0x9c65f1, 0x9c65f9, 0x9c65fe, 0x9c6606, 0x9c660e, 0x9c661e,
                                   0x9c6628, 0x9c6d03, 0x9c6668, 0x3ad045, 0x3ad04e, 0x3ad053,
                                   0x3ad0f1, 0x3ad0f8, 0x3ad101, 0x3ad106, 0x3a42e5, 0x3a42e8,
                                   0x3a42fa, 0x3a430b, 0x3a48c0, 0x3a48c3, 0x9c6a38, 0x9c6a85, 0x9c6c06),
        "separate-mb2-apply": (0x9cf7ab, 0x9cf844, 0x9cf8c8, 0x9cf914, 0x3ad728, 0x3ad739,
                                0x3a49d6, 0x3a49df, 0x3a4a6b),
        "setup-control-names": tuple(NAME_LEAS),
    }
    decoder = Cs(CS_ARCH_X86, CS_MODE_64)
    instructions = {}
    for group, addresses in anchors.items():
        items = []
        for a in addresses:
            ins = next(decoder.disasm(image.read(a, 15), a, count=1))
            row = {"rva": hex(a), "bytes": ins.bytes.hex(), "instruction": f"{ins.mnemonic} {ins.op_str}".rstrip()}
            if a in NAME_LEAS:
                ptr = ins.address + ins.size + struct.unpack("<i", ins.bytes[-4:])[0]
                expected = NAME_LEAS[a].encode("ascii") + b"\0"
                check(image.read(ptr, len(expected)), expected, "original setupUi object name")
                row.update(string_rva=hex(ptr), text=NAME_LEAS[a])
            items.append(row)
        instructions[group] = items
    additional = {
        "tr5_mb2::on_pushButton_2_clicked": (0x9cf6d0, 0x38b),
        "tr5_mb2::refresh": (0x9cd670, 0xbe9),
        "vrm192c::wr_ll_tr5": (0x3ad6f0, 0x62), "Wr_ECSMB_Word": (0x3a4900, 0x1a1),
    }
    spans = [{"function": name, "rva": hex(a), "size": n, "sha256": hashlib.sha256(image.read(a, n)).hexdigest()}
             for name, (a, n) in {**FNS, **additional}.items()]
    return {"module": "OCPak_1506/octool-linux/octool", "sha256": COMMON["ELF_SHA"], "image_base": "0x0",
            "instructions": instructions, "spans": spans, "coefficient_symbol": flag_symbol(image)}


def study(path):
    image = Image(path, COMMON["ELF_SHA"])
    evidence = source_evidence(image)
    startup = startup_flag_cases(image)
    power, traces = power_cases(image)
    second = verify_mb2(path)
    return {
        "schema": 1, "platform": "TRX50", "track": "A", "hardware_accessed": False, "source": evidence,
        "defaults": {"reply": payload(125, -1), "initial_pages": {"88": 1, "a0": 1}, "words": DEFAULT_WORDS,
                     "other_probes": False, "flag": 0},
        "first_power_pair": {
            "route": "The original tr5_mb constructor independently probes 0x88 and 0xa0 and falls back to 0x84 and 0x90. Slot 0 refresh reads the first VRM_PARENT (type 0x781) after publishing both clocks.",
            "flag_rva": hex(FLAG), "coefficient_flag": "GLOBAL_IS_GNR_SP starts at zero in .bss. The AMD root vendor branch skips the Intel isit_gnr_sp assignment. Nonzero cases separately exercise the reader's branch as a counterexample, outside a fresh AMD startup.",
            "read_order": ["rd_vcore/page0/cd:00000020", "rd_offset/page0/cd:00000030"],
            "voltage": "Low 12 bits of little-endian reply[2:4]. Zero returns 0. Otherwise (49 + code) * (flag == 0 ? 5 : 10).",
            "offset": "Signed reply[2] * (flag == 0 ? 5 : 10). The consumer still bounds-checks vector index 3.",
            "published": "If voltage lies in [751,2299] or offset is 0, label_8 gets voltage and label_40 gets 0. Otherwise label_8 gets 0 and label_40 gets offset. All power readings precede the first QLabel setter.",
            "partial": "A missing EC byte holds the original block helper before its requested four-byte vector returns. A short vector injected at that ABI enters the separately observed out_of_range path; the original does not issue the zero-block reset or EC restart after that branch.",
        },
        "loadline": {
            "tr5_mb": "Two stack-local vrm192c objects use 0x88 (page 0; also page 1 if 0x6c is absent) and 0xa0 (page 0) even after constructor address fallback. The two words of each address have separate simulated storage.",
            "tr5_mb2": "Second Apply writes 0x28 through the layout-selected pair 0x88/0xa0 or 0xac/0xb0. A refused page selection can leave a write on page 1, with later successful readback selecting page 0.",
            "polls": "A ready bit on the 51st status read reissues the same operation. A ready bit on the 50th or 52nd status read does not reissue. 52 busy statuses fall through to the data/return path.",
        },
        "simulated_boundaries": [
            "Fallback constructor is entered at the 6c probe and stopped after the second address setter. DMI and earlier clock-device routing are verified separately in R5. Allocations, two parent constructor shells and physical probe replies are simulated.",
            "Fallback slot 0 runs through return, bounds error or missing EC RAM read. Both original clock setters execute with simulated clock helper results. Other VRM rows are fixed returns; reported first voltage/offset and load-line readers execute original functions, vector operations and SMBus helpers.",
            "When 6c is present, label_21 follows a different vrm1928 reader supplied the sentinel 73. Old-page rejection trials at 0x88/0xa0 use primary/secondary voltage controllers 0x84/0x90 so unrelated reads cannot change those load-line pages.",
            "EC RAM, allocation, memcpy, the C library log2 and stream output, Qt strings/widgets/modal and time are simulated. Missing EC reads hold at the EC RAM ABI in tr5_mb. The mb2 replay also runs the original EC port instructions over a simulated banked device.",
            "Each case starts with its recorded device pages. The read status/acceptance inputs are independent. No IRQ timing, process unwind or real board state is inferred.",
        ],
        "legacy_quirk": [FIXED_ADDRESS, PAIR_DISPLAY, OLD_PAGE_WRITE,
                         LOADLINE["QUIRK"], LOADLINE["APPLY"]["QUIRK"]],
        "cases": power, "indexed_traces": traces, "mb2_cases": second, "startup_cases": startup,
        "case_counts": {"fallback_panel_slots": len(power), "mb2_second_apply_slots": len(second)},
        "original_instruction_cases": len(power) + len(second),
        "supplemental_startup_cases": len(startup),
        "r7": "Trace the fallback 6c branch's vrm1928 second voltage/offset pair into its PCI/MMIO reader, and the 0x789 third controller on the same source before the label group publishes.",
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", required=True, type=Path)
    action = parser.add_mutually_exclusive_group()
    action.add_argument("--output", type=Path)
    action.add_argument("--check", type=Path)
    args = parser.parse_args()
    report = study(args.elf)
    blob = (json.dumps(report, indent=2, allow_nan=False) + "\n").encode()
    if args.output:
        args.output.write_bytes(blob)
    if args.check:
        check(hashlib.sha256(blob).digest(), hashlib.sha256(args.check.read_bytes()).digest(), str(args.check))
    counts = report["case_counts"]
    print(f"{counts['fallback_panel_slots']} original fallback refreshes, "
          f"{counts['mb2_second_apply_slots']} original mb2 clicks, SHA-256 {hashlib.sha256(blob).hexdigest()}")


if __name__ == "__main__":
    main()

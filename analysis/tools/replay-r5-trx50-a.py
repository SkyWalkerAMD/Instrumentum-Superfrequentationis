#!/usr/bin/env python3
"""Execute the two OCTool 1506 fallback Apply BCLK slots and their independent refresh slots."""
import argparse
from fractions import Fraction
import hashlib
import json
import math
from pathlib import Path
import runpy
import struct

from capstone import Cs, CS_ARCH_X86, CS_MODE_64
from unicorn import UC_HOOK_CODE
from unicorn import x86_const as x86


HERE = Path(__file__).resolve().parent
SHARED = runpy.run_path(str(HERE / "replay-board-w790.py"))
QT = runpy.run_path(str(HERE / "replay-tr5-qt-loadline-input.py"))
NUMBER = runpy.run_path(str(HERE / "replay-board-qt-number.py"))
MENU = runpy.run_path(str(HERE / "emulate-legacy-menu-routing.py"))
Image, Replay, u64 = (SHARED[name] for name in ("Image", "Replay", "u64"))
STACK, PANEL, UI, WIDGETS, QDATA, STOP = (SHARED[name] for name in
                                          ("STACK", "PANEL", "UI", "WIDGETS", "QDATA", "STOP"))
PE_BASE = 0x140000000
QMASK = (1 << 64) - 1
CONTROL = {WIDGETS + 0x30: "d1_5", WIDGETS + 8: "d1_6"}
PHASES = ("pre-fd1", "write-fd1", "write-fd0", "refresh-fd1", "refresh-fd0")
ELF_CODE = {
    "metacall": (0xa797a0, 0x5d), "apply": (0x9c6140, 0x278),
    "refresh_clocks": (0x9c63d0, 0xdf), "read1": (0x3a52b0, 0xc8), "read0": (0x3a51e0, 0xc8),
    "write1": (0x3a5a40, 0x323), "write0": (0x3a5d70, 0x323),
    "rs0": (0x225340, 0x3d), "rs1": (0x225380, 0x3d),
    "ws0": (0x2253c0, 0x56), "ws1": (0x225420, 0x56),
    "set_internal": (0x233030, 0x32), "disable_ssc": (0x232f60, 0x15),
    "load_enable": (0x233010, 0x1e), "override": (0x232f80, 0x8f), "lookup": (0x232290, 0x4e),
    "fch_field_write": (0x232310, 0x72), "fch_update": (0x2322e0, 0x2f),
}
PE_CODE = {
    "metacall": (0xd9db40, 0x47), "apply": (0xce09a0, 0x164),
    "refresh_clocks": (0xce1390, 0xa7), "read1": (0x28f060, 0xee), "read0": (0x28ee70, 0xee),
    "write1": (0x28f620, 0x243), "write0": (0x28f3d0, 0x243),
    "rs0": (0x4da20, 0x2a), "rs1": (0x4da50, 0x2a),
    "ws0": (0x56c50, 0x4b), "ws1": (0x56ca0, 0x4b), "set_internal": (0x240f30, 0x117),
    "fch_field_write": (0x1d9e40, 0xc5),
}
ELF_MOCKS = {
    0xddc6d0: "text", 0x14318f0: "double", 0x1431e90: "number", 0xddc840: "set_text",
    0x3a4770: "page", 0x3a4180: "read", 0x3a3e10: "block", 0x22a020: "vector",
    0x3ac6b0: "pci_write", 0x3ac770: "pci_read", 0x14c0a0: "delay",
    0x14a2a0: "release", 0x25d070: "local_ctor", 0x233140: "strap", 0x232130: "local_dtor",
    0x230ea0: "mmio_read", 0x230f20: "mmio_write",
}
PE_MOCKS = {
    0x28e4f0: "page", 0x28db10: "read", 0x28eb20: "block", 0x048430: "vector",
    0x069000: "pci_write", 0x068b00: "pci_read", 0x506d20: "delay", 0xe51c68: "release",
    0x1cb910: "local_ctor", 0x212840: "strap", 0x1d2630: "local_dtor",
    0xe52ba0: "pow2",
}
PE_IAT = {0xf89a98: "text", 0xf87678: "double", 0xf87a10: "qstr_dtor",
          0xf875f0: "number", 0xf89a90: "set_text"}
ELF_CONST = {0x168a048: 20, 0x1620a50: 8, 0x16239c4: 8, 0x1622448: 4, 0x1622478: 4,
             0x15cd140: 8, 0x1620f68: 8, 0x16208f0: 8}
PE_CONST = {a: 8 for a in (0xfc99d8, 0xfcb8e0, 0xf912a0, 0xf91340, 0xf91328, 0xf914b8)}
FCH_BASE = 0xfed80e00
FCH_INITIAL = {8: 0x11, 0x10: 0xa4a50f0f, 0x40: 0x1240}
QUIRKS = ["tr5_manual_clock_scratch_ignores_fd_refusal", "tr5_manual_internal_refresh_reads_external",
          "tr5_manual_fd1_read_uses_fd0_fraction", "tr5_manual_out_of_range_divider_abi_rounding",
          "tr5_manual_scratch_value_overwrites_tag"]


def check(actual, expected, context):
    if actual != expected:
        raise AssertionError((context, actual, expected))


def bits(value):
    return struct.unpack("<Q", struct.pack("<d", value))[0]


def double(value):
    return struct.unpack("<d", u64(value & QMASK))[0]


class QtDouble(QT["OriginalQt"]):
    """Use QString::toDouble(nullptr) from the pinned Linux application for both text boundaries."""

    def __call__(self, text):
        data = text.encode("utf-16-le")
        self.uc.mem_write(QT["STRING"], struct.pack("<iiQQ", -1, len(data) // 2, 0, 24) + data + bytes(2))
        self.uc.mem_write(QT["STACK"], u64(QT["STOP"]))
        for register, value in ((x86.UC_X86_REG_RSP, QT["STACK"]), (x86.UC_X86_REG_RDI, QT["DESCRIPTOR"]),
                                (x86.UC_X86_REG_RSI, 0)):
            self.uc.reg_write(register, value)
        self.uc.emu_start(0x14318f0, QT["STOP"], count=200000)
        check(self.uc.reg_read(x86.UC_X86_REG_RIP), QT["STOP"], "original Qt decimal conversion")
        return double(self.uc.reg_read(x86.UC_X86_REG_XMM0))


def clock_table(image, pe):
    # Constructor constants are arranged differently in the two binaries. Follow the
    # fourteen load instructions, preserving the order in which the constructor copies them.
    if pe:
        pcs = [PE_BASE + 0x1cb950 + 0x10 * i for i in range(14)]
    else:
        pcs = [0x25d0ce, 0x25d0fb, 0x25d119, 0x25d12c, 0x25d138, 0x25d144, 0x25d150,
               0x25d15c, 0x25d168, 0x25d177, 0x25d186, 0x25d195, 0x25d1a4, 0x25d1b3]
    table = bytearray()
    addresses = []
    base = PE_BASE if pe else 0
    for pc in pcs:
        ins = image.read(pc, 8)
        check(ins[:3], bytes.fromhex("660f6f"), f"BCLK table load {pc:#x}")
        addr = pc + 8 + struct.unpack_from("<i", ins, 4)[0]
        addresses.append(hex(addr - base))
        table.extend(image.read(addr, 16))
    check(list(struct.unpack("<56I", table)), [96 + (i ^ 4) for i in range(56)], "BCLK index order")
    return bytes(table), addresses


class ManualPanel:
    def __init__(self, image, pe, table, qt_parse, qt_fmt, config):
        self.machine = Replay()
        self.cpu = self.machine.cpu
        self.pe = pe
        self.base = PE_BASE if pe else 0
        self.config = config
        self.phase = ""
        self.readback = False
        self.waiting = None
        self.trace = []
        self.scratch = list(config.get("scratch", [0, 0]))
        self.fch = []
        self.mmio = dict(FCH_INITIAL)
        self.mmio_writes = []
        self.page = config.get("initial_page", 0)
        self.pages = []
        for integer1, integer0, fraction in ((20, 40, 0), (99, 49, 1 << 28), (25, 125, 0)):
            storage = bytearray(256)
            storage[0xf0], storage[0xe0] = integer1, integer0
            storage[0xe4:0xe8] = struct.pack("<I", fraction)
            self.pages.append(storage)
        self.edits = dict(zip(("d1_5", "d1_6"), config["edits"]))
        self.updates = []
        self.parse, self.format = qt_parse, qt_fmt
        self.code = PE_CODE if pe else ELF_CODE
        for rva, length in (*self.code.values(), *((PE_CONST if pe else ELF_CONST).items())):
            self.machine.put(self.base + rva, image.read(self.base + rva, length))
        self.mocks = {(self.base + rva): name for rva, name in (PE_MOCKS if pe else ELF_MOCKS).items()}
        if pe:
            for i, (iat, name) in enumerate(PE_IAT.items()):
                address = 0x60500000 + 16 * i
                self.machine.put(self.base + iat, u64(address))
                self.mocks[address] = name
            for i, name in enumerate(("mmio_read", "mmio_write")):
                address = 0x60500100 + 16 * i
                self.cpu.mem_write(PANEL + 0x68 + 0x58 + 8 * i, u64(address))
                self.mocks[address] = name
        for address in self.mocks:
            self.machine.hook(address, self.external)
        for name in ("read0", "read1", "write0", "write1"):
            pc = self.base + self.code[name][0]
            self.cpu.hook_add(UC_HOOK_CODE, self.enter_generator, name, begin=pc, end=pc)
        pc = self.base + self.code["fch_field_write"][0]
        self.cpu.hook_add(UC_HOOK_CODE, self.observe_fch, begin=pc, end=pc)
        self.cpu.mem_write(PANEL + (0x68 + 0x94 if pe else 0x58 + 0x3c), struct.pack("<I", FCH_BASE))
        self.cpu.mem_write(PANEL + (0x150 if pe else 0xf8), u64(UI))
        self.cpu.mem_write(PANEL + (0x64 if pe else 0x49), bytes([config.get("internal", False)]))
        for offset in (8, 0x30):
            self.cpu.mem_write(UI + offset, u64(WIDGETS + offset))
        vector = PANEL + (0x68 + 0x78 if pe else 0x58 + 0x20)
        self.cpu.mem_write(vector, u64(UI + 0x200) + u64(UI + 0x200 + len(table)))
        self.cpu.mem_write(UI + 0x200, table)
        self.pci_index = None
        self.qtext = {}

    def reg(self, name):
        return self.cpu.reg_read(getattr(x86, "UC_X86_REG_" + name))

    def qword(self, ptr):
        return struct.unpack("<Q", self.cpu.mem_read(ptr, 8))[0]

    def enter_generator(self, cpu, pc, size, name):
        if name.startswith("write"):
            self.phase = "write-fd" + name[-1]
        else:
            self.phase = ("refresh-fd" if self.readback else "pre-fd") + name[-1]

    def stop_at(self, where):
        if self.config.get("wait") != where:
            return False
        self.waiting = where
        self.cpu.emu_stop()
        return True

    def observe_fch(self, cpu, pc, size, unused):
        if self.pe:
            offset, value, low = (self.reg(r) for r in ("RDX", "R8", "R9"))
            high = self.qword(self.reg("RSP") + 0x28)
        else:
            offset, value, low, high = (self.reg(r) for r in ("RSI", "RDX", "RCX", "R8"))
        self.fch.append([offset & 0xffffffff, low & 255, high & 255, value & 0xffffffff])

    def external(self, cpu, pc, size, unused):
        name = self.mocks[pc]
        args = ("RCX", "RDX", "R8", "R9") if self.pe else ("RDI", "RSI", "RDX", "RCX")
        a, b, c, d = (self.reg(reg) for reg in args)
        if name == "text":
            widget, storage = (a, b) if self.pe else (b, a)
            control = CONTROL[widget]
            text = self.edits[control]
            self.trace.append(["text", control])
            self.cpu.mem_write(QDATA, struct.pack("<ii", -1, len(text.encode("utf-16-le")) // 2))
            self.cpu.mem_write(storage, u64(QDATA))
            self.qtext[storage] = text
            cpu.reg_write(x86.UC_X86_REG_RAX, storage)
        elif name == "double":
            check(b, 0, "QString::toDouble ok pointer")
            cpu.reg_write(x86.UC_X86_REG_XMM0, bits(self.parse(self.qtext[a])))
        elif name == "number":
            fmt, precision = (c & 255, d) if self.pe else (b, c)
            check((fmt, precision), (ord("g"), 6), "clock display format")
            value = double(self.reg("XMM1" if self.pe else "XMM0"))
            self.qtext[a] = self.format(value)
            self.cpu.mem_write(a, u64(QDATA))
            cpu.reg_write(x86.UC_X86_REG_RAX, a)
        elif name == "set_text":
            self.edits[CONTROL[a]] = self.qtext[b]
            self.updates.append([CONTROL[a], self.qtext[b]])
        elif name == "page":
            check((a & 255, b & 255, c & 255), (0xd2, 0xfd, 1), "external selector")
            if self.stop_at(self.phase + "/select"):
                return
            accepted = self.phase + "/select" not in self.config.get("refused", [])
            self.trace.append(["select", self.phase, self.page, accepted])
            if accepted:
                self.page = 1
        elif name == "read":
            check(a & 255, 0xd2, "reader address")
            reg = b & 255
            if self.stop_at(f"{self.phase}/{reg:02x}"):
                return
            value = self.pages[self.page][reg]
            self.trace.append(["read", self.phase, self.page, reg, value])
            cpu.reg_write(x86.UC_X86_REG_EAX, value)
        elif name == "vector":
            check((self.qword(a), b), (0, 0), "first byte of std::vector")
            data = QDATA + 0x100
            self.cpu.mem_write(data, bytes(self.cpu.mem_read(c, 1)))
            self.cpu.mem_write(a, struct.pack("<QQQ", data, data + 1, data + 8))
        elif name == "block":
            first, last = self.qword(c), self.qword(c + 8)
            reg = b & 255
            check((a & 255, reg, d & 255, last - first),
                  (0xd2, 0xf0 if self.phase == "write-fd1" else 0xe0, 8, 8), "block address and length")
            if self.stop_at(self.phase + "/block"):
                return
            payload = bytes(self.cpu.mem_read(first, 8))
            accepted = self.phase + "/block" not in self.config.get("refused", [])
            self.trace.append(["block", self.phase, self.page, payload.hex(), accepted])
            if accepted:
                self.pages[self.page][reg:reg + 8] = payload
        elif name in ("pci_read", "pci_write"):
            # Both binaries use the Microsoft ABI at the PCI accessor.
            device, offset = self.reg("RCX") & 0xffffffff, self.reg("RDX") & 255
            check(device, 0, "scratch PCI device")
            value = self.reg("R8") & 0xffffffff
            if name == "pci_write" and offset == 0xf8:
                check(value in (0x13b00068, 0x13b0006c), True, "scratch index")
                self.pci_index = (value - 0x13b00068) // 4
            else:
                check(offset, 0xfc, "scratch data register")
                if name == "pci_read":
                    value = self.scratch[self.pci_index]
                    cpu.reg_write(x86.UC_X86_REG_EAX, value)
                else:
                    self.scratch[self.pci_index] = value
                self.trace.append([name, self.pci_index, value])
        elif name == "delay":
            check(a & 0xffffffff, 20000, "synthetic scratch wait in microseconds")
        elif name == "strap":
            cpu.reg_write(x86.UC_X86_REG_EAX, self.config.get("strap", 0))
        elif name in ("mmio_read", "mmio_write"):
            offset = a - FCH_BASE if self.pe else b
            check(offset in FCH_INITIAL, True, "internal generator register")
            if name == "mmio_write":
                value = (b if self.pe else c) & 0xffffffff
                accepted = len(self.mmio_writes) not in self.config.get("refused_mmio_writes", ())
                self.mmio_writes.append([offset, value, accepted])
                if accepted:
                    self.mmio[offset] = value
            elif self.pe:
                self.cpu.mem_write(b, u64(self.mmio[offset]))
            else:
                cpu.reg_write(x86.UC_X86_REG_EAX, self.mmio[offset])
        elif name == "pow2":
            check([double(self.reg("XMM0")), double(self.reg("XMM1"))], [2.0, 28.0], "Windows pow")
            cpu.reg_write(x86.UC_X86_REG_XMM0, bits(2.0 ** 28))
        elif name not in ("release", "local_ctor", "local_dtor", "qstr_dtor"):
            raise AssertionError(name)

    def invoke(self, slot):
        # Invoke through Qt metadata on both platforms. Slot 3 must return on its own.
        # For independently triggered slot 0 the clock prefixes end at the first VRM read.
        self.readback = slot == 0
        registers = ("RCX", "RDX", "R8") if self.pe else ("RDI", "RSI", "RDX")
        for reg, value in zip(registers, (PANEL, 0, slot)):
            self.cpu.reg_write(getattr(x86, "UC_X86_REG_" + reg), value)
        self.cpu.reg_write(x86.UC_X86_REG_RSP, STACK + 0xfc8)
        self.cpu.reg_write(x86.UC_X86_REG_FPCW, 0x37f)
        self.cpu.mem_write(STACK + 0xfc8, u64(STOP))
        boundary = self.base + sum(self.code["refresh_clocks"]) if self.readback else STOP
        self.cpu.emu_start(self.base + self.code["metacall"][0], boundary, count=6000)
        if self.waiting is None:
            check(self.reg("RIP"), boundary, "native Qt slot completion")


def cvtt(value, width):
    indefinite = -(1 << (width - 1))
    if not math.isfinite(value):
        return indefinite
    whole = int(value)
    return whole if indefinite <= whole < -indefinite else indefinite


def packet(value, pe):
    if value == 0 or not math.isfinite(value):
        return bytes(8)
    q = 10000.0 / value
    if not math.isfinite(q):
        return bytes(8)
    whole = cvtt(q, 32)
    # legacy_quirk tr5_manual_out_of_range_divider_abi_rounding
    # Up to the 64-bit conversion boundary the x87 significand retains the low packet
    # bits. SSE2 rounds q - INT_MIN to binary64 before multiplying by the power of two.
    raw = (q - whole if pe else Fraction.from_float(q) - whole) * (1 << 28)
    frac = int(raw) if -(1 << 63) <= raw < (1 << 64) else 0
    return bytes((whole & 255, 0, 0, 0)) + struct.pack("<I", frac & 0xffffffff)


def cases():
    entries = []

    def add(label, fd1="125", fd0="160", **fields):
        entries.append(dict(name=label, edits=[fd1, fd0], **fields))

    for mask in range(4):
        refused = [x + "/block" for i, x in enumerate(PHASES[1:3]) if mask & (1 << i)]
        add(f"independent device acceptance {mask}", refused=refused,
            scratch=[0x4d430001, 0x42430002], strap=1)
    for mask in range(8):
        for strap in (0, 1):
            scratch = [0x4d4300a7 if mask & 1 else 0x4d4200a7, 0x424300b8 if mask & 2 else 0x424200b8]
            add(f"scratch signature matrix {mask} strap {strap}", fd0="160" if mask & 4 else "",
                scratch=scratch, strap=strap)
    for mask in (0, 1, 3, 7, 15, 23, 24, 31):
        add(f"selector refusal mask {mask}", initial_page=2,
            refused=[v + "/select" for i, v in enumerate(PHASES) if mask & (1 << i)])
    for text1, text0 in [("", ""), ("bad", " "), ("  125.5 ", "1.5625e2"), ("-125", "125.25"),
                         ("125.25", ""), ("640", "32"), ("96.0625", "151.9375"), ("100", "-0"),
                         (" 12 5", "100,5"), ("inf", "nan"), ("100.25", "100.75")]:
        add("Qt decimal / generator packet", text1, text0)
    for text in ("95.875", "96", "99.0625", "100", "101.8125", "125.99", "151", "152.5", "-2.5", "bad"):
        add("D2 absent / internal lookup", text, "ignored", internal=True)
    for bits_refused in (0x01, 0x04, 0x10, 0x40, 0x55, 0xaa, 0xff):
        add(f"internal MMIO refusal mask {bits_refused:02x}", "125.75", "unused", internal=True,
            refused_mmio_writes=[i for i in range(8) if bits_refused & (1 << i)])
    for wait in ("pre-fd1/select", "pre-fd1/e4", "write-fd1/select", "write-fd1/block",
                 "write-fd0/select", "write-fd0/block", "refresh-fd1/e5", "refresh-fd0/e0"):
        add("capture ends at simulated EC boundary", wait=wait, scratch=[0x4d4300aa, 0x424300bb], strap=1)
    add("internal write followed by hidden CLK0 read wait", "125.5", "edited hidden", internal=True,
        wait="refresh-fd0/e0")
    return entries


def execute(image, pe, table, parse, fmt, config):
    panel = ManualPanel(image, pe, table, parse, fmt, config)
    panel.invoke(3)
    check(list(panel.edits.values()), config["edits"], "Apply cannot publish a readback")
    check(panel.updates, [], "no Qt text setter in Apply")
    apply_trace = list(panel.trace)
    blocks = [event for event in apply_trace if event[0] == "block"]
    writes = [event[1:] for event in apply_trace if event[0] == "pci_write"]
    external = not config.get("internal")
    first, second = config["edits"]
    if external:
        for _, phase, _, payload, _ in blocks:
            check(payload, packet(parse(first if phase == "write-fd1" else second), pe).hex(), phase)
        if panel.waiting is None:
            check([x[1] for x in blocks], ["write-fd1", "write-fd0"] if second else ["write-fd1"], "payload order")
            native_reads = [event[3] for event in apply_trace if event[0] == "read"]
            check(native_reads, [0xe7, 0xe6, 0xe5, 0xe4, 0xf0], "unused pre-read and no implicit post-read")
            s0, s1 = config.get("scratch", [0, 0])
            expected = []
            for slot, gate, value in ((0, s0 >> 16 == 0x4d43, first),
                                      (1, s0 >> 16 == 0x4d43 and config.get("strap", 0) != 1, first),
                                      (1, bool(second) and s1 >> 16 == 0x4243 and config.get("strap", 0) == 1, second)):
                if gate:
                    marker = (0x4d430000, 0x42430000)[slot]
                    # legacy_quirk tr5_manual_scratch_value_overwrites_tag
                    expected.append([slot, (marker | cvtt(parse(value) * 100, 64)) & 0xffffffff])
            # legacy_quirk tr5_manual_clock_scratch_ignores_fd_refusal
            check(writes, expected, "scratch writes are independent of SMBus acceptance")
        check(panel.fch, [], "external path must skip the internal clock")
    else:
        value = parse(first)
        whole = cvtt(value, 32)
        idx = (min(max(whole, 96), 151) - 96) ^ 4
        frac = value - whole
        field = cvtt(frac * 16, 32) & 0xffffffff if frac > 0 else 0
        check(panel.fch, [[8, 0, 0, 0], [64, 25, 25, 1], [16, 4, 12, idx],
                          [16, 25, 28, field]], "FCH internal writes")
        check(apply_trace, [["text", "d1_5"]], "internal route reads only CLK1 text")
        registers = dict(FCH_INITIAL)
        expected_writes = []
        for field in panel.fch:
            for offset, low, high, raw in (field, [0x40, 30, 30, 1]):
                mask = ((1 << (high - low + 1)) - 1) << low
                value = registers[offset] & ~mask | (raw << low) & mask
                accepted = len(expected_writes) not in config.get("refused_mmio_writes", ())
                expected_writes.append([offset, value, accepted])
                if accepted:
                    registers[offset] = value
        check(panel.mmio_writes, expected_writes, "update bit 30 request after each field")
        check(panel.mmio, registers, "persistent FCH registers after independent refusals")
    panel.trace.clear()
    if not panel.waiting:
        # legacy_quirk tr5_manual_internal_refresh_reads_external
        panel.invoke(0)
    check(panel.waiting, config.get("wait"), "capture end")
    reads = [event for event in panel.trace if event[0] == "read"]
    for control, text in panel.updates:
        phase = "refresh-fd1" if control == "d1_5" else "refresh-fd0"
        samples = [e[3:] for e in reads if e[1] == phase]
        # legacy_quirk tr5_manual_fd1_read_uses_fd0_fraction
        check([r for r, _ in samples], [0xe7, 0xe6, 0xe5, 0xe4, 0xf0 if phase == "refresh-fd1" else 0xe0],
              "readback samples")
        scaled = samples[-1][1] + int.from_bytes(bytes(v for _, v in samples[:4]), "big") / (1 << 28)
        check(text, fmt(10000.0 / scaled if scaled else math.inf), "published Qt text")
    if not panel.waiting:
        check([c for c, _ in panel.updates], ["d1_5", "d1_6"], "two independent text setters")
    elif panel.waiting.startswith("refresh-fd0/"):
        check([c for c, _ in panel.updates], ["d1_5"], "previous hidden or visible CLK0 retained")
    else:
        check(panel.updates, [], "a wait prevented refresh publication")
    answer = {"apply_requests": blocks, "scratch_writes": writes, "scratch_after": panel.scratch,
            "fch_bit_field_requests": panel.fch, "apply_kept_typed_text": True,
            "later_refresh_updates": panel.updates, "later_display": list(panel.edits.values()),
            "wait": panel.waiting, "final_page": panel.page,
            "page_selects": [e[1:] for e in apply_trace + panel.trace if e[0] == "select"]}
    if panel.fch:
        answer["fch_register_writes"] = panel.mmio_writes
        answer["fch_registers_after"] = {hex(k): v for k, v in panel.mmio.items()}
    return answer


def constructor_modes(image, pe):
    base = PE_BASE if pe else 0
    if pe:
        ctor, size, init, start, end = 0xce0000, 0x2bb, 0xce0052, 0xce00ad, 0xce00e9
        probe, step, hide = 0x28edd0, 0x28f390, 0x60500200
    else:
        ctor, size, init, start, end = 0x9c7100, 0x351, 0x9c7133, 0x9c71c0, 0x9c71d7
        probe, step, hide = 0x3a3cb0, 0x3a50a0, 0xd2b8d0
    out = []
    for present in (False, True):
        m = Replay()
        m.put(base + ctor, image.read(base + ctor, size))
        log = []
        arg1, arg2 = (x86.UC_X86_REG_RCX, x86.UC_X86_REG_RDX) if pe else (x86.UC_X86_REG_RDI, x86.UC_X86_REG_RSI)

        def on_probe(cpu, pc, length, unused):
            check(cpu.reg_read(arg1) & 255, 0xd2, "D2 probe first")
            log.append("probe D2")
            cpu.reg_write(x86.UC_X86_REG_EAX, int(present))

        def on_hide(cpu, pc, length, unused):
            widget = cpu.reg_read(arg1) - WIDGETS
            check(cpu.reg_read(arg2) & 255, 1, "setHidden(true)")
            log.append({0x10: "hide label_45", 8: "hide d1_6"}[widget])

        m.hook(base + probe, on_probe)
        m.hook(base + step, lambda *_: log.append("step size"))
        m.hook(hide, on_hide)
        if pe:
            m.put(base + 0xf89990, u64(hide))
        mode_addr = PANEL + (0x64 if pe else 0x49)
        m.cpu.mem_write(mode_addr, bytes([0x7f]))
        m.cpu.mem_write(PANEL + (0x150 if pe else 0xf8), u64(UI))
        for offset in (8, 0x10):
            m.cpu.mem_write(UI + offset, u64(WIDGETS + offset))
        m.cpu.reg_write(x86.UC_X86_REG_RDI if pe else x86.UC_X86_REG_RBP, PANEL)
        m.run(base + init, base + init + 4)
        check(bytes(m.cpu.mem_read(mode_addr, 1)), bytes([0]), "constructor initializes external mode")
        m.run(base + start, base + end)
        mode = m.cpu.mem_read(mode_addr, 1)[0]
        check(mode, int(not present), "D2 probe chooses clock mode")
        check(log, ["probe D2", "step size"] if present else ["probe D2", "hide label_45", "hide d1_6"],
              "constructor clock controls before 6C probe")
        out.append({"D2_probe": present, "mode": mode, "calls": log})
    return out


def menu_cases(image):
    fixture = MENU["load_fixture"]()
    for fn in fixture["functions"]:
        check(image.read(fn["address"], fn["size"]), bytes.fromhex(fn["code_hex"]), fn["symbol"])
    rows = []
    for dmi, vendor, bdf, shimada, expected in [
        ("Pro WS TRX50-SAGE WIFI", 0x1022, 0, True, "tr5_mb2"),
        ("WRX90E/TRX50", 0x1002, 0x100, True, "tr5_mb2"),
        ("Pro WS trx50-SAGE WIFI", 0x1022, 0, False, "tr5_mb"),
        ("TrX50", 0x1002, -1, True, "tr5_mb"),
        ("TRX 50", 0x1022, -1, False, "am5_mb3"),
        ("Pro WS TRX50-SAGE WIFI", 0x8086, 0x100, True, None),
    ]:
        inputs = dict(board=dmi, vendor=vendor, tr5_bdf=bdf, shimada=shimada)
        m = MENU["MenuMachine"](fixture, inputs)
        result = m.run(MENU["AMD"])
        check(result["outcome"], "returned", "original AMD board menu returned")
        opened = [p["panel"] for p in m.panels]
        check(opened[0] if opened else None, expected, "DMI/PCI/flag routing")
        rows.append({"inputs": inputs, "opened": opened, "manual_button_reachable": "tr5_mb" in opened})
    return rows


def windows_menu(image):
    # The PE's second PCI predicate reads the root device. It does not implement
    # the Linux menu's FindPciDeviceById2 search elsewhere on the PCI bus.
    specs = [
        ("Pro WS TRX50-SAGE WIFI", 0x1022, 0, 0, "tr5_mb2"),
        ("prefix-WRX90E", 0x1002, 0, 0xffffffff, "tr5_mb2"),
        ("fakeTxxxTRX50", 0x1022, 0x14a4, 0, "tr5_mb2"),
        ("WRX90E+TRX50", 0x1022, 0x14a4, 1, "tr5_mb2"),
        ("Pro WS trx50-SAGE WIFI", 0x1022, 0x14a4, 0, "tr5_mb"),
        ("TrX50", 0x1022, 0x14a3, 0, "other AM5"),
        ("TrX50", 0x1002, 0x14a4, 0, "other AM5"),
        ("TrX50", 0x1002, 0x14a4, 0x100, "tr5_mb"),
        ("", 0x1022, 0, 1, "tr5_mb"),
        ("TRX50", 0x8086, 0x14a4, 1, "unsupported"),
    ]
    base = PE_BASE
    flag_branch = base + 0xbdc60f
    cmp = image.read(flag_branch, 7)
    check(cmp[:2], bytes.fromhex("833d"), "raw menu dword")
    flag_address = flag_branch + 7 + struct.unpack_from("<i", cmp, 2)[0]
    rows = []
    for board, vendor, device, flag, want in specs:
        m = Replay()
        for address, size in ((0xbdc3f0, 0x441), (0x4d8d40, 0x22), (0x60270, 0x42),
                              (0x4520ab8, 8), (0x10777dc, 14)):
            m.put(base + address, image.read(base + address, size))
        m.put(flag_address, struct.pack("<I", flag))
        seen, at, reads = [], [], []

        def leave(label):
            def callback(cpu, pc, length, unused):
                seen.append(label)
                at.append(hex(pc - base))
                cpu.reg_write(x86.UC_X86_REG_RIP, STOP)
            return callback

        def pci(cpu, pc, length, unused):
            check(cpu.reg_read(x86.UC_X86_REG_RCX), 0, "Windows menu BDF")
            offset = cpu.reg_read(x86.UC_X86_REG_RDX) & 255
            reads.append(offset)
            cpu.reg_write(x86.UC_X86_REG_EAX, {0: vendor, 2: device}[offset])

        def get_product(cpu, pc, length, unused):
            obj = cpu.reg_read(x86.UC_X86_REG_RCX)
            data = board.encode("ascii")
            heap_string = len(data) >= 16
            if heap_string:
                cpu.mem_write(obj, u64(QDATA))
            cpu.mem_write(QDATA if heap_string else obj, data + bytes(1))
            cpu.mem_write(obj + 16, u64(len(data)) + u64(len(data) if heap_string else 15))
            cpu.reg_write(x86.UC_X86_REG_RAX, obj)

        def memchr(cpu, pc, length, unused):
            ptr = cpu.reg_read(x86.UC_X86_REG_RCX)
            size = cpu.reg_read(x86.UC_X86_REG_R8)
            check(size <= len(board), True, "bounded MSVC string search")
            byte = cpu.reg_read(x86.UC_X86_REG_RDX) & 255
            index = bytes(cpu.mem_read(ptr, size)).find(bytes([byte]))
            cpu.reg_write(x86.UC_X86_REG_RAX, ptr + index if index >= 0 else 0)

        m.hook(base + 0x068d10, pci)
        m.hook(base + 0x28d440, get_product)
        m.hook(base + 0xe52b64, memchr)
        m.hook(base + 0x506d20, lambda cpu, *_: check(cpu.reg_read(x86.UC_X86_REG_RCX), 1000, "probe delay"))
        m.hook(base + 0xe51c2c, lambda cpu, *_: cpu.reg_write(x86.UC_X86_REG_RAX, PANEL))
        for addr, label in ((0xce0000, "tr5_mb"), (0xce5520, "tr5_mb2"),
                            (0x434640, "other AM5"), (0xbdc42e, "unsupported")):
            m.hook(base + addr, leave(label))
        m.run(base + 0xbdc3f0)
        check(seen, [want], "first PE board constructor or non-TR5 branch")
        expected_reads = [0] if want in ("unsupported", "tr5_mb2") else ([0, 0, 2] if vendor == 0x1022 else [0, 0])
        check(reads, expected_reads, "root PCI access order")
        rows.append({"dmi": board, "root_vendor": hex(vendor), "root_device": hex(device),
                     "raw_global_dword": flag, "first_branch": seen[0], "entry_rva": at[0], "pci_offsets": reads})
    return {"global_rva": hex(flag_address - base), "cases": rows}


def numeric_extremes(elf, win, tables, parse, fmt):
    inputs = ("1e-20", "-1e-20", "1e200", "-1e200", "inf", "-inf", "nan", "-0", "1e309", "4.9e-324",
              "4.656612873077392578125e-6", "4.656612874e-6", "6.25e-7", "2622.5", "-125.5")
    rows = []
    for text in inputs:
        for internal in (False, True):
            config = dict(edits=[text, text], internal=internal, strap=1, scratch=[0x4d430001, 0x42430002])
            results = []
            for img, pe, table in ((elf, False, tables[0]), (win, True, tables[1])):
                result = execute(img, pe, table[0], parse, fmt, config)
                results.append({"packets": [e[3] for e in result["apply_requests"]],
                                "scratch": list(map(hex, result["scratch_after"])),
                                "display": result["later_display"], "fch_fields": result["fch_bit_field_requests"]})
            if text == "6.25e-7" and not internal:
                check([r["packets"] for r in results], [["0000000000feffff"] * 2, ["0000000000000000"] * 2],
                      "out-of-range q subtraction distinguishes x87 and SSE2")
            if text == "2622.5" and not internal:
                for result in results:
                    check(result["scratch"], ["0x4d47006a", "0x4247006a"], "both signature gates are now false")
            rows.append({"edit1_and_edit0": text, "internal": internal, "linux": results[0], "windows": results[1]})
    return rows


def evidence(image, pe, data):
    base = PE_BASE if pe else 0
    code = dict(PE_CODE if pe else ELF_CODE)
    code.update({"lookup_initializer": (0x1cb950, 0x141), "constructor": (0xce0000, 0x2bb),
                 "board_menu": (0xbdc3f0, 0x441), "root_vendor": (0x4d8d40, 0x22),
                 "root_device": (0x60270, 0x42)} if pe else {
        "lookup_initializer": (0x25d0ce, 0xf4), "constructor": (0x9c7100, 0x351),
        "board_menu": (0x8ee5f0, 0x414), "QString_toDouble": (0x14318f0, 0x4b)})
    anchors = ([0xbdc421, 0xbdc515, 0xbdc5b2, 0xbdc602, 0xbdc60f, 0xbdc660, 0xbdc6a6, 0x60278,
                0x60295, 0x6029f, 0xd9db72, 0xd9db81, 0xce0052, 0xce00af, 0xce00b6, 0xce00b8, 0xce00bf, 0xce00d0,
                0xce00e3, 0xce02a7, 0xce09ed, 0xce09fa, 0xce0a04, 0xce0a0c, 0xce0a35,
                0xce0a40, 0xce0a4d, 0xce0a81, 0xce0abc, 0xce0acb, 0xce0ada, 0xce13af, 0xce13df,
                0xce13f3, 0xce1423, 0x28f64d, 0x28f80e, 0x240f8d, 0x240fe7, 0x241027,
                0x56c86, 0x56cd6, 0x1d9eb7, 0x1d9ed6, 0x1d9ee5] if pe else [
                    0x8ee65e, 0x8ee71b, 0x9c7133, 0x9c71c5, 0x9c71cc, 0x9c73a7, 0x9c73b4, 0x9c73c9,
                    0x9c1be1, 0x9c1f00, 0x9c20be, 0x9c0774, 0xa797c8, 0xa797e8, 0x9c6186, 0x9c61b3,
                    0x9c61e8, 0x9c61f0, 0x9c61fa, 0x9c621e, 0x9c6345, 0x9c6359, 0x9c626d, 0x9c62b9,
                    0x9c62c6, 0x9c6385, 0x9c6403, 0x9c642b, 0x9c6459, 0x9c6481, 0x3a5c10,
                    0x225404, 0x225464, 0x2322a3, 0x2322ad, 0x233042, 0x23304a, 0x23305d, 0x232fd2,
                    0x232336, 0x23236d, 0x23237d, 0x2322f4, 0x232304])
    cs = Cs(CS_ARCH_X86, CS_MODE_64)
    sites = {}
    for rva in anchors:
        ins = next(cs.disasm(image.read(base + rva, 16), base + rva, count=1))
        sites[hex(rva)] = {"bytes": ins.bytes.hex(), "instruction": f"{ins.mnemonic} {ins.op_str}"}
    meta_rva = 0x4517680 if pe else 0x168a200
    names = ["tr5_mb", "refresh", "", "on_pushButton_clicked", "on_pushButton_2_clicked",
             "on_pushButton_7_clicked", "closeEvent", "QCloseEvent*"]
    names_raw = b"\0".join(s.encode("ascii") for s in names) + b"\0"
    check(image.read(base + meta_rva, len(names_raw)), names_raw, "Qt class and slot names")
    return {"module": "OCPak_1506/Tool.exe" if pe else "OCPak_1506/octool-linux/octool",
            "sha256": hashlib.sha256(image.data).hexdigest(), "image_base": hex(base),
            "function_windows": {name: {"rva": hex(rva), "size": size,
                                        "sha256": hashlib.sha256(image.read(base + rva, size)).hexdigest()}
                                 for name, (rva, size) in code.items()},
            "instruction_anchors": sites, "clock_lookup_data_rvas_in_copy_order": data,
            "qt_method_names": names, "qt_strings_rva": hex(meta_rva),
            "meta_dispatch": {"0": "refresh", "3": "on_pushButton_7_clicked"}}


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--elf", type=Path, required=True)
    p.add_argument("--pe", type=Path, required=True)
    p.add_argument("--output", type=Path)
    p.add_argument("--check", type=Path)
    args = p.parse_args()
    elf = Image(args.elf, SHARED["ELF_SHA"])
    win = Image(args.pe, SHARED["PE_SHA"])
    parse, fmt = QtDouble(args.elf), NUMBER["QtGeneralNumber"](args.elf)
    tables = [clock_table(image, pe) for image, pe in ((elf, False), (win, True))]
    rows = []
    for config in cases():
        results = [execute(image, pe, table[0], parse, fmt, config)
                   for image, pe, table in ((elf, False, tables[0]), (win, True, tables[1]))]
        check(results[0], results[1], config)
        rows.append({"capture": config, "both_native_results": results[0]})
    routed = menu_cases(elf)
    win_menu = windows_menu(win)
    extreme_rows = numeric_extremes(elf, win, tables, parse, fmt)
    ctor = constructor_modes(elf, False)
    check(ctor, constructor_modes(win, True), "both fallback constructor branches")
    report = {"schema": 1, "platform": "TRX50", "track": "A", "hardware_accessed": False, "sources": {
        "linux": evidence(elf, False, tables[0][1]), "windows": evidence(win, True, tables[1][1])},
        "simulated_boundaries": "Original Qt method 3 runs until return or a specified generator boundary. "
        "A separate invocation of method 0 runs through the first two QLineEdit setters, before unrelated VRM rows. "
        "Qt widget IO, low-level SMBus, PCI scratch, local helper construction, the captured strap bit, FCH register "
        "reads/writes, Windows pow(2,28), memory allocation and delays are intercepted. The field read/modify/write "
        "and its following configuration update request execute original instructions. The Linux binary's real QString "
        "toDouble(nullptr) and number(g,6) supply text conversion for both ABIs. The device model stores an accepted "
        "eight-byte block at consecutive addresses of its actual selected page. No physical board, bus or driver.",
        "panel_boundary": "These slots belong to tr5_mb. Uppercase TRX50 / WRX90E DMI takes tr5_mb2 in both "
        "menus. Windows tr5_mb2 also has a separate Apply BCLK slot. With no case-sensitive match Linux uses "
        "FindPciDeviceById2 or the Shimada flag; Windows checks 1022:14a4 at BDF zero or the raw global dword. "
        "The PE menu runs from entry to its first constructor, unsupported message branch, or other-AM5 predicate.",
        "initial_FCH": {hex(k): v for k, v in FCH_INITIAL.items()}, "constructor_cases_both": ctor,
        "menu_cases": routed, "windows_menu": win_menu, "cases": rows, "extreme_input_cases": extreme_rows,
        "legacy_quirk": QUIRKS,
        "case_counts": {"linux_manual": len(rows), "windows_manual": len(rows), "linux_menu": len(routed),
                        "windows_menu": len(win_menu["cases"]), "linux_ctor": len(ctor), "windows_ctor": len(ctor),
                        "linux_extreme": len(extreme_rows), "windows_extreme": len(extreme_rows)},
        "original_instruction_cases": 2 * (len(rows) + len(ctor) + len(extreme_rows)) + len(routed) + len(win_menu["cases"]),
        "r6": "Follow the fallback tr5_mb refresh past the first two clock setters to its first supply read, "
        "including the branch selecting between the two controller families. The generator readback and simulated "
        "FCH update request do not establish that a physical clock changed."}
    output = (json.dumps(report, indent=2, allow_nan=False) + "\n").encode()
    if args.check:
        check(json.loads(output), json.loads(args.check.read_bytes()), "archived evidence")
    if args.output:
        args.output.write_bytes(output)
    print(f"{report['original_instruction_cases']} original TR5 fallback and menu scenarios passed")


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Replay the TR5 MB2 Windows clock slot and the Linux/Windows Enable write gates offline."""

import argparse
import hashlib
import json
from pathlib import Path
import runpy
import struct

from capstone import Cs, CS_ARCH_X86, CS_MODE_64
from unicorn import UC_HOOK_CODE, UC_HOOK_INSN
from unicorn import x86_const as x86


BASE = runpy.run_path(str(Path(__file__).with_name("replay-board-w790.py")))
Image, Replay, require, u64 = (BASE[name] for name in ("Image", "Replay", "require", "u64"))
PANEL, UI, WIDGETS, QDATA, STACK, STOP = (BASE[name] for name in ("PANEL", "UI", "WIDGETS", "QDATA", "STACK", "STOP"))
PE = 0x140000000
PE_SLOT = 0xce5a30
PE_META = 0xd9dcc0
LINUX_META = 0xa79950
QUIRK_WAIT = "tr5_enable_input_buffer_wait_has_no_deadline"
QUIRK_BLANK = "tr5_windows_clock_button_blank_clk1_reaches_setter"
INITIAL = {0x5c: 0xa7, 0x58: 0x42, 0x5d: 0xf3, 0x59: 0x67}


def evidence(image, base, functions, anchors):
    decoder = Cs(CS_ARCH_X86, CS_MODE_64)
    body = []
    for name, addr, size in functions:
        data = image.read(base + addr, size)
        body.append({"function": name, "rva": hex(addr), "size": size,
                     "sha256": hashlib.sha256(data).hexdigest()})
    instructions = []
    for addr in anchors:
        op = next(decoder.disasm(image.read(base + addr, 15), addr, count=1))
        instructions.append({"rva": hex(addr), "bytes": op.bytes.hex(),
                             "instruction": (op.mnemonic + " " + op.op_str).strip()})
    return {"functions": body, "instructions": instructions}


def map_original(machine, image, address, size):
    machine.put(address, image.read(address, size))


def imported(machine, offset, name, callbacks):
    address = BASE["TLS"] + 0x100 + len(callbacks) * 8
    machine.put(PE + offset, u64(address))
    callbacks.append(name)
    return address


def get(uc, register):
    return uc.reg_read(getattr(x86, "UC_X86_REG_" + register.upper()))


def set_reg(uc, register, value):
    uc.reg_write(getattr(x86, "UC_X86_REG_" + register.upper()), value)


def double_bits(value):
    return struct.unpack("<Q", struct.pack("<d", value))[0]


def read_double(uc, register):
    return struct.unpack("<d", u64(get(uc, register) & 0xffffffffffffffff))[0]


def window_rows(image, checked, reg, gate, busy, rejected, windows, missing_status=False):
    """Execute the original Enable tail and complete banked writer. The preceding four reads are fixtures."""
    machine = Replay()
    cpu = machine.cpu
    values, reads, writes, payloads, seen_notice = dict(INITIAL), [], [], [], []
    active = None
    gate_polls = 0
    stopped = False
    checks = []
    callbacks = []
    sp = STACK + 0x800
    set_reg(cpu, "rsp", sp)
    set_reg(cpu, "rbp", STACK + 0x900 if windows else PANEL)
    machine.put(PANEL + (0x190 if windows else 0xf0), u64(UI))
    machine.put(UI + 0x158, u64(WIDGETS))

    def read_register(uc, *_):
        port = get(uc, "dl" if windows else "sil")
        require(get(uc, "r8b" if windows else "dl") == 2, "unexpected Enable read bank")
        reads.append(port)
        set_reg(uc, "eax", INITIAL[port])

    def check(uc, *_):
        require(get(uc, "rcx" if windows else "rdi") == WIDGETS, "wrong checkbox")
        checks.append(checked)
        set_reg(uc, "eax", int(checked))

    def begin(uc, *_):
        nonlocal active
        register = get(uc, "dl" if windows else "sil")
        bank = get(uc, "r8b" if windows else "dl")
        value = get(uc, "r9b" if windows else "cl")
        require(bank == 2, "unexpected write bank")
        active = [register, value, []]
        writes.append(active)

    def poll():
        nonlocal gate_polls, stopped
        require(active is not None, "input-buffer poll before write")
        if active[0] != reg or len(active[2]) != gate:
            return 0xfd  # bit 0 and all high bits set, input buffer ready.
        gate_polls += 1
        if busy is None or gate_polls <= busy:
            if busy is None and gate_polls == 8:
                stopped = True
                cpu.emu_stop()
            return 0xff
        return 0xfd

    def output(port, value):
        require(active is not None, "port write outside the banked writer")
        register, expected, ports = active
        sequence = [(0x66, 0x81), (0x62, 0xff), (0x62, 2), (0x66, 0x81), (0x62, register), (0x62, expected)]
        require((port, value) == sequence[len(ports)], "unexpected original port output")
        ports.append([port, value])
        if len(ports) == 6:
            accepted = register not in rejected
            payloads.append([register, value, accepted])
            if accepted:
                values[register] = value

    if windows:
        start, end = PE + 0xce661a, PE + 0xce674a
        map_original(machine, image, start, end - start + 5)
        write = PE + 0x4d75e0
        map_original(machine, image, write, 0x1b6)
        set_reg(cpu, "rdi", PANEL)
        set_reg(cpu, "rsi", PANEL + 0x50)
        machine.hook(PE + 0x4d2d70, read_register)
        machine.hook(imported(machine, 0xf89758, "checked", callbacks), check)

        def status(uc, *_):
            require(get(uc, "ecx") == 0x66, "wrong status port")
            value = poll()
            if not missing_status or value != 0xff:
                uc.mem_write(get(uc, "rdx"), bytes([value]))
            set_reg(uc, "eax", 0 if missing_status else 1)

        def port_out(uc, *_):
            output(get(uc, "ecx"), get(uc, "dl"))
            set_reg(uc, "eax", 0)  # returned driver status is ignored by the original slot.

        machine.hook(PE + 0x689c0, status)
        machine.hook(PE + 0x68e20, port_out)
        for imp in (0xf89948, 0xf876f0, 0xf89998, 0xf879e0, 0xf87a10):
            machine.hook(imported(machine, imp, hex(imp), callbacks), lambda uc, *_: set_reg(uc, "rax", QDATA))
        notice = imported(machine, 0xf89938, "notice", callbacks)
    else:
        start, end = 0x9ceef0, 0x9cf06d
        map_original(machine, image, start, 0x9cf0d6 - start)
        write = 0x4b2950
        for address, length in ((write, 0x20), (0xa7da50, 0x80), (0xa7d8b0, 0x35)):
            map_original(machine, image, address, length)
        set_reg(cpu, "r13", PANEL + 0x50)
        machine.hook(0x4b2920, read_register)
        machine.hook(0xdbb350, check)

        def port_in(_uc, port, size, _user):
            require((port, size) == (0x66, 1), "unrecognized real IN")
            return poll()

        def port_out(_uc, port, size, value, _user):
            require(size == 1, "unexpected port width")
            output(port, value)

        cpu.hook_add(UC_HOOK_INSN, port_in, None, 1, 0, x86.UC_X86_INS_IN)
        cpu.hook_add(UC_HOOK_INSN, port_out, None, 1, 0, x86.UC_X86_INS_OUT)
        for address in (0xe96ab0, 0xd2d610, 0x142ec90):
            machine.hook(address, lambda uc, *_: set_reg(uc, "rax", QDATA))
        notice = 0xe97a60
    machine.hook(notice, lambda uc, *_: seen_notice.append(True))
    cpu.hook_add(UC_HOOK_CODE, begin, begin=write, end=write)
    cpu.emu_start(start, end, count=400000)
    reached_refresh = get(cpu, "rip") == end
    require(reached_refresh == (busy is not None) and stopped != reached_refresh, "unexpected completion")
    require(reads == [0x5c, 0x58, 0x5d, 0x59] and checks == [checked], "Enable read order or branch")
    expected = ([(0x58, 2), (0x5c, 0xa5)] if checked else []) + [(0x59, 8), (0x5d, 0xfb if checked else 0xf3)]
    count = next((i for i, (r, _) in enumerate(expected) if stopped and r == reg), len(expected))
    require(payloads == [[r, v, r not in rejected] for r, v in expected[:count]], "wrong write prefix")
    require(len(seen_notice) == int(reached_refresh), "notification timing")
    require(len(writes[-1][2]) == (gate if stopped else 6), "wire cutoff")
    require(gate_polls == (0 if reg is None else 8 if stopped else busy + 1), "poll count")
    return {"writes": payloads, "pending_wire_prefix": writes[-1][2] if stopped else [],
            "bank2": {hex(k): v for k, v in values.items()}, "widget_checked_request": checked,
            "notice": bool(seen_notice), "refresh_call_reached": reached_refresh, "target_polls": gate_polls}


def enable_cases(elf, pe):
    specs = []
    for checked in (False, True):
        regs = (0x58, 0x5c, 0x59, 0x5d) if checked else (0x59, 0x5d)
        specs.append((checked, None, None, 0, []))
        for reg in regs:
            for gate in range(6):
                specs.append((checked, reg, gate, None, [0x59] if reg == 0x5d else []))
        specs.append((checked, 0x5d, 5, 10000, [0x59, 0x5d]))
    rows = []
    for checked, reg, gate, busy, rejected in specs:
        a = window_rows(elf, checked, reg, gate, busy, rejected, False)
        b = window_rows(pe, checked, reg, gate, busy, rejected, True)
        require(a == b, "ELF/PE diverged at the same gate")
        rows.append({"checked": checked, "register": reg, "gate": gate, "busy_replies": busy,
                     "rejected": rejected, "linux_equals_windows": True, **a})
    missing = window_rows(pe, True, 0x5c, 0, None, [], True, missing_status=True)
    require(len(missing["writes"]) == 1, "unchanged initial ff on failed PE status read")
    return rows, missing


# Inputs to the imported Qt conversion/formatting boundary. The optional Windows
# oracle checks these exact fixtures against the pinned distribution Qt5Core.dll.
TEXTS = {"": 0.0, "bad": 0.0, "1,5": 0.0, "100.125": 100.125, " 96.5 ": 96.5, "0": 0.0}
FORMATTED = {102.10005: "102.1", 93.75: "93.75", 101.125: "101.125"}


def check_original_qt(path):
    import ctypes
    import os

    path = path.resolve()
    require(hashlib.sha256(path.read_bytes()).hexdigest() == BASE["QT_SHA"], "wrong PE Qt5Core.dll")
    with os.add_dll_directory(str(path.parent)):
        qt = ctypes.CDLL(str(path))
        ptr = ctypes.c_void_p
        convert = getattr(qt, "?toDouble@QString@@QEBANPEA_N@Z")
        convert.argtypes, convert.restype = [ctypes.POINTER(ptr), ptr], ctypes.c_double
        number = getattr(qt, "?number@QString@@SA?AV1@NDH@Z")
        number.argtypes = [ctypes.POINTER(ptr), ctypes.c_double, ctypes.c_char, ctypes.c_int]
        number.restype = ptr
        destroy = getattr(qt, "??1QString@@QEAA@XZ")
        destroy.argtypes, destroy.restype = [ctypes.POINTER(ptr)], None
        for text, value in TEXTS.items():
            utf = text.encode("utf-16-le")
            data = ctypes.create_string_buffer(struct.pack("<iiQq", -1, len(utf) // 2, 0, 24) + utf + bytes(2))
            obj = ptr(ctypes.addressof(data))
            require(convert(ctypes.byref(obj), None) == value, "original QString::toDouble differs")
        for value, text in FORMATTED.items():
            obj = ptr()
            number(ctypes.byref(obj), value, b"g", 6)
            try:
                _, size, _, offset = struct.unpack("<iiQq", ctypes.string_at(obj, 24))
                actual = ctypes.string_at(obj.value + offset, size * 2).decode("utf-16-le")
                require(actual == text, "original QString::number differs")
            finally:
                destroy(ctypes.byref(obj))


def clock_slot(pe, d2, clk1, clk0, sig1, sig0, selector):
    machine = Replay()
    cpu = machine.cpu
    callbacks, events, qt_values, formatted = [], [], {}, []
    shown = {0xe0: clk1, 0x160: clk0}
    map_original(machine, pe, PE + PE_META, 0x47)
    map_original(machine, pe, PE + PE_SLOT, 0x251)
    machine.put(PANEL + 0x190, u64(UI))
    machine.put(UI + 0xe0, u64(WIDGETS + 0xe0))
    machine.put(UI + 0x160, u64(WIDGETS + 0x160))
    machine.put(PANEL + 0x144, bytes([int(not d2)]))

    def string(obj, text):
        data = QDATA + len(qt_values) * 64
        qt_values[data] = text
        machine.put(data, struct.pack("<ii", -1, len(text)))
        machine.put(obj, u64(data))
        set_reg(cpu, "rax", obj)

    def text_at(obj):
        data, = struct.unpack("<Q", cpu.mem_read(obj, 8))
        return qt_values[data]

    def qt(uc, pc, *_):
        name = callbacks[(pc - (BASE["TLS"] + 0x100)) // 8]
        rcx, rdx = get(uc, "rcx"), get(uc, "rdx")
        if name == "text":
            offset = rcx - WIDGETS
            events.append(["text", offset])
            string(rdx, shown[offset])
        elif name == "toDouble":
            require(rdx == 0, "slot requested a Qt conversion success flag")
            set_reg(uc, "xmm0", double_bits(TEXTS[text_at(rcx)]))
        elif name == "number":
            require(get(uc, "r8b") == ord("g") and get(uc, "r9d") == 6, "original number format")
            value = read_double(uc, "xmm1")
            string(rcx, FORMATTED[value])
            formatted.append(value)
        elif name == "setText":
            offset = rcx - WIDGETS
            shown[offset] = text_at(rdx)
            events.append(["setText", offset, shown[offset]])

    for addr, name in ((0xf89a98, "text"), (0xf87678, "toDouble"), (0xf87a10, "destroy"),
                       (0xf875f0, "number"), (0xf89a90, "setText")):
        machine.hook(imported(machine, addr, name, callbacks), qt)

    names = {0x240f30: "alternate_write1", 0x1e2db0: "alternate_read1", 0x28f060: "read1",
             0x28f620: "write1", 0x4da20: "signature1", 0x1cb910: "construct",
             0x212840: "selector", 0x56c50: "side_effect_a", 0x56ca0: "side_effect_b",
             0x28f3d0: "write0", 0x4da50: "signature0", 0x28ee70: "read0", 0x1d2630: "destroy"}
    reads1 = []

    def hardware(uc, pc, *_):
        name = names[pc - PE]
        if name in ("alternate_write1", "alternate_read1"):
            require(get(uc, "rcx") == PANEL + 0x50, "wrong alternate clock object")
        if name in ("write1", "write0", "side_effect_a", "side_effect_b", "alternate_write1"):
            events.append([name, read_double(uc, "xmm1" if name == "alternate_write1" else "xmm0")])
        else:
            events.append([name])
        if name == "read1":
            reads1.append(True)
            # The original discards the first read. Keep it distinct from the post-write reply.
            set_reg(uc, "xmm0", double_bits(77.0 if len(reads1) == 1 else 102.10005))
        elif name == "read0":
            set_reg(uc, "xmm0", double_bits(93.75))
        elif name == "alternate_read1":
            set_reg(uc, "xmm0", double_bits(101.125))
        elif name in ("signature0", "signature1", "selector"):
            set_reg(uc, "eax", {"signature1": sig1, "signature0": sig0, "selector": selector}[name])

    for addr in names:
        machine.hook(PE + addr, hardware)
    set_reg(cpu, "rcx", PANEL)
    set_reg(cpu, "edx", 0)
    set_reg(cpu, "r8d", 3)
    machine.run(PE + PE_META)
    v1, v0 = TEXTS[clk1], TEXTS[clk0]
    expected = [["text", 0xe0]]
    if d2:
        expected += [["read1"], ["write1", v1], ["signature1"], ["construct"], ["selector"]]
        if sig1 >> 16 == 0x4d43:
            expected.append(["side_effect_a", v1])
            if selector != 1:
                expected.append(["side_effect_b", v1])
        expected.append(["text", 0x160])
        if clk0:
            expected += [["text", 0x160], ["write0", v0], ["signature0"]]
            if sig0 >> 16 == 0x4243 and selector == 1:
                expected.append(["side_effect_b", v0])
        expected += [["read1"], ["setText", 0xe0, "102.1"], ["read0"], ["setText", 0x160, "93.75"], ["destroy"]]
    else:
        expected += [["alternate_write1", v1], ["alternate_read1"], ["setText", 0xe0, "101.125"]]
    require(events == expected, f"clock slot: {events} != {expected}")
    require(formatted == ([102.10005, 93.75] if d2 else [101.125]), "independent clock readback")
    return {"d2": d2, "clk1_text": clk1, "clk0_text": clk0, "signature1": hex(sig1),
            "signature0": hex(sig0), "selector": selector, "events": events,
            "display": [shown[0xe0], shown[0x160]]}


def linux_routes(elf):
    results = []
    for slot, call_type, target in ((3, 0, "closeEvent"), (4, 0, None), (3, 1, None), (0, 0, "refresh"),
                                   (1, 0, "first Apply"), (2, 0, "second Apply")):
        machine = Replay()
        map_original(machine, elf, LINUX_META, 0x56)
        seen = []
        cpu = machine.cpu
        machine.put(PANEL, u64(UI))
        machine.put(UI + 0x108, u64(WIDGETS))
        machine.put(QDATA + 8, u64(QDATA + 0x40))
        machine.put(QDATA + 0x40, u64(QDATA + 0x80))
        for address, name in [(WIDGETS, "closeEvent"), (0x9cd670, "refresh"), (0x9ce3e0, "first Apply"),
                              (0x9cf6d0, "second Apply")]:
            machine.hook(address, lambda _uc, pc, *_args, n=name: seen.append(n))
        for register, value in (("rdi", PANEL), ("rcx", QDATA), ("edx", slot), ("esi", call_type)):
            set_reg(cpu, register, value)
        machine.run(LINUX_META)
        require(seen == ([target] if target else []), "Linux meta-object dispatch")
        if target == "closeEvent":
            require(get(cpu, "rsi") == QDATA + 0x80, "wrong close event argument")
        results.append({"slot": slot, "call_type": call_type, "dispatch": target})
    return results


def windows_construction(pe, d2, alternate_vrm):
    machine = Replay()
    cpu = machine.cpu
    start, finish = PE + 0xce565b, PE + 0xce56b2
    map_original(machine, pe, start, finish - start + 5)
    initial = pe.read(PE + 0xce557e, 9)
    require(initial == bytes.fromhex("66c787440100000001"), "initial D2 flag store")
    machine.put(PE + 0xce557e, initial)
    machine.put(PANEL + 0x190, u64(UI))
    for offset in (0x188, 0x160):
        machine.put(UI + offset, u64(WIDGETS + offset))
    events = []

    def probe(uc, *_):
        address = get(uc, "cl")
        events.append(["probe", address])
        set_reg(uc, "eax", {0xd2: int(d2), 0x6c: int(alternate_vrm)}[address])

    def hide(uc, *_):
        require(get(uc, "dl") == 1, "unexpected setHidden argument")
        events.append(["hide", get(uc, "rcx") - WIDGETS])

    machine.hook(PE + 0x28edd0, probe)
    machine.hook(PE + 0x28f390, lambda *_: events.append(["step_size"]))
    machine.hook(imported(machine, 0xf89990, "hide", []), hide)
    set_reg(cpu, "rdi", PANEL)
    cpu.emu_start(PE + 0xce557e, PE + 0xce557e + len(initial), count=2)
    require(cpu.mem_read(PANEL + 0x144, 2) == b"\x00\x01", "uninitialized Windows flags")
    machine.run(start, finish)
    expected = [["probe", 0xd2]] + ([["step_size"]] if d2 else [["hide", 0x188], ["hide", 0x160]]) + [["probe", 0x6c]]
    require(events == expected and bool(cpu.mem_read(PANEL + 0x144, 1)[0]) == (not d2), "Windows clock routing")
    require(bool(cpu.mem_read(PANEL + 0x30, 1)[0]) == alternate_vrm, "6C contaminated D2 flag")
    return {"d2": d2, "device_6c": alternate_vrm, "events": events, "alternate_clock": not d2}


def clock_cases(pe):
    rows = []
    for selector in (0, 1, 2):
        for sig1 in (0x4d43ffff, 0x4d420001):
            for sig0 in (0x42430001, 0x4242ffff):
                for clk0 in ("", " 96.5 "):
                    rows.append(clock_slot(pe, True, "100.125", clk0, sig1, sig0, selector))
    for d2 in (False, True):
        for clk1, clk0 in (("", ""), ("bad", "0"), ("1,5", "bad"), ("100.125", " 96.5 ")):
            rows.append(clock_slot(pe, d2, clk1, clk0, 0x4d430000, 0x42430000, 1))
    return rows


def report(elf, pe):
    strings = ((0x45177e0, b"tr5_mb2\0refresh\0\0on_pushButton_clicked\0on_pushButton_2_clicked\0on_pushButton_7_clicked\0closeEvent\0"),
               (0x1013698, b"Apply BCLK\0"), (0x10135dc, b"d1_6\0"), (0x10135d4, b"d1_5\0"),
               (0xffe8f0, b"pushButton_7\0"))
    for addr, value in strings:
        require(pe.read(PE + addr, len(value)) == value, "unexpected PE widget or meta-object text")
    linux = evidence(elf, 0, [("tr5_mb2::qt_static_metacall", LINUX_META, 0x56),
                             ("first Apply Enable tail and unchecked branch", 0x9ceef0, 0x1e6),
                             ("EC::Wr_ECRAM", 0x4b2950, 0x20), ("banked writer", 0xa7da50, 0x80),
                             ("input buffer wait", 0xa7d8b0, 0x35)],
                     [0xa79978, 0xa79987, 0xa7998e, 0x9cef4b, 0x9cef52, 0x9cef70, 0x9cef8b, 0x9cefa2,
                      0x9cefb7, 0x9cf01f, 0x9cf06d, 0x9cf0b2, 0x9cf0cc, 0xa7d8b7, 0xa7d8c8, 0xa7d8d2,
                      0xa7d8d4, 0xa7da76, 0xa7da86, 0xa7da94, 0xa7daa4, 0xa7dab2, 0xa7dac0])
    windows = evidence(pe, PE, [("constructor", 0xce5520, 0x1a6), ("tr5_mb2::qt_static_metacall", PE_META, 0x47),
                                ("tr5_mb2::on_pushButton_7_clicked", PE_SLOT, 0x251),
                                ("tr5_mb2::on_pushButton_clicked", 0xce5c90, 0xb07), ("banked writer", 0x4d75e0, 0x1b6)],
                       [0xd9dcf2, 0xd9dcfc, 0xce557e, 0xce5627, 0xce565b, 0xce565d, 0xce5664, 0xce566d, 0xce569a,
                        0xce7b63, 0xce7c17, 0xce7c29, 0xce7c6b, 0xce8cbb, 0xce8cc6, 0xce94d0, 0xce94db,
                        0xce9732, 0xce973d, 0xce97ce, 0xce97d9, 0xce5a5d, 0xce5a69, 0xce5a80, 0xce5a93, 0xce5aa9,
                        0xce5ae9, 0xce5af1, 0xce5b1a, 0xce5b25, 0xce5b2d, 0xce5b32, 0xce5b69, 0xce5ba7, 0xce5bb6,
                        0xce5bc0, 0xce5bc5, 0xce5bca, 0xce5c13, 0xce6666, 0xce667f, 0xce6694, 0xce66a4, 0xce66b5,
                        0xce672b, 0xce674a, 0x4d7614, 0x4d7632, 0x4d7774, 0x4d7791])
    enable, missing = enable_cases(elf, pe)
    clocks, routes = clock_cases(pe), linux_routes(elf)
    constructors = [windows_construction(pe, d2, other) for d2 in (False, True) for other in (False, True)]
    return {"schema": 1, "platform": "Pro WS WRX90E-SAGE SE", "track": "B", "panel": "tr5_mb2",
            "originals": {"linux": {"file": "octool-linux/octool", "sha256": BASE["ELF_SHA"], **linux},
                          "windows": {"file": "Tool.exe", "sha256": BASE["PE_SHA"], **windows}},
            "legacy_quirk": [QUIRK_WAIT, QUIRK_BLANK],
            "scope": "Original button/dispatcher code, banked writes and busy loops execute under Unicorn. No device I/O. Enable's four pre-write reads are fixed independent byte replies. The finite persistent-busy observation ends after eight polls. A separate run clears bit 1 after 10000 busy polls. Linux initializes ECX to 10000 but never decrements it; Windows loops on the byte alone. The Windows clock setter, signature, selector and independent readback functions are synthetic call boundaries. No physical change, timing, or signature interpretation is claimed.",
            "qt_clock_boundary": {"module": "Qt5Core.dll", "sha256": BASE["QT_SHA"],
                                  "method": "The replay supplies the listed imported Qt conversion/formatting results. On Windows --qt-core verifies them by invoking the original DLL.",
                                  "toDouble_null_ok": [{"text": k, "value": v} for k, v in TEXTS.items()],
                                  "number_g_6": [{"value": k, "text": v} for k, v in FORMATTED.items()]},
            "enable_gate_ports": [[0x66, 0x81], [0x62, 0xff], [0x62, 2], [0x66, 0x81], [0x62, "register"], [0x62, "value"]],
            "enable_linux_pe_pairs": enable, "pe_status_read_failed_buffer_unchanged": missing,
            "windows_apply_bclk": clocks, "linux_dispatch": routes, "windows_constructor": constructors,
            "executed": {"enable_linux": len(enable), "enable_windows": len(enable) + 1,
                         "windows_apply_bclk": len(clocks), "linux_dispatch": len(routes), "windows_constructor": len(constructors),
                         "total": 2 * len(enable) + 1 + len(clocks) + len(routes) + len(constructors)},
            "r6": "Trace the identified PE alternate/D2 clock writer and side-effect callees to independent simulated bus transactions; compare construction and persisted clock state across windows."}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", type=Path, required=True)
    parser.add_argument("--windows", type=Path, required=True)
    parser.add_argument("--qt-core", type=Path, help="optional Windows native Qt oracle")
    parser.add_argument("--output", type=Path)
    parser.add_argument("--check", type=Path)
    args = parser.parse_args()
    if args.qt_core:
        check_original_qt(args.qt_core)
    result = report(Image(args.elf, BASE["ELF_SHA"]), Image(args.windows, BASE["PE_SHA"]))
    if args.check:
        require(result == json.loads(args.check.read_bytes()), "R5 WRX90E B replay changed")
    content = json.dumps(result, indent=2) + "\n"
    if args.output:
        args.output.write_text(content, encoding="utf-8", newline="\n")
    else:
        print(content, end="")


if __name__ == "__main__":
    main()

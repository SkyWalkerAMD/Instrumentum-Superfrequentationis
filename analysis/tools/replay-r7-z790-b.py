#!/usr/bin/env python3
"""Replay Z790's ordinary ring/Atom controls and independent report reads from both original programs."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import struct
import zipfile

from unicorn import UC_HOOK_CODE


TOOLS = Path(__file__).resolve().parent
ROOT = TOOLS.parents[1]
R6 = runpy.run_path(str(TOOLS / "replay-r6-z790-b.py"))
ORIGINAL = runpy.run_path(str(TOOLS / "replay-board-w790.py"))
MACHINE = runpy.run_path(str(TOOLS / "replay-board-z790.py"))
# Each session below maps only the original ranges for its selected operation.
MACHINE["CODE_RANGES"].clear()
PANEL, STACK, STOP = (MACHINE[k] for k in ("PANEL", "STACK", "STOP"))
PE_BASE = 0x140000000
LABELS = ("OCMB Max Ring Ratio", "OCMB Max Atom Ratio", "Min Ring Ratio", "Max Ring Ratio")
REPORT_LABELS = ("Rd_150max_ring_ratio ", "Rd_150max_atom_ratio ")
BUSY = 1 << 63
MASKS = (1, 4, 16)
SPANS = {
    "elf": {
        "meta": (0xa6eb90, 0x101), "meta_jump_table": (0x1678e50, 80),
        "selector": (0x8478a0, 0x5d), "write": (0x851f80, 0x98c),
        "option_table": (0x16609b0, 19 * 4), "constructor": (0x8497f0, 0x53f4),
        "ratio_cache": (0x39e970, 0xd6), "ring_get": (0x375860, 0x19f), "atom_get": (0x375a00, 0x80),
        "ring_atom_report": (0x264b78, 0x8a), "atom_panel": (0x848c50, 0xd),
        "limit_candidate": (0x326c2d, 0x10), "limit_report": (0x326d27, 0x40),
    },
    "pe": {
        "meta": (0xd93e30, 0xa0), "meta_jump_table": (0xd93ed0, 80),
        "selector": (0x7eeb70, 0x4c), "write": (0x7f43b0, 0x704),
        "option_table": (0x7f4ab4, 19 * 4), "constructor_strings": (0x7eb89b, 0x47f),
        "constructor_insert": (0x7ee510, 0x91), "constructor_at": (0x1dfab0, 0x2a),
        "topology_mask": (0x4df400, 0x2a), "ratio_cache": (0x263b10, 0x9c),
        "ring_get": (0x260900, 0x162), "atom_get": (0x260570, 0x8c),
        "ring_atom_report": (0x2309a1, 0x84), "atom_panel": (0x7f6e28, 8),
        "limit_candidate": (0x2361bd, 0xc), "limit_report": (0x23636b, 0x3b),
    },
}


class Session(MACHINE["Machine"]):
    def __init__(self, edition, image, *ranges):
        super().__init__(image)
        self.pe = edition == "pe"
        self.base = PE_BASE if self.pe else 0
        self.edition = edition
        self.stubs = {}
        self.set("rsp", STACK - 8)
        self.qword(STACK - 8, STOP)
        for item in ranges:
            pos, length = SPANS[edition][item]
            self.original(pos, length)

    def put(self, address, data):
        for page in range(address & ~4095, (address + len(data) + 4095) & ~4095, 4096):
            if page not in self.pages:
                self.uc.mem_map(page, 4096)
                self.pages.add(page)
        self.uc.mem_write(address, data)

    def original(self, pos, length):
        address = self.base + pos
        self.put(address, self.image.read(address, length))

    def at(self, pos, func):
        self.hook(self.base + pos, func)

    def imported(self, pos, func):
        address = self.base + pos
        raw = self.image.read(address, 6)
        assert raw[:2] in (b"\xff\x15", b"\xff\x25")
        iat = address + 6 + struct.unpack_from("<i", raw, 2)[0]
        if iat not in self.stubs:
            target = 0x60000000 + 16 * len(self.stubs)
            self.stubs[iat] = target
            self.put(iat, struct.pack("<Q", target))
            self.hook(target, func)

    def args(self, count):
        abi = ("rcx", "rdx", "r8", "r9") if self.pe else ("rdi", "rsi", "rdx", "rcx")
        return tuple(self.reg(k) for k in abi[:count])

    def meta(self, method, operand=0):
        inputs = self.alloc(16)
        self.qword(inputs + 8, self.alloc(8))
        self.qword(self.integer(inputs + 8, 8), operand)
        abi = ("rcx", "rdx", "r8", "r9") if self.pe else ("rdi", "rsi", "rdx", "rcx")
        for reg, arg in zip(abi, (PANEL, 0, method, inputs)):
            self.set(reg, arg)
        self.run(self.base + (0xd93e30 if self.pe else 0xa6ec70), STOP)

    def widgets(self):
        offsets = (0x190, 0x198, 0x718, 0x720) if self.pe else (0x188, 0x190, 0x290, 0x298)
        ui = self.alloc(0x750)
        self.qword(PANEL + (0x2f8 if self.pe else 0x300), ui)
        controls = {}
        for offset, name in zip(offsets, ("domain_2", "lineEdit_2", "label_68", "lineEdit_75")):
            widget = self.alloc(16)
            self.qword(ui + offset, widget)
            controls[widget] = name
        return controls


def pe_constructor(image):
    m = Session("pe", image, "constructor_strings", "constructor_insert", "constructor_at")
    for page in (0xfa7000, 0xfbb000, 0x1042000):
        m.original(page, 0x1000)
    frame = m.alloc(0x520)
    m.set("rbp", frame)
    m.set("rbx", 0)

    def set_string():
        obj, source, count = m.args(3)
        if count < 16:
            dest = obj
        else:
            dest = m.alloc(count + 1)
            m.qword(obj, dest)
            m.qword(obj + 24, count)
        m.uc.mem_write(dest, m.image.read(source, count + 1))
        m.qword(obj + 16, count)
        return obj

    m.at(0xe51c2c, lambda: m.alloc(m.reg("ecx")))
    m.at(0x5c390, set_string)
    m.run(m.base + 0x7eb89b, m.base + 0x7ebd1a)
    def standard_string(obj):
        ptr = obj if m.integer(obj + 24, 8) < 16 else m.integer(obj, 8)
        return bytes(m.uc.mem_read(ptr, m.integer(obj + 16, 8))).decode("ascii")

    first = frame + 0x1d0
    names = [standard_string(first + i * 32) for i in range(19)]
    controls = m.widgets()
    m.qword(PANEL + 0x2b0, first)
    m.qword(PANEL + 0x2b8, first + 19 * 32)
    m.set("r14", PANEL)
    m.set("r15", PANEL + 0x2b0)
    inserted = []

    def to_qstring():
        out, source = m.args(2)
        m.qword(out, R6["qdata"](m, standard_string(source)))
        return out

    def append():
        widget, string = m.args(2)
        assert controls[widget] == "domain_2"
        inserted.append(R6["string_at"](m, string))

    m.imported(0x7ee542, lambda: m.reg("rcx"))
    m.imported(0x7ee55e, to_qstring)
    m.imported(0x7ee56e, append)
    m.imported(0x7ee57a, lambda: None)
    m.imported(0x7ee585, lambda: None)
    m.run(m.base + 0x7ee510, m.base + 0x7ee5a1)
    assert inserted == names
    return inserted


def metadata(image, edition):
    pe = edition == "pe"
    base = PE_BASE if pe else 0
    strings = base + (0x4509f90 if pe else 0x1679120)
    table = base + (0x109a070 if pe else 0x1678ee0)
    head = struct.unpack("<14I", image.read(table, 56))
    assert head[:2] == (8, 0) and head[4:6] == (20, 14)

    def string(i):
        at = strings + i * 24
        _, size, _, offset = struct.unpack("<iiQQ", image.read(at, 24))
        return image.read(at + offset, size).decode("ascii")

    assert string(0) == "intel_ctl"
    methods = {}
    for method in range(head[4]):
        name, argc, *_ = struct.unpack("<5I", image.read(table + 4 * head[5] + 20 * method, 20))
        methods[string(name)] = (method, argc)
    assert methods["on_domain_2_currentIndexChanged"] == (19, 1)
    assert methods["on_pushButton_4_clicked"] == (10, 0)
    # ELF PIE statically records the original virtual addresses in the relocation slots.
    obj = base + (0x450a3c0 if pe else 0x1c1e800)
    string_ptr, table_ptr, fn = struct.unpack("<3Q", image.read(obj + 8, 24))
    assert (string_ptr, table_ptr, fn) == (strings, table, base + (0xd93e30 if pe else 0xa6ec70))
    return {name: list(methods[name]) for name in ("on_domain_2_currentIndexChanged", "on_pushButton_4_clicked")}


def selection(edition, image, index, method):
    m = Session(edition, image, "meta", "meta_jump_table", "selector")
    controls = m.widgets()
    result = []

    def hidden():
        widget, flag = m.args(2)
        result.append([controls[widget], bool(flag & 255)])

    if m.pe:
        m.imported(0x7eeb8e, hidden)
    else:
        m.at(0xd2b8d0, hidden)
    m.meta(method, index)
    assert result == [[name, index != 5] for name in ("lineEdit_75", "label_68")]
    return {"index": index, "set_hidden": result}


def action(edition, image, index, value, core, seed, method):
    m = Session(edition, image, "meta", "meta_jump_table", "write", "option_table")
    fields = m.widgets()
    texts, parsed, lookups, events, dialog = [], [], [], [], []
    sample = {"lineEdit_2": str(value), "lineEdit_75": core}
    if m.pe:
        m.original(*SPANS["pe"]["topology_mask"])
        lengths = m.alloc(len(MASKS))
        m.qword(PANEL + 0xf0, lengths)
        m.qword(PANEL + 0xf8, lengths + len(MASKS))
        table = m.alloc(len(MASKS) * 8)
        m.uc.mem_write(table, struct.pack("<3Q", *MASKS))
        m.qword(PANEL + 0xb8 + 0x70, table)
        m.qword(PANEL + 0xb8 + 0x78, table + 8 * len(MASKS))

        def observe_lookup(uc, address, size, user):
            lookups.append(m.reg("edx"))

        m.uc.hook_add(UC_HOOK_CODE, observe_lookup, begin=PE_BASE + 0x4df400, end=PE_BASE + 0x4df400)

    def current():
        assert fields[m.args(1)[0]] == "domain_2"
        return index

    def text():
        first, second = m.args(2)
        obj, widget = (second, first) if m.pe else (first, second)
        field = fields[widget]
        texts.append(field)
        m.qword(obj, R6["qdata"](m, sample[field]))
        return obj

    def to_uint():
        obj, ok, radix = m.args(3)
        assert ok == 0 and radix == 10
        field_text = R6["string_at"](m, obj)
        # Only decimal positive ratios and a blank or valid decimal Core input are used.
        result = int(field_text or "0")
        parsed.append(result)
        return result

    def ascii_qt():
        string, length = m.args(2)
        return R6["qdata"](m, image.read(string, length).decode("ascii"))

    def message():
        panel, title, body = m.args(3)
        assert panel == PANEL
        dialog.extend([R6["string_at"](m, title), R6["string_at"](m, body)])
        return 0x400

    def read_limit():
        key, lower, upper, target = m.args(4)
        assert key == 0x620 and index in (9, 10)
        events.append(["read-limit", hex(target) if m.pe else None, f"0x{seed:016x}"])
        m.uc.mem_write(lower, struct.pack("<I", seed & 0xffffffff))
        m.uc.mem_write(upper, struct.pack("<I", seed >> 32))
        return 1

    def capture_limit():
        key, lower, upper, target = m.args(4)
        assert key == 0x620 and index in (9, 10)
        word = (upper & 0xffffffff) << 32 | (lower & 0xffffffff)
        events.append(["mock-limit", hex(target) if m.pe else None, f"0x{word:016x}"])
        return 1

    def setter(row):
        assert row == index
        events.append(["helper-entry", LABELS[row - 7], m.args(1)[0] & 0xffffffff])

    if m.pe:
        for pos, cb in ((0x7f43d3, current), (0x7f43ee, text), (0x7f45a8, to_uint),
                        (0x7f4a48, ascii_qt), (0x7f4a7e, message)):
            m.imported(pos, cb)
        for pos in (0x7f43fe, 0x7f4a16, 0x7f4a29, 0x7f4a36, 0x7f4a9f):
            m.imported(pos, lambda: m.reg("rcx"))
        m.at(0x68890, read_limit)
        m.at(0x69330, capture_limit)
        m.at(0x268430, lambda: setter(7))
        m.at(0x268380, lambda: setter(8))
    else:
        for pos, cb in ((0xdc75c0, current), (0xddc6d0, text), (0x14317a0, to_uint),
                        (0x142ec90, ascii_qt), (0xe97a60, message), (0x36f7d0, read_limit),
                        (0x36f720, capture_limit), (0x375280, lambda: setter(7)),
                        (0x3757a0, lambda: setter(8))):
            m.at(pos, cb)
        for pos in (0xe96ab0, 0xd2d610, 0xe93cd0):
            m.at(pos, lambda: None)
    m.meta(method)
    assert texts == ["lineEdit_2", "lineEdit_2"] + (["lineEdit_75"] if m.pe else [])
    ordinal = int(core or "0")
    assert parsed == [value] + ([ordinal] if m.pe else [])
    assert dialog == ["Write", "Applied!"]
    assert lookups == ([ordinal, ordinal] if m.pe and index in (9, 10) else [])
    if index < 9:
        assert events == [["helper-entry", LABELS[index - 7], value]]
    else:
        target = hex(MASKS[ordinal]) if m.pe else None
        shift = 8 if index == 9 else 0
        expected = seed & ~(255 << shift) | value << shift
        assert events == [["read-limit", target, f"0x{seed:016x}"], ["mock-limit", target, f"0x{expected:016x}"]]
    return {"index": index, "value": value, "core_text": core, "edit_reads": texts, "converted": parsed,
            "topology_lookups": lookups, "observed": events, "dialog": dialog}


def read_limits(m, word):
    def read_word():
        reg, lo, hi = m.args(3)
        assert reg == 0x620
        m.uc.mem_write(lo, struct.pack("<I", word & 0xffffffff))
        m.uc.mem_write(hi, struct.pack("<I", word >> 32))
        return 1

    def append():
        vec, where, src = m.args(3)
        begin = m.integer(vec, 8)
        end = m.integer(vec + 8, 8)
        assert end == where
        old = bytes(m.uc.mem_read(begin, end - begin)) if begin else b""
        # Use the ordinary two reallocations made by the original vector builder.
        storage = m.alloc(len(old) + 4)
        m.uc.mem_write(storage, old + bytes(m.uc.mem_read(src, 4)))
        m.qword(vec, storage)
        m.qword(vec + 8, storage + len(old) + 4)
        m.qword(vec + 16, storage + len(old) + 4)

    m.at(0x68790 if m.pe else 0x36f7d0, read_word)
    m.at(0x47ce0 if m.pe else 0x229eb0, append)


def vector_values(m, vec):
    start, end = m.integer(vec, 8), m.integer(vec + 8, 8)
    assert end - start == 8
    return list(struct.unpack("<2I", m.uc.mem_read(start, 8)))


def limit_vector(edition, image, word):
    m = Session(edition, image, "ratio_cache")
    read_limits(m, word)
    vec = m.alloc(24)
    m.set("rcx" if m.pe else "rdi", vec)
    start, _ = SPANS[edition]["ratio_cache"]
    m.run(m.base + start, STOP)
    actual = vector_values(m, vec)
    assert actual == [word & 0xff, (word >> 8) & 0xff]
    return {"capture": f"0x{word:016x}", "max_then_min": actual}


class Mailbox:
    """Feed the two original report getters fixed, independent read-only traces."""
    def __init__(self, machine, replies):
        self.m = machine
        self.replies = replies
        self.active = None
        self.positions = dict.fromkeys(replies, 0)
        self.events = []
        m = self.m
        for addr in ((0x45280ac, 0x45280b0) if m.pe else (0x1c7c630, 0x1c7c641)):
            m.put(m.base + addr, bytes(4 if m.pe else 1))
        m.at(0x69220 if m.pe else 0x36f720, self.request)
        m.at(0x68790 if m.pe else 0x36f7d0, self.reply)

    def request(self):
        reg, low, high = self.m.args(3)
        assert reg == 0x150 and low == 0 and high in (0x80000210, 0x80000510)
        self.active = "ring" if high == 0x80000210 else "atom"
        assert self.active in self.replies
        self.events.append([self.active, "request"])
        return 1

    def reply(self):
        m = self.m
        reg, lo, hi = m.args(3)
        assert reg == 0x150 and self.active is not None
        pos = self.positions[self.active]
        sample = self.replies[self.active][pos]
        self.positions[self.active] += 1
        self.events.append([self.active, "read", f"0x{sample:016x}"])
        m.uc.mem_write(lo, struct.pack("<I", sample & 0xffffffff))
        m.uc.mem_write(hi, struct.pack("<I", sample >> 32))
        return 1

    def check(self):
        assert all(count == len(self.replies[key]) - int(not self.m.pe)
                   for key, count in self.positions.items())


def report_rows(edition, image, replies):
    m = Session(edition, image, "ring_get", "atom_get", "ring_atom_report")
    bus = Mailbox(m, replies)
    stream = m.alloc(0x80)
    lines = []

    def label():
        obj, text = m.args(2)
        assert obj == stream
        size = 21 if m.pe else m.reg("edx")
        assert size == 21
        lines.append([image.read(text, size).decode("ascii")])
        return obj

    def number():
        obj, val = m.args(2)
        assert obj == stream and len(lines[-1]) == 1
        lines[-1].append(val & 0xffffffff)
        return obj

    if m.pe:
        m.set("rsi", stream)
        m.at(0x47730, label)
        m.imported(0x2309ab, lambda: stream)
        m.imported(0x2309cd, number)
        m.imported(0x2309dd, lambda: stream)
    else:
        stream = PANEL + 0x370
        table = m.alloc(128) + 32
        m.qword(stream, table)
        m.set("rbx", PANEL)
        m.set("r14", stream)
        m.at(0x14bf50, label)
        m.at(0x14cc30, number)
        m.at(0x22f230, lambda: stream)
    start, size = SPANS[edition]["ring_atom_report"]
    m.run(m.base + start, m.base + start + size)
    bus.check()
    position = -1 if m.pe else -2
    assert lines == [[text, replies[key][position] & 255] for text, key in zip(REPORT_LABELS, ("ring", "atom"))]
    return {"rows": lines, "events": bus.events}


def panel_atom(edition, image, replies):
    m = Session(edition, image, "atom_get", "atom_panel")
    bus = Mailbox(m, {"atom": replies["atom"]})
    m.set("rsi" if m.pe else "rbx", PANEL)
    m.qword(PANEL + 0x40, 0x12345678)
    start, size = SPANS[edition]["atom_panel"]
    m.run(m.base + start, m.base + start + size)
    bus.check()
    actual = m.integer(PANEL + 0x40, 4)
    assert actual == replies["atom"][-1 if m.pe else -2] & 255
    return {"member_0x40": actual, "events": bus.events}


def limit_report(edition, image, replies, word):
    # Two slices of the independent outer report. Intervening unrelated readouts are omitted.
    m = Session(edition, image, "ring_get", "ratio_cache", "limit_candidate", "limit_report")
    bus = Mailbox(m, {"ring": replies["ring"]})
    sp = m.reg("rsp")
    frame = m.alloc(0x240)
    m.set("rbx", PANEL)
    m.set("rbp", frame)
    candidate_slot = sp + (0x30 if m.pe else 0x68)
    first, _ = SPANS[edition]["limit_candidate"]
    m.run(m.base + first, m.base + (0x2361c9 if m.pe else 0x326c3d))
    bus.check()
    before = m.integer(candidate_slot, 4)
    assert before == replies["ring"][-1 if m.pe else -2] & 255
    read_limits(m, word)
    start, size = SPANS[edition]["limit_report"]
    m.run(m.base + start, m.base + start + size)
    vec = vector_values(m, frame + 0x110 if m.pe else sp + 0x2c0)
    result = m.integer(candidate_slot, 4)
    assert vec == [word & 255, word >> 8 & 255]
    assert result == (min(before, vec[0]) if before else vec[0])
    return {"ocmb_candidate": before, "limit_capture": f"0x{word:016x}", "max_then_min": vec,
            "combined_report_candidate": result, "events_before_limit_read": bus.events}


def scenarios():
    # The low byte of each ready reply and the next independent read deliberately differ.
    for i, (ring, atom, after_ring, after_atom, max_limit, min_limit, busy) in enumerate((
        (38, 31, 46, 36, 48, 22, 0), (48, 37, 41, 34, 44, 25, 1),
        (44, 34, 44, 34, 44, 31, 2), (0, 0, 0, 0, 39, 20, 0),
        (52, 36, 0, 32, 48, 17, 1), (0, 29, 55, 30, 45, 19, 0),
        (41, 35, 42, 36, 0, 24, 1), (31, 28, 33, 29, 47, 18, 3),
    )):
        replies = {}
        for label, ready, after in (("ring", ring, after_ring), ("atom", atom, after_atom)):
            replies[label] = [BUSY | (0x785600 + j) for j in range(busy)]
            replies[label] += [0x4100 | ready, 0x5200 | after]
        yield i, replies, (min_limit << 8) | max_limit


STATIC = {
    "elf": {
        "main_controls_constructor": (0x8ec594, 5),
        "constructor_option_vector": (0x84a0cc, 10), "constructor_selector_insert": (0x84c1f3, 0x15),
        "domain_2": (0x83cfc5, 26), "lineEdit_2": (0x83d047, 26), "label_68": (0x83e109, 26),
        "lineEdit_75": (0x83e18b, 26), "label_core": (0x83907e, 0x2c),
        "input_and_table": (0x852014, 0x69), "ring_limit_min": (0x8526a0, 0x40),
        "ring_limit_max": (0x852498, 0x37), "max_ring_dispatch": (0x8526e0, 13),
        "max_atom_dispatch": (0x852690, 13), "client_ring_ready": (0x37593a, 0x22),
        "client_atom_ready": (0x375a53, 0x11), "ring_label": (0x15d51f5, 22), "atom_label": (0x15d520b, 22),
    },
    "pe": {
        "main_controls_constructor": (0xbddd68, 5),
        "constructor_to_setup": (0x7ebdef, 5), "setup_to_translation": (0x802e6c, 5),
        "domain_2": (0x7fad3d, 26), "lineEdit_2": (0x7fade5, 26), "label_68": (0x8021d9, 26),
        "lineEdit_75": (0x802281, 26), "label_core": (0x7f8ba5, 0x33),
        "hidden_core_conversion_and_route": (0x7f45ba, 0x77), "ring_limit_min": (0x7f4881, 0x5f),
        "ring_limit_max": (0x7f48e0, 0x32), "max_ring_dispatch": (0x7f4869, 12),
        "max_atom_dispatch": (0x7f4875, 12), "client_ring_ready_extra": (0x260a11, 0x46),
        "client_atom_ready_extra": (0x2605a5, 0x52),
        "ring_label": (0xfa8470, 22), "atom_label": (0xfa8488, 22),
    },
}


def evidence(edition, image):
    base = PE_BASE if edition == "pe" else 0

    def rip_string(pos):
        loc = base + pos
        ins = image.read(loc, 7)
        assert ins[1] == 0x8d and ins[2] & 0xc7 == 5
        return image.read(loc + 7 + struct.unpack_from("<i", ins, 3)[0], 32).split(b"\0", 1)[0].decode("ascii")

    if base:
        controls = (0x7fad4a, 0x7fadf2, 0x7faf43, 0x8021e6, 0x80228e, 0x7f8bb9)
    else:
        controls = (0x83cfd1, 0x83d053, 0x83d159, 0x83e115, 0x83e197, 0x839093)
    names = [rip_string(pos) for pos in controls]
    assert names == ["domain_2", "lineEdit_2", "pushButton_4", "label_68", "lineEdit_75", "Core"]
    ctor_call = STATIC[edition]["main_controls_constructor"][0]
    op = image.read(base + ctor_call, 5)
    assert op[0] == 0xe8 and ctor_call + 5 + struct.unpack_from("<i", op, 1)[0] == (0x7eb760 if base else 0x8497f0)

    def encode(ranges, raw):
        rows = []
        for name, (pos, length) in sorted(ranges.items()):
            value = image.read(base + pos, length)
            row = {"name": name, "rva": hex(pos), "size": length}
            row["bytes" if raw else "sha256"] = value.hex() if raw else hashlib.sha256(value).hexdigest()
            rows.append(row)
        return rows

    table = 0x7f4ab4 if base else 0x16609b0
    branches = {}
    for i in range(7, 11):
        disp, = struct.unpack("<i", image.read(base + table + i * 4, 4))
        branches[str(i)] = hex(disp if base else table + disp)
    return {"sha256": hashlib.sha256(image.data).hexdigest(), "image_base": hex(base),
            "qt_methods": metadata(image, edition), "four_option_jump_targets_rva": branches,
            "setup_strings_by_instruction_rva": {hex(pos): name for pos, name in zip(controls, names)},
            "function_spans": encode(SPANS[edition], False), "instruction_windows": encode(STATIC[edition], True)}


def verify(args):
    with zipfile.ZipFile(args.linux_zip) as archive:
        elf = ORIGINAL["Image"](zipfile.Path(archive, "octool-linux/octool"), ORIGINAL["ELF_SHA"])
    pe = ORIGINAL["Image"](args.windows, ORIGINAL["PE_SHA"])
    editions = {}
    total_cases = total_runs = 0
    for edition, image in (("elf", elf), ("pe", pe)):
        source = evidence(edition, image)
        methods = source["qt_methods"]
        names = R6["constructor"](image) if edition == "elf" else pe_constructor(image)
        assert tuple(names[7:11]) == LABELS
        selections = [selection(edition, image, i, methods["on_domain_2_currentIndexChanged"][0])
                      for i in range(len(names))]
        actions = []
        for index in range(7, 11):
            for core in ("", "0", "1", "2"):
                for value in ((36, 44) if index in (7, 10) else (26, 33)):
                    actions.append(action(edition, image, index, value, core, 0x1c30,
                                          methods["on_pushButton_4_clicked"][0]))
        captures = [(0, 0), (48, 24), (41, 26), (44, 44), (0, 33), (49, 0), (128, 32), (40, 192)]
        vectors = [limit_vector(edition, image, 0x1234000056780000 | low | high << 8) for low, high in captures]
        reports, panels, clamps = [], [], []
        for fixture_id, replies, word in scenarios():
            reports.append({"fixture": fixture_id, **report_rows(edition, image, replies)})
            panels.append({"fixture": fixture_id, **panel_atom(edition, image, replies)})
            clamps.append({"fixture": fixture_id, **limit_report(edition, image, replies, word)})
        counts = {"constructor": 1, "visibility": len(selections), "safe_actions": len(actions),
                  "ring_limit_vector": len(vectors), "two_row_report": len(reports),
                  "atom_refresh_member": len(panels), "ring_report_candidate": len(clamps)}
        cases = sum(counts.values())
        # Each constructor has two runs. Each ring candidate follows two linked instruction windows.
        runs = cases + 1 + len(clamps)
        total_cases += cases
        total_runs += runs
        editions[edition] = {"source": source, "items": names, "selection": selections, "actions": actions,
                             "limit_vectors": vectors, "report_rows": reports, "panel_refresh": panels,
                             "limit_report": clamps, "counts": counts, "original_scenarios": cases,
                             "original_execution_windows": runs}
    assert editions["elf"]["items"] == editions["pe"]["items"]
    return {
        "schema": "octool.r7.z790-b.v1", "platform": "Z790", "track": "B", "baseline": "ef08469",
        "hardware_accessed": False,
        "method": "SHA-256 pinned OCPak 1506 ELF and PE x86-64 instructions executed in Unicorn. The original "
                  "Qt metadata selects the slots. Synthetic Qt calls supply ordinary decimal edits, observe text "
                  "and visibility, and capture dialogs. All register interfaces terminate in fixed in-memory "
                  "observations. Values 128 and 192 appear only in read-only byte-width fixtures.",
        "comparison": "R6 B recovered selector behavior and ratios 5/6 in the ELF. R5 B recovered 17/18. "
                      "This track executes both editions' visible constructors, four other in-range rows, "
                      "separately named ring and Atom reports, and cache-limit data. The independent "
                      "intelUncoreMinimum/Maximum functions in gui/core/intel_uncore.cpp at the baseline "
                      "return seven-bit fields; the archived original report returns complete bytes.",
        "topology_masks_for_normal_ordinals": [hex(v) for v in MASKS],
        "legacy_quirk": {
            "z790_ring_limits_pe_uses_hidden_core": "PE Write reads lineEdit_75 even while its label and input "
                "are hidden. For 9/10 it recovers the corresponding mask separately for the observed read and "
                "the captured write. ELF reads only the value entry and uses untargeted calls. Normal witnesses "
                "use three valid ordinals. For 7/8 PE also parses this hidden field but does not forward an "
                "ordinal to the dispatched helper.",
            "z790_ocmb_ring_atom_pe_reads_after_ready": "ELF reports the low byte of the first ready sample. "
                "Both PE getters perform another read after ready and return its low byte; the two rows can "
                "therefore differ on identical supplied streams. The panel Atom member follows the same getter.",
            "z790_legacy_ring_limit_read_keeps_eight_bits": "Both original cache-limit vector builders "
                "retain all eight bits for each field. Read-only captures with max=128 and min=192 distinguish "
                "the original values from the public Intel Uncore panel's seven-bit display at the R6 baseline.",
        },
        "limits": [
            "Only rows 7 through 10 have complete normal Write-slot observations here. Rows 7/8 stop their "
            "setter internals at the original helper entry; the UI returns from that mocked helper.",
            "Each edition's read-only vector is [max, min], from bits 7:0 and 15:8. The ring candidate in the "
            "separate report uses only max. The rest of that report and untouched rows do not gain UI parity here.",
            "Input conversion, vector growth, Qt publication and ostream boundaries are simulated. Client "
            "NVL/GNR flags are clear. Physical hardware acceptance, timing and firmware enforcement are unknown.",
        ],
        "counts": {"original_scenarios": total_cases, "original_execution_windows": total_runs,
                   "raw_instruction_or_data_windows": sum(len(v["source"]["instruction_windows"]) for v in editions.values()),
                   "function_or_fragment_digests": sum(len(v["source"]["function_spans"]) for v in editions.values()),
                   "synthetic_public_application_cases": 0},
        "editions": editions,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--linux-zip", type=Path, default=ROOT / "dist/octool-linux.zip")
    parser.add_argument("--windows", type=Path, default=ROOT.parent / "octool-windows/Tool.exe")
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    args = parser.parse_args()
    result = verify(args)
    if args.output:
        args.output.write_bytes((json.dumps(result, indent=2, ensure_ascii=False) + "\n").encode("utf-8"))
    if args.check and json.loads(args.check.read_bytes()) != result:
        raise ValueError("Z790 B archived evidence differs from fresh original-byte replay")
    print(json.dumps(result["counts"], sort_keys=True))


if __name__ == "__main__":
    main()

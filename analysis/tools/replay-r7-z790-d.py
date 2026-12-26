#!/usr/bin/env python3
"""Replay the ordinary Intel client VF Points menu, enumerators and list refresh on finite captures."""
import argparse
from collections import Counter
import hashlib
import json
import math
from pathlib import Path
import runpy
import struct
import zipfile

from capstone import Cs, CS_ARCH_X86, CS_MODE_64
from unicorn import UC_HOOK_CODE


TOOLS = Path(__file__).resolve().parent
ROOT = TOOLS.parents[1]
LEGACY = runpy.run_path(str(TOOLS / "replay-board-z790.py"))
IMAGES = runpy.run_path(str(TOOLS / "replay-board-w790.py"))
LEGACY["CODE_RANGES"].clear()
STACK, STOP = (LEGACY[n] for n in ("STACK", "STOP"))
BASE = 0x140000000
MASK = (1 << 32) - 1
DOMAINS = ("core", "ring")
SPANS = {
    "elf": {
        "menu_meta": (0xa72e00, 0x16), "menu_meta_dispatch": (0xa72b30, 0x1c),
        "menu_meta_case": (0xa72da0, 5), "menu_meta_table_entry": (0x167e924, 4),
        "menu": (0x8ea930, 0x639), "core_enum": (0x393be0, 0x2f9), "ring_enum": (0x393ee0, 0x356),
        "core_ctor": (0xa02c80, 0xee), "ring_ctor": (0xa04ba0, 0xfe),
        "core_show": (0xa023f0, 0x88c), "ring_show": (0xa03b80, 0x1011),
        "core_refresh": (0xa02e30, 0x16), "ring_refresh": (0xa04ff0, 0x16),
        "core_meta": (0xa7b1d0, 0x45), "ring_meta": (0xa7b310, 0x63),
        "ring_meta_table": (0x168c5e0, 20), "signed_helper": (0x38d450, 0x49),
    },
    "pe": {
        "menu_meta": (0xd97800, 0x29), "menu_meta_case": (0xd97856, 5),
        "menu_meta_table_entry": (0xd97a14, 4),
        "menu": (0xbe2200, 0x5c2), "core_enum": (0x26de80, 0x2dc), "ring_enum": (0x26edc0, 0x2dc),
        "core_ctor": (0xd344f0, 0x31d), "ring_ctor": (0xd368b0, 0x9c),
        "core_show": (0xd34fb0, 0x585), "ring_show": (0xd373c0, 0x9b7),
        "core_refresh": (0xd34890, 0x1b), "ring_refresh": (0xd36be0, 0x1b),
        "core_meta": (0xda1460, 0x3c), "ring_meta": (0xda17a0, 0x4d),
    },
}
# Call sites identifying the three users of an enumeration. The PE core constructor
# samples once more before calling its own list publisher.
CALLERS = {
    "elf": {0x8eaa90: "menu", 0x8eaaf9: "menu", 0xa0243b: "list", 0xa03fce: "list"},
    "pe": {0xbe24e8: "menu", 0xbe2586: "menu", 0xd3458e: "constructor", 0xd35005: "list", 0xd378b7: "list"},
}
UNITS = (0, 1, -1, 2, -2, 9, -9, 32, -32, 51, -51, 64, -64, 128, -128)
RATIOS = (8, 12, 16, 20, 24, 28, 32, 36, 40, 44, 46, 48, 50, 50, 52)
META_TABLES = {
    "elf": ((0x167ea60, 0x167f2a0), (0x168c460, 0x168c500), (0x168c620, 0x168c700)),
    "pe": ((0x109c7a0, 0x450e8b0), (0x10a33c0, 0x451b6e0), (0x10a3600, 0x451bab0)),
}
BRANCHES = {
    "elf": {"core_ready_and_operand": (0x393cf0, 0x393cff), "core_status_exit": (0x393d2d, 0x393d36),
            "ring_ready_and_operand": (0x393fe5, 0x394002), "ring_status_exit": (0x394039, 0x394044),
            "ring_rounded_status_exit": (0x394140, 0x394150), "core_menu_gate": (0x8eaa95, 0x8eaaa1),
            "ring_menu_gate": (0x8eabc8, 0x8eabd4), "core_insert": (0xa026b2, 0xa026cf),
            "ring_insert": (0xa041b6, 0xa041d4)},
    "pe": {"core_ready_and_operand": (0x26df92, 0x26dfb1), "core_status_exit": (0x26e030, 0x26e03a),
           "ring_ready_and_operand": (0x26eed2, 0x26eef1), "ring_status_exit": (0x26ef70, 0x26ef7a),
           "core_menu_gate": (0xbe2500, 0xbe2516), "ring_menu_gate": (0xbe269a, 0xbe26b0),
           "core_insert": (0xd353b9, 0xd353da), "ring_insert": (0xd37b31, 0xd37b51)},
}


def sha(data):
    return hashlib.sha256(data).hexdigest()


class ZipMember:
    def __init__(self, path):
        self.path = path

    def read_bytes(self):
        with zipfile.ZipFile(self.path) as z:
            return z.read("octool-linux/octool")


def integer_mv(units, round_out):
    """Comparator for the ordinary signed offsets used here, in units of 1/1024 V."""
    magnitude, fraction = divmod(abs(units) * 1000, 1024)
    truncated = -magnitude if units < 0 else magnitude
    if round_out and fraction:
        return truncated + (-1 if truncated < 0 else 1)
    return truncated


def word(units, ratio, neighbors):
    return ((units & 2047) << 21) | (neighbors << 8) | ratio


class Session(LEGACY["Machine"]):
    def __init__(self, edition, image, *, route_only=False):
        super().__init__(image)
        self.edition = edition
        self.pe = edition == "pe"
        self.base = BASE if self.pe else 0
        self.registers = ("rcx", "rdx", "r8", "r9") if self.pe else ("rdi", "rsi", "rdx", "rcx")
        self.strings = {}
        self.panels, self.widgets, self.items = {}, {}, {}
        self.rows = {name: [] for name in DOMAINS}
        self.events, self.sweeps, self.queue = [], [], []
        self.publications = []
        self.generation = Counter()
        self.source_count = Counter()
        self.stubs = {}
        self.item_vtable = self.alloc(16)
        destroy = 0x60000000
        self.qword(self.item_vtable + (0 if self.pe else 8), destroy)
        self.hook(destroy, self.delete_first)
        self.stage = "menu"
        for name, (rva, size) in SPANS[edition].items():
            self.original(rva, size)
        if not route_only:
            for domain in DOMAINS:
                self.watch(domain + "_enum", lambda d=domain: self.begin_sweep(d))
                self.watch(domain + "_show", lambda d=domain: self.enter_show(d))
            for rva in CALLERS[edition]:
                at = self.base + rva + 5
                self.uc.hook_add(UC_HOOK_CODE, lambda *_: self.finish_sweep(), begin=at, end=at)
        self.wire()

    def args(self):
        return tuple(self.reg(k) for k in self.registers)

    def put(self, address, data):
        for page in range(address & ~4095, (address + len(data) + 4095) & ~4095, 4096):
            if page not in self.pages:
                self.uc.mem_map(page, 4096)
                self.pages.add(page)
        self.uc.mem_write(address, data)

    def original(self, rva, size):
        address = self.base + rva
        self.put(address, self.image.read(address, size))

    def at(self, rva, callback):
        self.hook(self.base + rva, callback)

    def imported(self, call, callback):
        at = self.base + call
        raw = self.image.read(at, 6)
        assert raw[:2] == b"\xff\x15"
        iat = at + 6 + struct.unpack_from("<i", raw, 2)[0]
        assert iat not in self.stubs
        target = 0x60000100 + 16 * len(self.stubs)
        self.stubs[iat] = target
        self.put(iat, struct.pack("<Q", target))
        self.hook(target, callback)

    def watch(self, name, callback):
        at = self.base + SPANS[self.edition][name][0]
        self.uc.hook_add(UC_HOOK_CODE, lambda *_: callback(), begin=at, end=at)

    def invoke(self, name, *args):
        self.set("rsp", STACK - 8)
        self.qword(STACK - 8, STOP)
        for reg, value in zip(self.registers, args):
            self.set(reg, value)
        self.run(self.base + SPANS[self.edition][name][0], STOP)
        assert not self.queue

    def qdata(self, s):
        ptr = self.alloc(8)
        self.uc.mem_write(ptr, b"\xff" * 4)
        self.strings[ptr] = s
        return ptr

    def set_string(self, obj, s):
        self.qword(obj, self.qdata(s))
        return obj

    def txt(self, obj):
        return self.strings[self.integer(obj, 8)]

    def literal(self, at, length=MASK):
        if length & MASK == MASK:
            return self.image.read(at, 64).split(b"\0", 1)[0].decode("ascii")
        return self.image.read(at, length).decode("ascii")

    def wire(self):
        # Hardware transport is replaced in its entirety by two named bounded callbacks.
        for rva, fn in ((0x69220 if self.pe else 0x36f720, self.request),
                        (0x68790 if self.pe else 0x36f7d0, self.read_response),
                        (0x6bad0 if self.pe else 0x28bfc0, self.first_vector_insert)):
            self.at(rva, fn)
        arg = self.args
        allocate = lambda: self.alloc(arg()[0])
        free = lambda: None
        number = lambda: self.set_string(arg()[0], str(struct.unpack("<i", struct.pack("<I", arg()[1] & MASK))[0]))
        utf8 = lambda: self.set_string(arg()[0], self.literal(arg()[1], arg()[2] & MASK))
        ascii_data = lambda: self.qdata(self.literal(arg()[0], arg()[1] & MASK))
        assign = lambda: self.set_string(arg()[0], self.txt(arg()[1]))
        append = lambda: self.set_string(arg()[0], self.txt(arg()[0]) + self.txt(arg()[1]))
        count = lambda: len(self.rows[self.widgets[arg()[0]]])
        setup_core = lambda: self.setup("core")
        setup_ring = lambda: self.setup("ring")
        if self.pe:
            for rva, fn in {
                0xe51c2c: allocate, 0xe51c68: free, 0x5bcf0: self.pair_allocate, 0xe52b76: self.copy_pair,
                0x5b650: self.release_vector, 0xe52030: free, 0x4e4970: lambda: 0,
                0xd349d0: setup_core, 0xd36d50: setup_ring,
            }.items():
                self.at(rva, fn)
            for site, fn in {
                0x26dfd5: self.log2, 0xd3450b: free, 0xd3455b: ascii_data, 0xd34574: self.title,
                0xd34583: free, 0xd36934: self.hide, 0xbe255a: self.show_window, 0xbe256b: self.attribute,
                0xd34ff3: count, 0xd3513c: lambda: self.set_string(arg()[0], ""),
                0xd351b7: number, 0xd351d7: number, 0xd351f2: utf8, 0xd35207: append,
                0xd35218: assign, 0xd352d3: assign,
                0xd353b3: lambda: self.set_string(arg()[0], self.txt(arg()[0]) + self.literal(arg()[1])),
                0xd353d4: self.insert, 0xd35417: self.select, 0xd354ba: self.first_item, 0xd354d1: self.detach,
            }.items():
                self.imported(site, fn)
            self.put(BASE + 0x45280b0, bytes(4))
            self.put(BASE + 0x4528840, bytes(1))
            self.original(0xf91498, 8)
            self.put(BASE + 0x4520ab8, bytes(8))
        else:
            for rva, fn in {
                0x14c6b0: allocate, 0x14a2a0: free, 0x14daa0: self.log2, 0x4bbb70: lambda: 0,
                0xd44660: free, 0xa01d80: setup_core, 0xa03350: setup_ring, 0x142ec90: ascii_data,
                0xd33800: self.title, 0xd2b8d0: self.hide, 0xd3fdc0: self.show_window, 0xd356f0: self.attribute,
                0xef9d60: count, 0x1431c60: number, 0x1431cd0: number, 0x142ee50: utf8, 0x142bc50: append,
                0x142b8d0: assign, 0xefb9e0: self.insert, 0xef9e20: self.select, 0xef9c90: self.first_item,
                0xef9fb0: self.detach,
            }.items():
                self.at(rva, fn)
            self.put(0x1c7c630, bytes(1))
            self.put(0x1c7c642, bytes(1))
            self.original(0x1620928, 8)
            self.original(0x181cb00, 8)
            self.strings[0x181cb00] = ""

    def pair_allocate(self):
        assert self.args()[1] == 2
        return self.alloc(8)

    def copy_pair(self):
        dst, src, length, _ = self.args()
        assert length == 8
        self.uc.mem_write(dst, bytes(self.uc.mem_read(src, length)))
        return dst

    def first_vector_insert(self):
        vector, pos, src, _ = self.args()
        assert self.integer(vector, 8) == pos == self.integer(vector + 8, 8) == 0
        begin = self.integer(src, 8)
        assert self.integer(src + 8, 8) == begin + 8
        backing, pair = self.alloc(24 * 15), self.alloc(8)
        self.uc.mem_write(pair, bytes(self.uc.mem_read(begin, 8)))
        self.uc.mem_write(backing, struct.pack("<QQQ", pair, pair + 8, pair + 8))
        self.uc.mem_write(vector, struct.pack("<QQQ", backing, backing + 24, backing + 15 * 24))
        return backing

    def release_vector(self):
        self.uc.mem_write(self.args()[0], bytes(24))

    def log2(self):
        raw = struct.pack("<Q", self.reg("xmm0") & ((1 << 64) - 1))
        value = struct.unpack("<d", raw)[0]
        assert 0 < value <= 1023
        self.set("xmm0", struct.unpack("<Q", struct.pack("<d", math.log2(value)))[0])

    def begin_sweep(self, domain):
        if self.sweeps:
            assert len(self.sweeps[-1]["points"]) == 15 and not self.queue
        caller = self.integer(self.reg("rsp"), 8) - self.base - 5
        role = CALLERS[self.edition][caller]
        self.generation[domain] += 1
        self.sweeps.append(dict(domain=domain, origin=role, caller=hex(caller), stage=self.stage, points=[]))
        self.events.append([self.stage, domain, "enumerate", role])

    def finish_sweep(self):
        vector = self.reg("rax")
        first, last, _ = struct.unpack("<QQQ", self.uc.mem_read(vector, 24))
        sw = self.sweeps[-1]
        assert not self.queue and last - first == 24 * 15
        pairs = []
        for row in range(first, last, 24):
            start, end, _ = struct.unpack("<QQQ", self.uc.mem_read(row, 24))
            assert end - start == 8
            pairs.append(list(struct.unpack("<ii", self.uc.mem_read(start, 8))))
        assert pairs == [record[-2:] for record in sw["points"]]
        sw["native_returned_ratio_mv"] = pairs

    def request(self):
        msr, data, command, _ = self.args()
        sw = self.sweeps[-1]
        point = len(sw["points"]) + 1
        domain = sw["domain"]
        assert not self.queue and 1 <= point <= 15
        assert (msr, data, command) == (0x150, 0, 0x80000010 | (0x200 if domain == "ring" else 0) | point << 16)
        ordinal = self.generation[domain] - 1
        # Adjacent plateaus and signed steps are ordinary chart data. Distinct ready
        # and post-ready payloads identify the sampled read without using stale/busy data.
        ratio = RATIOS[point - 1] + ordinal - (2 if domain == "ring" else 0)
        units = UNITS[point - 1]
        ready = word(units, ratio, 0x02a)
        extra = word(units, ratio + 1, 0x035)
        retries = (point + ordinal) % 3
        double_read = self.pe or domain == "ring"
        self.queue = [(0x80000000, ready)] * retries + [(0, ready)]
        if double_read:
            self.queue.append((0, extra))
        sw["points"].append([point, hex(command), f"0x{ready:08x}", f"0x{extra:08x}" if double_read else None,
                             0, ratio + int(double_read), integer_mv(units, double_read)])
        return 1

    def read_response(self):
        msr, lo, hi, _ = self.args()
        assert msr == 0x150 and self.queue
        status, value = self.queue.pop(0)
        self.uc.mem_write(lo, struct.pack("<I", value))
        self.uc.mem_write(hi, struct.pack("<I", status))
        self.sweeps[-1]["points"][-1][4] += 1
        return 1

    def setup(self, domain):
        ui, panel, _, _ = self.args()
        self.panels[panel] = domain
        widget = self.alloc(16)
        self.widgets[widget] = domain
        self.qword(ui + 8, widget)
        if domain == "ring":
            self.ring_combo = self.alloc(16)
            self.qword(ui + 0x30, self.ring_combo)

    def title(self):
        panel, text, _, _ = self.args()
        assert self.txt(text) == "VF Points"
        self.events.append([self.stage, self.panels[panel], "title", self.txt(text)])

    def hide(self):
        combo, hidden, _, _ = self.args()
        assert combo == self.ring_combo and hidden & 255 == 1
        self.events.append([self.stage, "ring", "combo_hidden", True])

    def show_window(self):
        self.events.append([self.stage, self.panels[self.args()[0]], "show_window"])

    def attribute(self):
        panel, key, enabled, _ = self.args()
        assert self.panels[panel] in DOMAINS and key in (0x4c, 0x37) and enabled & 255 == 1
        self.events.append([self.stage, self.panels[panel], "attribute", hex(key)])

    def enter_show(self, domain):
        assert self.panels[self.args()[0]] == domain
        self.events.append([self.stage, domain, "show_me", len(self.rows[domain])])

    def insert(self):
        widget, row, string, _ = self.args()
        domain = self.widgets[widget]
        assert row == len(self.rows[domain])
        point, _, _, _, _, ratio, offset = self.sweeps[-1]["points"][row]
        assert self.sweeps[-1]["domain"] == domain and self.sweeps[-1]["origin"] == "list"
        observed = self.txt(string)
        assert observed == f"VF Point {point} : {ratio * 100}MHz : {offset}mv", observed
        item = self.alloc(16)
        self.qword(item, self.item_vtable)
        self.items[item] = domain
        self.rows[domain].append((item, observed))
        self.source_count["list_insertions"] += 1

    def select(self):
        widget, row, _, _ = self.args()
        domain = self.widgets[widget]
        assert row == 0 and len(self.rows[domain]) == 15
        self.publications.append(dict(stage=self.stage, domain=domain, selected_row=row,
                                      rows=[text for _, text in self.rows[domain]]))
        self.events.append([self.stage, domain, "select", row])

    def first_item(self):
        widget, row, _, _ = self.args()
        assert row == 0 and self.rows[self.widgets[widget]]
        return self.rows[self.widgets[widget]][0][0]

    def detach(self):
        widget, item, embedded_widget, _ = self.args()
        assert self.rows[self.widgets[widget]][0][0] == item and embedded_widget == 0
        self.source_count["detach_first"] += 1

    def delete_first(self):
        item = self.args()[0]
        domain = self.items[item]
        assert self.rows[domain].pop(0)[0] == item
        self.source_count["delete_first"] += 1


def metadata(edition, image):
    base = BASE if edition == "pe" else 0
    records = []
    for (table, strings), (cls, instance) in zip(META_TABLES[edition],
                                                (("MainWindow", 9), ("vfpoints", 0), ("vfpoints_ring", 0))):
        def string(index):
            at = base + strings + 24 * index
            _, n, _, _, rel = struct.unpack("<iIIIq", image.read(at, 24))
            return image.read(at + rel, n).decode("utf-8")

        header = struct.unpack("<14I", image.read(base + table, 56))
        assert header[0] in (7, 8) and string(header[1]) == cls and instance < header[4]
        name, argc, _, _, _ = struct.unpack("<5I", image.read(base + table + 4 * header[5] + 20 * instance, 20))
        slot = string(name)
        assert slot == ("on_actionVF_Points_triggered" if cls == "MainWindow" else "on_pushButton_2_clicked")
        assert argc == 0
        records.append(dict(qt_class=cls, metadata_rva=hex(table), string_table_rva=hex(strings),
                            method_index=instance, method=slot))
    return records


def source_windows(edition, image):
    base = BASE if edition == "pe" else 0
    dis = Cs(CS_ARCH_X86, CS_MODE_64)
    windows = {}
    for name, (start, end) in BRANCHES[edition].items():
        raw = image.read(base + start, end - start)
        ins = list(dis.disasm(raw, start))
        assert sum(i.size for i in ins) == len(raw), name
        windows[name] = dict(rva=hex(start), bytes=raw.hex(),
                             instructions=[(i.mnemonic + " " + i.op_str).strip() for i in ins])
    return windows


def window_labels(edition, image):
    # All coordinates name literal operands of the two original Ui setup/retranslate functions.
    pe = edition == "pe"
    base = BASE if pe else 0
    locations = ({"core": 0x108ea70, "ring": 0x108ecf0, "refresh": 0x1027360, "list": 0x1022ce0,
                  "refresh_object": 0xffdd28, "title": 0x10772a0} if pe else
                 {"core": 0x1667e08, "ring": 0x1667e98, "refresh": 0x15df87e, "list": 0x164cf5f,
                  "refresh_object": 0x162dc6d, "title": 0x1662216})
    refs = ([0xd34f4a, 0xd3735e, 0xd34ee5, 0xd34b43, 0xd34cf8, 0xd34554] if pe else
            [0xa01c5b, 0xa0322b, 0xa01bd9, 0xa01f22, 0xa020e9, 0xa02ce5])
    result = {}
    for (name, target), instruction in zip(locations.items(), refs):
        raw = image.read(base + instruction, 7)
        assert raw[1] == 0x8d and instruction + 7 + struct.unpack_from("<i", raw, 3)[0] == target
        value = image.read(base + target, 160).split(b"\0", 1)[0].decode("ascii")
        result[name] = dict(operand_rva=hex(instruction), string_rva=hex(target), text=value)
    assert "Core Domain" in result["core"]["text"] and "Ring Domain" in result["ring"]["text"]
    assert [result[k]["text"] for k in ("refresh", "list", "refresh_object", "title")] == [
        "Refresh", "listWidget", "pushButton_2", "VF Points"]
    return result


def route_matrix(edition, image):
    """Run the real menu gate on finite typed domain-vector results at its helper boundaries."""
    cases = []
    for core, ring in ((False, False), (False, True), (True, False), (True, True)):
        m = Session(edition, image, route_only=True)
        available = {"core": core, "ring": ring}
        requested = []
        constructed = []

        def returned(domain):
            requested.append(domain)
            vector = m.args()[0]
            if available[domain]:
                pair, rows = m.alloc(8), m.alloc(24)
                m.uc.mem_write(pair, struct.pack("<ii", 36, 0))
                m.uc.mem_write(rows, struct.pack("<QQQ", pair, pair + 8, pair + 8))
                m.uc.mem_write(vector, struct.pack("<QQQ", rows, rows + 24, rows + 24))
            else:
                m.uc.mem_write(vector, bytes(24))
            return vector

        def constructor(domain):
            panel, parent, _, _ = m.args()
            assert parent == 0
            constructed.append(domain)
            m.panels[panel] = domain
            return panel

        for domain in DOMAINS:
            m.at(SPANS[edition][domain + "_enum"][0], lambda d=domain: returned(d))
            m.at(SPANS[edition][domain + "_ctor"][0], lambda d=domain: constructor(d))
        m.invoke("menu_meta", m.alloc(0x100), 0, 9, 0)
        shown = [e[1] for e in m.events if e[2] == "show_window"]
        assert requested == list(DOMAINS)
        assert constructed == shown == [d for d in DOMAINS if available[d]]
        cases.append(dict(typed_vector_row_counts=[int(core), int(ring)], original_probe_order=requested,
                          original_constructors_invoked=constructed, shown_windows=shown))
    return cases


def exercise(edition, image):
    m = Session(edition, image)
    m.invoke("menu_meta", m.alloc(0x100), 0, 9, 0)
    assert [p["domain"] for p in m.publications] == list(DOMAINS)
    menu_origins = [(s["domain"], s["origin"]) for s in m.sweeps]
    assert menu_origins == ([("core", "menu")] + ([("core", "constructor")] if m.pe else []) +
                            [("core", "list"), ("ring", "menu"), ("ring", "list")])
    for domain in DOMAINS:
        m.stage = "refresh"
        panel = next(addr for addr, name in m.panels.items() if name == domain)
        m.invoke(domain + "_meta", panel, 0, 0, 0)
    assert [(p["stage"], p["domain"]) for p in m.publications] == [
        (stage, domain) for stage in ("menu", "refresh") for domain in DOMAINS]
    assert m.source_count == {"list_insertions": 60, "detach_first": 30, "delete_first": 30}
    for domain in DOMAINS:
        entries = [e[3] for e in m.events if e[1:3] == [domain, "show_me"]]
        assert entries == [0, 15, 0]
    assert all(len(s["points"]) == 15 for s in m.sweeps)
    assert [e[1] for e in m.events if e[2] == "show_window"] == list(DOMAINS)
    routes = route_matrix(edition, image)
    counts = dict(complete_menu_or_refresh_invocations=3, full_path_menu_calls=1, refresh_slot_calls=2,
                  enumerator_invocations=len(m.sweeps),
                  point_requests=sum(len(s["points"]) for s in m.sweeps),
                  synthetic_response_reads=sum(row[4] for s in m.sweeps for row in s["points"]),
                  list_publications=len(m.publications), additional_typed_menu_gate_runs=len(routes),
                  total_original_entry_runs=3 + len(routes), **m.source_count)
    return dict(source_sha256=sha(image.data), meta=metadata(edition, image), window_labels=window_labels(edition, image),
        instruction_windows=source_windows(edition, image), spans={
        k: dict(rva=hex(rva), size=size, sha256=sha(image.read(m.base + rva, size)))
        for k, (rva, size) in SPANS[edition].items()}, counts=counts, events=m.events,
        enumerations=m.sweeps, publications=m.publications, typed_menu_gate_runs=routes)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--linux-zip", type=Path, default=ROOT / "dist/octool-linux.zip")
    parser.add_argument("--windows", type=Path, default=ROOT.parent / "octool-windows/Tool.exe")
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    args = parser.parse_args()
    editions = {name: exercise(name, IMAGES["Image"](path, IMAGES[identity])) for name, path, identity in
                (("elf", ZipMember(args.linux_zip), "ELF_SHA"), ("pe", args.windows, "PE_SHA"))}
    result = dict(schema="octool.r7.z790-d.v1", platform="Z790", track="D", baseline="ef08469",
                  hardware_accessed=False, original_process_started=False, editions=editions,
                  fixed_sources={"elf": "dist/octool-linux.zip!octool-linux/octool", "pe": "../octool-windows/Tool.exe"},
                  point_columns=["selector", "original query high dword", "first ready low", "post-ready low if read",
                                 "observed response reads including busy", "reference ratio",
                                 "reference integer mV (compared with native_returned_ratio_mv)"],
                  counts={k: sum(e["counts"][k] for e in editions.values()) for k in editions["elf"]["counts"]},
                  scope="The two original client menu functions run from their Qt metaobject's named method 9 to "
                        "return. Both original constructors, "
                        "enumerators and publishers run against finite status-zero synthetic responses, with NVL/ARL "
                        "flags clear. Each refresh dispatch starts at its own edition's Qt static metacall, method 0.",
                  legacy_quirks={
                      "z790_vf_ready_sample_depends_on_edition_and_domain":
                          "For the same successful command, ELF core consumes its first ready reply; ELF ring and "
                          "both PE domains read again and use that later reply for both payload and status.",
                      "z790_vf_negative_one_step_displayed_positive":
                          "A raw offset of -1/1024 V yields +1mv in the ELF ring and both PE lists; ELF core yields 0mv.",
                      "z790_vf_points_menu_resamples_before_display":
                          "Four complete scans on the ELF and five on the PE when both domains open, including the "
                          "additional PE core constructor pass. Each publisher consumes an independent scan.",
                      "z790_vf_points_refresh_uses_two_show_calls":
                          "The named Refresh slot executes the same publisher twice. A populated first pass deletes "
                          "row zero repeatedly. The second pass reads and republishes the rows."},
                  findings=[
                      "The ordinary action probes core and ring independently. A nonempty result enters its window. "
                      "The ELF probes each domain twice including the list read. The PE core adds a constructor "
                      "probe; its list still uses a new scan. Each new scan in the fixture has different ratios. "
                      "A separate 0/1-row typed-vector matrix executes the menu gate and shows just the domains with rows.",
                      "Both enumerate selectors 1 through 15 in order. Every successful pair is included, including "
                      "equal adjacent ratios. The application attaches the 1-based displayed ordinal when formatting.",
                      "ELF core consumes the first ready observation and truncates toward zero. ELF ring and both "
                      "PE enumerators perform another read and consume its data. They round nonintegral results "
                      "away from zero using the truncated quotient sign. Encoded -1 consequently displays +1 mV "
                      "on those three paths and 0 mV on ELF core. Encoded ±128 produces ±125 mV everywhere.",
                      "Both windows append at the current list count, print the ratio byte multiplied by 100 with "
                      "the literal MHz, then the offset with lowercase mv. Row zero is selected after all appends. "
                      "Both windows have the same title. Their original labels read Core Domain and Ring Domain. "
                      "The normal ring constructor hides its combo box.",
                      "Refresh calls show_me twice. Given populated lists the first pass removes each current row "
                      "zero, then returns. The second pass enumerates, publishes the new list and selects row zero.",
                  ],
                  limits=["Qt allocation, strings, widgets, vector growth/disposal, log2 and transport are "
                          "in-memory boundaries. The optional core UEFI-variable lookup reports unavailable. The "
                          "ELF/PE normal list code, integer calculations, selectors, call order and insertion operands execute. "
                          "The additional typed-vector menu cases stop at the enumerator and constructor boundaries.",
                          "Both domains use successful complete sequences. The source branches at ELF 0x393d2d, "
                          "0x394039 and PE 0x26e030, 0x26ef70 exit on nonzero status before insertion. The meaning "
                          "of individual firmware statuses or the number supported by physical hardware was not tested. "
                          "The signed units tested span -128 through +128. The original signed path flips bits through "
                          "the most significant set bit of its low ten-bit operand before its fixed mask and inversion. "
                          "The observed integer conversion is qualified by this fixture range.",
                          "Baseline IntelVfPanel/readIntelVf expose configured ratio, precise signed mV, raw reply "
                          "and per-point status. The legacy list has its own integer display and selection semantics. "
                          "The compiled non-NVL/non-ARL route is shared; B7 is the recovered application's explicit "
                          "supported profile. Original CPUID detection, live BCLK, silicon results, the settings "
                          "action and NVL/ARL routes were outside these experiments."])
    if args.output:
        args.output.write_bytes((json.dumps(result, indent=2, ensure_ascii=False) + "\n").encode())
    else:
        assert json.loads(args.check.read_bytes()) == result, "archived Z790 D replay differs"
    print(json.dumps(result["counts"], sort_keys=True))


if __name__ == "__main__":
    main()

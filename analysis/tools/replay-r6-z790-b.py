#!/usr/bin/env python3
"""Replay both adjacent Z790 OCMB ratio rows and independent readback on simulated MSR I/O."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import struct

from unicorn import UC_HOOK_CODE


TOOLS = Path(__file__).resolve().parent
PREVIOUS = runpy.run_path(str(TOOLS / "replay-r5-z790-b.py"))
LEGACY = PREVIOUS["legacy"]
LEGACY["CODE_RANGES"][:] = [
    (0x263000, 0x265000), (0x326000, 0x327000), (0x36f000, 0x370000), (0x374000, 0x377000),
    (0x379000, 0x37a000), (0x37b000, 0x37c000), (0x4b1000, 0x4b2000),
    (0x847000, 0x84b000), (0x84c000, 0x84d000), (0x851000, 0x853000),
    (0x15cd000, 0x15ce000), (0x163a000, 0x163d000), (0x1660000, 0x1661000),
]
PANEL, STACK, STOP = (LEGACY[key] for key in ("PANEL", "STACK", "STOP"))
U32, BUSY = (1 << 32) - 1, 1 << 63
SLOT = 0x851f80
LABELS = {5: "OCMB Final VF Ratio", 6: "OCMB Max Per Core Ratio"}
COMMANDS = {0x10: "global_or_selected_ratio_get", 0x11: "global_or_selected_ratio_set",
            0x14: "override_get", 0x15: "override_set",
            0x1c: "per_core_ratio_get", 0x1d: "per_core_ratio_set"}
READ_SITES = {
    0x374213: "override_ready", 0x37422b: "override_operand", 0x37425b: "override_set_ready",
    0x3742e3: "override_ready", 0x3742fb: "override_operand", 0x37432b: "override_set_ready",
    0x375f4b: "global_ratio_ready", 0x3765fe: "selected_pre_ready",
    0x37663e: "selected_ratio_ready", 0x376686: "selected_set_ready",
    0x37b8fe: "bulk_first_ready", 0x37b93e: "bulk_second_ready",
    0x3795de: "read_per_core_ready", 0x375b8b: "read_global_ready", 0x375ba3: "read_global_operand",
}


class CaptureBoundary(Exception):
    """Stop at a missing synthetic arrival or the original C++ out-of-range throw."""


def digest(data):
    return hashlib.sha256(data).hexdigest()


def hexword(value):
    return f"0x{value:016x}"


def machine(image):
    m = PREVIOUS["machine"](image)
    # BSS: GLOBAL_IS_NVL (0x1c7c630) and GLOBAL_IS_GNR_SP (0x1c7c641).
    m.uc.mem_map(0x1c7c000, 0x1000)
    return m


def install_topology(m, base, count, groups, targets):
    for offset, values, fmt in ((0x10, groups, "H"), (0x40, [1] * count, "B"),
                                (0x80, targets, "I")):
        data = struct.pack("<" + fmt * len(values), *values)
        start = m.alloc(max(len(data), 1))
        if data:
            m.uc.mem_write(start, data)
        m.qword(base + offset, start)
        m.qword(base + offset + 8, start + len(data))


def qdata(m, text):
    raw = text.encode("utf-16-le")
    ptr = m.alloc(26 + len(raw))
    m.uc.mem_write(ptr, struct.pack("<iiQQ", -1, len(raw) // 2, 0, 24) + raw + bytes(2))
    return ptr


def string_at(m, obj):
    ptr = m.integer(obj, 8)
    raw = m.uc.mem_read(ptr + m.integer(ptr + 16, 8), m.integer(ptr + 4, 4) * 2)
    return bytes(raw).decode("utf-16-le")


def ascii_at(image, at):
    return image.read(at, 80).split(b"\0", 1)[0].decode("ascii")


def widgets(m):
    ui = m.alloc(0x300)
    m.qword(PANEL + 0x300, ui)
    controls = {}
    for offset, name in ((0x188, "domain_2"), (0x190, "lineEdit_2"),
                         (0x290, "label_68"), (0x298, "lineEdit_75")):
        ptr = m.alloc(16)
        m.qword(ui + offset, ptr)
        controls[ptr] = name
    return controls


def constructor(image):
    # Run the original producer of the 19 std::strings; supply those strings to its original Qt insert loop.
    names = PREVIOUS["labels_from_constructor"](image)
    m = machine(image)
    controls = widgets(m)
    table = m.alloc(32 * len(names))
    for i, name in enumerate(names):
        raw = name.encode("utf-8")
        data = m.alloc(len(raw) + 1)
        m.uc.mem_write(data, raw + b"\0")
        m.qword(table + 32 * i, data)
        m.qword(table + 32 * i + 8, len(raw))
    m.qword(PANEL + 0x2b8, table)
    m.qword(PANEL + 0x2c0, table + 32 * len(names))
    sp = m.reg("rsp")
    for reg, off in (("r12", 0x50), ("r13", 0x80), ("r14", 0x70)):
        m.set(reg, sp + off)
    m.set("rbp", PANEL)
    inserted = []

    def from_utf8():
        text = bytes(m.uc.mem_read(m.reg("rsi"), m.reg("edx"))).decode("utf-8")
        m.qword(m.reg("rdi"), qdata(m, text))

    def insert():
        assert controls[m.reg("rdi")] == "domain_2" and m.reg("esi") == len(inserted)
        inserted.append(string_at(m, m.reg("rcx")))

    m.hook(0x142ee50, from_utf8)
    m.hook(0xdc6fb0, lambda: len(inserted))
    m.hook(0xdcc570, insert)
    for fn in (0x10af1b0, 0x10af1e0, 0x153c6e0):
        m.hook(fn, lambda: None)
    m.run(0x84c11f, 0x84c628)
    assert inserted == names and [inserted[j] for j in (5, 6)] == list(LABELS.values())
    return inserted


def selection(image, index):
    m = machine(image)
    controls = widgets(m)
    changed = []
    m.hook(0xd2b8d0, lambda: changed.append([controls[m.reg("rdi")], bool(m.reg("esi"))]))
    m.set("esi", index & U32)
    m.run(0x8478a0, STOP)
    assert changed == [[name, index != 5] for name in ("lineEdit_75", "label_68")]
    return {"option": index, "set_hidden": changed}


class Bus:
    """All I/O stops at original MSR wrapper entry; the harness never opens a device."""
    def __init__(self, m, data):
        self.m = m
        self.data = data
        self.events = []
        self.boundary = None
        self.lookups = []
        self.nread = 0
        self.nset = 0
        for address, targeted in ((0x36f670, True), (0x36f720, False)):
            m.hook(address, lambda targeted=targeted: self.write(targeted))
        for address, targeted in ((0x36f880, True), (0x36f7d0, False)):
            m.hook(address, lambda targeted=targeted: self.read(targeted))
        for address in (0x4b14a0, 0x4b1550):
            m.uc.hook_add(UC_HOOK_CODE, self.lookup, begin=address, end=address)
        m.hook(0x14a360, self.out_of_range)

    def site(self):
        return self.m.integer(self.m.reg("rsp"), 8) - 5

    def io(self, targeted):
        assert self.m.reg("edi") == 0x150
        return {"site": hex(self.site()), "target": self.m.reg("ecx") if targeted else None}

    def write(self, targeted):
        m = self.m
        hi, low = m.reg("edx"), m.reg("esi")
        assert hi - 0x80000000 in COMMANDS
        cmd = hi & 0xff
        event = {"op": "write", **self.io(targeted), "command": hex(cmd), "word": hexword(hi << 32 | low)}
        if cmd in (0x11, 0x15, 0x1d):
            acceptance = self.data["set_accepts"]
            event["mock_accepted"] = acceptance[self.nset] if self.nset < len(acceptance) else True
            self.nset += 1
        self.events.append(event)
        return int(self.data["wrapper_ok"])

    def read(self, targeted):
        m = self.m
        event = {"op": "read", **self.io(targeted), "phase": READ_SITES[self.site()]}
        if self.nread == len(self.data["reads"]):
            self.boundary = {"kind": "capture_end", **event}
            raise CaptureBoundary
        val = self.data["reads"][self.nread]
        if val is not None:
            val = int(val, 16)
            m.uc.mem_write(m.reg("rsi"), struct.pack("<I", val & U32))
            m.uc.mem_write(m.reg("rdx"), struct.pack("<I", val >> 32))
        event["outputs"] = hexword(m.integer(m.reg("rdx"), 4) << 32 | m.integer(m.reg("rsi"), 4))
        self.events.append(event)
        self.nread += 1
        return int(self.data["wrapper_ok"])

    def lookup(self, _, address, size, user):
        self.lookups.append(["group" if address == 0x4b14a0 else "target", self.m.reg("esi")])

    def out_of_range(self):
        m = self.m
        kind = {0x4b14c9: "group", 0x4b157f: "target", 0x848d82: "panel_edits"}[self.site()]
        self.boundary = {"kind": "std::out_of_range", "vector": kind, "index": m.reg("esi"),
                         "index_as_size_t": hexword(m.reg("rsi")),
                         "size": m.reg("rdx"), "site": hex(self.site())}
        raise CaptureBoundary


def run_write(image, qt, data):
    m = machine(image)
    controls = widgets(m)
    install_topology(m, PANEL + 0xa8, data["core_count"], data["groups"], data["targets"])
    bus = Bus(m, data)
    visits, converted, dialogs = [], [], []

    def current_index():
        assert controls[m.reg("rdi")] == "domain_2"
        return data["option"]

    def text_field():
        field = controls[m.reg("rsi")]
        visits.append(field)
        text = data[{"lineEdit_2": "value_text", "lineEdit_75": "core_text"}[field]]
        m.qword(m.reg("rdi"), qdata(m, text))

    def parse():
        assert m.reg("edx") == 10 and m.reg("rsi") == 0
        value = qt.convert(string_at(m, m.reg("rdi")))
        converted.append(value)
        return value

    def message(kind):
        assert m.reg("rdi") == PANEL
        dialogs.append([kind, string_at(m, m.reg("rsi")), string_at(m, m.reg("rdx"))])
        return 0x400

    def ascii_string():
        raw = image.read(m.reg("rdi"), m.reg("esi"))
        return qdata(m, raw.decode("ascii"))

    m.hook(0xdc75c0, current_index)
    m.hook(0xddc6d0, text_field)
    m.hook(0x14317a0, parse)
    m.hook(0x142ec90, ascii_string)
    m.hook(0xe97aa0, lambda: message("warning"))
    m.hook(0xe97a60, lambda: message("information"))
    for addr in (0x4e6070, 0xe96ab0, 0xd2d610, 0xe93cd0):
        m.hook(addr, lambda: None)
    try:
        m.run(SLOT, STOP)
    except CaptureBoundary:
        pass
    assert bus.nread == len(data["reads"])
    return {"edit_reads": visits, "converted": converted, "lookups": bus.lookups, "events": bus.events,
            "boundary": bus.boundary, "dialog": dialogs[0] if dialogs else None}


def scenario(option, ratio, core, words, groups=(0, 1), targets=(7, 3), *,
             core_count=None, accepts=(), wrapper=True):
    return {"option": option, "value_text": ratio, "core_text": core,
            "core_count": len(groups) if core_count is None else core_count,
            "groups": list(groups), "targets": list(targets),
            "reads": [None if w is None else hexword(w) for w in words], "set_accepts": list(accepts),
            "wrapper_ok": wrapper}

def run_readback(image, data):
    m = machine(image)
    bus = Bus(m, data)
    sp = m.reg("rsp")
    which = data["view"]
    ordinal = data["ordinal"]
    rows = []
    helpers = []
    initial = 0x13579bdf
    if which == "global-refresh":
        m.set("rbx", PANEL)
        m.uc.mem_write(PANEL + 0x3c, struct.pack("<I", initial))
        start, stop = 0x848c48, 0x848c50
    elif which == "global-report":
        m.uc.mem_write(sp + 0x11c, struct.pack("<I", initial))
        start, stop = 0x326c21, 0x326c2d
    else:
        base = PANEL + (0xa8 if which == "panel" else 0x78)
        install_topology(m, base, len(data["groups"]), data["groups"], data["targets"])
        if which == "panel":
            rowptr = m.alloc(8)
            edit = m.alloc(8)
            m.qword(rowptr, edit)
            m.qword(PANEL + 0x250, rowptr)
            m.qword(PANEL + 0x258, rowptr + (8 if data.get("has_edit", True) else 0))
            # The original loop's visible edit index and topology index arrive separately.
            m.set("rbx", PANEL)
            m.set("r12", 0)
            m.set("r15", 0)
            m.set("r13d", ordinal)
            m.set("r14", base)
            m.set("rbp", sp + 0xa0)

            def number():
                assert m.reg("edx") == 10
                m.qword(m.reg("rdi"), qdata(m, str(m.reg("esi"))))

            def publish():
                assert m.reg("rdi") == edit
                rows.append(string_at(m, m.reg("rsi")))

            m.hook(0x1431cd0, number)
            m.hook(0xddc840, publish)
            start, stop = 0x8487cb, 0x848834
        else:
            assert which == "report"
            stream = PANEL + 0x370
            vtable = m.alloc(128) + 32
            m.qword(stream, vtable)
            m.qword(sp + 8, 0x163ada7)  # original "Core" label
            m.set("rbp", base)
            m.set("r13", PANEL)
            m.set("r12", ordinal)
            m.set("r14", stream)

            def granular():
                assert m.reg("rdi") == base and m.reg("esi") == ordinal
                helpers.append("get_granular_frequency_minus")
                bits, = struct.unpack("<Q", struct.pack("<d", data["granular_minus"]))
                m.set("xmm0", bits)

            def stream_string():
                assert m.reg("rdi") == stream
                rows.append(image.read(m.reg("rsi"), m.reg("edx")).decode("ascii"))
                return stream

            def stream_value(real):
                assert m.reg("rdi") == stream
                if real:
                    bits = m.reg("xmm0") & ((1 << 64) - 1)
                    value, = struct.unpack("<d", struct.pack("<Q", bits))
                else:
                    value = m.reg("esi")
                rows.append(value)
                return stream

            m.hook(0x381e80, granular)
            m.hook(0x14bf50, stream_string)
            m.hook(0x14cc30, lambda: stream_value(False))
            m.hook(0x14b6c0, lambda: stream_value(True))
            start, stop = 0x263fbe, 0x264073
    try:
        m.run(start, stop)
    except CaptureBoundary:
        pass
    assert bus.nread == len(data["reads"])
    member = None
    if which.startswith("global-"):
        address = PANEL + 0x3c if which == "global-refresh" else sp + 0x11c
        value = m.integer(address, 4)
        if bus.boundary is None:
            assert value <= 255
            member = value
        else:
            assert value == initial
    return {"lookups": bus.lookups, "events": bus.events, "boundary": bus.boundary,
            "published": rows, "global_sample": member, "helper_returns_consumed": helpers}


def write_cases(image, qt):
    cases = []
    seen = set()

    def replay(name, inp):
        key = json.dumps(inp, sort_keys=True)
        assert key not in seen, (name, inp)
        seen.add(key)
        res = run_write(image, qt, inp)
        value, core, opt = inp["value_text"], inp["core_text"], inp["option"]
        edits = ["lineEdit_2"]
        if value:
            edits.append("lineEdit_2")
            if opt == 5:
                edits.extend(["lineEdit_75"] * (2 if core else 1))
        assert res["edit_reads"] == edits
        if not value:
            assert not res["events"] and res["dialog"] == ["warning", "Error", "Nothing to Write!"]
        elif opt == 6 and res["boundary"] is None:
            assert res["dialog"] == ["information", "Write", "Applied!"]
        else:
            assert res["dialog"] is None
        sets = [e for e in res["events"] if "mock_accepted" in e]
        for idx, item in enumerate(sets):
            assert item["mock_accepted"] == (inp["set_accepts"][idx] if idx < len(inp["set_accepts"]) else True)
        cases.append({"case": name, "input": inp, "original": res})
        return res

    default = {"all": [0x7777, 0x11223344, 0, 0xaabbccdd],
               "selected": [0x7777, 0x11223344, 0, 0x74, 0xaabbccdd, 0x71],
               "bulk": [0x11112222, 0x33abcdef, 0x55556666, 0x77abc321]}
    settings = [(5, "", "all"), (5, "1", "selected"), (6, "1", "bulk")]
    inputs = [("", None), ("0", 0), ("1", 1), ("+0255", 255), ("256", 256), ("257", 257),
              ("4294967295", U32), ("4294967296", 0), ("-1", 0), ("1x", 0), ("  ", 0),
              ("\u00a0258\u3000", 258), ("\uff11", 0)]
    for opt, core, mode in settings:
        for text, number in inputs:
            inp = scenario(opt, text, core, default[mode] if text else [])
            res = replay("ratio text / " + mode, inp)
            assert res["converted"] == (([number] + ([1] if mode == "selected" else [])) if text else [])
            actual = [(e["command"], e["target"], int(e["word"], 16) & U32) for e in res["events"] if e["op"] == "write"]
            if text:
                if mode == "bulk":
                    wanted = [(cmd, target, operand | (number & 255) if cmd == "0x1d" else 0)
                              for target, operand in ((7, 0x33abcd00), (3, 0x77abc300))
                              for cmd in ("0x1c", "0x1c", "0x1d")]
                else:
                    target = 3 if mode == "selected" else None
                    wanted = [("0x14", None, 0), ("0x15", None, 0x1122334c if mode == "selected" else 0x11223344),
                              ("0x10", target, 0), ("0x11", target, 0xaabbcc00 | (number & 255))]
                assert actual == wanted
                assert res["boundary"] is None
            else:
                assert not actual

    for text, expected in (("0", 0), ("+01", 1), (" 1 ", 1), ("-1", 0), (" ", 0),
                           ("wrong", 0), ("4294967296", 0), ("\uff11", 0), ("\u00a01\u3000", 1),
                           ("2", 2), ("2147483648", 0x80000000), ("4294967295", U32)):
        words = default["selected"][:3] if expected >= 2 else default["selected"]
        res = replay("separately converted core editor", scenario(5, "117", text, words))
        assert res["converted"] == [117, expected] and res["lookups"][0] == ["group", expected]
        if expected >= 2:
            boundary = res["boundary"]
            assert boundary["vector"] == "group" and boundary["size"] == 2
            assert [e["command"] for e in res["events"] if e["op"] == "write"] == ["0x14", "0x15"]
        else:
            sets = [e for e in res["events"] if "mock_accepted" in e]
            assert sets[-1]["target"] == [7, 3][expected] and not res["boundary"]
    for mask_text in ("", "0", "-1", "4294967295", "\u2003"):
        res = replay("hidden editor has no effect on bulk command", scenario(6, "117", mask_text, default["bulk"]))
        assert res["lookups"] == [["group", 0], ["target", 0], ["group", 1], ["target", 1]]

    rejection = [False, True, False, True]
    # Exercise every boundary of each path, including retained outputs on explicitly returned mock calls.
    full_reads = {
        "all": [BUSY | 5, None, 0xff00000099, BUSY | 0x99887766, BUSY | 1, 8,
                BUSY | 2, 0xeeaabbccdd],
        "selected": [BUSY, 7, BUSY | 0x12345678, BUSY | 2, 4,
                     BUSY | 3, 11, BUSY | 4, 0xefcafebabe, BUSY | 5, 12],
        "bulk": [BUSY | 8, 0x11112222, BUSY | 0x100, 0xef01234567,
                 BUSY | 9, None, 0x55556666, BUSY | 10, 0xcd89abcdef],
    }
    for opt, core, mode in settings:
        words = full_reads[mode]
        full = replay("completed after busy and error/status words " + mode,
                      scenario(opt, "1000", core, words, accepts=rejection, wrapper=False))
        assert not full["boundary"]
        events = full["events"]
        for end in range(len(words)):
            res = replay("captured prefix " + mode, scenario(opt, "1000", core, words[:end],
                                                              accepts=rejection, wrapper=False))
            before = [i for i, e in enumerate(events) if e["op"] == "read"][end]
            assert res["events"] == events[:before]
            assert res["boundary"]["kind"] == "capture_end"
            assert res["boundary"]["phase"] == events[before]["phase"]

    for groups, targets, count, expected_vec, expected_sets in (
        ([], [], 0, None, 0), ([], [1], 1, "group", 0), ([2], [], 1, "target", 0),
        ([2], [31, 17], 2, "group", 1), ([2, 1], [31], 2, "target", 1),
        ([65535, 1, 32], [31, 31, 0xffffffff], 3, None, 3),
        ([65535, 1, 32], [31, 31, 10], 1, None, 1),
    ):
        words = [x for i in range(expected_sets) for x in (i + 1, 0x55443300 + i)]
        res = replay("independent loop length, group and target vectors",
                     scenario(6, "509", "ignored", words, groups, targets, core_count=count,
                              accepts=[False] * expected_sets))
        assert (res["boundary"] and res["boundary"]["vector"]) == expected_vec
        sets = [e for e in res["events"] if "mock_accepted" in e]
        assert len(sets) == expected_sets and [e["target"] for e in sets] == targets[:expected_sets]

    res = replay("empty target vector after enable and valid group", scenario(
        5, "336", "1", default["selected"][:3], [1, 3], [77], core_count=1, accepts=[False]))
    assert res["boundary"]["vector"] == "target" and res["lookups"] == [["group", 1], ["target", 1]]

    # Alternate all 32 reply bit positions in the first and second reads.
    for bit in range(32):
        word = 1 << bit
        words = [word ^ U32, word, word, word ^ U32]
        res = replay("second GET controls the preserved high 24 bits", scenario(6, "342", "23", words))
        sent = [int(e["word"], 16) & U32 for e in res["events"] if "mock_accepted" in e]
        assert sent == [(x & 0xffffff00) | 86 for x in (word, word ^ U32)]

    for opt, core, mode in settings:
        for accepted in (False, True):
            res = replay("SET results independent of application messages " + mode,
                         scenario(opt, "127", core, default[mode], accepts=[accepted, accepted], wrapper=accepted))
            assert not res["boundary"]
    res = replay("101 busy replies and one more still waiting", scenario(6, "88", "", [BUSY] * 102))
    assert res["boundary"]["phase"] == "bulk_first_ready" and res["events"][0]["command"] == "0x1c"
    return cases


def read_cases(image):
    cases = []
    for view in ("panel", "report", "global-refresh", "global-report"):
        global_view = view.startswith("global-")
        # The global getter issues an additional independent read after ready; the per-core getter does not.
        for lo in (0, 1, 0x7f, 0x80, 0xfe, 0xff):
            for modifier in (0, 0x7e << 32):
                operand = 0x98abcd00 | lo
                reads = ([BUSY | 1, 0x44112233, modifier | BUSY | operand] if global_view
                         else [BUSY | 0xff, modifier | operand])
                for adjustment in ((0., 25., -50.) if view == "report" else (0.,)):
                    inp = dict(view=view, ordinal=1, groups=[5, 0xffff], targets=[3, 12],
                               granular_minus=adjustment, reads=[hexword(w) for w in reads],
                               wrapper_ok=modifier == 0, set_accepts=[])
                    res = run_readback(image, inp)
                    assert len([e for e in res["events"] if e["op"] == "write"]) == 1
                    assert res["events"][0]["command"] == ("0x10" if global_view else "0x1c")
                    assert res["events"][0]["target"] == (None if global_view else 12)
                    assert res["global_sample"] == (lo if global_view else None)
                    expected = ["Core", 1, " Ratio ", lo - adjustment / 100.] if view == "report" else [str(lo)]
                    assert res["published"] == ([] if global_view else expected)
                    cases.append({"case": "separate ratio read", "input": inp, "original": res})
        for words in ([[], [BUSY], [BUSY, None], [BUSY, 0x1200]] if global_view else
                      [[], [BUSY], [BUSY, None]]):
            inp = dict(view=view, ordinal=0, groups=[11], targets=[31], granular_minus=25.,
                       reads=[None if v is None else hexword(v) for v in words], wrapper_ok=False, set_accepts=[])
            res = run_readback(image, inp)
            assert res["boundary"]["kind"] == "capture_end" and not res["published"] and res["global_sample"] is None
            cases.append({"case": "incomplete independent read", "input": inp, "original": res})
    for view in ("panel", "report"):
        for vec, groups, targets, has_edit in (
            ("group", [], [0], True), ("target", [9], [], True), ("panel_edits", [9], [11], False)
        ):
            if view == "report" and not has_edit:
                continue
            inp = dict(view=view, ordinal=0, groups=groups, targets=targets, has_edit=has_edit,
                       granular_minus=0., reads=[], wrapper_ok=True, set_accepts=[])
            res = run_readback(image, inp)
            assert res["boundary"]["vector"] == vec and not res["published"] and not res["events"]
            cases.append({"case": "readback selection before I/O", "input": inp, "original": res})
    return cases


def wrapper_cases(image):
    """Run the original path formatting and read/write wrappers with in-memory libc substitutes."""
    cases = []
    for fn, targeted, read in ((0x36f670, True, False), (0x36f720, False, False),
                               (0x36f7d0, False, True), (0x36f880, True, True)):
        for target in ((0, 3, 31, U32) if targeted else (0,)):
            for result in ((-1, 0, 1, 4, 7, 8) if read else (-1, 4, 8)):
                m = machine(image)
                seed = 0x6ef031524803ad29
                sample = 0x82ac46d1f9275583
                low, high = m.alloc(8), m.alloc(8)
                m.qword(low, U32)
                m.qword(high, U32)
                m.qword(m.reg("rsp") - 0x80, seed)
                m.set("rdi", 0x150)
                m.set("ecx", target)
                if read:
                    m.set("rsi", low)
                    m.set("rdx", high)
                else:
                    m.set("esi", sample & U32)
                    m.set("edx", sample >> 32)
                events = []
                expected_cpu = target - (1 << 32) if target & (1 << 31) else target

                def format_path():
                    assert m.reg("esi") == 1 and m.reg("edx") == 64
                    assert ascii_at(image, m.reg("rcx")) == "/dev/cpu/%d/msr"
                    assert m.reg("r8d") == (target if targeted else 0)
                    name = f"/dev/cpu/{expected_cpu}/msr"
                    m.uc.mem_write(m.reg("rdi"), name.encode("ascii") + b"\0")
                    events.append(["format", name])
                    return len(name)

                def fake_open():
                    path = bytes(m.uc.mem_read(m.reg("rdi"), 64)).split(b"\0")[0].decode("ascii")
                    assert path == events[0][1] and m.reg("esi") == (0 if read else 1)
                    events.append(["open", m.reg("esi")])
                    return 4

                def seek():
                    assert (m.reg("edi"), m.reg("esi"), m.reg("edx")) == (4, 0x150, 0)
                    events.append(["seek", m.reg("esi")])
                    return 0x150

                def transfer():
                    assert (m.reg("edi"), m.reg("edx")) == (4, 8)
                    if read:
                        assert m.integer(m.reg("rsi"), 8) == seed
                        if result > 0:
                            m.uc.mem_write(m.reg("rsi"), struct.pack("<Q", sample)[:result])
                    else:
                        assert m.integer(m.reg("rsi"), 8) == sample
                    events.append(["read" if read else "write", result])
                    return result & U32

                def close():
                    assert m.reg("edi") == 4
                    events.append(["close", 4])
                    return 0

                for address, hook in ((0x14e720, format_path), (0x14cfc0, fake_open), (0x14a880, seek),
                                      (0x14d910 if read else 0x14e090, transfer), (0x14ca00, close)):
                    m.hook(address, hook)
                m.run(fn, STOP)
                preserved = None
                if read:
                    mask = (1 << (8 * max(0, result))) - 1
                    actual = m.integer(low, 4) | (m.integer(high, 4) << 32)
                    assert actual == (sample & mask | seed & ~mask)
                    preserved = hexword(actual)
                assert [e[0] for e in events] == ["format", "open", "seek", "read" if read else "write", "close"]
                cases.append({"wrapper_rva": hex(fn), "target_argument": target if targeted else None,
                              "transfer_result": result, "synthetic_stack_seed": hexword(seed) if read else None,
                              "transfer_word": hexword(sample), "events": events, "copied_to_outputs": preserved})
    return cases


def evidence(image):
    funcs = {
        "intel_ctl::intel_ctl (constructor fragments)": (0x8497f0, 0x53f4),
        "intel_ctl::on_domain_2_currentIndexChanged": (0x8478a0, 0x5d),
        "intel_ctl::on_pushButton_4_clicked": (0x851f80, 0x98c),
        "percoreoverride_en": (0x3741c0, 0xc4), "percoreoverride_dis": (0x374290, 0xc4),
        "Wr_150maxratio(int)": (0x375c40, 0x3af), "Wr_150maxratio_masked": (0x376010, 0x74e),
        "wrratio_masked": (0x37b620, 0x50e), "Rd_PC_Ratio_masked": (0x3791f0, 0x4bf),
        "Rd_150maxratio()": (0x375a80, 0x1b8), "get_Group": (0x4b14a0, 0x2e),
        "get_Processor_Mask": (0x4b1550, 0x34), "WrmsrTx": (0x36f670, 0xa8),
        "Wrmsr": (0x36f720, 0xa8), "Rdmsr": (0x36f7d0, 0xac), "RdmsrTx": (0x36f880, 0xac),
    }
    spans = [{"name": name, "rva": hex(start), "size": size, "sha256": digest(image.read(start, size))}
             for name, (start, size) in funcs.items()]
    parts = (
        ("Mainstream Intel Controls route", 0x8ec594, 5),
        ("domain_2 named QComboBox", 0x83cfc5, 26), ("lineEdit_2 name", 0x83d047, 26),
        ("pushButton_4 name", 0x83d14d, 26), ("label_68 name", 0x83e109, 26),
        ("lineEdit_75 name", 0x83e18b, 26), ("label_68 translated Core", 0x83907e, 0x2c),
        ("write option vector construction", 0x84a0cc, 10), ("domain_2 insert", 0x84c1f3, 0x15),
        ("second editor visibility depends on 5", 0x8478af, 0x16),
        ("primary input gate", 0x851fc7, 12), ("5 bypasses regular Write jump table", 0x852014, 10),
        ("row 6 jump-table displacement", 0x16609b0 + 6 * 4, 4),
        ("empty Core disables before global tail return", 0x8520f6, 0x37),
        ("unsigned Core conversion and override enable", 0x852386, 0x26),
        ("group, target and selected tail return", 0x8523ac, 0x47),
        ("row 6 count from byte vector", 0x852500, 0x1e), ("row 6 masked writes", 0x85252f, 0x36),
        ("unconditional shared information", 0x8522c3, 5),
        ("enable: poll then replace operand and write", 0x374213, 0x39),
        ("disable bit-three write", 0x3742fb, 0x25), ("global GET completion and SET", 0x375f4b, 0x32),
        ("selected pre-poll", 0x3765fe, 13), ("selected ratio mask and SET", 0x37663e, 0x35),
        ("selected SET acknowledgement loop", 0x376686, 14),
        ("bulk first GET", 0x37b8c0, 0x2e), ("bulk second GET", 0x37b90b, 0x24),
        ("bulk merged low byte and SET", 0x37b93e, 0x3c),
        ("word group vector checked", 0x4b14a4, 0x29),
        ("dword target vector checked", 0x4b1554, 0x30),
        ("independent panel resolves edit and CPU", 0x8487cb, 0x4e),
        ("independent panel emits decimal into QLineEdit", 0x848819, 0x1b),
        ("independent panel reads global member", 0x848c48, 8),
        ("separate global report snapshot", 0x326c21, 12),
        ("separate per-core report reads ratio", 0x263fc8, 0x34),
        ("report divides helper by 100 and subtracts", 0x264014, 0x10),
        ("report emits ratio columns", 0x264039, 0x3a),
        ("divisor binary64 100", 0x15cd140, 8),
        ("per-core read returns first ready low byte", 0x3795de, 0x12),
        ("global read returns extra low byte", 0x375b8b, 0x21),
        ("targeted wrapper forwards int to path formatter", 0x36f674, 15),
        ("failed read still copies the transfer slot", 0x36f8ec, 0x20),
    )
    windows = [{"name": n, "rva": hex(a), "bytes": image.read(a, size).hex()} for n, a, size in parts]
    return {"function_spans": spans, "instruction_windows": windows}


def verify(path):
    image = LEGACY["Image"](path)
    qt = PREVIOUS["qt_number"]["OriginalQt"](path)
    names = constructor(image)
    for rva, label in ((0x83cfd1, "domain_2"), (0x83d053, "lineEdit_2"),
                       (0x83d159, "pushButton_4"), (0x83e115, "label_68"),
                       (0x83e197, "lineEdit_75"), (0x839093, "Core")):
        off, = struct.unpack("<i", image.read(rva + 3, 4))
        assert ascii_at(image, rva + 7 + off) == label
    routes = PREVIOUS["menu_routes"](image)
    selections = [selection(image, i) for i in (-1, 0, 4, 5, 6, 7, 17, 28)]
    writes = write_cases(image, qt)
    reads = read_cases(image)
    wrappers = wrapper_cases(image)
    counts = {"menu": len(routes), "constructor_strings_and_insert": 1, "index_change": len(selections),
              "complete_write_slot_or_prefix": len(writes), "separate_readback": len(reads),
              "native_wrappers_with_mock_syscalls": len(wrappers)}
    counts["total"] = sum(counts.values())
    quirks = {
        "z790_ratio_max_per_core_ignores_core_editor": {
            "rvas": ["0x8478b6", "0x852014", "0x852500", "0x85254a"],
            "witness": "Only index 5 (Final VF Ratio) uses the Core editor. Index 6 (Max Per Core Ratio) "
                       "hides and ignores it, submitting for every byte in the topology vector."},
        "z790_ratio_override_precedes_core_bounds": {
            "rvas": ["0x8523a7", "0x8523b2", "0x8523bf", "0x4b14c9", "0x4b157f"],
            "witness": "A nonempty Core value allows the override SET and its poll to finish before "
                       "group or target bounds can throw. Neither ratio SET nor a dialog follows the throw."},
        "z790_ratio_bad_core_text_converts_to_zero": {
            "rvas": ["0x8520f6", "0x852390", "0x8523a7", "0x8523b2"],
            "witness": "Nonempty malformed, negative and uint-overflow Core text select ordinal zero and "
                       "enable override. Only zero-length Core text disables override and selects global."},
        "z790_ratio_bulk_second_get_supplies_payload": {
            "rvas": ["0x37b8e9", "0x37b8fe", "0x37b92a", "0x37b93e", "0x37b970"],
            "witness": "Each bulk iteration executes GET 0x1c twice. The second ready word supplies "
                       "bits 31:8 for SET 0x1d, including on nonzero completion codes."},
        "z790_ratio_bulk_rejected_or_empty_still_applied": {
            "rvas": ["0x852511", "0x37b970", "0x37b975", "0x852562", "0x8522c3"],
            "witness": "Empty topology and return from refused SET both reach Applied! on row 6. "
                       "The successful global/selected row 5 tail returns bypass the information call."},
        "z790_ratio_short_read_copies_stack_suffix": {
            "rvas": ["0x36f83c", "0x36f848", "0x36f8ec", "0x36f8f8"],
            "witness": "The original Linux wrappers copy eight stack bytes to the output words after "
                       "read(2) with no length or error check. A known prefix plus a seeded old suffix "
                       "demonstrates the dependency; unknown real stack bytes have no inferred value."},
    }
    return {"schema": 1, "platform": "Z790", "track": "B", "module": "OCPak_1506/octool-linux/octool",
            "source_sha256": LEGACY["ELF_SHA"], "image_base": "0x0", "hardware_accessed": False,
            "method": "Client GLOBAL_IS_NVL=GLOBAL_IS_GNR_SP=0. Original x86-64 code with "
                      "synthetic Qt objects, original QString::toUInt and intercepted MSR wrappers. "
                      "Trace exhaustion stops before a read returns. An explicit null word is a returned "
                      "mock wrapper leaving both prior outputs in place. Separate native wrapper replays "
                      "use mocked libc and a known stack seed to characterize short actual transfer lengths.",
            "report_boundary": "Panel reads run from the selected ratio edit through its setText call. "
                               "Global snapshots stop at the member/local store. The per-core report "
                               "starts after the separate voltage read, supplies an independent "
                               "get_granular_frequency_minus binary64, and stops after the ratio stream "
                               "insertion. None is called from the two complete Write paths.",
            "controls": {"selector": "domain_2", "value": "lineEdit_2", "target": "lineEdit_75",
                         "target_label": "label_68", "target_label_text": "Core", "write": "pushButton_4"},
            "constructor_items": names, "menu_routes": routes, "selection_cases": selections,
            "cases": writes, "readback_cases": reads, "wrapper_cases": wrappers, "case_counts": counts,
            "legacy_quirk": list(quirks), "quirk_evidence": quirks, **evidence(image),
            "r7": "Follow the 0x381e80 granular accessor and its separate 0x26 response into both "
                  "report variants. Compare real per-row topology selection and the ratio shown on "
                  "the creator's P/E-core index mapping using captured, simulated responses."}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", type=Path)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    args = parser.parse_args()
    result = verify(args.elf)
    encoded = (json.dumps(result, indent=2) + "\n").encode("utf-8")
    if args.check and args.check.read_bytes() != encoded:
        raise ValueError("Z790 ratio evidence differs from the original instruction replay")
    if args.output:
        args.output.write_bytes(encoded)
    print(f"{result['case_counts']['total']} Z790 OCMB selector, Write, readback and wrapper replays passed")


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Replay the Z790 timing tail and two Intel per-core report views on fixed synthetic inputs."""
import argparse
from functools import partial
import hashlib
import json
from pathlib import Path
import runpy
import struct
from zipfile import ZipFile

from capstone import Cs, CS_ARCH_X86, CS_MODE_64
from unicorn import UC_HOOK_CODE

TOOLS = Path(__file__).resolve().parent
ROOT = TOOLS.parent.parent
R6 = runpy.run_path(str(TOOLS / "replay-r6-z790-a.py"))
R5 = R6["R5"]
CPU_HARNESS = runpy.run_path(str(TOOLS / "replay-board-z790-tppd.py"))
CPU = CPU_HARNESS["original"]
# Only normal report, selector and formatting blocks execute in these pages.
CPU.CODE_RANGES = [
    (0x24b000, 0x24c000), (0x263000, 0x266000), (0x2c6000, 0x2c7000),
    (0x325000, 0x32b000), (0x373000, 0x375000), (0x379000, 0x37a000),
    (0x381000, 0x383000), (0x4b1000, 0x4b2000), (0x4ce000, 0x4cf000),
    (0x15cd000, 0x15ce000),
    (0x1620000, 0x1621000), (0x1623000, 0x1624000),
]
PANEL, STACK, STOP = CPU.PANEL, CPU.STACK, CPU.STOP
BUSY = 1 << 63
TAIL = (
    ("tXSDLL", 0xe440, 12, 0), ("tZQOPER", 0xe440, 23, 13), ("tMOD", 0xe440, 30, 24),
    ("Ref_interval", 0xe444, 12, 0), ("Ref_stagger_en", 0xe444, 15, 15),
    ("ref_stagger_mode", 0xe444, 16, 16), ("Disable_stolen_refresh", 0xe444, 13, 13),
    ("en_ref_type_display", 0xe444, 14, 14), ("ODT_Read_Duration", 0xe070, 3, 0),
    ("ODT_Read_Delay", 0xe070, 7, 4), ("ODT_Write_Duration", 0xe070, 11, 8),
    ("ODT_Write_Delay", 0xe070, 15, 12), ("dis_odt", 0xe028, 12, 12),
    ("dis_async_odt", 0xe02c, 4, 4), ("Write_Early_ODT", 0xe074, 6, 6),
)
PREFIX = R5.FIELDS + R6["REFRESH"]
PREFIX_WORDS = R5.SAMPLE + R6["BASE_WORDS"]
MASK32 = (1 << 32) - 1


class ZipMember:
    def __init__(self, path):
        self.path = path

    def read_bytes(self):
        with ZipFile(self.path) as source:
            return source.read("octool-linux/octool")


def digest(data):
    return hashlib.sha256(data).hexdigest()


def packed_double(bits):
    return struct.unpack("<d", struct.pack("<Q", bits & ((1 << 64) - 1)))[0]


def store_u32(machine, address, value):
    machine.uc.mem_write(address, struct.pack("<I", value))


def vector(machine, obj, values, fmt):
    data = struct.pack("<" + fmt * len(values), *values)
    start = machine.alloc(max(1, len(data)))
    if data:
        machine.uc.mem_write(start, data)
    machine.uc.mem_write(obj, struct.pack("<QQQ", start, start + len(data), start + len(data)))
    return start


class TimingMachine(R5.Machine):
    def __init__(self, image, seen):
        super().__init__(image)
        def observe(_uc, address, _size, _data):
            index = self.reg("r12")
            if address == 0x8ad9ce:
                seen["bits"].append([index, self.reg("edx"), self.reg("esi")])
            elif address == 0x8ada44:
                seen["names"].append(bytes(self.uc.mem_read(self.reg("rsi"), self.reg("rdx"))).decode())
            elif self.integer(self.reg("rsp"), 8) == 0x8ad94f:
                seen["offsets"].append(self.reg("esi"))
        for at in (0x230ea0, 0x8ad9ce, 0x8ada44):
            self.uc.hook_add(UC_HOOK_CODE, observe, begin=at, end=at)


def timing_cases(image):
    native = R6["load_page_harness"]()
    native.FIELDS = PREFIX + TAIL
    predicate = native.KMOD["Display"](image)
    samples = [0xfedcba98, 0x12345678, 0xedcba987, 0x7fd8fc21, 0xa8a88000,
               0x2aaa0000, 0x54322000, 0x9bbb0000, 0xabcde034, 0x54db2190,
               0x56842c56, 0x99aa701b, 0xaa554222, 0x1234001f, 0x76543210]
    cases = []

    def check(name, bank, mode, words):
        seen = {"offsets": [], "bits": [], "names": []}
        native.Machine = partial(TimingMachine, seen=seen)
        inputs = R6["good_inputs"](PREFIX_WORDS + tuple(words), mode)
        result = native.main_page(image, predicate, bank, mode, inputs)
        count = len(PREFIX) + len(words)
        fields = native.FIELDS[:count]
        expected = [R6["masked"](word, high, low) for (_, _, high, low), word
                    in zip(fields, PREFIX_WORDS + tuple(words))]
        assert seen["bits"] == [[i, high, low] for i, (_, _, high, low) in enumerate(fields)]
        assert seen["names"] == [name for name, *_ in fields]
        entered = native.FIELDS[:min(len(native.FIELDS), count + 1)]
        assert seen["offsets"] == [bank * 0x10000 + f[1] for f in entered]
        observed = [f["value"] for f in result["fields"][:count]]
        assert observed == expected
        assert result["staged_group_rows"] == count
        assert result["set_text_executed"] == (count == len(native.FIELDS))
        cases.append(dict(case=name, bank=bank, mode=mode, tail_dwords=[f"0x{v:08x}" for v in words],
                          tail_values=observed[len(PREFIX):], group_rows_staged=result["staged_group_rows"],
                          group_reads_entered=result["reads_entered_in_group"], set_text_executed=result["set_text_executed"],
                          whole_widget_sha256=result["widget_sha256"]))

    for bank in (0, 1):
        for mode in ("mapped", "kmod"):
            check("independent words at every row", bank, mode, samples)
            check("complement of each independent response", bank, mode, [v ^ MASK32 for v in samples])
    # Every single-row influence is distinguished from a cached register word.
    for i, (_name, _offset, high, low) in enumerate(TAIL):
        words = [0] * len(TAIL)
        words[i] = ((1 << (high - low + 1)) - 1) << low
        check("only " + TAIL[i][0] + " has its field set", i % 2, ("mapped", "kmod")[i % 2], words)
        check("capture ends before " + TAIL[i][0], (i + 1) % 2, ("kmod", "mapped")[i % 2], samples[:i])
    return cases


class ReportMachine:
    """An in-memory topology and a read-only reply queue at the original wrapper entries."""
    def __init__(self, image, type_codes, targets, group_count):
        self.image = image
        self.m = m = CPU_HARNESS["Machine"](image)
        self.top = PANEL + 0x78
        self.stream = PANEL + 0x370
        self.targets = targets
        self.ordinals = {target: i for i, target in enumerate(targets)}
        assert len(self.ordinals) == len(targets) == len(type_codes)
        self.groups = [i % group_count for i in range(len(targets))]
        self.events = []
        self.lines = []
        self.line = []
        self.granular_calls = []
        self.ratio_calls = []
        self.reply_queue = []
        self.words = {}
        self.retries = 0
        m.uc.mem_map(0x1c7c000, 0x1000)  # NVL, GNR and ARL globals start at zero.
        vtable = m.alloc(120) + 32
        self.ctype = m.alloc(128)
        m.qword(self.stream, vtable)
        m.qword(self.stream + 0xf0, self.ctype)
        m.uc.mem_write(self.ctype + 0x38, b"\x01")
        m.uc.mem_write(self.ctype + 0x43, b"\n")
        store_u32(m, PANEL + 0x48, len(targets))
        store_u32(m, self.top + 8, group_count)
        vector(m, self.top + 0x10, self.groups, "H")
        flags = vector(m, self.top + 0x40, [0] * len(targets), "B")
        vector(m, self.top + 0x80, targets, "I")
        vector(m, self.top + 0x108, type_codes, "B")
        # Execute the original constructor's in-bounds class and count updates, then
        # the report constructor's copy to +0x6c. Input codes are synthetic.
        frame = STACK - 0x400
        m.set("rbp", frame)
        m.set("rbx", self.top)
        for i in range(len(type_codes)):
            m.qword(frame - 0x78, i)
            m.run(0x4ce459, 0x4ce4a6)
        self.classes = list(m.uc.mem_read(flags, len(type_codes)))
        self.e_count = m.integer(self.top + 0x98, 4)
        assert self.classes == [int(code == 0x40) for code in type_codes]
        assert self.e_count == self.classes.count(0)
        m.set("rbx", PANEL)
        m.run(0x2c6c89, 0x2c6ca1)
        assert m.integer(PANEL + 0x6c, 4) == self.e_count

        m.hook(0x36f670, self.query)
        m.hook(0x36f880, self.read)
        m.hook(0x14bf50, self.stream_string)
        for at in (0x14cc30, 0x14ac20):
            m.hook(at, lambda: self.stream_value(m.reg("esi")))
        m.hook(0x14b6c0, lambda: self.stream_value(packed_double(m.reg("xmm0"))))
        m.hook(0x14d310, self.newline)
        m.hook(0x14d0d0, lambda: self.stream)
        for at in (0x381e80, 0x3791f0):
            m.uc.hook_add(UC_HOOK_CODE, self.observe_helper, begin=at, end=at)

    def observe_helper(self, _uc, at, _size, _data):
        if at == 0x381e80:
            assert self.m.reg("rdi") == self.top
            self.granular_calls.append(self.m.reg("esi"))
        else:
            self.ratio_calls.append([self.m.reg("edi"), self.m.reg("esi")])

    def query(self):
        m = self.m
        msr, parameter, command, target = (m.reg(k) for k in ("edi", "esi", "edx", "ecx"))
        assert msr == 0x150 and parameter == 0 and not self.reply_queue
        assert command in (0x8000001c, 0x80000026)
        op, index = command & 255, self.ordinals[target]
        word = self.words[op][index]
        self.reply_queue = [BUSY | 0x55] * self.retries + [word]
        self.events.append({"command": hex(op), "target": target, "ordinal": index,
                            "ready_low": f"0x{word:08x}", "polls": 0})

    def read(self):
        m = self.m
        msr, target = m.reg("edi"), m.reg("ecx")
        index = self.ordinals[target]
        if msr == 0x198:
            word = self.words[msr][index]
            self.events.append({"command": "0x198", "target": target, "ordinal": index,
                                "ready_low": f"0x{word:08x}", "polls": 1})
        else:
            assert msr == 0x150 and self.events[-1]["target"] == target and self.reply_queue
            self.events[-1]["polls"] += 1
            word = self.reply_queue.pop(0)
        store_u32(m, m.reg("rsi"), word & MASK32)
        store_u32(m, m.reg("rdx"), word >> 32)

    def text(self, at, size):
        if at >= CPU.DATA:
            return bytes(self.m.uc.mem_read(at, size))
        return self.image.read(at, size)

    def stream_string(self):
        m = self.m
        return self.stream_value(self.text(m.reg("rsi"), m.reg("rdx")).decode("ascii"))

    def stream_value(self, value):
        assert self.m.reg("rdi") == self.stream
        self.line.append(value)
        return self.stream

    def newline(self):
        assert self.m.reg("rdi") == self.stream and self.m.reg("esi") == 10
        self.lines.append(self.line)
        self.line = []
        return self.stream

    def init_frame(self):
        m = self.m
        m.set("rsp", STACK - 8)
        m.set("rbx", PANEL)
        m.set("r14", self.stream)
        m.qword(m.reg("rsp"), PANEL)
        return m.reg("rsp")


def correction(word, e_core):
    """Independent comparison using the six original binary64 constants."""
    selector = word & 7
    step = {2: 50.0, 3: 100.0 / 3.0, 4: 25.0, 5: 100.0, 6: 100.0 / 6.0}.get(selector, 100.0)
    scaled = step * ((word >> 8) & 255) * 100.0
    if scaled == 0:
        return 0.0
    remainder = (int(scaled) % 10000) / 100.0
    if e_core:
        return remainder
    if scaled < 10004.0:
        return scaled / 100.0 - 100.0
    return -remainder if selector > remainder else remainder - 100.0


def detail(image, types, targets, ratio_words, granular_words, section_words, section_enabled, retries):
    view = ReportMachine(image, types, targets, 2)
    m = view.m
    view.retries = retries
    view.init_frame()
    view.words = {0x1c: ratio_words, 0x26: granular_words}
    # The voltage helper has separate inputs and outputs; its columns are outside this comparison.
    m.hook(0x38e610, lambda: 0)
    m.run(0x263f02, 0x264140)
    expected = [(ratio_words[i] & 255) - correction(w, not view.classes[i]) / 100.0
                for i, w in enumerate(granular_words)]
    assert [line[:4] for line in view.lines] == [["Core", i, " Ratio ", x] for i, x in enumerate(expected)]
    assert view.granular_calls == list(range(len(types)))
    first_events = list(view.events)
    assert [(r["command"], r["target"], r["polls"]) for r in first_events] == [
        (hex(op), target, retries + 1) for target in targets for op in (0x1c, 0x26)]
    ratio_rows = [line[:4] for line in view.lines]
    assert view.ratio_calls == [[target, group] for target, group in zip(targets, view.groups)]
    view.lines = []
    view.events = []
    view.granular_calls = []
    view.words[0x26] = section_words
    m.set("ebx", int(section_enabled))
    m.run(0x2654d4, 0x265600)
    section = [correction(w, not flag) for w, flag in zip(section_words, view.classes)] if section_enabled else []
    assert view.lines == [["Core", i, " Granular down Mhz ", x] for i, x in enumerate(section)]
    assert view.granular_calls == list(range(len(section)))
    assert [row["target"] for row in view.events] == (list(targets) if section_enabled else [])
    return dict(type_codes=types, target_by_ordinal=targets, group_by_ordinal=view.groups,
                ratio_call_target_and_group=view.ratio_calls, class_bytes=view.classes, e_count=view.e_count,
                ratio_rows=ratio_rows, ratio_events=first_events, ccp_support=section_enabled,
                granular_rows=view.lines, granular_events=view.events)


def table(image, types, targets, groups, arl, enabled, bclk):
    view = ReportMachine(image, types, targets, groups)
    m = view.m
    sp = view.init_frame()
    m.uc.mem_write(0x1c7c642, bytes([arl]))
    vector(m, PANEL + 0x288, [enabled], "I")
    m.uc.mem_write(PANEL + 0x50, struct.pack("<d", bclk))
    pll_words = [(0xab0000a3 | ((41 + i) << 8)) for i in range(len(types))]
    granular_words = [0x81230000 | (((i * 5 + 3) % 251) << 8) | (i % 8) for i in range(len(types))]
    view.words = {0x198: pll_words, 0x26: granular_words}
    m.hook(0x3712f0, lambda: 100)  # Multi-group branch's unrelated TCC value.
    single = groups == 1
    start, ready = (0x32545e, 0x3254b9) if single else (0x325530, 0x3255b8)
    m.run(0x3251f8, start)
    # Pre-reserve a vector for the ordinary native append path.
    values = m.alloc(len(types) * 4)
    m.uc.mem_write(sp + 0x140, struct.pack("<QQQ", values, values, values + len(types) * 4))
    frequencies = []
    for i, flag in enumerate(view.classes):
        assert m.reg("ebp" if single else "r14d") == i
        m.run(start, ready)
        m.run(0x3253a8 if single else 0x3256c3, 0x3253e1 if single else 0x3256fc)
        ratio = (pll_words[i] >> 8) & 255
        if arl and enabled:
            ratio -= correction(granular_words[i], not flag) / 100.0
        frequencies.append(m.integer(values + 4 * i, 4))
        assert frequencies[-1] == int(ratio * bclk)
        m.run(0x325452 if single else 0x325764, start if i + 1 < len(types) else 0x325772)
    assert view.granular_calls == (list(range(len(types))) if arl and enabled else [])
    assert [e["target"] for e in view.events if e["command"] == "0x198"] == list(targets)
    # Execute the real class-prefix branches and native integer formatting for both row blocks.
    def resize():
        obj, length, fill = m.reg("rdi"), m.reg("esi"), m.reg("edx")
        R5.put_string(m, obj, bytes([fill]) * length)

    def insert():
        obj = m.reg("rdi")
        assert (m.reg("rsi"), m.reg("rdx"), m.reg("r8")) == (0, 0, 2)
        old = view.text(m.integer(obj, 8), m.integer(obj + 8, 8))
        R5.put_string(m, obj, view.text(m.reg("rcx"), 2) + old)
        return obj

    m.hook(0x14b280, resize)
    m.hook(0x14d360, insert)
    m.hook(0x14a2a0, lambda: None)
    m.set("r14", view.stream)
    m.set("rbx", PANEL)
    m.qword(sp, len(types) * 4)
    m.qword(sp + 0x18, values)
    m.run(0x325e75, 0x325eb0)
    first_limit = m.integer(sp + 0x20, 8)
    assert first_limit == 9
    formatted = []
    for i, flag in enumerate(view.classes):
        assert m.reg("rbp") == i
        first = i < first_limit
        m.run(0x325eb0 if first else 0x3262b0, 0x3260c0 if first else 0x3264a5)
        expected_field = (("P " if flag else "E ") + str(frequencies[i])) if view.e_count else frequencies[i]
        assert view.line == [expected_field]
        formatted.append(view.line[0])
        view.line = []
        if i + 1 < len(types):
            nxt = 0x325eb0 if i + 1 < first_limit else 0x3262b0
            m.run(0x326270 if first else 0x32661e, nxt)
    return dict(type_codes=types, target_by_ordinal=targets, group_by_ordinal=view.groups,
                group_count=groups, arl=bool(arl), first_config_word=enabled, bclk=bclk,
                raw_198=[hex(w) for w in pll_words], raw_26=[hex(w) for w in granular_words],
                original_query_trace=view.events, granular_helper_ordinals=view.granular_calls,
                frequency_mhz=frequencies, formatted_frequency_fields=formatted,
                first_format_block_rows=min(first_limit, len(types)),
                second_format_block_rows=max(0, len(types) - first_limit))


def granular_cases(image):
    # Preselected ordinary reply examples include every step code on both core classes,
    # a zero reply, count transitions across 100 MHz, and neighbors outside the two fields.
    counts = (0, 1, 2, 3, 7, 13, 255)
    view = ReportMachine(image, [0x40, 0x20], [7, 2], 1)
    m = view.m
    results = []
    for index in range(2):
        for selector in range(8):
            for count in counts:
                word = 0x56a500d8 | (count << 8) | selector
                view.words = {0x26: [word, word]}
                m.set("rdi", view.top)
                m.set("esi", index)
                m.set("rsp", STACK - 8)
                m.qword(STACK - 8, STOP)
                m.run(0x381e80, STOP)
                value = packed_double(m.reg("xmm0"))
                assert value.hex() == correction(word, index == 1).hex()
                assert view.events[-1]["target"] == view.targets[index]
                results.append([index, hex(word), value.hex()])
    return results


def sources(image):
    functions = {
        "intel_memtime::timings_adl": (0x8aa9e0, 0x61de),
        "intel_report::refresh2": (0x263ea0, 0x4667), "intel_report::refresh": (0x325150, 0x5c0d),
        "intel_report::intel_report": (0x2c5650, 0x22b4),
        "My_Processor_Cores::My_Processor_Cores": (0x4cdad0, 0x117b),
        "get_granular_frequency_minus": (0x381e80, 0x2c7), "Rd_PC_Ratio_masked": (0x3791f0, 0x4bf),
        "core_pll_ratio": (0x373fc0, 0x5b),
    }
    selected = {
        "timing_offsets": (0x8ad364, 0x8ad3d8), "self_refresh_masks": (0x8ad661, 0x8ad785),
        "read_per_descriptor": (0x8ad924, 0x8ad94f), "extract": (0x8ad9b8, 0x8ad9d3),
        "width_50": (0x8ad9f8, 0x8ada0b), "native_label_decimal": (0x8ada36, 0x8ada54),
        "only_widget_set_text": (0x8afce4, 0x8afce9), "selector_and_count": (0x381f89, 0x381fb4),
        "hybrid_type_branch": (0x382080, 0x3820a0), "report_count": (0x2c6c89, 0x2c6ca1),
        "type_input": (0x4ce474, 0x4ce4a6), "type_40": (0x4ce520, 0x4ce53d),
        "detail_ratio_and_granular": (0x263fc8, 0x264024), "detail_ccp_gate": (0x2654d4, 0x2654f4),
        "detail_granular_column": (0x26557f, 0x2655a5), "single_group_gate": (0x32547b, 0x3254b9),
        "single_group_correction": (0x328e10, 0x328e35), "multi_group_gate": (0x325569, 0x3255b8),
        "multi_group_correction": (0x32a120, 0x32a146), "E_prefix": (0x326004, 0x326016),
        "P_prefix": (0x328b94, 0x328ba6), "continued_E_prefix": (0x3263e9, 0x3263fb),
        "continued_P_prefix": (0x328cf1, 0x328d03),
    }
    dis = Cs(CS_ARCH_X86, CS_MODE_64)
    windows = []
    for name, (start, end) in selected.items():
        raw = image.read(start, end - start)
        instructions = list(dis.disasm(raw, start))
        assert sum(i.size for i in instructions) == len(raw), name
        windows.append(dict(name=name, rva=hex(start), size=len(raw), bytes=raw.hex(),
                            instructions=[dict(rva=hex(i.address), bytes=i.bytes.hex(),
                                               text=(i.mnemonic + " " + i.op_str).strip()) for i in instructions]))
    constants = [(0x15cd140, "<d"), (0x1623660, "<5d"), (0x16236e0, "<d")]
    return dict(function_spans=[dict(name=n, rva=hex(s), size=z, sha256=digest(image.read(s, z)))
                                for n, (s, z) in functions.items()], instruction_windows=windows,
                data_constants=[dict(rva=hex(s), bytes=image.read(s, struct.calcsize(fmt)).hex(),
                                     values=struct.unpack(fmt, image.read(s, struct.calcsize(fmt))))
                                for s, fmt in constants])


def build(image):
    timings = timing_cases(image)
    adjustments = granular_cases(image)
    mixed = [0x40, 0x20, 0x20, 0x40]
    targets = [7, 2, 9, 4]
    details = []
    for types, enabled, retries in [(mixed, True, 1), ([0x20, 0x40, 0x40, 0x20], False, 0),
                                    ([0x40] * 4, True, 0), ([0x20] * 4, True, 0)]:
        details.append(detail(image, types, targets, [0x7654003c, 0x6543003c, 0x54320031, 0x43210038],
                              [0x302, 0x302, 0x706, 0x203], [0x104, 0x502, 0x403, 0x702], enabled, retries))
    tables = []
    for groups in (1, 2):
        for arl, config in [(False, 1), (True, 0), (True, 1)]:
            tables.append(table(image, mixed, targets, groups, arl, config, 99.75))
    large_types = [0x40, 0x20] * 5 + [0x40, 0x20]
    large_targets = [7, 2, 9, 4, 3, 14, 11, 6, 8, 0, 13, 5]
    tables.append(table(image, large_types, large_targets, 2, True, 1, 100.0))
    tables.append(table(image, [0x40] * 4, targets, 1, False, 1, 100.0))
    counts = dict(mmio_page_runs=len(timings), standalone_granular_get_runs=len(adjustments),
                  detail_report_pair_runs=len(details), clock_table_runs=len(tables))
    return dict(schema="octool.r7.z790-a.original.v1", baseline="ef08469", hardware_accessed=False,
                original=dict(member="octool-linux/octool", sha256=digest(image.data)),
                evidence=sources(image), counts={**counts, "total": sum(counts.values())},
                timing_fields=[dict(index=len(PREFIX) + i, name=n, offset=hex(o), high=h, low=l,
                                    mask=hex(((1 << (h - l + 1)) - 1) << l))
                               for i, (n, o, h, l) in enumerate(TAIL)],
                timing_cases=timings, granular_columns=["ordinal (0=P, 1=E in this fixture)",
                                                       "synthetic low dword", "binary64 adjustment in MHz"],
                granular_samples=adjustments, detail_reports=details, frequency_tables=tables,
                observations={
                    "timing": "Three individual E440 and five E444 reads. The latter four displayed flags use "
                              "bits 15,16,13,14 in that order. Seven ODT rows follow in the same 26-row group. "
                              "Labels use width 50 and decimal values. The whole pane publishes after completing "
                              "the original page. Captures ending before a row have no new widget text.",
                    "detail": "refresh2 uses the same zero-based ordinal for the ratio target and 0x26 correction. "
                              "The separate ccp_support-gated section obtains fresh 0x26 replies for each ordinal.",
                    "table": "refresh reads 0x198[15:8] with the indexed target. Both group-count branches gate "
                             "the correction on IS_ARL_GLOBAL and config[0]. Multiply the corrected ratio by "
                             "the captured base clock, then truncate into the frequency vector. The two output "
                             "blocks read the same ordinal from that vector and the type vector.",
                    "class": "For the captured 0x40 and 0x20 class codes, the native topology branch stores "
                             "1 and 0 respectively. A positive E-count enables the P / E prefix; both the "
                             "same 0x26 reply and the read ordinal can yield different signed corrections by class.",
                    "legacy_quirks": {
                        "z790_granular_minus_changes_sign_by_core_class":
                            "Identical 0x0302 produces -50 MHz for P and +50 MHz for E. With ratio byte 60, "
                            "the same subtraction displays 60.5 and 59.5 respectively.",
                        "z790_granular_zero_remainder_selector_zero":
                            "At count 2 a P row with selector 0 returns -100 MHz; selector 1 returns negative "
                            "zero despite its identical 100 MHz step. The strict comparison includes the selector.",
                        "z790_ratio_report_granular_read_gates_differ":
                            "The detail ratio requests a correction for every ordinal. The general frequency "
                            "table's two acquisition branches require both the ARL flag and first config word."}},
                limits=["The ELF was executed in Unicorn with simulated read replies and C++/Qt I/O boundaries. "
                        "This establishes visible formatting operands and the timing pane setText, not silicon state.",
                        "For the frequency table only its original acquisition, corrected-frequency append, ordinal "
                        "increment, class prefix and field formatting blocks ran. Other columns and later publication "
                        "were skipped. The detail voltage helper was replaced by zero and is outside the compared columns.",
                        "ARL-enabled table inputs describe a shared original path. Actual Z790 machine class, "
                        "CCP support, mailbox availability and clock values remain unverified.",
                        "The separate stored 41-name/44-descriptor consumer and cross-OS parity remain unresolved."])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", type=Path)
    parser.add_argument("--linux-zip", type=Path, default=ROOT / "dist/octool-linux.zip")
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    args = parser.parse_args()
    data = build(R5.Image(args.elf or ZipMember(args.linux_zip)))
    serialized = (json.dumps(data, indent=2, ensure_ascii=False) + "\n").encode()
    if args.output:
        args.output.write_bytes(serialized)
    else:
        assert json.loads(serialized) == json.loads(args.check.read_bytes()), "stored capture differs"
    print(json.dumps(data["counts"], sort_keys=True))


if __name__ == "__main__":
    main()

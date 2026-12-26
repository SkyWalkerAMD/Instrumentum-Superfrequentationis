#!/usr/bin/env python3
"""Replay the original Z790 refresh-policy rows and both independent tREFi readers."""
import argparse
from functools import partial
import hashlib
import importlib.util
import json
from pathlib import Path
import struct

from capstone import Cs, CS_ARCH_X86, CS_MODE_64
from unicorn import UC_HOOK_CODE


def load_page_harness():
    # A private module keeps the archived R5 replay and its five-field scope intact.
    path = Path(__file__).with_name("replay-r5-z790-a.py")
    spec = importlib.util.spec_from_file_location("_octool_r5_mmio_page", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


R5 = load_page_harness()
Image, Machine, PANEL, STACK = R5.Image, R5.Machine, R5.PANEL, R5.STACK
REFRESH = (
    ("tAONPD", 0xe074, 5, 0),
    ("tZQCS", 0xe448, 20, 10),
    ("oref_ri", 0xe438, 7, 0),
    ("refresh_hp_wm", 0xe438, 11, 8),
    ("refresh_panic_wm", 0xe438, 15, 12),
    ("tREFIx9", 0xe438, 31, 24),
)
BASE_WORDS = (0xffffffcb, 0xfff557ff, 0xffffff82, 0xfffff6ff, 0xffffbfff, 0x39ffffff)
BUSY = 1 << 63
DRAM_TYPE_QUIRK = "z790_adl_zqcs_label_ignores_dram_type"
STORED_NAMES_QUIRK = "z790_adl_times_omits_three_stored_labels"


def sha(raw):
    return hashlib.sha256(raw).hexdigest()


def masked(word, high, low):
    return (word >> low) & ((1 << (high - low + 1)) - 1)


def good_inputs(words, mode):
    if mode == "kmod":
        return [([0x100000001, 1], word, "ok") for word in words]
    return [("mapped", word) for word in words]


class PageMachine(Machine):
    """Observe native row descriptors and supply the independent earlier tREFi response."""
    def __init__(self, image, *, context, predicate):
        super().__init__(image)
        self.context = context
        self.predicate = predicate
        self.read = None
        for address, callback in (
            (0x230ea0, self.observe_read),
            (0x8ad9ce, self.observe_mask),
            (0x8abc77, self.observe_trefi_mask),
            (0x8abcd8, self.observe_trefi_label),
            (0x8abce3, self.observe_trefi_value),
        ):
            self.uc.hook_add(UC_HOOK_CODE, callback, begin=address, end=address)

    def observe_read(self, uc, address, size, data):
        site = self.integer(self.reg("rsp"), 8) - 5
        index, offset = self.reg("r12"), self.reg("esi")
        self.read = site, index, offset
        self.context["all_offsets"].append(offset)
        if site == 0x8abc0b and index == 3:
            assert offset == 0xe43c + self.context["bank"] * 0x10000
            self.context["trefi"].update(entered=True, offset=hex(offset))

    def observe_mask(self, uc, address, size, data):
        site, index, offset = self.read
        assert site == 0x8ad94a
        if len(R5.FIELDS) <= index < len(R5.FIELDS) + len(REFRESH):
            _, base, high, low = REFRESH[index - len(R5.FIELDS)]
            assert (offset, self.reg("r8d"), self.reg("esi")) == (
                self.context["bank"] * 0x10000 + base, high, low)

    def observe_trefi_mask(self, uc, address, size, data):
        site, index, offset = self.read
        if site == 0x8abc0b and index in (2, 3):
            assert offset == 0xe43c + self.context["bank"] * 0x10000
            expected = (30, 18) if index == 2 else (17, 0)
            assert (self.reg("r8d"), self.reg("esi")) == expected

    def observe_trefi_label(self, uc, address, size, data):
        site, index, _ = self.read
        if site == 0x8abc0b and index in (2, 3):
            value = bytes(self.uc.mem_read(self.reg("rsi"), self.reg("rdx")))
            assert value == (b"tRFC" if index == 2 else b"tREFi")

    def observe_trefi_value(self, uc, address, size, data):
        if self.read[:2] == (0x8abc0b, 2):
            self.context["trfc_value"] = self.reg("esi")
        elif self.read[:2] == (0x8abc0b, 3):
            self.context["trefi"]["formatted"] = self.reg("esi")

    def hook(self, address, callback):
        if address in (0x36e110, 0x36ea40):
            callback = partial(self.external_read, address, callback)
        super().hook(address, callback)

    def external_read(self, address, fallback):
        site, index, offset = self.read
        context = self.context
        if offset in (0xd800, 0x1d800):
            # Expose the simulated MCHBAR DRAM type if the original requests it.
            value = context["dram_type"]
        elif (site, index) == (0x8abc0b, 2):
            value = context["trfc_word"]
        elif (site, index) == (0x8abc0b, 3):
            if address == 0x36e110:
                states, value, status = context["trefi_input"]
                event = context["trefi"]
                event["completion_reads_consumed"] = 0
                for sample in states:
                    event["completion_reads_consumed"] += 1
                    if self.predicate.ready(sample):
                        event.update(confirmed=value is not None and status == "ok",
                                     state="returned_word_missing" if value is None else status)
                        break
                else:
                    event["state"] = "waiting_at_trace_end"
                    raise R5.EndOfCapture
            else:
                state, value = context["trefi_input"]
                context["trefi"].update(state=state, confirmed=state == "mapped" and value is not None)
                if state == "mapping_result_missing":
                    raise R5.EndOfCapture
                if state == "null_mapping":
                    return 0
            if value is None:
                value = context["witness"]
                context["trefi"]["used_witness"] = True
        else:
            return fallback()
        if address == 0x36e110:
            return value
        assert self.reg("rsi") == 4
        cell = self.alloc(4)
        self.uc.mem_write(cell, struct.pack("<I", value))
        return cell


class PageHarness:
    def __init__(self, image):
        self.image = image
        self.predicate = R5.KMOD["Display"](image)
        self.harness = load_page_harness()
        self.harness.FIELDS += REFRESH

    def run(self, bank, mode, rows, *, following_wait=False, witness=0, trefi=None, dram_type=0):
        default_trefi = good_inputs([0], mode)[0]
        context = {"bank": bank, "dram_type": dram_type, "witness": witness,
                   "trfc_word": 0xd41ea568, "trfc_value": None,
                   "trefi_input": default_trefi if trefi is None else trefi,
                   "trefi": {"entered": False, "formatted": None, "confirmed": False,
                             "used_witness": False}, "all_offsets": []}
        self.harness.Machine = partial(PageMachine, context=context, predicate=self.predicate)
        # The exception type belongs to each isolated module. An independently
        # stalled earlier tREFi must stop the same original page observation.
        self.harness.EndOfCapture = R5.EndOfCapture
        preceding = good_inputs([0] * len(R5.FIELDS), mode)
        result = self.harness.main_page(self.image, self.predicate, bank, mode, preceding + rows,
                                        later_wait=following_wait, missing_witness=witness)
        pair = context["trefi"]
        if pair["used_witness"]:
            pair["witness_value"] = pair["formatted"]
            pair["formatted"] = None
        pair["display"] = pair["formatted"] if result["set_text_executed"] else None
        assert context["trfc_value"] == masked(context["trfc_word"], 30, 18)
        return {
            "fields": result["fields"][len(R5.FIELDS):],
            "staged_group_rows": result["staged_group_rows"],
            "reads_entered_in_group": result["reads_entered_in_group"],
            "set_text_executed": result["set_text_executed"],
            "widget_sha256": result["widget_sha256"],
            "widget_used_substitute_word": bool(result["set_text_executed"]) and
                                          (result["widget_used_substitute_word"] or pair["used_witness"]),
            "mmio_requests": len(context["all_offsets"]),
            "dram_type_register_reads": sum(o in (0xd800, 0x1d800) for o in context["all_offsets"]),
            "previous_trfc": context["trfc_value"],
            "trefi": pair,
        }


def mailbox(image, target, trefi_reads):
    """Run every native ADL Times timing/RTL row for the selected target or an observed wait."""
    m = Machine(image)
    m.uc.mem_map(0x28e000, 0x1000)
    m.uc.mem_write(0x28e000, image.read(0x28e000, 0x1000))
    m.set("rbx", PANEL)
    m.uc.mem_write(STACK + 0x84, bytes([target]))
    stream, vtable, ctype = m.alloc(512), m.alloc(128) + 32, m.alloc(128)
    m.qword(STACK, stream)
    m.qword(stream, vtable)
    m.qword(stream + 0xf0, ctype)
    m.uc.mem_write(ctype + 0x38, b"\x01")
    m.uc.mem_write(ctype + 0x43, b"\n")
    names, descriptors = m.alloc(96 * 32), m.alloc(96 * 24)
    for off, start, width in ((8, descriptors, 24), (0x28, names, 32)):
        m.uc.mem_write(PANEL + off, struct.pack("<QQQ", start, start, start + 96 * width))
    events = []

    def read_bytes(ptr, size):
        if ptr < R5.BASE["DATA"]:
            return image.read(ptr, size)
        return bytes(m.uc.mem_read(ptr, size))

    def insert_name():
        vec, source = m.reg("rdi"), m.reg("rsi")
        assert vec == PANEL + 0x28
        write = m.integer(vec + 8, 8)
        assert write + 32 <= m.integer(vec + 16, 8)
        R5.put_string(m, write, read_bytes(m.integer(source, 8), m.integer(source + 8, 8)))
        m.qword(vec + 8, write + 32)

    def copy_name():
        start, end = m.reg("rsi"), m.reg("rdx")
        R5.put_string(m, m.reg("rdi"), read_bytes(start, end - start))

    m.hook(0x14c6b0, lambda: m.alloc(m.reg("rdi")))
    m.hook(0x14a2a0, lambda: None)
    m.hook(0x22eeb0, lambda: R5.put_string(m, m.reg("rdi"), read_bytes(m.reg("rsi"), 96).split(b"\0")[0]))
    m.hook(0x250e80, lambda: R5.copy_strings(m))
    for address, size in ((0x254770, 4), (0x2508d0, 4), (0x250580, 24)):
        m.hook(address, lambda size=size: R5.BASE["copy_vector"](m, size))
    m.hook(0x2c55e0, insert_name)
    m.hook(0x2fa6c0, copy_name)
    for address in (0x22f230, 0x14d310, 0x14d0d0):
        m.hook(address, lambda: stream)

    def descriptor(uc, address, size, data):
        assert m.reg("edx") == target
        events.append({"request_site": hex(m.integer(m.reg("rsp"), 8) - 5),
                       "index": m.reg("esi"), "low": m.reg("ecx"), "high": m.reg("r8d"),
                       "request": None, "reads": 0, "last_reply": None,
                       "field": None, "formatted": None, "confirmed": False})

    def write_msr():
        assert m.reg("edi") == 0x150 and m.reg("esi") == 0
        event = events[-1]
        assert event["request"] is None
        request = m.reg("edx") << 32
        assert request == (0x8000001e | target << 16 | event["index"] << 8) << 32
        event["request"] = hex(request)

    def read_msr():
        assert m.reg("edi") == 0x150
        event = events[-1]
        # Native order 0..4 primary, then 5..12 first descriptor group.
        if len(events) == 9:
            assert (event["index"], event["low"], event["high"]) == (1, 0, 17)
            if event["reads"] >= len(trefi_reads):
                raise R5.EndOfCapture
            raw = trefi_reads[event["reads"]]
        else:
            raw = (target * 0x01010101 + len(events) * 0x01325b9) & 0xffffffff
        event["reads"] += 1
        event["last_reply"] = hex(raw)
        for reg, word in (("rsi", raw & 0xffffffff), ("rdx", raw >> 32)):
            m.uc.mem_write(m.reg(reg), struct.pack("<I", word))

    def insert_text():
        value = read_bytes(m.reg("rsi"), m.reg("rdx")).decode("ascii")
        if value not in (" :  ", "================================="):
            assert events and events[-1]["field"] is None, value
            events[-1]["field"] = value
        return stream

    def insert_number():
        event = events[-1]
        if event["field"] is not None:
            assert event["formatted"] is None
            raw = int(event["last_reply"], 16)
            event["formatted"] = m.reg("esi")
            event["confirmed"] = (raw & BUSY) == 0 and ((raw >> 32) & 0xff) == 0
            value = masked(raw, event["high"], event["low"])
            assert event["formatted"] == value + (event["field"] == "CMD Rate")
        return stream

    m.uc.hook_add(UC_HOOK_CODE, descriptor, begin=0x23b000, end=0x23b000)
    m.hook(0x36f720, write_msr)
    m.hook(0x36f7d0, read_msr)
    m.hook(0x14bf50, insert_text)
    m.hook(0x14cc30, insert_number)
    try:
        # The simulated standard stream replaces the library constructor;
        # all original descriptor construction, selection and timing loops run.
        m.run(0x304590, 0x306ade)
    except R5.EndOfCapture:
        assert len(events) == 9 and events[-1]["formatted"] is None
        return events, False, None
    count = len(events)
    assert count == 44
    assert (m.integer(PANEL + 0x10, 8) - descriptors) // 24 == count
    name_count = (m.integer(PANEL + 0x30, 8) - names) // 32
    stored_names = []
    for index in range(name_count):
        name = names + index * 32
        stored_names.append(read_bytes(m.integer(name, 8), m.integer(name + 8, 8)).decode("ascii"))
    # legacy_quirk: z790_adl_times_omits_three_stored_labels. The original
    # third loop appends descriptors and prints names without appending names
    # to the panel's parallel vector. Do not infer a subsequent GUI use.
    assert [e["field"] for e in events[33:36]] == ["tRPab_ext", "tPPD", "trefsbrd"]
    assert stored_names == [e["field"] for e in events[:33] + events[36:]]
    for index, event in enumerate(events):
        row = m.integer(descriptors + index * 24, 8)
        assert struct.unpack("<III", m.uc.mem_read(row, 12)) == (event["index"], event["low"], event["high"])
    return events, True, stored_names


def functions(image):
    """Pin full functions and the exact field, call, formatter and polling instructions."""
    dis = Cs(CS_ARCH_X86, CS_MODE_64)
    selected = {
        "intel_memtime::timings_adl": (0x8aa9e0, 0x61de, (
            0x8ab865, 0x8ab996, 0x8abab3, 0x8abc0b, 0x8abc77, 0x8abcd8, 0x8abce3,
            0x8acd0f, 0x8acd16, 0x8acd32, 0x8acd8e, 0x8acda6, 0x8ace0a, 0x8ace19,
            0x8ad337, 0x8ad348, 0x8ad359, 0x8ad364, 0x8ad577, 0x8ad59a, 0x8ad5c3,
            0x8ad5e6, 0x8ad60f, 0x8ad638, 0x8ad661, 0x8ad928, 0x8ad946, 0x8ad94a,
            0x8ad9b8, 0x8ad9c5, 0x8ad9ce, 0x8ada44, 0x8ada4f, 0x8afc64, 0x8afce4, 0x8afcfb)),
        "intel_adl_memtime::timings_adl3": (0x3043b0, 0x369e, (
            0x304590, 0x304b0f, 0x304b2b, 0x304c23, 0x304da4, 0x30502d, 0x305032,
            0x30504e, 0x305090, 0x30509d, 0x3050ab, 0x3050df, 0x30512f, 0x30513a,
            0x305c3a, 0x305c4e, 0x305c5f, 0x305eb0, 0x305ed2, 0x305f30, 0x305f65,
            0x305fb9, 0x305fc4, 0x3067d5, 0x3069dd, 0x3070c1, 0x3072dd, 0x306acc)),
        "intel_adl_memtime::getval_frommem2": (0x23b000, 0xda, (0x23b072, 0x23b082, 0x23b09d)),
        "intel_adl_memtime::make_vec": (0x28e190, 0x15d, (0x28e190,)),
        "RW_MMIO::Rd_MMIO": (0x230ea0, 27, (0x230ea0, 0x230eb8)),
        "Read_MMIO": (0x36ef70, 228, (0x36ef70, 0x36f039)),
        "kmod_completion_predicate": (0x36e150, 9, (0x36e150,)),
    }
    out = {}
    for name, (start, size, sites) in selected.items():
        raw = image.read(start, size)
        by_rva = {item.address: item for item in dis.disasm(raw, start)}
        assert sum(item.size for item in by_rva.values()) == size
        if start == 0x8aa9e0:
            assert [address for address, item in by_rva.items() if item.mnemonic == "call"
                    and item.op_str == "0xe3da70"] == [0x8afce4]
        if start == 0x3043b0:
            assert [address for address, item in by_rva.items() if item.mnemonic == "call"
                    and item.op_str == "0x23b000"] == [
                        0x30467c, 0x304762, 0x304838, 0x30490e, 0x3049e7, 0x3050ab,
                        0x305b09, 0x305f30, 0x3067d5, 0x3069dd, 0x3070c1, 0x3072dd]
        out[name] = {"rva": hex(start), "size": size, "sha256": sha(raw),
                     "instructions": [{"rva": hex(address), "bytes": by_rva[address].bytes.hex(),
                                       "instruction": (by_rva[address].mnemonic + " " + by_rva[address].op_str).strip()}
                                      for address in sites]}
    return out


def refresh_cases(page):
    cases = []
    values = [masked(word, high, low) for word, (_, _, high, low) in zip(BASE_WORDS, REFRESH)]

    def check(name, bank, mode, inputs, expected, *, publish=True, following_wait=False,
              witness=0, dram_type=0):
        result = page.run(bank, mode, inputs, following_wait=following_wait,
                          witness=witness, dram_type=dram_type)
        assert [f["value"] for f in result["fields"]] == expected, (name, result)
        assert result["set_text_executed"] == publish, name
        # legacy_quirk: z790_adl_zqcs_label_ignores_dram_type. With both
        # simulated type words available, this row still reads E448 and prints
        # the same original literal. The record is a reading, not a DDR probe.
        assert result["dram_type_register_reads"] == 0
        if publish:
            assert result["staged_group_rows"] == result["reads_entered_in_group"] == 26
        cases.append({"case": name, "bank": bank, "mode": mode, "inputs": inputs,
                      "following_wait": following_wait, "witness": witness,
                      "simulated_d800_type": dram_type, **result})
        return result

    for bank in (0, 1):
        for mode in ("mapped", "kmod"):
            inputs = good_inputs(BASE_WORDS, mode)
            ddr4 = check("DDR4 context and six distinct words", bank, mode, inputs, values)
            ddr5 = check("DDR5 context and the same six words", bank, mode, inputs, values, dram_type=1)
            assert ddr4["widget_sha256"] == ddr5["widget_sha256"]
            assert ddr4["fields"][1]["field"] == ddr5["fields"][1]["field"] == "tZQCS"
            interrupted = check("unreturned following E440 tXSDLL", bank, mode, inputs, values,
                                publish=False, following_wait=True)
            assert interrupted["staged_group_rows"] == 11 and interrupted["reads_entered_in_group"] == 12

    for bit in range(32):
        for inverted in (False, True):
            mask = 0xffffffff if inverted else 0
            words = [(1 << ((bit + 7 * i) % 32)) ^ mask for i in range(len(REFRESH))]
            expected = [masked(w, hi, lo) for w, (_, _, hi, lo) in zip(words, REFRESH)]
            mode = "kmod" if (bit & 2) else "mapped"
            check(f"rotating bit {bit}, inverted {inverted}", bit & 1, mode, good_inputs(words, mode), expected)

    for row, (field, _, high, low) in enumerate(REFRESH):
        bank = row & 1
        def inject(mode, sample):
            rows = good_inputs(BASE_WORDS, mode)
            rows[row] = sample
            return rows
        zeros = values[:]
        zeros[row] = 0
        good = check(field + " captured zero", bank, "mapped", inject("mapped", ("mapped", 0)), zeros)
        failed = check(field + " null mapping", bank, "mapped", inject("mapped", ("null_mapping", None)), zeros)
        assert good["fields"][row]["confirmed"] and not failed["fields"][row]["confirmed"]
        assert good["widget_sha256"] == failed["widget_sha256"]  # legacy_quirk: null_mapping_streams_zero
        for mode, observation in (
            ("mapped", ("mapping_result_missing", None)),
            ("kmod", ([0x100000001, 2, 0], BASE_WORDS[row], "error")),
        ):
            trace = inject(mode, observation)[:row + 1]
            stopped = check(field + " unfinished accessor", bank, mode, trace, values[:row] + [None], publish=False)
            assert stopped["staged_group_rows"] == len(R5.FIELDS) + row
        check(field + " requested but absent word", bank, "kmod", good_inputs(BASE_WORDS[:row], "kmod"),
              values[:row] + [None], publish=False)
        impaired = check(field + " diagnostic and supplied payload", bank, "kmod",
                         inject("kmod", ([1], BASE_WORDS[row], "error")), values)
        assert not impaired["fields"][row]["confirmed"]
        unknown = values[:]
        unknown[row] = None
        for mode, observation in (("mapped", ("mapped_word_missing", None)), ("kmod", ([1], None, "ok"))):
            result = [check(field + " unobserved payload witness " + hex(w), bank, mode,
                            inject(mode, observation), unknown, witness=w) for w in (0, 0xffffffff)]
            assert [r["fields"][row]["witness_value"] for r in result] == [0, (1 << (high - low + 1)) - 1]
            assert result[0]["widget_sha256"] != result[1]["widget_sha256"]
            assert all(r["widget_used_substitute_word"] for r in result)

    slow = good_inputs(BASE_WORDS, "kmod")
    slow[1] = ([0, 0x100000001] * 54 + [1], BASE_WORDS[1], "ok")
    late = check("tZQCS completes on the 109th poll", 0, "kmod", slow, values)
    assert late["fields"][1]["completion_reads_consumed"] == 109  # legacy_quirk: unbounded_completion_poll
    return cases


def comparisons(page, image):
    pairs = []
    for label, target, bank, mode, trefi, replies, later_wait, witness in (
        ("both equal", 1, 0, "mapped", ("mapped", 0x12ab4), [0x12ab4], False, 0),
        ("source disagreement", 4, 0, "mapped", ("mapped", 0xdeab4567), [0xa7811020], False, 0),
        ("crossed independent selectors", 1, 1, "kmod", ([1], 0x3abcd, "ok"), [0x15678], False, 0),
        ("high bits outside both masks", 2, 1, "kmod", ([1], 0xabfe0001, "ok"), [0x12360001], False, 0),
        ("prior E43C and index 1 replies are not tREFi replies", 3, 0, "mapped",
         ("mapped", 0), [0x87671234], False, 0),
        ("MMIO null, valid mailbox zero", 4, 1, "mapped", ("null_mapping", None), [0], False, 0),
        ("MMIO completed with diagnostic", 1, 0, "kmod", ([0x100000001, 1], 0x30984, "error"),
         [0x30984], False, 0),
        ("mailbox error retains final low", 2, 1, "mapped", ("mapped", 0xfabc1234),
         [(0x9b << 32) | 0x2cdef], False, 0),
        ("mailbox 100 busy and first ready", 3, 1, "mapped", ("mapped", 0x23aef),
         [BUSY | 0x11111] * 100 + [0x23aef], False, 0),
        ("mailbox 101 busy", 4, 0, "kmod", ([1], 0x27831, "ok"),
         [BUSY | 0x2abcd] * 101, False, 0),
        ("mailbox still busy after 100", 2, 0, "mapped", ("mapped", 0x14789),
         [BUSY | 0x26789] * 100, False, 0),
        ("mailbox returned no word", 1, 1, "kmod", ([1], 0x23bcd, "ok"), [], False, 0),
        ("MMIO pending before tREFi returns", 1, 1, "kmod", ([0, 0x100000001], 0x34aef, "ok"),
         [0x1febc], False, 0),
        ("no MMIO mapping result", 3, 0, "mapped", ("mapping_result_missing", None), [0x41a2], False, 0),
        ("missing MMIO word under a zero witness", 3, 1, "mapped", ("mapped_word_missing", None),
         [0x259cf], False, 0),
        ("missing MMIO word under an all-ones witness", 3, 1, "mapped", ("mapped_word_missing", None),
         [0x259cf], False, 0xffffffff),
        ("earlier tREFi staged, later page blocked", 2, 0, "mapped", ("mapped", 0x2789a),
         [0x2789a], True, 0),
    ):
        result = page.run(bank, mode, good_inputs(BASE_WORDS, mode), trefi=trefi,
                          following_wait=later_wait, witness=witness)
        native, done, _ = mailbox(image, target, replies)
        tx = native[8]
        assert tx["index"] == 1 and (tx["low"], tx["high"]) == (0, 17)
        assert (tx["formatted"] is not None) == done
        assert native[7]["field"] == "tRFC" and native[7]["request"] == tx["request"]
        mmio = result["trefi"]
        word = trefi[1]
        if mmio["confirmed"] or mmio["state"] == "error":
            assert mmio["formatted"] == masked(word, 17, 0)
        if mmio["used_witness"]:
            assert mmio["formatted"] is None and mmio["witness_value"] == masked(witness, 17, 0)
        if later_wait:
            assert mmio["formatted"] is not None and mmio["display"] is None
        pairs.append({"case": label, "bank": bank, "mode": mode, "target": target,
                      "mmio_input": trefi, "mailbox_replies": [hex(r) for r in replies],
                      "witness": witness, "following_wait": later_wait,
                      "earlier_trfc_mmio": result["previous_trfc"], "earlier_trfc_mailbox": native[7],
                      "mmio": mmio, "mmio_page_published": result["set_text_executed"],
                      "widget_sha256": result["widget_sha256"], "mailbox": tx,
                      "mailbox_finished_all_rows": done})
    return pairs


def verify(image):
    page = PageHarness(image)
    caps = refresh_cases(page)
    pairs = comparisons(page, image)
    inventories = []
    for target in range(1, 5):
        events, complete, names = mailbox(image, target, [0x34567])
        assert complete and not {f[0] for f in REFRESH}.intersection(e["field"] for e in events)
        inventories.append({"target": target, "formatted_rows": len(events), "descriptor_count": len(events),
                            "stored_label_count": len(names), "stored_labels": names,
                            "transactions": events})
    native_count = len(caps) + 2 * len(pairs) + len(inventories)
    return {
        "schema": 1, "platform": "Z790", "track": "A", "hardware_accessed": False,
        "module": "OCPak_1506/octool-linux/octool", "source_sha256": sha(image.data),
        "address_space": "Linux x86-64 ET_DYN image base zero; all code offsets are ELF RVAs",
        "functions": functions(image),
        "controls": [{"field": name, "group_row": i + len(R5.FIELDS), "offset": hex(offset),
                      "high": high, "low": low} for i, (name, offset, high, low) in enumerate(REFRESH)],
        "dual_source_field": {"label": "tREFi", "mmio_offset": "0xe43c", "mailbox_index": "0x01",
                              "low": 0, "high": 17, "source_reads": "fourth independent read of each eight-row group"},
        "legacy_quirk": ["null_mapping_streams_zero", "unbounded_completion_poll",
                         "z790_adl_settext_restores_only_vertical_scroll", "z790_adl_mailbox_unconfirmed_value_printed",
                         DRAM_TYPE_QUIRK, STORED_NAMES_QUIRK],
        "new_legacy_quirks": [DRAM_TYPE_QUIRK, STORED_NAMES_QUIRK],
        "scope": {
            "mmio": "R5 full native page harness, including RTL-selected bank, all native descriptor groups, the "
                    "single setText and scroll restore or an earlier stopped observation. The stream constructor "
                    "and external C++/Qt/MMIO operations are simulated. First five reset rows use captured zero "
                    "words. All six following rows have independent responses, including four at E438. Rows "
                    "outside this group use deterministic synthetic observations. A pending twelfth group read "
                    "(E440 tXSDLL) prevents publication of the previous eleven rows.",
            "missing": "A missing result or exhausted completion trace stops the observed prefix. For a completed "
                       "operation whose payload was not captured, divergent witness words show possible widget "
                       "texts; neither is the confirmed field value.",
            "technology": "On this original path, changing the simulated D800 DDR4/DDR5 type changes no group "
                          "bytes. The fixed original label at 0x8acd0f is tZQCS in both cases. Prior checked "
                          "Intel 743846-001 field semantics and original display semantics are separate.",
            "technology_source": {"path": "docs/validation/intel-memory-sources.json",
                                  "json_pointer": "/official_pdf/numeric_facts/tzqcs_alias"},
            "mailbox": "Original instructions from 0x304590 after stream setup through 0x306ade before vector "
                       "destruction, including every descriptor, tracked member name, all target-dependent RTL "
                       "branches and the natural final group exit. MSR/alloc/string/stream boundaries are "
                       "simulated. Original getval_frommem2, make_vec and integer mask bodies run. The 44 "
                       "numeric stream insertions per selected target are method-local formatter observations. "
                       "The outer ADL Times widget setter is outside the captured function.",
            "bindings": "All four original selected targets format 44 rows; none has a tAONPD, tZQCS or E438 "
                        "refresh-policy label. The independently populated tREFi windows both select bits 17:0. "
                        "tREFIx9 is a different MMIO row. The earlier tRFC independently reads the same E43C "
                        "offset and mailbox index 1 using bits 30:18.",
            "member_layout": "Descriptor ordinals 33..35 correspond to tRPab_ext, tPPD and trefsbrd. These "
                             "three rows print normally but the native third loop does not append their names "
                             "to the panel member. The final target RTL rows immediately follow ordinal 32 in "
                             "the stored-name vector. Effects on other consumers have not been established.",
        },
        "counts": {"standalone_full_page_or_interrupted": len(caps), "dual_source_pairs": len(pairs),
                   "complete_mailbox_inventories": len(inventories), "native_executions": native_count},
        "cases": caps, "dual_source": pairs, "mailbox_layouts": inventories,
        "R7": "Follow E440/E444 self-refresh and stagger fields into the final optional ODT group. Locate "
              "consumers of the stored 41-name / 44-descriptor vectors before assigning a visible effect.",
    }


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", type=Path)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    args = parser.parse_args()
    report = verify(Image(args.elf))
    data = (json.dumps(report, indent=2) + "\n").encode("utf-8")
    if args.check and args.check.read_bytes() != data:
        raise ValueError("R6 Z790 original-instruction report differs")
    if args.output:
        args.output.write_bytes(data)
    print(json.dumps(report["counts"]))

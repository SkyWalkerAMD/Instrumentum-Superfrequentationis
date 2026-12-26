#!/usr/bin/env python3
"""Replay the Z790 reset timing group, page publication and separate ADL Times source."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import struct

from capstone import Cs, CS_ARCH_X86, CS_MODE_64
from unicorn import UC_HOOK_CODE

HERE = Path(__file__).resolve().parent
BASE = runpy.run_path(str(HERE / "replay-board-z790-tppd.py"))
KMOD = runpy.run_path(str(HERE / "replay-z790-kmod-tppd.py"))
Image, Machine, STACK, PANEL = (BASE[key] for key in ("Image", "Machine", "STACK", "PANEL"))
FIELDS = (
    ("reset_on_command", 0xe0bc, 4, 1),
    ("reset_delay", 0xe0bc, 7, 5),
    ("tCAL", 0xe088, 21, 19),
    ("tXPDLL", 0xe050, 20, 14),
    ("tXP", 0xe050, 13, 7),
)
SAMPLE = (0xffffffeb, 0xffffff5f, 0xffd7ffff, 0xffd8bfff, 0xffffcfff)


class EndOfCapture(Exception):
    pass


def digest(data):
    return hashlib.sha256(data).hexdigest()


def put_string(m, obj, value):
    n = len(value)
    address = obj + 16 if n < 16 else m.alloc(n + 1)
    m.qword(obj, address)
    m.qword(obj + 8, n)
    if n >= 16:
        m.qword(obj + 16, n)
    m.uc.mem_write(address, value + b"\0")


def copy_strings(m):
    dest, source, count = (m.reg(reg) for reg in ("rdi", "rsi", "rdx"))
    values = m.alloc(count * 32)
    for i in range(count):
        obj = source + i * 32
        put_string(m, values + i * 32, bytes(m.uc.mem_read(m.integer(obj, 8), m.integer(obj + 8, 8))))
    m.uc.mem_write(dest, struct.pack("<QQQ", values, values + count * 32, values + count * 32))


def main_page(image, predicate, bank, mode, inputs, later_wait=False, missing_witness=0,
              adjacent_word=0):
    """Run all original page groups with separate simulated reads, up to the widget call."""
    m = Machine(image)
    frame = STACK - 8
    stream = frame - 0x5c0
    m.set("rdi", PANEL)
    m.uc.mem_map(0x1c7c000, 0x1000)
    m.uc.mem_write(0x1c7c5a0, bytes([mode == "kmod"]))
    # Original label constants and the original empty, immortal QString.
    for page in (0x1661000, 0x181c000):
        m.uc.mem_map(page, 0x1000)
        m.uc.mem_write(page, image.read(page, 0x1000))
    m.hook(0x14c6b0, lambda: m.alloc(m.reg("rdi")))
    m.hook(0x14b5e0, lambda: m.alloc(m.integer(m.reg("rsi"), 8) + 1))
    m.hook(0x14a2a0, lambda: None)
    m.hook(0x8aa060, lambda: BASE["copy_vector"](m, 4))
    m.hook(0x8aa110, lambda: BASE["copy_vector"](m, 24))
    m.hook(0x2257b0, lambda: copy_strings(m))

    def read_bytes(address, size):
        if address < BASE["DATA"]:
            return image.read(address, size)
        return bytes(m.uc.mem_read(address, size))

    def literal():
        address = m.reg("rsi")
        put_string(m, m.reg("rdi"), read_bytes(address, 96).split(b"\0")[0])

    m.hook(0x8a9820, literal)
    # Initial summary vectors feed a separate optional presentation at the end.
    # Their allocation operations use the normal std::vector representation.
    def append_item(size, address):
        vec = m.reg("rdi")
        begin, end = (m.integer(vec + x, 8) for x in (0, 8))
        old = bytes(m.uc.mem_read(begin, end - begin)) if end > begin else b""
        new = m.alloc(len(old) + size)
        m.uc.mem_write(new, old + bytes(m.uc.mem_read(address, size)))
        m.uc.mem_write(vec, struct.pack("<QQQ", new, new + len(old) + size, new + len(old) + size))

    m.hook(0x8aa970, lambda: append_item(32, m.reg("rsi")))
    m.hook(0x2296c0, lambda: append_item(4, m.reg("rdx")))
    m.hook(0x229eb0, lambda: append_item(4, m.reg("rdx")))
    controller_base = 0xf7a00000
    m.hook(0x230de0, lambda: m.qword(m.reg("rdi") + 0x18, controller_base))
    m.hook(0x230e90, lambda: None)
    m.hook(0x14e738, lambda: None)

    # Execute the actual prologue, RTL-vector setup, local MMIO object and string
    # construction. Supply a memory-backed stream at the libstdc++ ABI boundary.
    m.run(0x8aa9e0, 0x8aaed0)
    vtable, ctype = m.alloc(128) + 32, m.alloc(128)
    m.qword(stream, vtable)
    m.qword(vtable - 0x18, 0)
    m.qword(stream + 0xf0, ctype)
    m.uc.mem_write(ctype + 0x38, b"\x01")
    m.uc.mem_write(ctype + 0x43, b"\n")
    m.set("rbx", stream)
    ui, widget, vertical, horizontal = (m.alloc(96) for _ in range(4))
    m.qword(PANEL + 0x48, ui)
    m.qword(ui, widget)
    out_buffer = m.alloc(16384)
    text = bytearray()
    rows = []
    entered = []
    field_events = []
    preceding = []
    last = {}
    published = []
    scroll = []

    def at_read(uc, address, size, _):
        return_pc = m.integer(m.reg("rsp"), 8)
        last.clear()
        last.update(caller=return_pc - 5, offset=m.reg("esi"), index=m.reg("r12"))
        if last["caller"] == 0x8ad94a:
            i = last["index"]
            entered.append(last["offset"])
            if i < len(FIELDS):
                name, offset, _, _ = FIELDS[i]
                assert last["offset"] == bank * 0x10000 + offset
                field_events.append({"field": name, "offset": hex(last["offset"]), "value": None,
                                     "confirmed": False, "state": "not_captured"})

    m.uc.hook_add(UC_HOOK_CODE, at_read, begin=0x230ea0, end=0x230ea0)

    def next_word():
        site, off, i = last["caller"], last["offset"], last["index"]
        if site == 0x8ab151:
            return 0xff19ff19 if bank else 0
        if site == 0x8acb40 and i == 3:
            return adjacent_word
        if site != 0x8ad94a:
            return 0
        if i >= len(FIELDS):
            if later_wait and i == len(FIELDS):
                raise EndOfCapture
            return 0
        event = field_events[-1]
        if i >= len(inputs):
            raise EndOfCapture
        raw = inputs[i]
        if mode == "kmod":
            states, word, status = raw
            event["completion_reads_consumed"] = 0
            for state in states:
                event["completion_reads_consumed"] += 1
                if predicate.ready(state):
                    event["confirmed"] = word is not None and status == "ok"
                    event["state"] = "returned_word_missing" if word is None else status
                    return missing_witness if word is None else word
            event["state"] = "waiting_at_trace_end"
            raise EndOfCapture
        state, word = raw
        event.update(state=state, confirmed=state == "mapped" and word is not None)
        if state == "mapping_result_missing":
            raise EndOfCapture
        if state == "null_mapping":
            return None
        return missing_witness if word is None else word

    def map_read():
        assert m.reg("rsi") == 4
        word = next_word()
        if word is None:
            return 0
        cell = m.alloc(4)
        m.uc.mem_write(cell, struct.pack("<I", word & 0xffffffff))
        return cell

    m.hook(0x36e110, next_word)
    m.hook(0x36ea40, map_read)

    def write(data):
        assert m.reg("rdi") == stream
        width = m.integer(stream + 0x10, 8)
        assert width in (0, 30, 50)
        formatted = data.ljust(width)
        assert len(text) + len(formatted) < 16384
        m.uc.mem_write(out_buffer + len(text), formatted)
        text.extend(formatted)
        end = out_buffer + len(text)
        m.qword(frame - 0x598, out_buffer)
        m.qword(frame - 0x590, end)
        m.qword(frame - 0x5a0, end)
        m.qword(stream + 0x10, 0)
        return stream

    def write_label():
        label = read_bytes(m.reg("rsi"), m.reg("rdx"))
        call = m.integer(m.reg("rsp"), 8) - 5
        if call == 0x8ada44:
            rows.append([label.decode("ascii"), None])
        return write(label)

    def write_number():
        value = m.reg("esi")
        call = m.integer(m.reg("rsp"), 8) - 5
        if call == 0x8ada4f:
            rows[-1][1] = value
            i = len(rows) - 1
            if i < len(FIELDS):
                event = field_events[i]
                assert event["field"] == rows[i][0]
                key = "witness_value" if event["state"] in ("returned_word_missing", "mapped_word_missing") else "value"
                event[key] = value
        if call == 0x8acbf7:
            preceding.append(value)
        return write(str(value).encode("ascii"))

    m.hook(0x14bf50, write_label)
    m.hook(0x14cc30, write_number)
    m.hook(0x14ae20, write_number)
    m.hook(0x8a9900, lambda: write(b"\n"))
    m.hook(0x14d310, lambda: write(bytes([m.reg("esi")])))
    m.hook(0x14d0d0, lambda: stream)
    # Opt into the original Linux branch that appends a separately obtained
    # supplementary memory summary. Simulate its external source as empty.
    m.hook(0x23a430, lambda: 1)
    m.hook(0x2905f0, lambda: m.uc.mem_write(m.reg("rdi"), bytes(64)))
    m.hook(0x324320, lambda: None)
    m.hook(0x4b75f0, lambda: None)

    def copy_stream_string():
        # _M_replace receives the native basic_stringbuf begin and end difference.
        assert m.reg("rcx") == out_buffer and m.reg("r8") == len(text)
        value = bytes(m.uc.mem_read(m.reg("rcx"), m.reg("r8")))
        assert value == bytes(text)
        put_string(m, m.reg("rdi"), value)

    def to_qstring():
        payload = bytes(m.uc.mem_read(m.reg("rsi"), m.reg("edx")))
        assert payload == bytes(text)
        shared = m.alloc(16)
        m.qword(shared, 1)
        m.qword(m.reg("rdi"), shared)
        published.append({"qstring_data": shared, "staged_sha256": digest(payload)})

    def set_text():
        assert published and m.reg("rdi") == widget
        assert m.integer(m.reg("rsi"), 8) == published[-1]["qstring_data"]
        published[-1]["widget_sha256"] = digest(text)
        scroll.append("setText")

    def scrollbar(handle, name):
        assert m.reg("rdi") == widget
        scroll.append(name)
        return handle

    def scroll_position():
        handle = m.reg("rdi")
        assert handle in (vertical, horizontal)
        return 23 if handle == vertical else 79

    def restore():
        assert m.reg("rdi") == vertical and m.reg("esi") == 23
        scroll.append("restore_vertical")

    m.hook(0x14d360, copy_stream_string)
    m.hook(0x142ee50, to_qstring)
    m.hook(0xe3da70, set_text)
    m.hook(0xdb94a0, lambda: scrollbar(vertical, "get_vertical"))
    m.hook(0xdb95c0, lambda: scrollbar(horizontal, "get_horizontal"))
    m.hook(0xdbe6e0, scroll_position)
    m.hook(0xdbe6f0, restore)
    try:
        m.run(0x8ab0bb, 0x8afd00)
    except EndOfCapture:
        assert not published
    if published:
        assert len(published) == 1 and len(rows) == 26 and len(entered) == 26
        assert scroll == ["get_vertical", "get_horizontal", "setText", "get_vertical", "restore_vertical"]
        assert m.integer(PANEL + 0x34, 4) == 23 and m.integer(PANEL + 0x38, 4) == 79
        for name, value in rows:
            assert f"{name:<50}{value}\n".encode("ascii") in text
    witness = any("witness_value" in field for field in field_events)
    return {"fields": field_events, "staged_group_rows": len(rows), "reads_entered_in_group": len(entered),
            "set_text_executed": bool(published), "widget_sha256": digest(text) if published else None,
            "widget_used_substitute_word": bool(published) and witness,
            "text_bytes": len(text) if published else None, "previous_trefsbrd": preceding[-1] if preceding else None}


def adl_times(image, target, third_replies):
    """Run the three-row mailbox group, including its independent third transaction."""
    m = Machine(image)
    m.uc.mem_map(0x28e000, 0x1000)
    m.uc.mem_write(0x28e000, image.read(0x28e000, 0x1000))
    m.set("rbx", PANEL)
    m.set("rbp", STACK + 0x3b0)
    # Original stack aliases from the preceding descriptor groups.
    for slot, relative in ((0x58, 0x3d0), (0x60, 0x3f0), (0x48, 0x410),
                           (0xa8, 0x3f8), (0xb8, 0x388)):
        m.qword(STACK + slot, STACK + relative)
    m.qword(STACK + 8, target)
    stream, vtable, ctype = m.alloc(512), m.alloc(128) + 32, m.alloc(128)
    m.qword(STACK, stream)
    m.qword(stream, vtable)
    m.qword(stream + 0xf0, ctype)
    m.uc.mem_write(ctype + 0x38, b"\x01")
    m.uc.mem_write(ctype + 0x43, b"\n")
    descriptors = m.alloc(3 * 24)
    m.uc.mem_write(PANEL + 8, struct.pack("<QQQ", descriptors, descriptors, descriptors + 3 * 24))
    m.hook(0x14c6b0, lambda: m.alloc(m.reg("rdi")))
    m.hook(0x14a2a0, lambda: None)
    m.hook(0x22eeb0, lambda: put_string(m, m.reg("rdi"), image.read(m.reg("rsi"), 32).split(b"\0")[0]))
    m.hook(0x250e80, lambda: copy_strings(m))
    for address, size in ((0x254770, 4), (0x2508d0, 4), (0x250580, 24)):
        m.hook(address, lambda size=size: BASE["copy_vector"](m, size))
    m.hook(0x14d310, lambda: stream)
    m.hook(0x14d0d0, lambda: stream)
    replies = ([0xa500], [0xab00000], third_replies)
    transactions = []

    def write_msr():
        assert m.reg("edi") == 0x150 and m.reg("esi") == 0
        transactions.append({"request": hex(m.reg("edx") << 32), "reads": 0, "last_reply": None,
                             "field": None, "formatted": None})

    def read_msr():
        assert m.reg("edi") == 0x150
        i, event = len(transactions) - 1, transactions[-1]
        if event["reads"] == len(replies[i]):
            raise EndOfCapture
        raw = replies[i][event["reads"]]
        event.update(reads=event["reads"] + 1, last_reply=hex(raw))
        for arg, value in (("rsi", raw & 0xffffffff), ("rdx", raw >> 32)):
            m.uc.mem_write(m.reg(arg), struct.pack("<I", value))

    def label():
        if m.integer(m.reg("rsp"), 8) == 0x305fbe:
            transactions[-1]["field"] = bytes(m.uc.mem_read(m.reg("rsi"), m.reg("rdx"))).decode("ascii")
        return stream

    def value():
        if m.integer(m.reg("rsp"), 8) == 0x305fc9:
            transactions[-1]["formatted"] = m.reg("esi")
        return stream

    m.hook(0x36f720, write_msr)
    m.hook(0x36f7d0, read_msr)
    m.hook(0x14bf50, label)
    m.hook(0x14cc30, value)
    try:
        m.run(0x305c3a, 0x30601d)
    except EndOfCapture:
        assert transactions[-1]["formatted"] is None
    assert len(transactions) == 3
    for i, (name, index, low, high) in enumerate(
            (("tRPab_ext", 6, 8, 12), ("tPPD", 6, 20, 23), ("trefsbrd", 8, 24, 31))):
        event = transactions[i]
        assert event["request"] == hex((0x8000001e | target << 16 | index << 8) << 32)
        if event["formatted"] is not None:
            assert event["field"] == name
            des = m.integer(descriptors + i * 24, 8)
            assert struct.unpack("<III", m.uc.mem_read(des, 12)) == (index, low, high)
            raw = int(event["last_reply"], 16)
            assert event["formatted"] == ((raw >> low) & ((1 << (high - low + 1)) - 1))
            event["confirmed"] = not bool(raw & (1 << 63)) and ((raw >> 32) & 255) == 0
        else:
            event["confirmed"] = False
    return transactions[-1]


def evidence(image):
    dis = Cs(CS_ARCH_X86, CS_MODE_64)
    report = {}
    for name, start, size, wanted in (
        ("intel_memtime::timings_adl", 0x8aa9e0, 0x61de, (
            0x8ab151, 0x8acb40, 0x8acbf7, 0x8acc83, 0x8acc99, 0x8accac, 0x8accc6,
            0x8acccd, 0x8acce9, 0x8ad2b7, 0x8ad309, 0x8ad326, 0x8ad337,
            0x8ad454, 0x8ad4a2, 0x8ad4d5, 0x8ad508, 0x8ad54e,
            0x8ad928, 0x8ad946, 0x8ad94a, 0x8ad9b8, 0x8ad9c5, 0x8ad9ce,
            0x8ada44, 0x8ada4f, 0x8afb93, 0x8afc64, 0x8afce4, 0x8afcfb)),
        ("intel_adl_memtime::timings_adl3", 0x3043b0, 0x369e, (
            0x305c3a, 0x305c4e, 0x305c5f, 0x305cc7, 0x305cb5, 0x305d20,
            0x305d77, 0x305d98, 0x305ed2, 0x305f15, 0x305f22, 0x305f30,
            0x305fb9, 0x305fc4)),
        ("intel_adl_memtime::getval_frommem2", 0x23b000, 0xda, (0x23b072, 0x23b082, 0x23b09d)),
        ("RW_MMIO::Rd_MMIO", 0x230ea0, 27, (0x230ea0,)),
        ("Read_MMIO", 0x36ef70, 228, (0x36ef70,)),
    ):
        raw = image.read(start, size)
        instructions = {i.address: i for i in dis.disasm(raw, start)}
        assert sum(i.size for i in instructions.values()) == size
        if start == 0x8aa9e0:
            assert [i.address for i in instructions.values() if i.mnemonic == "call" and i.op_str == "0xe3da70"] == [0x8afce4]
        selected = []
        for address in wanted:
            i = instructions[address]
            selected.append({"rva": hex(address), "bytes": i.bytes.hex(), "instruction": i.mnemonic + " " + i.op_str})
        report[name] = {"rva": hex(start), "size": size, "sha256": digest(raw), "instructions": selected}
    return report


def verify(image):
    predicate = KMOD["Display"](image)
    cases = []
    sample = list(SAMPLE)
    base = [(word >> low) & ((1 << (high - low + 1)) - 1) for word, (_, _, high, low) in zip(sample, FIELDS)]

    def kmod(words):
        return [([0x100000001, 1], word, "ok") for word in words]

    def mapped(words):
        return [("mapped", word) for word in words]

    def check(name, mode, inputs, expected, *, bank=0, publish=True, later_wait=False, witness=0):
        result = main_page(image, predicate, bank, mode, inputs, later_wait, witness)
        assert [f["value"] for f in result["fields"]] == expected, (name, result)
        assert result["set_text_executed"] == publish
        cases.append({"case": name, "bank": bank, "mode": mode, "inputs": inputs, **result})
        return result

    for bank in (0, 1):
        for mode, build in (("kmod", kmod), ("mapped", mapped)):
            out = check("five distinct read words", mode, build(sample), base, bank=bank)
            assert all(f["confirmed"] for f in out["fields"])
        stalled = check("later sixth read ends observation before page publication", "kmod", kmod(sample), base,
                        bank=bank, publish=False, later_wait=True)
        assert stalled["reads_entered_in_group"] == 6 and stalled["staged_group_rows"] == 5
    for bit in range(32):
        words = [1 << ((bit + i) % 32) for i in range(5)]
        expected = [(word >> low) & ((1 << (high - low + 1)) - 1)
                    for word, (_, _, high, low) in zip(words, FIELDS)]
        check(f"single bit rotation {bit}", "mapped", mapped(words), expected, bank=bit % 2)
    for i, (field, _, high, low) in enumerate(FIELDS):
        def replace(mode, value):
            rows = mapped(sample) if mode == "mapped" else kmod(sample)
            rows[i] = value
            return rows

        expected_zero = base[:]
        expected_zero[i] = 0
        zero = check(field + " valid mapped zero", "mapped", replace("mapped", ("mapped", 0)), expected_zero)
        null = check(field + " null mapping", "mapped", replace("mapped", ("null_mapping", None)), expected_zero)
        assert zero["fields"][i]["confirmed"] and not null["fields"][i]["confirmed"]
        assert zero["widget_sha256"] == null["widget_sha256"]  # legacy_quirk null_mapping_streams_zero
        check(field + " mapping result unavailable", "mapped", replace("mapped", ("mapping_result_missing", None)),
              base[:i] + [None], publish=False)
        check(field + " trace ends before read returns", "kmod", kmod(sample)[:i], base[:i] + [None], publish=False)
        stalled = check(field + " completion high-word alias and finite timeout", "kmod",
                        replace("kmod", ([0, 0x100000001, 2], sample[i], "error")), base[:i] + [None], publish=False)
        assert stalled["fields"][i]["completion_reads_consumed"] == 3
        failed = check(field + " request diagnostic with returned payload", "kmod",
                       replace("kmod", ([1], sample[i], "error")), base)
        assert not failed["fields"][i]["confirmed"]
        missing = base[:]
        missing[i] = None
        for mode in ("kmod", "mapped"):
            data = ([1], None, "ok") if mode == "kmod" else ("mapped_word_missing", None)
            alternatives = [check(field + " missing payload " + str(w), mode, replace(mode, data), missing, witness=w)
                            for w in (0, 0xffffffff)]
            assert [a["fields"][i]["witness_value"] for a in alternatives] == [0, (1 << (high - low + 1)) - 1]
            assert all(a["widget_used_substitute_word"] for a in alternatives)
            assert alternatives[0]["widget_sha256"] != alternatives[1]["widget_sha256"]
    late = check("completes after 102 nonready observations", "kmod",
                 [([0] * 102 + [1], sample[0], "ok")] + kmod(sample)[1:], base)
    assert late["fields"][0]["completion_reads_consumed"] == 103  # legacy_quirk unbounded_completion_poll

    paired = []
    busy = 1 << 63
    for target, mode, mmio_word, replies, blocked in (
        (1, "mapped", 0x90000000, [0x12000000], False),
        (2, "kmod", 0x43000000, [0x7a000000], False),
        (3, "mapped", 0, [3 << 32 | 0xd0000000], False),
        (4, "kmod", 0xf0000000, [0], False),
        (2, "mapped", 0x12000000, [busy | 0x45000000] * 100 + [0xaa000000], False),
        (3, "kmod", 0xbb000000, [busy | 0x45000000] * 101, False),
        (4, "mapped", 0xcc000000, [busy | 0x45000000] * 100, False),
        (1, "kmod", 0x23000000, [0x45000000], True),
    ):
        bank = (target - 1) // 2
        native = main_page(image, predicate, bank, mode, kmod(sample) if mode == "kmod" else mapped(sample),
                           later_wait=blocked, adjacent_word=mmio_word)
        mailbox = adl_times(image, target, replies)
        assert native["previous_trefsbrd"] == mmio_word >> 24 and native["set_text_executed"] == (not blocked)
        if len(replies) < 101 and all(r & busy for r in replies):
            assert mailbox["formatted"] is None
        else:
            assert mailbox["formatted"] == (replies[-1] >> 24) & 255
        paired.append({"target": target, "mmio_controller": bank, "mmio_mode": mode, "mmio_input": hex(mmio_word),
                       "mmio_staged": native["previous_trefsbrd"],
                       "mmio_published": native["previous_trefsbrd"] if native["set_text_executed"] else None,
                       "widget_sha256": native["widget_sha256"], "mailbox_supplied_replies": len(replies),
                       "mailbox_first_reply": hex(replies[0]), "mailbox_last_reply": hex(replies[-1]),
                       "mailbox": mailbox})
    return {
        "platform": "Z790", "track": "A", "hardware_accessed": False,
        "source": "OCPak_1506/octool-linux/octool", "source_sha256": digest(image.data),
        "address_space": "ELF ET_DYN RVA, image base 0",
        "functions": evidence(image),
        "controls": [{"name": name, "offset": hex(offset), "high": high, "low": low}
                     for name, offset, high, low in FIELDS],
        "counts": {"standalone_full_page_or_interrupted": len(cases), "dual_source_pairs": len(paired),
                   "native_executions": len(cases) + 2 * len(paired)},
        "scope": {
            "page": "Original prologue to 0x8aaed0, then continuous 0x8ab0bb through all printed groups, the native std::string extraction, QString conversion, the single setText and scroll restoration at 0x8afd00, or an earlier observed wait. The libstdc++ stream constructor interval is replaced by an in-memory stream. Its width, bytes and position are preserved through the original string and widget arguments. External containers, stream, Qt, MMIO, capability and optional supplementary summary calls use simulated storage; other MMIO payloads default to zero except the explicit RTL and comparison words. This is an original-call-boundary replay.",
            "unknown_payload": "A supplied zero or all-ones witness permits observing control flow after a missing word. Its page hash belongs only to that witness. The field value in the capture stays unknown.",
            "pair": "The common trefsbrd label binds to MMIO E008[31:24] on its fourth independent adjacent-row read and to independent mailbox index 8[31:24] on the third ADL Times group read. trefsbrd_A0 uses a different slice. The five new reset/power labels belong to the MMIO window. No equivalent ADL Times mailbox bindings for them were established. A mailbox formatted value is recorded at the integer insertion, independently of MMIO publication.",
            "transport": "The native 64-bit completion predicate at 0x36e150 is run for every supplied kmod completion sample. An external trace timeout terminates observation.",
        },
        "legacy_quirk": ["null_mapping_streams_zero", "unbounded_completion_poll",
                         "z790_adl_settext_restores_only_vertical_scroll", "z790_adl_mailbox_unconfirmed_value_printed"],
        "new_legacy_quirks": [],
        "cases": cases, "dual_source": paired,
        "R6": "Extend the same independently sampled 26-row group to tAONPD, tZQCS and refresh thresholds, and trace the post-group optional ODT/miscellaneous formatter.",
    }


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", type=Path)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--check", type=Path)
    args = parser.parse_args()
    report = verify(Image(args.elf))
    serialized = (json.dumps(report, indent=2) + "\n").encode("utf-8")
    if args.check and args.check.read_bytes() != serialized:
        raise ValueError("R5 Z790 original-instruction report changed")
    if args.output:
        args.output.write_bytes(serialized)
    print(json.dumps(report["counts"]))

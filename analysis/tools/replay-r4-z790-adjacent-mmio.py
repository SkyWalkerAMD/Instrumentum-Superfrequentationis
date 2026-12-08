#!/usr/bin/env python3
"""Replay four adjacent Intel Mem Timings rows against independently supplied reads."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import struct

from capstone import Cs, CS_ARCH_X86, CS_MODE_64


HERE = Path(__file__).parent
prior = runpy.run_path(str(HERE / "replay-board-z790-tppd.py"))
predicate = runpy.run_path(str(HERE / "replay-z790-kmod-tppd.py"))
Image, Machine = prior["Image"], prior["Machine"]
PANEL, STACK, DATA = prior["PANEL"], prior["STACK"], prior["DATA"]
FIELDS = (
    ("tRPab_ext", 0xe000, 12, 8),
    ("tPPD", 0xe000, 23, 20),
    ("trefsbrd_A0", 0xe008, 31, 25),
    ("trefsbrd", 0xe008, 31, 24),
)
SENTINEL = 0xff19ff19ff19ff19
MAX_WORD = (1 << 64) - 1


def replay(image, mode, inputs, bank1=False, missing_witness=0):
    """An uncaptured payload can be varied to test what later rows depend on."""
    m = Machine(image)
    frame = STACK + 0x4000
    stream, vtable, ctype = DATA + 0x4000, DATA + 0x4800, DATA + 0x4a00
    fake_base = 0xf7a00000
    m.set("rbp", frame)
    m.set("rsp", STACK - 0x800)
    m.hook(0x14c6b0, lambda: m.alloc(m.reg("rdi")))
    m.hook(0x14a2a0, lambda: None)
    m.hook(0x8aa060, lambda: prior["copy_vector"](m, 4))
    m.hook(0x8aa110, lambda: prior["copy_vector"](m, 24))
    m.run(0x8aa9ff, 0x8aae44)
    # The preceding, unrelated timing groups initialized these two stack aliases.
    m.run(0x8ab824, 0x8ab83c)
    m.run(0x8abe37, 0x8abe4f)

    rtl = [SENTINEL] * 4
    rtl[2 if bank1 else 0] = 0
    rtl_bytes = {offset + i * 4: (word >> (i * 32)) & 0xffffffff
                 for offset, word in zip((0xe020, 0xe820, 0x1e020, 0x1e820), rtl) for i in range(2)}
    m.set("r14", m.integer(frame - 0xbc0, 8))
    m.qword(frame - 0xbe8, PANEL)
    m.qword(PANEL + 0x18, fake_base)
    m.set("r15", frame - 0xbd0)
    m.hook(0x230ea0, lambda: rtl_bytes[m.reg("rsi")])
    m.run(0x8ab126, 0x8ab1e8)
    del m.callbacks[0x230ea0]
    bank = m.integer(frame - 0xbe0, 4)
    assert bank == (0x10000 if bank1 else 0)
    for page in (0x1c7c000, 0x1661000):
        m.uc.mem_map(page, 0x1000)
    m.uc.mem_write(0x1661000, image.read(0x1661000, 0x1000))
    # Construct native label, offset and {high, low} arrays. Only STL storage and
    # stream/locale infrastructure are modeled. The loop determines every read.
    m.uc.mem_write(0x1c7c5a0, bytes([mode == "kmod"]))
    m.qword(frame - 0x5c0, vtable)
    m.qword(stream, vtable)
    m.qword(vtable - 0x18, 0)
    m.qword(stream + 0xf0, ctype)
    m.uc.mem_write(ctype + 0x38, b"\x01")
    m.uc.mem_write(ctype + 0x43, b"\n")
    m.set("rbx", stream)
    m.set("r15", frame - 0xbd0)

    def put_short_string(obj, value):
        assert len(value) <= 15
        m.qword(obj, obj + 16)
        m.qword(obj + 8, len(value))
        m.uc.mem_write(obj + 16, value + b"\0")

    def create_string():
        value = image.read(m.reg("rsi"), 32).split(b"\0", 1)[0]
        put_short_string(m.reg("rdi"), value)

    def copy_strings():
        dest, src, count = (m.reg(reg) for reg in ("rdi", "rsi", "rdx"))
        assert count == 4
        heap = m.alloc(count * 32)
        for i in range(count):
            obj = src + i * 32
            value = bytes(m.uc.mem_read(m.integer(obj, 8), m.integer(obj + 8, 8)))
            put_short_string(heap + i * 32, value)
        m.uc.mem_write(dest, struct.pack("<QQQ", heap, heap + count * 32, heap + count * 32))

    events = []
    display_predicate = predicate["Display"](image)

    class EndOfObservation(Exception):
        pass

    def next_observation():
        i = m.reg("r12")
        assert i == len(events)
        name, rel, _, _ = FIELDS[i]
        offset = m.reg("rdi") - fake_base
        assert offset == bank + rel
        event = {"field": name, "offset": hex(offset), "display": None, "confirmed": False,
                 "integer_stream_call": False}
        events.append(event)
        if i >= len(inputs):
            event["state"] = "read_entered_capture_ends"
            raise EndOfObservation
        return inputs[i], event

    def kmod_return():
        observation, event = next_observation()
        states, word, diagnostic = observation
        event.update(completion_reads_consumed=0, diagnostic=diagnostic)
        for state in states:
            event["completion_reads_consumed"] += 1
            if display_predicate.ready(state):
                event["state"] = "returned_word_missing" if word is None else "returned"
                event["confirmed"] = word is not None and diagnostic != "error"
                return missing_witness if word is None else word
        event["state"] = "no_completion_seen"
        raise EndOfObservation

    def non_kmod_map():
        assert m.reg("rsi") == 4
        (state, word), event = next_observation()
        event.update(state=state, confirmed=state == "mapped")
        if state == "null_mapping":
            return 0
        if state == "mapping_result_missing":
            raise EndOfObservation
        cell = m.alloc(4)
        m.uc.mem_write(cell, struct.pack("<I", (missing_witness if word is None else word) & 0xffffffff))
        return cell

    def stage_label():
        name = bytes(m.uc.mem_read(m.reg("rsi"), m.reg("rdx"))).decode("ascii")
        assert name == events[-1]["field"] and m.reg("rdi") == stream
        return stream

    def stage_integer():
        event = events[-1]
        event["integer_stream_call"] = True
        if event["state"] not in ("returned_word_missing", "mapped_word_missing"):
            event["display"] = m.reg("esi")
        else:
            event["witness_display"] = m.reg("esi")
        return stream

    m.hook(0x8a9820, create_string)
    m.hook(0x2257b0, copy_strings)
    m.hook(0x36e110, kmod_return)
    m.hook(0x36ea40, non_kmod_map)
    m.hook(0x14e738, lambda: None)
    m.hook(0x14bf50, stage_label)
    m.hook(0x14cc30, stage_integer)
    m.hook(0x14d310, lambda: stream)
    m.hook(0x14d0d0, lambda: stream)
    try:
        m.run(0x8ac867, 0x8acc50)
    except EndOfObservation:
        pass
    return {"bank": hex(bank), "rows": events, "row_loop_exited": m.reg("rip") == 0x8acc50}


def verify(image):
    good = [0xdeadbeef00001900, 0x9876543200b00000, 0x80000000, 0x39000000]
    complete = [([0, 1, 2], word, "ok") for word in good]
    cases = []

    def add(name, mode, inputs, expected, bank1=False, witness=0):
        result = replay(image, mode, inputs, bank1, witness)
        assert [row["display"] for row in result["rows"]] == expected, (name, result)
        if mode == "kmod":
            observations = [{"completion_reads": [hex(value) for value in states],
                             "returned_word": hex(word) if word is not None else None,
                             "request_status": diagnostic} for states, word, diagnostic in inputs]
        else:
            observations = [{"mapping": status, "word": hex(word) if word is not None else None}
                            for status, word in inputs]
        cases.append({"case": name, "mode": mode, "inputs": observations, **result})
        return result

    for bank1 in (False, True):
        add("four fresh kmod words on " + ("MC1" if bank1 else "MC0"),
            "kmod", complete, [25, 11, 64, 57], bank1)
        add("four fresh mapped words on " + ("MC1" if bank1 else "MC0"), "mapped",
            [("mapped", word & 0xffffffff) for word in good], [25, 11, 64, 57], bank1)
    base = [25, 11, 64, 57]
    for i, (name, _, high, low) in enumerate(FIELDS):
        before = complete[:i]
        wait = add(name + " still waiting at last supplied observation", "kmod",
                   before + [([0, 2, 0x100000001], good[i], "error")] + complete[i + 1:],
                   base[:i] + [None])
        assert not wait["row_loop_exited"] and not wait["rows"][-1]["integer_stream_call"]
        add(name + " first missing observation in shorter capture", "kmod", before, base[:i] + [None])
        absent = base[:]
        absent[i] = None
        observations = before + [([1], None, "ok")] + complete[i + 1:]
        witnesses = [add(name + " missing word with " + label + " witness", "kmod", observations,
                         absent, witness=n) for label, n in (("zero", 0), ("ones", MAX_WORD))]
        assert [r["rows"][i]["witness_display"] for r in witnesses] == [0, (1 << (high - low + 1)) - 1]
        assert all(r["row_loop_exited"] and r["rows"][i]["integer_stream_call"] for r in witnesses)
        zeros = base[:]
        zeros[i] = 0
        mapped = [("mapped", word & 0xffffffff) for word in good]
        null = add(name + " known null mapping", "mapped", mapped[:i] + [("null_mapping", None)] + mapped[i + 1:], zeros)
        zero = add(name + " valid mapped zero", "mapped", mapped[:i] + [("mapped", 0)] + mapped[i + 1:], zeros)
        assert not null["rows"][i]["confirmed"] and zero["rows"][i]["confirmed"]
        add(name + " mapping result not captured", "mapped", mapped[:i] + [("mapping_result_missing", None)], base[:i] + [None])
        diagnostic = add(name + " error with completed known payload", "kmod",
                         before + [([1], good[i], "error")] + complete[i + 1:], base)
        assert not diagnostic["rows"][i]["confirmed"] and diagnostic["row_loop_exited"]
    late = add("103rd observation completes; no native 101-read ceiling", "kmod",
               [([0] * 102 + [1], good[0], "ok")] + complete[1:], base)
    assert late["rows"][0]["completion_reads_consumed"] == 103
    # Original caller defers publishing the complete stream until the page tail.
    start, size = 0x8aa9e0, 0x61de
    listing = {i.address: i for i in Cs(CS_ARCH_X86, CS_MODE_64).disasm(image.read(start, size), start)}
    assert [a for a, i in listing.items() if i.mnemonic == "call" and i.op_str == "0xe3da70"] == [0x8afce4]
    selected = [0x8ac86e, 0x8ac884, 0x8ac89e, 0x8ac8a5, 0x8ac8b3, 0x8ac8c4, 0x8ac993,
                0x8ac9c8, 0x8ac9f9, 0x8aca22, 0x8aca4b, 0x8acb05, 0x8acb09, 0x8acb36,
                0x8acb3c, 0x8acb40, 0x8acbac, 0x8acbf7, 0x8afce4]
    return {
        "module": "OCPak_1506/octool-linux/octool", "sha256": prior["original"].ELF_SHA,
        "address_space": "ELF ET_DYN VA = RVA, lowest PT_LOAD at zero", "hardware_accessed": False,
        "function": {"name": "intel_memtime::timings_adl", "rva": hex(start), "bytes": size,
                     "sha256": hashlib.sha256(image.read(start, size)).hexdigest()},
        "instructions": [{"rva": hex(a), "bytes": listing[a].bytes.hex(),
                          "instruction": listing[a].mnemonic + " " + listing[a].op_str} for a in selected],
        "rows": [{"name": f, "relative_offset": hex(a), "high": high, "low": low} for f, a, high, low in FIELDS],
        "transport_predicate": {"source": "analysis/tools/replay-z790-kmod-tppd.py",
                                "rva": "0x36e150", "bytes": image.read(0x36e150, 9).hex()},
        "legacy_quirk": {
            "null_mapping_streams_zero": "A known null non-kmod mapping enters the formatter as zero, like a valid zero. The offline confirmation preserves that distinction.",
            "unbounded_completion_poll": "The userspace kmod completion predicate has no timeout. A finite trace bounds observation only.",
        },
        "limits": "The replay covers the contiguous native row loop from label construction to 0x8acc50. It stages four rows in the original output stream. Subsequent groups precede the sole QTextEdit::setText at 0x8afce4. Finishing or partially observing this group does not confirm publication of the entire widget. Witness values substituted for an uncaptured completed payload are explicitly labeled and are not captured displays. Request diagnostics are separate mock inputs.",
        "case_count": len(cases), "cases": cases,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", type=Path)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--check", type=Path)
    args = parser.parse_args()
    result = verify(Image(args.elf))
    if args.check and result != json.loads(args.check.read_text(encoding="utf-8")):
        raise ValueError("original-instruction report differs")
    if args.output:
        args.output.write_bytes((json.dumps(result, indent=2) + "\n").encode("utf-8"))
    print(f"{result['case_count']} adjacent MMIO row-loop cases passed")


if __name__ == "__main__":
    main()

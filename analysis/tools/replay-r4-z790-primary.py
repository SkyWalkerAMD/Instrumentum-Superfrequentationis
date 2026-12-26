#!/usr/bin/env python3
"""Replay the four leading ADL Times mailbox rows from the original Linux ELF."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import struct


legacy = runpy.run_path(str(Path(__file__).with_name("replay-board-z790.py")))
legacy["CODE_RANGES"].append((0x28e000, 0x28f000))  # intel_adl_memtime::make_vec
Image, Machine = legacy["Image"], legacy["Machine"]
PANEL, STACK = legacy["PANEL"], legacy["STACK"]
FIELDS = (
    # Original label, mailbox index, low bit, high bit, getval call, literal LEA, integer insertion.
    ("TCL",  0x11, 16, 22, 0x30467c, 0x3046c1, 0x3046f8),
    ("tRCD", 0x07, 19, 26, 0x304762, 0x3047aa, 0x3047e1),
    ("tRP",  0x06,  0,  7, 0x304838, 0x30487d, 0x3048b4),
    ("tRAS", 0x07, 10, 18, 0x30490e, 0x304956, 0x30498d),
)
BUSY = 1 << 63


def h64(value):
    return f"0x{value:016x}"


class MissingCapture(Exception):
    """An Rdmsr reply was not supplied by the simulated observation."""


def replay(image, target, replies):
    """Execute continuously from the first request through the fourth formatted row."""
    m = Machine(image)
    m.set("rbx", PANEL)
    m.uc.mem_write(STACK + 0x84, bytes((target,)))
    stream, vtable = m.alloc(128), m.alloc(128) + 32
    m.qword(STACK, stream)
    m.qword(stream, vtable)
    m.qword(STACK + 0x10, PANEL + 0x28)
    descriptors = m.alloc(4 * 24)
    m.uc.mem_write(PANEL + 8, struct.pack("<QQQ", descriptors, descriptors, descriptors + 4 * 24))
    transactions, numbers, strings, bound = [], [], [], []

    def write_msr():
        assert m.reg("edi") == 0x150 and m.reg("esi") == 0
        transactions.append({"request": h64(m.reg("edx") << 32), "reads": 0, "last_reply": None})

    def read_msr():
        assert m.reg("edi") == 0x150
        tx = transactions[-1]
        lane, pos = len(transactions) - 1, tx["reads"]
        if pos == len(replies[lane]):
            raise MissingCapture
        value = replies[lane][pos]
        tx["reads"] += 1
        tx["last_reply"] = h64(value)
        m.uc.mem_write(m.reg("rsi"), struct.pack("<I", value & 0xffffffff))
        m.uc.mem_write(m.reg("rdx"), struct.pack("<I", value >> 32))

    def insert_int():
        assert m.reg("rdi") == stream
        numbers.append(m.reg("esi"))
        return stream

    def insert_text():
        assert m.reg("rdi") == stream
        strings.append(image.read(m.reg("rsi"), m.reg("edx")).decode("ascii"))
        return stream

    def small_string():
        dest = m.reg("rdi")
        value = image.read(m.reg("rsi"), 16).split(b"\0", 1)[0]
        assert len(value) < 16
        m.uc.mem_write(dest, struct.pack("<QQ", dest + 16, len(value)) + value + b"\0")

    def append_label():
        assert m.reg("rdi") == PANEL + 0x28
        value = m.reg("rsi")
        bound.append(bytes(m.uc.mem_read(m.integer(value, 8), m.integer(value + 8, 8))).decode("ascii"))

    m.hook(0x36f720, write_msr)
    m.hook(0x36f7d0, read_msr)
    m.hook(0x14cc30, insert_int)
    m.hook(0x14bf50, insert_text)
    m.hook(0x22f230, lambda: stream)
    m.hook(0x22eeb0, small_string)
    m.hook(0x2c55e0, append_label)
    m.hook(0x14c6b0, lambda: m.alloc(m.reg("rdi")))
    m.hook(0x14a2a0, lambda: None)
    stopped = False
    try:
        m.run(0x30465b, 0x3049d0)
    except MissingCapture:
        stopped = True

    complete = len(bound)
    assert len(numbers) == 2 * complete and len(strings) == 2 * complete
    assert m.integer(PANEL + 0x10, 8) == descriptors + 24 * complete
    for lane, (name, index, low, high, *_) in enumerate(FIELDS[:len(transactions)]):
        tx = transactions[lane]
        assert tx["request"] == h64((0x8000001e | target << 16 | index << 8) << 32)
        tx["field"] = name
        tx["stream_value"] = None
        observed = replies[lane][:101]
        expected_count = next((i for i, word in enumerate(observed, 1) if not word & BUSY), len(observed))
        assert tx["reads"] == expected_count
        if lane < complete:
            lower = m.integer(descriptors + 24 * lane, 8)
            assert struct.unpack("<3I", m.uc.mem_read(lower, 12)) == (index, low, high)
            assert bound[lane] == strings[2 * lane + 1] == name and strings[2 * lane] == " :  "
            assert numbers[2 * lane] == lane
            raw = int(tx["last_reply"], 16)
            assert not raw & BUSY or tx["reads"] == 101
            assert numbers[2 * lane + 1] == (raw >> low) & ((1 << (high - low + 1)) - 1)
            tx["stream_value"] = numbers[2 * lane + 1]
        else:
            assert stopped and (not observed or observed[-1] & BUSY) and len(observed) < 101
    assert (complete < 4) == stopped and len(transactions) == complete + int(stopped)
    return {"target": target, "transactions": transactions, "completed_stream_rows": complete,
            "stop": "capture_ended_at_Rdmsr" if stopped else "next_row_CMD_Rate"}


def verify(image):
    cases = []
    # Independent reply words also separate the two requests to index 7.
    sample = [0x00350000, 0x02a80000, 0x00000039, 0x00051800]
    fixture_path = Path(__file__).resolve().parents[1] / "fixtures/z790-adl-primary-simulated.json"
    fixture_bytes = fixture_path.read_bytes()
    fixture = json.loads(fixture_bytes)
    rtl_words = [int(value, 16) for value in fixture["rtl"]]
    mask, _ = legacy["presence"](image, [(x & 0xffffffff, x >> 32) for x in rtl_words])
    selection = legacy["selector"](image, mask, fixture["selected_row"])
    assert selection["selected"] == 3
    for selected in (1, 2, 3, 4):
        traces = [[word] for word in sample]
        if selected == selection["selected"]:
            traces = [[int(word, 16) for word in tx["reads"]] for tx in fixture["transactions"]]
        result = replay(image, selected, traces)
        assert [item["stream_value"] for item in result["transactions"]] == [53, 85, 57, 326]
        if selected == selection["selected"]:
            for captured, native in zip(fixture["transactions"], result["transactions"]):
                assert captured["field"] == native["field"] and captured["request"] == native["request"]
                assert len(captured["reads"]) == native["reads"]
            result["gui_cli_fixture"] = {"path": "analysis/fixtures/" + fixture_path.name,
                                         "sha256": hashlib.sha256(fixture_bytes).hexdigest(),
                                         "presence_mask": mask, "selected_row": selection["row"]}
        cases.append(dict(case="independent four-row replies", **result))
    basis = []
    for bit in range(32):
        for raw in (1 << bit, 0xffffffff ^ (1 << bit)):
            result = replay(image, 3, [[raw]] * 4)
            basis.append([hex(raw), [item["stream_value"] for item in result["transactions"]]])

    for lane, field in enumerate(FIELDS):
        word = sample[lane]
        for label, trace in (
            ("empty capture before first Rdmsr", []),
            ("partial busy prefix", [BUSY | word, BUSY | word]),
            ("99 busy replies followed by success", [BUSY] * 99 + [word]),
            ("100 busy replies followed by success", [BUSY] * 100 + [word]),
            ("final busy reply still supplies displayed data", [BUSY] * 100 + [BUSY | word]),
            ("nonzero completion code still supplies displayed data", [(0x53 << 32) | word]),
        ):
            replies = [[v] for v in sample]
            replies[lane] = trace
            result = replay(image, 3, replies)
            expected = lane if label.startswith(("empty", "partial")) else 4
            assert result["completed_stream_rows"] == expected
            cases.append(dict(case=label, injected_row=field[0], **result))

    functions = {"intel_adl_memtime::timings_adl3": (0x3043b0, 0x369e),
                 "intel_adl_memtime::getval_frommem2": (0x23b000, 0xda),
                 "intel_adl_memtime::make_vec": (0x28e190, 0x15d),
                 "max_valuefrombits": (0x4b32c0, 0x13)}
    bindings = []
    for name, index, low, high, getter, label, output in FIELDS:
        literal = label + 7 + struct.unpack("<i", image.read(label + 3, 4))[0]
        assert image.read(literal, len(name) + 1) == name.encode("ascii") + b"\0"
        bindings.append({"field": name, "mailbox_index": hex(index), "low": low, "high": high,
                         "display_bias": 0, "literal_rva": hex(literal),
                         "instructions": [{"role": role, "rva": hex(rva), "bytes": image.read(rva, n).hex()}
                                          for role, rva, n in (("getval_call", getter, 5), ("label_lea", label, 7),
                                                                ("ostream_value_call", output, 5))]})
    return {
        "platform": "Z790", "track": "B", "hardware_accessed": False,
        "module": "OCPak_1506/octool-linux/octool", "source_sha256": legacy["ELF_SHA"], "image_base": "0x0",
        "method": "Continuous original x86-64 instructions 0x30465b..0x3049d0, including three native helpers. "
                  "MSR reads/writes, allocation and C++ stream/string library services are simulated. "
                  "Each numeric operand is captured at its original ostream call. The complete window publishes later.",
        "functions": {name: {"rva": hex(start), "bytes": size, "sha256": hashlib.sha256(image.read(start, size)).hexdigest()}
                      for name, (start, size) in functions.items()},
        "controls": bindings,
        "legacy_quirk": ["z790_adl_mailbox_unconfirmed_value_printed"],
        "quirk_evidence": {"source": "getval_frommem2", "trace": "101 busy replies or nonzero completion code",
                           "polling": [{"rva": hex(a), "bytes": image.read(a, n).hex()}
                                       for a, n in ((0x23b072, 2), (0x23b074, 5), (0x23b082, 2),
                                                    (0x23b09d, 2), (0x23b09f, 3), (0x23b0b6, 2))],
                           "effect": "The original formatter receives the masked final low DWORD."},
        "case_counts": {"independent_targets": 4, "one_hot_and_inverted_dwords": len(basis),
                        "capture_and_status_cases": len(cases) - 4, "total": len(cases) + len(basis)},
        "one_hot_and_inverted_dwords": basis, "cases": cases,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", type=Path)
    parser.add_argument("--check", type=Path)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    report = verify(Image(args.elf))
    encoded = (json.dumps(report, indent=2) + "\n").encode("utf-8")
    if args.check and args.check.read_bytes() != encoded:
        raise ValueError("R4 Z790 ADL Times replay differs from the saved report")
    if args.output:
        args.output.write_bytes(encoded)
    print(f"{report['case_counts']['total']} four-row original-instruction replays passed")


if __name__ == "__main__":
    main()

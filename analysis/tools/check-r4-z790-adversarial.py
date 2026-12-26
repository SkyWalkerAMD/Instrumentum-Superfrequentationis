#!/usr/bin/env python3
"""Compare adversarial Z790 captures with the Linux ELF and the public capture decoder."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import subprocess

from capstone import Cs, CS_ARCH_X86, CS_MODE_64


HERE = Path(__file__).resolve().parent
MMIO = runpy.run_path(str(HERE / "replay-r4-z790-adjacent-mmio.py"))
MAILBOX = runpy.run_path(str(HERE / "replay-r4-z790-primary.py"))
BUSY = 1 << 63
WORDS = (0xc0181ba5, 0x41d20a56, 0xd3b6c834, 0x2d01f792)


def hex64(value):
    return f"0x{value:016x}"


def capture_header(fmt, mask):
    # Each absent RTL word contains both sentinel byte values. Present slots
    # have a single non-sentinel byte in different positions.
    rtl = [0xff19ff1919ff19ff] * 4
    for slot in range(4):
        if mask & (1 << slot):
            shift = 8 * (2 * slot + 1)
            rtl[slot] &= ~(255 << shift)
    return {"format": fmt, "cpu": "intel-06_b7", "host_bridge": "8086:a700", "rtl": list(map(hex64, rtl))}


def decode(probe, data):
    # r3-boundary-probe z790 calls the same parseIntelMemoryCapture and
    # intelMemoryJson entry points used by the GUI import and CLI.
    result = subprocess.run([str(probe), "z790"], input=json.dumps(data).encode(),
                            stdout=subprocess.PIPE, check=True)
    error, payload = result.stdout.split(b"\n", 1)
    if int(error):
        return None
    return json.loads(payload)


def publish_tail(image, vertical, horizontal):
    machine = MMIO["Machine"](image)
    frame = MMIO["STACK"] + 0x4000
    panel, ui, widget, vbar, hbar, staged = (machine.alloc(128) for _ in range(6))
    machine.set("rbp", frame)
    machine.qword(frame - 0xdb0, panel)
    machine.qword(frame - 0xbc8, staged)
    machine.qword(panel + 0x48, ui)
    machine.qword(ui, widget)
    events = []

    def scrollbar(which, handle):
        assert machine.reg("rdi") == widget
        events.append("get_" + which)
        return handle

    def value():
        handle = machine.reg("rdi")
        assert handle in (vbar, hbar)
        events.append("read_vertical" if handle == vbar else "read_horizontal")
        return vertical if handle == vbar else horizontal

    def set_text():
        assert machine.reg("rdi") == widget and machine.reg("rsi") == frame - 0xbc8
        assert machine.integer(machine.reg("rsi"), 8) == staged
        events.append("set_text")

    def set_value():
        assert machine.reg("rdi") == vbar and machine.reg("esi") == vertical
        events.append("restore_vertical")

    machine.hook(0xdb94a0, lambda: scrollbar("vertical", vbar))
    machine.hook(0xdb95c0, lambda: scrollbar("horizontal", hbar))
    machine.hook(0xdbe6e0, value)
    machine.hook(0xe3da70, set_text)
    machine.hook(0xdbe6f0, set_value)
    machine.run(0x8afc9e, 0x8afd00)
    assert machine.integer(panel + 0x34, 4) == vertical
    assert machine.integer(panel + 0x38, 4) == horizontal
    # legacy_quirk: z790_adl_settext_restores_only_vertical_scroll
    assert events == ["get_vertical", "read_vertical", "get_horizontal", "read_horizontal",
                      "set_text", "get_vertical", "restore_vertical"]
    return {"vertical": vertical, "horizontal": horizontal, "events": events}


def mmio_cases(image, probe):
    cases, counterexamples = [], []
    for bank in (0, 1):
        base = capture_header("octool-intel-adl-mmio-rows-v1", 0b0100 if bank else 0b0010)

        def compare(name, mode, observations, entries, published=False, timeout=False):
            result = MMIO["replay"](image, mode, observations, bool(bank))
            capture = dict(base, mmio_reads=entries, set_text_observed=published, capture_timeout=timeout)
            product = decode(probe, capture)
            assert product and product["controller"] == bank and product["channel"] == 0
            assert product["offline"] and not product["origin_verified"]
            expected, confirmed = [None] * 4, [False] * 4
            for idx, native in enumerate(result["rows"]):
                field = product["fields"][idx]
                assert native["field"] == field["name"] and int(native["offset"], 16) == int(field["offset"], 16)
                expected[idx], confirmed[idx] = native["display"], native["confirmed"]
                if "completion_reads_consumed" in native:
                    assert field["samples_consumed"] == native["completion_reads_consumed"]
            assert [f["buffered"] for f in product["fields"]] == expected
            assert [f["confirmed"] for f in product["fields"]] == confirmed
            assert [f["display"] for f in product["fields"]] == (expected if published else [None] * 4)
            if timeout:
                assert not result["row_loop_exited"]
                assert product["fields"][len(entries) - 1]["status"] == "capture_timeout"
                assert all(f["status"] == "not_reached_in_trace" for f in product["fields"][len(entries):])
            cases.append({"case": name, "bank": bank, "native_row_loop_exited": result["row_loop_exited"],
                          "buffered": expected, "confirmed": confirmed, "set_text_observed": published})
            return capture

        def row(index, payload):
            name, reg, _, _ = MMIO["FIELDS"][index]
            return dict(field=name, offset=f"0x{(bank << 16) + reg:08x}", **payload)

        for rotation in range(4):
            sequence, entries = [], []
            for i, value in enumerate(WORDS):
                n = (i + rotation) % 4
                states = [0x100000001, 2, 1, 0x8000000000000000] if n % 2 else [1]
                word = None if n == 1 else ((0xfedcba98 << 32) | value)
                diagnostic = "error" if n == 2 else "ok"
                evidence = {"completion_reads": list(map(hex64, states)), "request_status": diagnostic}
                if word is not None:
                    evidence["returned_word"] = hex64(word)
                sequence.append((states, word, diagnostic))
                entries.append(row(i, {"kmod_result": evidence}))
            compare(f"missing result beside independently failed and successful requests, rotation {rotation}", "kmod",
                    sequence, entries, published=bool(rotation & 1))
            mappings = [("null_mapping", None), ("mapped", 0), ("mapped", WORDS[2]), ("mapped", WORDS[3])]
            mappings = mappings[rotation:] + mappings[:rotation]
            entries = [row(i, {"mapping_failed": True} if state == "null_mapping" else
                           {"raw": f"0x{word:08x}"}) for i, (state, word) in enumerate(mappings)]
            compare(f"mapped zero and null mapping in the same row group, rotation {rotation}", "mapped",
                    mappings, entries, published=not bool(rotation & 1))

        for stop in range(4):
            states = [0x100000001] * 101
            sequence = [([1], WORDS[i], "ok") for i in range(stop)] + [(states, None, "error")]
            entries = [row(i, {"kmod_result": {"completion_reads": [hex64(1)],
                                               "returned_word": hex64(WORDS[i])}}) for i in range(stop)]
            entries.append(row(stop, {"kmod_result": {"completion_reads": list(map(hex64, states)),
                                                      "request_status": "error"}}))
            cap = compare(f"101 full-width nonready samples at row {stop}", "kmod",
                          sequence, entries, timeout=True)
            assert decode(probe, dict(cap, set_text_observed=True)) is None
            counterexamples.append(f"MC{bank} row {stop} publication while still waiting")
    return cases, counterexamples


def mailbox_cases(image, probe):
    cases, invalid = [], []
    for mask, row in ((1, 0), (2, 0), (4, 0), (8, 0), (6, 1), (10, 1), (13, 1), (15, 3)):
        base = capture_header("octool-intel-adl-primary-v1", mask)
        words = [int(v, 16) for v in base["rtl"]]
        actual_mask, _ = MAILBOX["legacy"]["presence"](image, [(w & 0xffffffff, w >> 32) for w in words])
        assert actual_mask == mask
        target = MAILBOX["legacy"]["selector"](image, mask, row)["selected"]
        assert target in (1, 2, 3, 4)
        mix = 0x10000040 | target << 8
        streams = [
            ("independent index-seven replies", [[WORDS[0]], [WORDS[1]], [WORDS[2]], [WORDS[3]]]),
            ("non-status high bits, then error with different second index-seven payload",
             [[(0x7f000000 << 32) | mix], [0xffffffff], [BUSY, 0], [(0x8001 << 32) | WORDS[3]]]),
            ("both index-seven calls reach the busy limit with different payloads",
             [[WORDS[0]], [BUSY | WORDS[1]] * 101, [WORDS[2]], [BUSY | WORDS[3]] * 101]),
            ("last allowed first index-seven reply clears busy; second remains incomplete",
             [[WORDS[0]], [BUSY | 0x55] * 100 + [mix], [WORDS[2]], [BUSY | WORDS[3]] * 100]),
        ]
        for name, reads in streams:
            outcome = MAILBOX["replay"](image, target, reads)
            txs = [dict(field=t["field"], request=t["request"], reads=list(map(hex64, reads[i])))
                   for i, t in enumerate(outcome["transactions"])]
            capture = dict(base, selected_row=row, transactions=txs)
            product = decode(probe, capture)
            assert product and product["target_id"] == target and product["presence_mask"] == mask
            assert product["offline"] and not product["origin_verified"]
            for field, tx in zip(product["fields"], outcome["transactions"]):
                assert field["name"] == tx["field"] and field["display"] == tx["stream_value"]
                assert field["last_reply"] == tx["last_reply"]
                assert field["original_display_reached"] == (tx["stream_value"] is not None)
                word = int(tx["last_reply"], 16)
                assert field["confirmed"] == (not (word & BUSY) and (word >> 32) & 255 == 0)
            cases.append({"case": name, "mask": mask, "row": row, "target": target,
                          "native_reads": [t["reads"] for t in outcome["transactions"]],
                          "formatted": [t["stream_value"] for t in outcome["transactions"]],
                          "confirmed": [f["confirmed"] for f in product["fields"]]})
        malformed = dict(capture, transactions=[dict(tx) for tx in capture["transactions"]])
        malformed["transactions"][1]["field"] = "tRAS"
        assert decode(probe, malformed) is None
        invalid.append(f"mask {mask:x}, row {row}, swapped first index seven label")
        malformed = dict(capture, transactions=[dict(tx) for tx in capture["transactions"]])
        malformed["transactions"][2]["request"] = hex64(int(malformed["transactions"][2]["request"], 16) ^ (1 << 48))
        assert decode(probe, malformed) is None
        invalid.append(f"mask {mask:x}, row {row}, wrong mailbox target after two valid rows")
    return cases, invalid


def verify(elf, probe):
    image = MMIO["Image"](elf)
    mmio, bad_mmio = mmio_cases(image, probe)
    mailbox, bad_mailbox = mailbox_cases(image, probe)
    tail = [publish_tail(image, v, h) for v, h in ((0, 19), (23, 0), (97, 161))]
    d = Cs(CS_ARCH_X86, CS_MODE_64)
    function = image.read(0x8aa9e0, 0x61de)
    wanted = {0xdb94a0, 0xdb95c0, 0xdbe6f0, 0xe3da70}
    listing = list(d.disasm(function, 0x8aa9e0))
    assert sum(i.size for i in listing) == len(function)
    calls = [{"rva": hex(i.address), "bytes": i.bytes.hex(), "target": i.op_str}
             for i in listing
             if i.mnemonic == "call" and i.op_str.startswith("0x") and int(i.op_str, 16) in wanted]
    assert [r["rva"] for r in calls] == ["0x8afcb3", "0x8afcca", "0x8afce4", "0x8afcf0", "0x8afcfb"]
    mailbox_functions = {}
    for name, address, length in (("intel_adl_memtime::timings_adl3", 0x3043b0, 0x369e),
                                  ("intel_adl_memtime::getval_frommem2", 0x23b000, 0xda)):
        mailbox_functions[name] = {"rva": hex(address), "size": length,
                                   "sha256": hashlib.sha256(image.read(address, length)).hexdigest()}
    return {
        "schema": 1, "platform": "Z790", "hardware_accessed": False,
        "elf_sha256": hashlib.sha256(image.data).hexdigest(), "coordinates": "ELF ET_DYN virtual addresses / RVA",
        "reproducer": "python -B analysis/tools/check-r4-z790-adversarial.py --elf ORIGINAL_ELF --probe R3_BOUNDARY_PROBE --check docs/validation/r4-z790-adversarial.json",
        "probe_source": "analysis/tools/r3-boundary-probe.cpp",
        "native_comparison_scope": "Both original formatters run against memory-backed transactions. The GUI and CLI share the tested parser/serializer. For Track A an explicit capture marker represents later publication; the row-loop and page-tail ranges are exercised separately. Track B formatted means the original ostream received the number, not that a widget was repainted.",
        "counts": {"A_row_loop_vs_cpp": len(mmio), "B_original_route_and_rows_vs_cpp": len(mailbox),
                   "A_original_publication_tail": len(tail), "A_invalid_capture_rejected": len(bad_mmio),
                   "B_invalid_capture_rejected": len(bad_mailbox)},
        "legacy_quirk": {
            "unbounded_completion_poll": "101 high-word aliases of ready (0x0000000100000001) do not end the MMIO wait.",
            "null_mapping_streams_zero": "A valid mapped zero and a failed non-kmod mapping can display the same number in a single group with different confirmation.",
            "z790_adl_mailbox_unconfirmed_value_printed": "Both index-7 reads separately emit their own final busy payload after 101 reads. A capture ending one busy poll earlier does not reach the formatter.",
            "z790_adl_settext_restores_only_vertical_scroll": "The page tail explicitly saves both scroll positions, calls setText once and writes back only the vertical position. Internal Qt scrollbar behavior is outside this replay."
        },
        "A": mmio, "B": mailbox, "rejected": bad_mmio + bad_mailbox, "page_tail_runs": tail,
        "A_native_range": {"row_loop": ["0x8ac867", "0x8acc50"], "page_tail": ["0x8afc9e", "0x8afd00"],
                           "function_rva": "0x8aa9e0", "size": len(function),
                           "sha256": hashlib.sha256(function).hexdigest()},
        "B_native_functions": mailbox_functions, "page_tail_calls": calls,
        "R5": "Replay the groups between 0x8acc50 and the final text update with an independently interrupted later read, then carry the same complete string through the actual widget call."
    }


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", type=Path, required=True)
    parser.add_argument("--probe", type=Path, required=True)
    parser.add_argument("--check", type=Path)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    report = verify(args.elf, args.probe.resolve())
    payload = (json.dumps(report, indent=2) + "\n").encode()
    if args.check and args.check.read_bytes() != payload:
        raise ValueError("Z790 original-instruction differential changed")
    if args.output:
        args.output.write_bytes(payload)
    print(json.dumps(report["counts"]))

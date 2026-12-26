#!/usr/bin/env python3
"""Check five fixed application read results against the pinned OCTool ELF and PE."""
import argparse
from collections import Counter
import hashlib
import json
from pathlib import Path
import runpy
import struct
from zipfile import ZipFile

from capstone import CS_ARCH_X86, CS_MODE_64, Cs
from unicorn import UC_HOOK_CODE
from unicorn import x86_const as x86


TOOLS = Path(__file__).resolve().parent
ROOT = TOOLS.parents[1]
AUDIT = runpy.run_path(str(TOOLS / "check-r4-evidence.py"))
BASE = runpy.run_path(str(TOOLS / "replay-board-w790.py"))
Source, Replay = AUDIT["Source"], BASE["Replay"]
STOP, STACK = BASE["STOP"], BASE["STACK"]
DATA = 0x62000000
OFFSETS, PAIRS, LIMITS, NAMES, STREAM, VTABLE, FRAME = (
    DATA + n * 0x400 for n in range(1, 8))
IDENTITY = {"elf": (0x378b30, 0x378ba0, 0x3ac820), "windows": (0x2780a0, 0x278101, 0x68d10)}
THERMAL = {"elf": (0x3712f0, 0x371348, 0x36f7d0), "windows": (0x25f290, 0x25f2c1, 0x68790)}
TIMING = {"elf": (0x8abbf3, 0x8abce3, 0x230ea0), "windows": (0x93a800, 0x93a912, 0x1d57a0)}
LABEL_REFS = {"elf": (0x8ab848, 0x8ab865), "windows": (0x93a34f, 0x93a38b)}
FIELDS = {
    "host_bridge_vendor": (2, 15, 0), "host_bridge_device": (2, 15, 0),
    "adl_trfc": (4, 30, 18), "adl_trefi": (4, 17, 0), "default_tcc": (8, 23, 16),
}
FIELD_SOURCES = {
    "host_bridge_vendor": "host PCI identity", "host_bridge_device": "host PCI identity",
    "adl_trfc": "ADL memory timing report", "adl_trefi": "ADL memory timing report",
    "default_tcc": "default TCC target getter",
}


def require(ok, description):
    if not ok:
        raise ValueError(description)


def sha(raw):
    return hashlib.sha256(raw).hexdigest()


def encoded(value):
    return (json.dumps(value, indent=2, sort_keys=True) + "\n").encode("ascii")


def instruction(image, address):
    cs = Cs(CS_ARCH_X86, CS_MODE_64)
    cs.detail = True
    return next(cs.disasm(image.read(address, 16), address, count=1))


def imm(image, address):
    ins = instruction(image, address)
    require(ins.mnemonic in ("mov", "movabs"), f"immediate setter at {address:#x}")
    return ins.operands[-1].imm


def bindings(image):
    # The report materializes labels, offsets and [high, low] pairs in the same order.
    labels = []
    for address in LABEL_REFS[image.name]:
        ins = instruction(image, address)
        require(ins.mnemonic == "lea", "row label reference")
        target = ins.address + ins.size + ins.operands[-1].mem.disp
        label = image.read(target, 8).split(b"\0", 1)[0].decode("ascii")
        labels.append((label, target))
    if image.name == "elf":
        offsets = struct.unpack("<II", struct.pack("<Q", imm(image, 0x8ab996)))
        trfc = struct.unpack("<II", struct.pack("<Q", imm(image, 0x8aba8a)))
        trefi = struct.unpack("<II", struct.pack("<Q", imm(image, 0x8abab3)))
    else:
        offsets = imm(image, 0x93a4fe), imm(image, 0x93a509)
        trfc = imm(image, 0x93a605), imm(image, 0x93a60d)
        trefi = struct.unpack("<II", struct.pack("<Q", imm(image, 0x93a64a)))
    rows = [(label, address, offset, bounds) for (label, address), offset, bounds
            in zip(labels, offsets, (trfc, trefi))]
    require([(name, offset, bounds) for name, _, offset, bounds in rows] ==
            [("tRFC", 0xe43c, (30, 18)), ("tREFi", 0xe43c, (17, 0))], "timing row definitions")
    return rows


class Consumer(Replay):
    """Map the named consumer slices, their arithmetic, and memory-backed result callbacks."""
    def __init__(self, image):
        super().__init__()
        self.image, self.base = image, image.base
        self.windows = image.name == "windows"
        self.native = Counter()

    def load(self, start, end):
        self.put(self.base + start, self.image.read(start, end - start))

        def count(uc, address, size, data):
            self.native[address - self.base] += 1

        self.cpu.hook_add(UC_HOOK_CODE, count, begin=self.base + start, end=self.base + end - 1)

    def reg(self, name, value=None):
        key = getattr(x86, "UC_X86_REG_" + name)
        if value is None:
            return self.cpu.reg_read(key)
        self.cpu.reg_write(key, value)

    def cell(self, address, value, size=8):
        self.put(address, value.to_bytes(size, "little"))

    def integer(self, address, size=8):
        return int.from_bytes(self.cpu.mem_read(address, size), "little")

    def callback(self, rva, function):
        self.hook(self.base + rva, lambda *_: function())

    def invoke(self, start, end=None):
        self.native.clear()
        self.run(self.base + start, STOP if end is None else self.base + end)
        return sum(self.native.values())


def identity_case(image, vendor, device):
    m = Consumer(image)
    start, end, reader = IDENTITY[image.name]
    m.load(start, end)
    reads = []

    def fixed_word():
        index = len(reads)
        require(index < 2 and m.reg("ECX") == 0 and m.reg("DL") == (0, 2)[index], "fixed root identity request")
        name = ("host_bridge_vendor", "host_bridge_device")[index]
        reads.append(name)
        m.reg("EAX", (vendor, device)[index])

    m.callback(reader, fixed_word)
    steps = m.invoke(start)
    selected = bool(m.reg("AL"))
    require(selected == (vendor == 0x8086 and
                         (device in (0x4648, 0x4660, 0x4668) or 0xa700 <= device <= 0xa780)), "ADL match")
    require(len(reads) == (2 if vendor == 0x8086 else 1), "device read follows vendor match")
    return {"consumed": reads, "selected": selected, "original_instructions": steps}


def thermal_case(image, raw):
    m = Consumer(image)
    start, end, reader = THERMAL[image.name]
    m.load(start, end)
    calls = []

    def fixed_target():
        selector, low, high = ("ECX", "RDX", "R8") if m.windows else ("EDI", "RSI", "RDX")
        require(m.reg(selector) == 0x1a2 and not calls, "fixed thermal target")
        p, q = m.reg(low), m.reg(high)
        require(m.integer(p, 4) == m.integer(q, 4) == 0, "initialized caller outputs")
        m.cell(p, raw & 0xffffffff, 4)
        m.cell(q, raw >> 32, 4)
        calls.append("default_tcc")
        m.reg("EAX", 1)  # Synthetic return register. Only the explicitly filled outputs carry sample data.

    m.callback(reader, fixed_target)
    steps = m.invoke(start)
    value = m.reg("EAX")
    require(calls == ["default_tcc"] and value == (raw >> 16) & 0xff, "default TCC field")
    return {"consumed": calls, "value": value, "original_instructions": steps}


def timing_case(image, rows, ordinal, bank, raw):
    m = Consumer(image)
    start, end, reader = TIMING[image.name]
    m.load(start, end)
    m.put(DATA, bytes(0x4000))
    # Only the selected row is reached. Both named rows have independently derived original records.
    for i, (label, address, offset, bounds) in enumerate(rows, 2):
        m.cell(OFFSETS + 4*i, offset, 4)
        m.put(LIMITS + 8*i, struct.pack("<II", *bounds))
        m.put(PAIRS + 24*i, struct.pack("<QQQ", LIMITS + 8*i, LIMITS + 8*i + 8, LIMITS + 8*i + 8))
        original = image.read(address, len(label))
        if m.windows:
            m.put(NAMES + 32*i, original.ljust(16, b"\0") + struct.pack("<QQ", len(original), 15))
        else:
            m.put(image.base + address, original)
            m.put(NAMES + 32*i, struct.pack("<QQ", image.base + address, len(original)))
    observed = {"labels": [], "reads": []}

    def fixed_timing():
        input_offset = m.reg("EDX" if m.windows else "ESI")
        require(input_offset == 0xe43c + (bank << 16) and not observed["reads"], "row selects fixed timing")
        observed["reads"].append(hex(input_offset))
        m.reg("EAX", raw)

    def insert_label():
        if m.windows:
            p = m.reg("RDX")
            require(p == NAMES + ordinal*32 and m.integer(p + 24) == 15, "MSVC string slot")
            length = m.integer(p + 16)
        else:
            p, length = m.reg("RSI"), m.reg("RDX")
        require(1 <= length <= 5, "timing label length")
        observed["labels"].append(bytes(m.cpu.mem_read(p, length)).decode("ascii"))
        m.reg("RAX", STREAM)

    m.callback(reader, fixed_timing)
    if m.windows:
        stack = STACK + 0xfc8
        for offset, ptr, stride in ((0x398, OFFSETS, 4), (0x1f0, PAIRS, 24), (0x770, NAMES, 32)):
            m.put(stack + offset, struct.pack("<QQQ", ptr, ptr + 8*stride, ptr + 8*stride))
        m.reg("ESI", ordinal)
        m.reg("R12D", bank << 16)
        m.reg("R13", 0x2aaaaaaaaaaaaaab)
        for a, b in ((0x1dfae0, 0x1dfb1e), (0x1dfa00, 0x1dfa20), (0x1dfab0, 0x1dfad4),
                     (0x4e5e00, 0x4e5e46)):
            m.load(a, b)
        # Three external stream layout/width operations precede the original string and number arguments.
        sink = DATA + 0x3600
        ins = instruction(image, 0x93a8c8)
        m.cell(m.base + ins.address + ins.size + ins.operands[0].mem.disp, sink)
        m.hook(sink, lambda *_: m.reg("RAX", STREAM))
        for helper in (0xe50af2, 0x6a7d0):
            m.callback(helper, lambda: m.reg("RAX", STREAM))
        m.callback(0x47710, insert_label)
    else:
        rbp = FRAME + 0x1000
        m.reg("RBP", rbp)
        m.reg("RBX", STREAM)
        m.reg("R12", ordinal)
        m.reg("R15", rbp - 0xbd0)
        m.cell(rbp - 0xbf0, OFFSETS)
        m.cell(rbp - 0xbe8, DATA)
        m.cell(rbp - 0xbe0, bank << 16, 4)
        m.cell(rbp - 0x5c0, VTABLE + 0x18)
        for offset, ptr, stride in ((0xaa0, PAIRS, 24), (0xae0, NAMES, 32)):
            m.put(rbp - offset, struct.pack("<QQQ", ptr, ptr + 8*stride, ptr + 8*stride))
        m.load(0x4b9dc0, 0x4b9de5)
        m.load(0x4b32c0, 0x4b32d3)
        m.callback(0x14bf50, insert_label)
    steps = m.invoke(start, end)
    value = m.reg("EDX" if m.windows else "ESI")
    label, _, _, (high, low) = rows[ordinal - 2]
    require(value == (raw >> low) & ((1 << (high - low + 1)) - 1), "streamed timing value")
    require(observed["labels"] == [label] and len(observed["reads"]) == 1, "output row")
    return {"label": label, "requested_offset": observed["reads"][0], "value": value,
            "original_instructions": steps}


def normalize(name, status, captured, native_length):
    """Interpret explicit bytes of the fixed field; no missing suffix is fabricated."""
    width, high, low = FIELDS[name]
    size = len(captured)
    require(status in {"ok", "error", "unknown", "pending", "unavailable", "not_attempted"},
            "read status")
    require(0 <= size <= width and (native_length is None or size <= native_length <= width),
            "capture and native lengths")
    require(status not in {"pending", "not_attempted", "unavailable"} or
            (size == 0 and native_length is None), "record without a completed result")
    native_extent = "unreported"
    if native_length is not None:
        native_extent = "full" if native_length == width else ("short" if native_length else "zero")
    value = None
    if 8 * size > high:
        value = (int.from_bytes(captured, "little") >> low) & ((1 << (high - low + 1)) - 1)
    return {
        "captured_bytes": size,
        "captured_le": captured.hex(),
        "complete_ok": status == "ok" and size == width,
        "field": name,
        "native_length": native_length,
        "native_extent": native_extent,
        "payload_coverage": "complete" if size == width else ("prefix" if size else "none"),
        "reported_short": None if native_length is None else native_length < width,
        "source": FIELD_SOURCES[name],
        "status": status,
        "value_from_captured_bits": value,
    }


def model_cases():
    cases = []
    examples = {"host_bridge_vendor": 0x8086, "host_bridge_device": 0xa700, "adl_trfc": 560 << 18,
                "adl_trefi": 62400, "default_tcc": 100 << 16}
    for name, raw in examples.items():
        width, high, _ = FIELDS[name]
        source = raw.to_bytes(width, "little")
        for received in range(width + 1):
            for status, length in (("ok", received), ("ok", width), ("ok", None), ("unknown", None), ("error", None)):
                item = normalize(name, status, source[:received], length)
                field_available = received >= (high // 8 + 1)
                require((item["value_from_captured_bits"] is not None) == field_available, "prefix field coverage")
                if field_available:
                    expected = (raw >> FIELDS[name][2]) & ((1 << (high - FIELDS[name][2] + 1)) - 1)
                    require(item["value_from_captured_bits"] == expected, "field from captured prefix bytes")
                require(item["complete_ok"] == (status == "ok" and received == width), "complete captured result")
                if item not in cases:
                    cases.append(item)
        for status in ("not_attempted", "pending", "unavailable"):
            cases.append(normalize(name, status, b"", None))
        require(normalize(name, "ok", bytes(width), width)["value_from_captured_bits"] == 0, "captured zero")
        cases.append(normalize(name, "ok", bytes(width), width))
    return cases


def example_snapshots():
    def row(name, status, prefix, count):
        return normalize(name, status, bytes.fromhex(prefix), count)

    examples = [
        {"name": "Intel identity, second field captured", "edition": "offline model",
         "records": [row("host_bridge_vendor", "ok", "8680", 2), row("host_bridge_device", "ok", "00a7", 2)]},
        {"name": "AMD identity, comparison skipped device word", "edition": "offline model",
         "records": [row("host_bridge_vendor", "ok", "2210", None),
                     row("host_bridge_device", "not_attempted", "", None)]},
        {"name": "Two independent controller samples", "edition": "offline model", "bank": 0,
         "records": [row("adl_trfc", "ok", "c0f30008", None), row("adl_trefi", "ok", "e0790006", None)]},
        {"name": "Second timing result pending after first result", "edition": "offline model", "bank": 1,
         "records": [row("adl_trfc", "ok", "c0f30008", None), row("adl_trefi", "pending", "", None)]},
        {"name": "Three-byte thermal capture from complete transfer", "edition": "offline model",
         "records": [row("default_tcc", "ok", "000064", 8)]},
        {"name": "Three-byte thermal transfer", "edition": "offline model",
         "records": [row("default_tcc", "ok", "000064", 3)]},
        {"name": "Same complete thermal bytes with error status", "edition": "offline model",
         "records": [row("default_tcc", "error", "0000640000000000", None)]},
    ]
    require([r["value_from_captured_bits"] for r in examples[2]["records"]] == [512, 31200],
            "two independent timing samples")
    require([r["value_from_captured_bits"] for r in examples[3]["records"]] == [512, None],
            "later pending observation leaves previous value independent")
    one, two, three = [case["records"][0] for case in examples[4:]]
    require(one["value_from_captured_bits"] == two["value_from_captured_bits"] == three["value_from_captured_bits"]
            == 100 and [one["native_extent"], two["native_extent"], three["native_extent"]] ==
            ["full", "short", "unreported"] and not any(r["complete_ok"] for r in (one, two, three)),
            "sample coverage, transfer length and status are independent")
    return examples


SITES = {
    "elf": (0x378b3c, 0x378b4a, 0x378b6b, 0x378b79, 0x378b94, 0x3712f8, 0x371315, 0x37131c,
            0x371324, 0x371329, 0x8ab848, 0x8ab865, 0x8ab996, 0x8aba8a, 0x8abab3, 0x8abc0b,
            0x8abc10, 0x8abc77, 0x8abcd8, 0x8abce3),
    "windows": (0x2780a8, 0x2780b2, 0x2780bb, 0x2780db, 0x2780ee, 0x25f2a0, 0x25f2a4,
                0x25f2a9, 0x25f2ad, 0x25f2b2, 0x25f2b6, 0x25f2b9, 0x93a34f, 0x93a38b,
                0x93a4fe, 0x93a509, 0x93a605, 0x93a60d, 0x93a64a, 0x93a831, 0x93a836, 0x93a8b1,
                0x93a907, 0x93a912),
}


def source_evidence(image, descriptors):
    edition = image.name
    spans = {"ADL identity selector": IDENTITY[edition][:2], "default TCC getter": THERMAL[edition][:2],
             "timing report row slice": TIMING[edition][:2]}
    if edition == "elf":
        spans.update({"timings_adl": (0x8aa9e0, 0x8b0bbe), "unsigned field extraction": (0x4b9dc0, 0x4b9de5),
                      "width mask": (0x4b32c0, 0x4b32d3)})
    else:
        spans.update({"timings_adl counterpart": (0x938f80, 0x93e257),
                      "unsigned field extraction": (0x4e5e00, 0x4e5e46),
                      "outer descriptor lookup": (0x1dfae0, 0x1dfb1e),
                      "inner descriptor lookup": (0x1dfa00, 0x1dfa20),
                      "row name lookup": (0x1dfab0, 0x1dfad4)})
    ranges = []
    for label, (start, end) in spans.items():
        ranges.append({"name": label, "rva": hex(start), "size": end-start, "sha256": sha(image.read(start, end-start))})
    sites = []
    for site in SITES[edition]:
        ins = instruction(image, site)
        sites.append({"rva": hex(site), "bytes": bytes(ins.bytes).hex(),
                      "instruction": (ins.mnemonic + " " + ins.op_str).strip()})
    return {
        "image_base": hex(image.base), "bytes": len(image.data), "sha256": sha(image.data),
        "code_ranges": ranges, "instruction_windows": sites,
        "row_definitions": [
            {"ordinal": i, "label": label, "literal_rva": hex(address),
             "offset": hex(offset), "high_bit": bounds[0], "low_bit": bounds[1]}
            for i, (label, address, offset, bounds) in enumerate(descriptors, 2)],
    }


def previous_evidence():
    arch = ROOT / "docs/validation"
    # Cite the existing OS-side characterization. Do not execute either native hardware wrapper.
    files = ("r6-z790-a-rea.json", "r6-z790-b-rea.json", "r6-wrx90-b-rea.json")
    reports = {name: json.loads((arch / name).read_bytes()) for name in files}
    msr = reports[files[1]]
    reads = [r for r in msr["wrapper_cases"] if r["wrapper_rva"] == "0x36f7d0"]
    archived_lengths = sorted({r["transfer_result"] for r in reads})
    require(8 in archived_lengths and any(0 < n < 8 for n in archived_lengths), "archived MSR byte counts")
    require("z790_ratio_short_read_copies_stack_suffix" in msr["legacy_quirk"], "ELF archived short-read flag")
    require("tr5_mb2_fch_clk1_ignores_read_status" in reports[files[2]]["legacy_quirk"],
            "PE archived callback status flag")
    require(reports[files[0]]["functions"]["intel_memtime::timings_adl"]["rva"] == "0x8aa9e0",
            "archived timing report")
    return {
        "baseline_commit": "ef08469",
        "archived_source_sha256_lf": {f"docs/validation/{n}": sha((arch/n).read_bytes().replace(b"\r\n", b"\n"))
                                      for n in files},
        "linux_native_read": {
            "prior_evidence": files[1] + " / wrapper_cases",
            "recorded_transfer_results": archived_lengths,
            "interpretation": "The archived Linux read returns a byte count or an error. "
                              "A shorter successful transfer only establishes its returned prefix. "
                              "The length is absent from the thermal getter's two output arguments.",
        },
        "windows_callback": {
            "prior_evidence": files[2] + " / readback",
            "interpretation": "The independently recorded Windows FCH clock callback has a status separate "
                              "from its assigned output. This is a different, named clock path. The timing "
                              "and identity consumers examined here receive scalars without a returned "
                              "byte count. The Windows driver's handling of short transfers remains unknown.",
        },
        "linux_timing_prior": files[0] + " / functions and dual_source_field",
    }


def replay(images):
    descriptors = {edition: bindings(image) for edition, image in images.items()}
    identity, thermal, timing = [], [], []
    for vendor, device in ((0x8086, 0xa700), (0x8086, 0xa703), (0x8086, 0x4648), (0x8086, 0x4660),
                           (0x8086, 0x4668), (0x8086, 0x3251), (0x1022, 0x14d8)):
        identity.append({"vendor": hex(vendor), "device": hex(device),
                         "original": {s: identity_case(v, vendor, device) for s, v in images.items()}})
    for target, offset in ((85, 0), (90, 3), (95, 0), (95, 5), (100, 0), (100, 5), (105, 0), (110, 0)):
        raw = (offset << 24) | (target << 16)
        thermal.append({"fixed_sample_le": raw.to_bytes(8, "little").hex(),
                        "original": {s: thermal_case(v, raw) for s, v in images.items()}})
    # Each pair is two independently returned samples, including samples that change at the same address.
    pairs = (((384, 31200), (384, 31200)), ((560, 62400), (384, 31200)),
             ((520, 31200), (620, 65535)), ((480, 18720), (560, 65536)),
             ((620, 70200), (480, 124800)))
    for bank in (0, 1):
        for sequence, pair in enumerate(pairs):
            for ordinal, (cycles, interval) in enumerate(pair, 2):
                raw = (cycles << 18) | interval
                case = {"bank": bank, "sequence": sequence, "ordinal": ordinal,
                        "fixed_sample_le": raw.to_bytes(4, "little").hex(),
                        "original": {s: timing_case(v, descriptors[s], ordinal, bank, raw)
                                     for s, v in images.items()}}
                timing.append(case)
    tests = {"identity": identity, "thermal": thermal, "timing": timing}
    count_by_edition = {}
    for edition in images:
        rows = [r["original"][edition] for group in tests.values() for r in group]
        count_by_edition[edition] = {"original_scenarios": len(rows),
                                     "executed_original_instructions": sum(r["original_instructions"] for r in rows)}
    for group in tests.values():
        for row in group:
            fields = {k: v for k, v in row["original"]["elf"].items() if k != "original_instructions"}
            other = {k: v for k, v in row["original"]["windows"].items() if k != "original_instructions"}
            require(fields == other, "edition field/sequence disagreement")
    cases = model_cases()
    examples = example_snapshots()
    sources = {key: source_evidence(im, descriptors[key]) for key, im in images.items()}
    distinct_timing = {(r["bank"], r["ordinal"], r["fixed_sample_le"]) for r in timing}
    return {
        "schema": "octool.r7.global-registers.v1", "hardware_accessed": False, "original_process_executed": False,
        "task": "Fixed read observations for named PCI selection, MMIO timing and MSR telemetry consumers",
        "sources": sources, "original_cases": tests, "previous_evidence": previous_evidence(),
        "counts": {"by_edition": count_by_edition,
                   "original_scenarios": sum(c["original_scenarios"] for c in count_by_edition.values()),
                   "original_instructions": sum(c["executed_original_instructions"] for c in count_by_edition.values()),
                   "paired_normal_scenarios": sum(map(len, tests.values())),
                   "distinct_single_consumer_inputs": len(identity) + len(thermal) + len(distinct_timing),
                   "offline_model_cases": len(cases), "offline_example_snapshots": len(examples),
                   "static_instruction_anchors": sum(len(rec["instruction_windows"]) for rec in sources.values()),
                   "source_range_digests": sum(len(rec["code_ranges"]) for rec in sources.values())},
        "original_scope": [
            "Both complete PCI predicates and default TCC getters execute with successful fixed-value callbacks.",
            "For timing ordinals 2 and 3, original application instructions run from row lookup through the "
            "numeric stream argument. Descriptor values and label strings come from the same pinned original, "
            "materialized in local vector layouts. The stream, clocked hardware and read accessors are boundary "
            "callbacks. Window creation, text publication and other rows are outside this replay.",
            "Original instruction counts exclude synthetic return stubs and stop before the number insertion in "
            "timing rows. All original scenarios use ordinary completed reads. Partial and failed captures "
            "exercise the separate offline model.",
        ],
        "findings": [
            "Both PCI predicates read the 16-bit host vendor first. Only an Intel vendor triggers a separate "
            "16-bit device read. The decision consumes the low word and returns a boolean.",
            "Each timing row receives one DWORD. Ordinals 2 and 3 use the same offset in the selected bank "
            "but have separate calls and samples. tRFC emits bits 30:18 of its sample and tREFi emits bits "
            "17:0 of its own sample. Each row requires its own observation.",
            "Both thermal getters zero both output words and extract bits 23:16 from the supplied low word. "
            "The next instruction after each fixed read loads that word directly. The getter emits the "
            "configured default thermal target.",
        ],
        "fixed_snapshot": {
            "fields": {k: {"width_bytes": w, "high_bit": h, "low_bit": l} for k, (w, h, l) in FIELDS.items()},
            "contract": "Each record identifies one field and provenance (edition, source and bank/ordinal where "
                        "applicable). captured_le holds explicit contiguous little-endian bytes. native_length is "
                        "a separately supplied count or null. status is independent from both. complete_ok "
                        "requires ok plus all fixed-width bytes. value_from_captured_bits is available once all "
                        "bits used by the field have arrived, even if the full sample remains incomplete or "
                        "unconfirmed. A failed result with bytes retains those supplied bytes. A pending, "
                        "unavailable or unattempted read has no completed payload or reported length.",
            "status_values": ["ok", "error", "unknown", "pending", "unavailable", "not_attempted"],
            "model_cases": cases, "example_snapshots": examples,
        },
        "unresolved": ["Windows kernel transfer byte counts and error translation behind the individual accessors.",
                       "A real device's thermal data, memory timing, hardware timeout, or origin of any capture.",
                       "Atomicity between the two MMIO reads. Unobserved bytes and values for unattempted calls."],
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", type=Path, help="unpacked pinned Linux ELF")
    parser.add_argument("--linux-zip", type=Path, default=ROOT / "dist/octool-linux.zip")
    parser.add_argument("--windows", type=Path, default=ROOT.parent / "octool-windows/Tool.exe")
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    args = parser.parse_args()
    if args.elf:
        elf = args.elf.read_bytes()
    else:
        with ZipFile(args.linux_zip) as archive:
            elf = archive.read("octool-linux/octool")
    report = replay({"elf": Source("elf", elf), "windows": Source("windows", args.windows.read_bytes())})
    payload = encoded(report)
    if args.output:
        args.output.write_bytes(payload)
    else:
        require(args.check.read_bytes().replace(b"\r\n", b"\n") == payload, "archived replay differs")
    print(json.dumps(report["counts"], sort_keys=True))


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Replay the Z790 Intel Controls TVB voltage-option and Vmax Stress rows on synthetic MSR I/O."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import struct


TOOLS = Path(__file__).resolve().parent
legacy = runpy.run_path(str(TOOLS / "replay-board-z790.py"))
qt_number = runpy.run_path(str(TOOLS / "replay-tr5-qt-loadline-input.py"))
dispatch = runpy.run_path(str(TOOLS / "emulate-legacy-dispatch.py"))
legacy["CODE_RANGES"][:] = [
    (0x263000, 0x264000), (0x328000, 0x32a000), (0x37f000, 0x380000),
    (0x395000, 0x396000), (0x849000, 0x84b000), (0x851000, 0x853000),
    (0x163b000, 0x163d000), (0x1660000, 0x1661000),
]
PANEL, STACK, STOP = (legacy[key] for key in ("PANEL", "STACK", "STOP"))
GET, SET, BUSY = 0x80000018, 0x80000019, 1 << 63
U32 = (1 << 32) - 1
LABELS = {17: "Disable TVB V Opt", 18: "Disable TVB Vmax Stress"}
HELPERS = {0x37fe50: 3, 0x37ff10: 4}
READ_SITES = {base + offset: (bit, purpose) for base, bit in HELPERS.items()
              for offset, purpose in ((0x5b, "poll"), (0x72, "operand"))}


def hex64(value):
    return f"0x{value:016x}"


def machine(image):
    m = legacy["Machine"](image)
    m.set("rsp", STACK - 8)
    m.qword(STACK - 8, STOP)
    m.set("rdi", PANEL)
    return m


def labels_from_constructor(image):
    m = machine(image)
    m.hook(0xd44660, lambda: None)  # QWidget construction
    m.hook(0x4cdad0, lambda: None)  # unrelated topology member
    m.hook(0x14b5e0, lambda: m.alloc(m.integer(m.reg("rsi"), 8) + 1))
    m.run(0x8497f0, 0x84a0d1)
    assert m.reg("rdi") == PANEL + 0x2b8 and m.reg("rdx") == 19
    start = m.reg("rsi")
    names = []
    for i in range(19):
        entry = start + i * 32
        addr, length = m.integer(entry, 8), m.integer(entry + 8, 8)
        names.append(bytes(m.uc.mem_read(addr, length)).decode("ascii"))
    assert names[17:19] == list(LABELS.values())
    return names


def menu_routes(image):
    fixture = dispatch["load_fixture"]()
    for fn in fixture["functions"]:
        assert image.read(fn["address"], fn["size"]) == bytes.fromhex(fn["code_hex"])
    observations = []
    for device, cores, hedt, expected in (
        (0xa700, 24, -1, "intel_ctl"), (0xa700, 32, -1, "intel_ctl"),
        (0xa700, 32, 0, "intel_ctl2"), (0xa781, 32, -1, "intel_ctl2"),
    ):
        inputs = dict(vendor=0x8086, device=device, cores=cores, hedt_bdf=hedt)
        result = dispatch["Machine"](fixture, inputs).run(dispatch["CONTROLS"])
        assert result["outcome"] == "panel-constructor-boundary" and expected + "C" in result["panel"]
        observations.append(dict(vendor="0x8086", device=hex(device), hwloc_count=cores,
                                 hedt_bdf=hedt, panel=expected))
    return observations


class CaptureEnd(Exception):
    """The synthetic boundary has no next Rdmsr observation."""


def replay(image, qt, index, edit, reads, set_accepts=(), wrapper_ok=True):
    """None in reads means a returned call that left both output pointers unchanged."""
    m = machine(image)
    ui, combo, line = (m.alloc(n) for n in (0x310, 16, 16))
    m.qword(PANEL + 0x300, ui)
    m.qword(ui + 0x188, combo)
    m.qword(ui + 0x190, line)
    writes, observed, dialogs, converted, awaited = [], [], [], [], []

    def qdata(text):
        raw = text.encode("utf-16-le")
        out = m.alloc(26 + len(raw))
        m.uc.mem_write(out, struct.pack("<iiQQ", -1, len(raw) // 2, 0, 24) + raw + bytes(2))
        return out

    def string_at(obj):
        ptr = m.integer(obj, 8)
        size = m.integer(ptr + 4, 4) * 2
        return bytes(m.uc.mem_read(ptr + m.integer(ptr + 16, 8), size)).decode("utf-16-le")

    def current_index():
        assert m.reg("rdi") == combo
        return index

    def text():
        assert m.reg("rsi") == line
        m.qword(m.reg("rdi"), qdata(edit))

    def parse_uint():
        assert m.reg("rsi") == 0 and m.reg("edx") == 10
        assert string_at(m.reg("rdi")) == edit
        value = qt.convert(edit)
        converted.append(value)
        return value

    def ascii_string():
        return qdata(image.read(m.reg("rdi"), m.reg("esi")).decode("ascii"))

    def message(kind):
        assert m.reg("rdi") == PANEL
        dialogs.append([kind, string_at(m.reg("rsi")), string_at(m.reg("rdx"))])
        return 0x400

    def write_msr():
        high, low = m.reg("edx"), m.reg("esi")
        assert m.reg("edi") == 0x150 and high in (GET, SET)
        pc = m.integer(m.reg("rsp"), 8) - 5
        if high == GET:
            assert low == 0
            accepted = None
        else:
            nth = sum(old["command"] == "SET" for old in writes)
            accepted = set_accepts[nth] if nth < len(set_accepts) else True
        writes.append(dict(pc=hex(pc), command="GET" if high == GET else "SET",
                           word=hex64(high << 32 | low), simulated_set_accepted=accepted))
        return int(wrapper_ok)

    def read_msr():
        assert m.reg("edi") == 0x150
        pc = m.integer(m.reg("rsp"), 8) - 5
        bit, purpose = READ_SITES[pc]
        if len(observed) == len(reads):
            awaited.append(dict(bit=bit, read=purpose, pc=hex(pc)))
            raise CaptureEnd
        sample = reads[len(observed)]
        low, high = m.reg("rsi"), m.reg("rdx")
        if sample is not None:
            m.uc.mem_write(low, struct.pack("<I", sample & U32))
            m.uc.mem_write(high, struct.pack("<I", sample >> 32))
        after = m.integer(high, 4) << 32 | m.integer(low, 4)
        observed.append(dict(bit=bit, read=purpose, pc=hex(pc), outputs=hex64(after)))
        return int(wrapper_ok)

    for address, callback in ((0xdc75c0, current_index), (0xddc6d0, text), (0x14317a0, parse_uint),
                              (0x142ec90, ascii_string), (0xe96ab0, lambda: None),
                              (0xd2d610, lambda: None), (0xe93cd0, lambda: None),
                              (0xe97aa0, lambda: message("warning")),
                              (0xe97a60, lambda: message("information")),
                              (0x36f720, write_msr), (0x36f7d0, read_msr)):
        m.hook(address, callback)
    try:
        m.run(0x851f80, STOP)
    except CaptureEnd:
        pass
    assert len(observed) == len(reads)
    return dict(index=index, edit=edit, input_reads=[hex64(x) if x is not None else None for x in reads],
                wrapper_ok=wrapper_ok, converted_uint=converted[0] if converted else None,
                writes=writes, reads=observed, awaiting=awaited[0] if awaited else None,
                dialog=dialogs[0] if dialogs else None)


def validate_case(result, expected_uint, expected_sets, pending=None):
    assert result["converted_uint"] == expected_uint, result
    writes = result["writes"]
    get_count = sum(w["command"] == "GET" for w in writes)
    assert get_count == len(expected_sets) + int(pending is not None)
    assert [w["command"] for w in writes] == ["GET", "SET"] * len(expected_sets) + (["GET"] if pending else [])
    assert [int(w["word"], 16) & U32 for w in writes if w["command"] == "SET"] == expected_sets
    assert (result["awaiting"] and (result["awaiting"]["bit"], result["awaiting"]["read"])) == pending
    expected_dialog = (["warning", "Error", "Nothing to Write!"] if expected_uint is None
                       else ["information", "Write", "Applied!"])
    assert result["dialog"] == (None if pending else expected_dialog)


def report_read(image, word, wrapper_ok, omit, rkl=False):
    m = machine(image)
    stream, vtable, bits_addr = m.alloc(128), m.alloc(128) + 32, m.alloc(8)
    m.set("r14", stream)
    m.set("rbx", PANEL)
    m.qword(PANEL + 0x370, vtable)
    operations, entries, rows = [], [], []

    def query():
        assert (m.reg("edi"), m.reg("esi"), m.reg("edx")) == (0x150, 0, GET)
        operations.append("GET")
        return int(wrapper_ok)

    def delay():
        assert m.reg("edi") == 1000
        operations.append("usleep(1000)")

    def read():
        assert m.reg("edi") == 0x150
        operations.append("READ")
        if omit:
            raise CaptureEnd
        if word is not None:
            m.uc.mem_write(m.reg("rsi"), struct.pack("<I", word & U32))
            m.uc.mem_write(m.reg("rdx"), struct.pack("<I", word >> 32))
        return int(wrapper_ok)

    def append(bit):
        vec = m.reg("rdi")
        entries.append(bit)
        m.qword(bits_addr, sum(b << i for i, b in enumerate(entries)))
        m.qword(vec, bits_addr)
        m.qword(vec + 0x10, bits_addr)
        m.qword(vec + 0x18, len(entries))
        m.qword(vec + 0x20, bits_addr + 8)

    def label():
        assert m.reg("rdi") == stream
        rows.append([image.read(m.reg("rsi"), m.reg("edx")).decode("ascii")])
        return stream

    def insert_bool():
        assert m.reg("rdi") == stream and m.reg("esi") in (0, 1)
        rows[-1].append(bool(m.reg("esi")))
        return stream

    for address, callback in ((0x36f720, query), (0x14c0a0, delay), (0x36f7d0, read),
                              (0x370ed0, lambda: append(m.reg("ecx"))),
                              (0x38d3e0, lambda: append(m.reg("esi"))),
                              (0x14bf50, label), (0x14ac20, insert_bool),
                              (0x22f230, lambda: stream), (0x378bd0, lambda: int(rkl))):
        m.hook(address, callback)
    try:
        m.run(0x328358, 0x3293c0 if rkl else 0x3285f7)
    except CaptureEnd:
        assert omit
    assert operations == ["GET", "usleep(1000)", "READ"]
    labels = ["Ring Downbin Disabled ", "TVB Clipping Disabled ", "TVB V Opt Disabled ",
              "TVB VMax Sress Disabled"]
    expected_bits = [bool((word or 0) & (1 << bit)) for bit in (1, 2, 3, 4)]
    assert entries == ([] if omit else [int(b) for b in expected_bits])
    assert rows == ([] if omit else [[key, b] for key, b in zip(labels[:3 if rkl else 4], expected_bits)])
    return dict(word=hex64(word) if word is not None else None, wrapper_ok=wrapper_ok,
                read_capture_missing=omit, isit_rkl_result=rkl,
                rows=rows, operations=operations)


def evidence(image):
    def window(name, address, length):
        data = image.read(address, length)
        return dict(name=name, rva=hex(address), bytes=data.hex(), sha256=hashlib.sha256(data).hexdigest())

    functions = (
        ("MainWindow::on_actionControls_triggered", 0x8ec1e0, 0x56e),
        ("intel_ctl::intel_ctl", 0x8497f0, 0x53f4),
        ("intel_ctl::on_pushButton_4_clicked", 0x851f80, 0x98c),
        ("disable_volt_opt", 0x37fe50, 0xbd), ("disable_vmax", 0x37ff10, 0xbd),
        ("Rd_Misc_Ratio", 0x395240, 0x154), ("intel_report::refresh", 0x325150, 0x5c0d),
        ("QString::toUInt", 0x14317a0, 0x6d),
    )
    return dict(
        functions=[dict(symbol=name, rva=hex(a), size=n, sha256=hashlib.sha256(image.read(a, n)).hexdigest())
                   for name, a, n in functions],
        instructions=[window(name, a, n) for name, a, n in (
            ("mainstream route calls intel_ctl", 0x8ec594, 5),
            ("UI+0x188 combo name and setter", 0x83cfc5, 0x26),
            ("UI+0x190 edit name and setter", 0x83d047, 0x26),
            ("UI+0x1a0 button name and setter", 0x83d14d, 0x26),
            ("combo and edit resolve from ui", 0x851fa3, 0x30),
            ("QString unsigned base ten conversion", 0x85201e, 0xf),
            ("constructor copies row 17 prefix", 0x849ffc, 8),
            ("constructor copies row 18 prefix", 0x84a075, 8),
            ("ordered array builds 19 initial strings", 0x84a0cc, 10),
            ("ordered row append", 0x84c1f3, 0x15),
            ("dispatch indexed jump", 0x852063, 0x1a),
            ("jump-table entry 17 and 18", 0x16609b0 + 4 * 17, 8),
            ("row 17 true also enters Vmax", 0x852470, 0x1d),
            ("row 17 false also enters Vmax", 0x852816, 12),
            ("row 18 changes only Vmax", 0x852590, 0x10),
            ("volt-opt poll, second read and bit", 0x37feab, 0x2a),
            ("Vmax poll, second read and bit", 0x37ff6b, 0x2a),
            ("Vmax SET wrapper call", 0x37ffaa, 5),
            ("unconditional information message", 0x8522c3, 5),
            ("empty-input warning", 0x8521ab, 5),
            ("independent report GET, delay and one read", 0x395279, 0x21),
            ("independent report calls Rd_Misc_Ratio", 0x328363, 5),
            ("report gates on object flags and isit_rkl", 0x328547, 0x27),
            ("fourth report row label", 0x32857f, 7),
            ("fourth report row index", 0x3285b4, 5),
            ("fourth report row ostream boolean", 0x3285e1, 0x16),
        )],
    )


def verify(path):
    image = legacy["Image"](path)
    qt = qt_number["OriginalQt"](path)
    names = labels_from_constructor(image)
    routes = menu_routes(image)
    for address, obj in ((0x83cfd1, "domain_2"), (0x83d053, "lineEdit_2"), (0x83d159, "pushButton_4")):
        target = address + 7 + struct.unpack("<i", image.read(address + 3, 4))[0]
        assert image.read(target, len(obj) + 1) == obj.encode("ascii") + b"\0"
    cases = []
    def case(name, index, edit, reads, value, sets, *, accepts=(), ok=True, pending=None):
        result = replay(image, qt, index, edit, reads, accepts, ok)
        validate_case(result, value, sets, pending)
        cases.append(dict(case=name, **result))

    operand = 0x50a65a5a
    for index in LABELS:
        for text, value in (("", None), ("0", 0), ("2", 2), ("+01", 1), ("  ", 0),
                            ("-1", 0), ("1x", 0), ("\u22121", 0), ("\u00a01\u3000", 1),
                            ("4294967295", U32), ("4294967296", 0)):
            bits = [3, 4] if index == 17 else [4]
            words = [operand ^ (1 << (pos + 25)) for pos in range(len(bits))]
            sets = [(word | (1 << bit)) if value else (word & ~(1 << bit)) for bit, word in zip(bits, words)]
            reads = [item for pos, word in enumerate(words) for item in (0x1234 + pos, word)]
            case("text conversion", index, text, reads if text else [], value, sets if text else [])

    # The ignored high word on the extra read may itself be busy or contain a failure.
    for idx in (17, 18):
        bits = [3, 4] if idx == 17 else [4]
        for big in (0, BUSY, 0xfe << 32, BUSY | (0xfe << 32)):
            for value in (0, 1):
                words = [0xc0001238, 0x30ee0050][:len(bits)]
                reads = [item for pos, word in enumerate(words)
                         for item in (BUSY | pos, (0x42 << 32) | (word ^ U32), big | word)]
                sets = [(word & ~(1 << bit)) | (value << bit) for word, bit in zip(words, bits)]
                case("independent operand after busy and completion error", idx, str(value), reads, value, sets,
                     ok=False, accepts=(False, True))

    before = [0xc001, 0xcd3210]
    for prefix in ([], [None], [BUSY | 0x77, None]):
        case("await first ready reply", 17, "1", prefix, 1, [], pending=(3, "poll"))
        case("await Vmax ready reply", 18, "0", prefix, 0, [], pending=(4, "poll"))
        case("earlier SET survives missing Vmax poll", 17, "1", before + prefix, 1, [0xcd3218], pending=(4, "poll"))
    for index, bit in ((17, 3), (18, 4)):
        case("ready observed, independent operand absent", index, "1", [0x7777], 1, [], pending=(bit, "operand"))
        case("returned Rdmsr left ready operand untouched", index, "0",
             ([0xab51, None] if index == 18 else [0xab51, None, 0xaa51, None]), 0,
             [0xab41] if index == 18 else [0xab51, 0xaa41], ok=False)
    case("earlier SET survives missing second operand", 17, "1", before + [0xc003], 1, [0xcd3218],
         pending=(4, "operand"))
    for accepts in ((False, False), (False, True), (True, False), (True, True)):
        case("separate simulated SET acceptance", 17, "1", [9, 0x1000, 8, 0x2000], 1, [0x1008, 0x2010],
             accepts=accepts, ok=False)
    for bit in range(32):
        value = 1 << bit
        for setting in (0, 1):
            case("single source bit independent of adjacent bits", 17, str(setting),
                 [0, value, 0, value ^ U32], setting,
                 [(value & ~8) | (setting << 3), ((value ^ U32) & ~16) | (setting << 4)])

    report_cases = [report_read(image, (mask << 1) | high, ok, False)
                    for mask in range(16)
                    for high, ok in ((0, True), (BUSY | (0x8f << 32), False))]
    report_cases.append(report_read(image, 0x1e, True, False, rkl=True))
    report_cases.extend(report_read(image, None, False, omit) for omit in (True, False))
    # legacy_quirk identifiers distinguish the Write slot's behavior from the separate report.
    quirks = {
        "z790_tvb_voltage_opt_also_writes_vmax": {
            "sites": ["0x85247e", "0x852488", "0x852818", "0x85259b"],
            "witness": "Both boolean choices on option 17 first submit a bit 3 edit and then a separate bit 4 edit."},
        "z790_tvb_second_read_overrides_ready_word": {
            "sites": ["0x37feab", "0x37fec2", "0x37ff6b", "0x37ff82"],
            "witness": "Operand reads after a ready response may change the entire word, even if busy/error returns."},
        "z790_tvb_rejected_set_still_reports_applied": {
            "sites": ["0x37feea", "0x37ffaa", "0x8522c3"],
            "witness": "Reject either or both SET writes. After the setters return, Write still displays Applied!."},
        "z790_tvb_invalid_text_clears_disable_bits": {
            "sites": ["0x851ffd", "0x852028", "0x852470", "0x852590"],
            "witness": "Nonempty '1x' and out-of-range decimal '4294967296' return zero and clear disable bits."},
        "z790_tvb_report_formats_unconfirmed_word": {
            "sites": ["0x395295", "0x3952c6", "0x328542", "0x3285f2"],
            "witness": "One busy/error response still formats bits 1..4. A returned call leaving both outputs "
                       "untouched formats four false values. A missing observation supplies no known rows."},
        "z790_tvb_report_vmax_sress_label": {
            "sites": ["0x32857f", "0x3285a8"],
            "witness": "The separate report's Vmax label spells Stress as Sress."},
    }
    return dict(
        schema=1, platform="Z790", track="B", module="OCPak_1506/octool-linux/octool",
        source_sha256=legacy["ELF_SHA"], image_base="0x0", hardware_accessed=False,
        method="Original ELF menu route, constructor option vector, complete mainstream Write slot, independent "
               "original Qt unsigned parser and both native setters. Widgets, C++ allocation and MSR wrappers "
               "are synthetic. A returned wrapper may leave both output pointers unchanged. A missing captured "
               "call stops the observation before the wrapper returns. Configuration acceptance is a simulated "
               "input; physical Vmax behavior on B7 is unverified.",
        menu_routes=routes, constructor_options=names,
        control_widgets={"combo": "domain_2", "edit": "lineEdit_2", "apply": "pushButton_4"},
        legacy_quirk=list(quirks), quirk_evidence=quirks,
        independent_report_scope="Optional separate Intel report sample. Rd_Misc_Ratio does one GET, a single 1000 "
                    "us delay and one read. The original report stream formats even a busy/error response. Its fourth "
                    "label literally says 'TVB VMax Sress Disabled'. No call from the Write dialog to this report.",
        case_counts=dict(menu_routes=len(routes), constructor=1, panel_writes=len(cases),
                         independent_report=len(report_cases), total=len(routes) + 1 + len(cases) + len(report_cases)),
        **evidence(image), cases=cases, independent_report_cases=report_cases,
        r6="Trace the adjacent original OCMB Max Per Core Ratio row from its second editor through selection "
           "of the per-core override and compare separate ratio readbacks.",
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", type=Path)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--check", type=Path)
    args = parser.parse_args()
    report = verify(args.elf)
    raw = (json.dumps(report, indent=2) + "\n").encode("utf-8")
    if args.check and args.check.read_bytes() != raw:
        raise ValueError("Z790 TVB original-instruction replay differs from its evidence")
    if args.output:
        args.output.write_bytes(raw)
    print(f"{report['case_counts']['total']} original Z790 TVB menu, constructor, Write and report replays passed")


if __name__ == "__main__":
    main()

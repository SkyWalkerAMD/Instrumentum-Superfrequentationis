#!/usr/bin/env python3
"""Replay OCTool 1506 W790 refresh against memory-backed EC and Qt callbacks."""
import argparse
import hashlib
import json
import math
from pathlib import Path
import struct

from unicorn import Uc, UC_ARCH_X86, UC_HOOK_CODE, UC_MODE_64
from unicorn import x86_const as x86


ELF_SHA = "44598dc8177050599afcc46f6355504161f942330d7917d1aaa010d864aaff10"
PE_SHA = "04a6a6043b9b653737a3e7030ded0cd3f67289575f6959ef8096b0b1a2a1c609"
QT_SHA = "3b2129169999b948ca6ef1931410c235ac2aece3088ff9fc486145dcf772dd46"
REFRESH, FD0, FD1 = 0xa2c390, 0x3a51e0, 0x3a52b0
EC_READ, EC_WRITE = 0x3a4180, 0x3a4770
QT_INT, QT_DOUBLE, LABEL_TEXT, EDIT_TEXT = 0x1431cd0, 0x1431e90, 0xdd6610, 0xddc840
VRM = (0x3c8170, 0x3c84b0, 0x3c7fd0, 0x3c8310, 0x3b9440, 0x3b73f0,
       0x3b7490, 0x3b84d0, 0x3b8570, 0x3b75d0, 0x3b7620, 0x3b86c0, 0x3b8710)
RAILS = (("PCH_V082", "label_13", 0x200, 820), ("PCH_V105", "label_14", 0x218, 1050),
         ("VNN Main", "label_16", 0x230, 1020))
PE_REFRESH, PE_AFTER_RAILS, PE_EC_READ = 0x140d5b990, 0x140d5ba2b, 0x14028db10
STACK, PANEL, UI, WIDGETS, QDATA, TLS, STOP = range(0x60000000, 0x60007000, 0x1000)


def require(condition, message):
    if not condition:
        raise ValueError(message)


def u64(number):
    return struct.pack("<Q", number)


def check_widget_strings(image):
    # Each address identifies a RIP-relative LEA used by setupUi or retranslateUi.
    for pc, expected in ((0xa2a7eb, "label_13"), (0xa2a9ba, "label_14"), (0xa2ab89, "label_16"),
                         (0xa27cb0, "PCH_V082"), (0xa27d4d, "PCH_V105"), (0xa27dea, "VNN Main"),
                         (0xa2a6b7, "d1_5"), (0xa2a750, "d1_6"),
                         (0xa27c18, "CLK0"), (0xa27c67, "CLK1")):
        instruction = image.read(pc, 7)
        require(instruction[1] == 0x8d and (instruction[2] & 0xc7) == 5,
                f"expected a RIP-relative LEA at {pc:#x}")
        target = pc + 7 + struct.unpack_from("<i", instruction, 3)[0]
        require(image.read(target, len(expected) + 1) == expected.encode("ascii") + b"\0",
                f"unexpected widget string at {target:#x}")


class Image:
    """Only hand verified file-backed ranges to the emulator."""
    def __init__(self, path, expected):
        self.data = path.read_bytes()
        require(hashlib.sha256(self.data).hexdigest() == expected, "source SHA-256 mismatch")
        self.segments = []
        if expected == ELF_SHA:
            phoff = struct.unpack_from("<Q", self.data, 32)[0]
            stride, count = struct.unpack_from("<HH", self.data, 54)
            for i in range(count):
                kind, _, offset, va, _, size, _, _ = struct.unpack_from(
                    "<IIQQQQQQ", self.data, phoff + i * stride)
                if kind == 1:
                    self.segments.append((va, size, offset))
        else:
            import pefile
            pe = pefile.PE(data=self.data, fast_load=True)
            for section in pe.sections:
                self.segments.append((pe.OPTIONAL_HEADER.ImageBase + section.VirtualAddress,
                                      section.SizeOfRawData, section.PointerToRawData))
            pe.close()

    def read(self, address, size):
        for start, length, offset in self.segments:
            if start <= address and address + size <= start + length:
                pos = offset + address - start
                return self.data[pos:pos + size]
        raise ValueError(f"no file-backed range for {address:#x}")


class Replay:
    def __init__(self):
        self.cpu = Uc(UC_ARCH_X86, UC_MODE_64)
        self.pages = set()
        self.put(STACK, bytes(0x7000))
        self.cpu.mem_write(QDATA, struct.pack("<i", -1))  # static simulated Qt string
        self.cpu.reg_write(x86.UC_X86_REG_FS_BASE, TLS)

    def put(self, address, data):
        for page in range(address & ~4095, (address + len(data) + 4095) & ~4095, 4096):
            if page not in self.pages:
                self.cpu.mem_map(page, 4096)
                self.pages.add(page)
        self.cpu.mem_write(address, data)

    def hook(self, address, callback):
        self.put(address, b"\xc3")
        self.cpu.hook_add(UC_HOOK_CODE, callback, begin=address, end=address)

    def run(self, start, end=STOP):
        self.cpu.reg_write(x86.UC_X86_REG_RSP, STACK + 0xfc8)
        self.cpu.mem_write(STACK + 0xfc8, u64(STOP))
        self.cpu.reg_write(x86.UC_X86_REG_FPCW, 0x037f)
        self.cpu.emu_start(start, end, count=3000)
        require(self.cpu.reg_read(x86.UC_X86_REG_RIP) == end, "did not reach expected return")


def check_elf_refresh(image):
    machine = Replay()
    cpu = machine.cpu
    for address, size in ((REFRESH, 0x949), (FD0, 0xc8), (FD1, 0xc8),
                          (0x16239c4, 4), (0x1622478, 4)):
        machine.put(address, image.read(address, size))
    cpu.mem_write(PANEL + 0x48, u64(UI))
    for offset in range(0, 0x250, 8):
        cpu.mem_write(UI + offset, u64(WIDGETS + offset))
    for address in VRM:
        machine.put(address, bytes.fromhex("31c0c3"))
    events, fields, formatted, raw = [], {}, {}, {}

    def ec_request(uc, address, _size, _data):
        device = uc.reg_read(x86.UC_X86_REG_DIL)
        register = uc.reg_read(x86.UC_X86_REG_SIL)
        if address == EC_WRITE:
            events.append(("write", device, register, uc.reg_read(x86.UC_X86_REG_DL)))
        else:
            events.append(("read", device, register))
            uc.reg_write(x86.UC_X86_REG_EAX, raw[device, register])

    def qt_number(uc, address, _size, _data):
        result = uc.reg_read(x86.UC_X86_REG_RDI)
        arg = uc.reg_read(x86.UC_X86_REG_ESI)
        if address == QT_INT:
            require(uc.reg_read(x86.UC_X86_REG_EDX) == 10, "unexpected integer base")
            formatted[result] = struct.unpack("<i", struct.pack("<I", arg))[0]
        else:
            require((arg, uc.reg_read(x86.UC_X86_REG_EDX)) == (ord("g"), 6),
                    "unexpected double format or precision")
            bits = uc.reg_read(x86.UC_X86_REG_XMM0) & ((1 << 64) - 1)
            formatted[result] = struct.unpack("<d", u64(bits))[0]
        uc.mem_write(result, u64(QDATA))

    def qt_text(uc, _address, _size, _data):
        widget = uc.reg_read(x86.UC_X86_REG_RDI) - WIDGETS
        fields[widget] = formatted[uc.reg_read(x86.UC_X86_REG_RSI)]

    for address in (EC_WRITE, EC_READ):
        machine.hook(address, ec_request)
    for address in (QT_INT, QT_DOUBLE):
        machine.hook(address, qt_number)
    for address in (EDIT_TEXT, LABEL_TEXT):
        machine.hook(address, qt_text)
    expected_events = [("read", 0x22, register) for register in (1, 2, 3)]
    for tail in (0xf0, 0xe0):
        expected_events.append(("write", 0xd2, 0xfd, 1))
        expected_events += [("read", 0xd2, register) for register in (0xe7, 0xe6, 0xe5, 0xe4, tail)]

    def run(rails, word, fd1, fd0):
        for register, value in enumerate(rails, 1):
            raw[0x22, register] = value
        for register, value in enumerate(word.to_bytes(4, "little"), 0xe4):
            raw[0xd2, register] = value
        raw[0xd2, 0xf0], raw[0xd2, 0xe0] = fd1, fd0
        events.clear()
        fields.clear()
        cpu.reg_write(x86.UC_X86_REG_RDI, PANEL)
        machine.run(REFRESH)
        require(events == expected_events, "EC request order differs from the original")
        return [fields[r[2]] for r in RAILS], [fields[0x1f0], fields[0x1f8]]

    cases = []
    for index in range(256):
        # Different permutations expose field aliasing and cover all 256 bytes in each slot.
        rails = (index, (index + 0x80) & 255, (255 - index) & 255)
        actual, _ = run(rails, 0, 100, 80)
        require(actual == expected_rails(rails), f"ELF display mismatch for {rails}")
    for rails in ((1, 0x81, 0x80), (0x7f, 0x80, 0xff), (0xff, 0, 1)):
        actual, _ = run(rails, 0, 100, 80)
        require(actual == expected_rails(rails), "ELF representative row mismatch")
        cases.append({"bytes": list(rails), "widgets_decimal": actual})
    clocks = []
    for word, fd1, fd0 in ((0, 100, 80), (0x08000000, 99, 100),
                           (0x12345678, 7, 129), (0xffffffff, 0, 255), (0, 0, 1)):
        _, actual = run((0, 0, 0), word, fd1, fd0)
        for result, tail in zip(actual, (fd1, fd0)):
            divisor = (word + (tail << 28))
            expected = (10000 << 28) / divisor if divisor else math.inf
            require(result == expected, f"clock replay mismatch for {word:#x} and {tail}")
        clocks.append({"e7_e6_e5_e4": f"{word:08x}", "f0_e0": [fd1, fd0],
                       "qt_g6_inputs": [value if math.isfinite(value) else "+infinity" for value in actual]})
    return cases, clocks


def expected_rails(raw):
    return [row[3] + 10 * ((value & 127) if value < 128 else -(value & 127))
            for row, value in zip(RAILS, raw)]


def check_pe_refresh(image):
    machine = Replay()
    machine.put(PE_REFRESH, image.read(PE_REFRESH, PE_AFTER_RAILS - PE_REFRESH))
    registers = []
    values = ()

    def read(uc, _pc, _size, _data):
        device, register = uc.reg_read(x86.UC_X86_REG_CL), uc.reg_read(x86.UC_X86_REG_DL)
        registers.append((device, register))
        uc.reg_write(x86.UC_X86_REG_EAX, values[register - 1])

    machine.hook(PE_EC_READ, read)
    for index in range(256):
        values = (index, (index + 0x80) & 255, 255 - index)
        registers.clear()
        machine.cpu.reg_write(x86.UC_X86_REG_RCX, PANEL)
        machine.run(PE_REFRESH, PE_AFTER_RAILS)
        require(registers == [(0x22, 1), (0x22, 2), (0x22, 3)], "PE EC request mismatch")
        frame = machine.cpu.reg_read(x86.UC_X86_REG_RBP)
        actual = struct.unpack("<3i", machine.cpu.mem_read(frame - 0x28, 12))
        require(list(actual) == expected_rails(values), "Windows prefix disagrees with Linux display")


def make_rea_view(image):
    """Keep three original text pages at their original VAs for static REA/Ghidra analysis."""
    import pefile
    pe = pefile.PE(data=image.data, fast_load=True)
    base = pe.OPTIONAL_HEADER.ImageBase
    pages = ((b".ec", 0x28d000), (b".refresh", 0xd5b000), (b".metacall", 0xda2000))
    require(pe.OPTIONAL_HEADER.FileAlignment == 0x200 and
            pe.OPTIONAL_HEADER.SectionAlignment == 0x1000, "unexpected PE alignment")
    header_size, page_size = 0x400, 0x1000
    coff = pe.DOS_HEADER.e_lfanew + 4
    opthdr = coff + 20
    table = opthdr + pe.FILE_HEADER.SizeOfOptionalHeader
    require(table + 40 * len(pages) <= header_size, "PE view headers overflow")
    view = bytearray(header_size)
    view[:table] = image.data[:table]
    struct.pack_into("<H", view, coff + 2, len(pages))
    struct.pack_into("<III", view, opthdr + 4, len(pages) * page_size, 0, 0)
    struct.pack_into("<II", view, opthdr + 16, 0xda2770, pages[0][1])
    struct.pack_into("<III", view, opthdr + 56, pages[-1][1] + page_size, header_size, 0)
    view[opthdr + 112:table] = bytes(table - opthdr - 112)  # imports and other original directories omitted
    for i, (name, rva) in enumerate(pages):
        chunk = image.read(base + rva, page_size)
        struct.pack_into("<8sIIIIIIHHI", view, table + 40 * i, name, page_size, rva,
                         page_size, len(view), 0, 0, 0, 0, 0x60000020)
        view.extend(chunk)
    parsed = pefile.PE(data=bytes(view), fast_load=True)
    for _, rva in pages:
        require(parsed.get_data(rva, page_size) == image.read(base + rva, page_size),
                "derived section differs from the hash-pinned original page")
    require(parsed.OPTIONAL_HEADER.ImageBase == base, "relocated PE view")
    parsed.close()
    pe.close()
    return bytes(view)


def read_rea_evidence(directory, view):
    """Reduce saved REA responses to evidence tied to this exact original-byte view."""
    def response(label):
        obj = json.loads((directory / (label + ".json")).read_text(encoding="utf-8"))
        require(not obj.get("isError"), f"REA failed at {label}")
        return obj["structuredContent"]

    digest = hashlib.sha256(view).hexdigest()
    active = response("active")["result"]
    require(active["open"] and active["sha256"] == digest and response("open")["result"]["sha256"] == digest,
            "REA used a different target")
    selected = {
        "metacall": (0x140da2770, 0x140da2774, 0x140da2777, 0x140da27b1),
        "refresh": (0x140d5b9af, 0x140d5b9b9, 0x140d5b9bf, 0x140d5b9c2, 0x140d5b9c7,
                    0x140d5b9cb, 0x140d5b9dc, 0x140d5b9f5, 0x140d5ba04, 0x140d5ba23),
        "read": (0x14028db65, 0x14028db8f, 0x14028dbb0, 0x14028dbd5),
    }
    procedures = []
    for label, addresses in selected.items():
        result = response(label)
        normalized = result["normalized_result"]
        procedure = normalized["procedure"]
        lines = normalized["instructions"]
        selected_rows = [line for line in lines if int(line.split(":", 1)[0], 16) in addresses]
        require(len(selected_rows) == len(addresses), "incomplete REA instruction evidence")
        procedures.append({"role": label, "entry": procedure["address"], "bytes": procedure["body"]["total_bytes"],
                           "instruction_count": len(lines), "evidence_id": result["evidence_id"],
                           "selected_instructions": selected_rows})
    version = json.loads((directory / "initialize.json").read_text(encoding="utf-8"))["serverInfo"]
    return {"server": version, "provider": response("refresh")["provider"], "tool": "read_function_instructions",
            "source": "Tool.exe", "sha256": PE_SHA, "view_sha256": digest, "view_bytes": len(view),
            "view": "Three complete 4096-byte pages at RVAs 0x28d000, 0xd5b000 and 0xda2000. The PE view preserves the original bytes and image base. Other sections and imports are omitted.",
            "reproduce": "Generate --rea-view with --windows, seed the three entry VAs below as functions, open_binary with Ghidra, verify the view SHA-256 with binary_session and query each entry using read_function_instructions.",
            "procedures": procedures}


def check_polling(image):
    machine = Replay()
    machine.put(EC_READ, image.read(EC_READ, 0xcf))
    status, commands, sleeps = [], [], []
    data_reads = []

    def ec_ram(uc, pc, _size, _data):
        register = uc.reg_read(x86.UC_X86_REG_SIL)
        require(uc.reg_read(x86.UC_X86_REG_DL) == 0, "unexpected EC RAM bank")
        if pc == 0x4b2950:
            commands.append((register, uc.reg_read(x86.UC_X86_REG_CL)))
        elif register == 1:
            uc.reg_write(x86.UC_X86_REG_EAX, status.pop(0))
        else:
            require(register == 4, "unexpected EC RAM read")
            data_reads.append(register)
            uc.reg_write(x86.UC_X86_REG_EAX, 0xff)

    for pc in (0x4b2950, 0x4b2920):
        machine.hook(pc, ec_ram)
    machine.hook(0x14c0a0, lambda uc, *_: sleeps.append(uc.reg_read(x86.UC_X86_REG_EDI)))
    rows = []
    for label, stream, ncommands, ndelays in (
        ("immediate", [0x80], 1, 0), ("delayed", [0, 0x80], 1, 1),
        ("ready_at_index_50_reissues_request", [0] * 50 + [0x80, 0x80], 2, 50),
        ("ready_at_index_51", [0] * 51 + [0x80], 1, 51),
        ("no_ready_52_polls_still_reads_data", [0] * 52, 1, 51),
    ):
        status[:] = stream
        commands.clear()
        data_reads.clear()
        sleeps.clear()
        machine.cpu.reg_write(x86.UC_X86_REG_EDI, 0x22)
        machine.cpu.reg_write(x86.UC_X86_REG_ESI, 3)
        machine.run(EC_READ)
        result = machine.cpu.reg_read(x86.UC_X86_REG_AL)
        require(not status and data_reads == [4] and result == 0xff, "EC completion/result mismatch")
        require(commands == [(2, 0x22), (3, 3), (0, 7)] * ncommands, "EC setup mismatch")
        require(sleeps == [100] * ndelays, "EC wait count mismatch")
        rows.append({"case": label, "polls": len(stream), "request_attempts": ncommands,
                     "delays": ndelays, "returned_data_byte": result})
    return rows


def check_qt_text(path, clocks):
    """Format only the already captured doubles in the packaged 64-bit Qt5Core."""
    import ctypes
    import os
    require(os.name == "nt" and struct.calcsize("P") == 8, "--qt-core needs 64-bit Windows")
    require(hashlib.sha256(path.read_bytes()).hexdigest() == QT_SHA, "Qt5Core SHA-256 mismatch")
    path = path.resolve()
    with os.add_dll_directory(str(path.parent)):
        qt = ctypes.WinDLL(str(path))
    number = getattr(qt, "?number@QString@@SA?AV1@NDH@Z")
    number.argtypes = (ctypes.POINTER(ctypes.c_void_p), ctypes.c_double, ctypes.c_char, ctypes.c_int)
    number.restype = ctypes.c_void_p
    release = getattr(qt, "?deallocate@QArrayData@@SAXPEAU1@_K1@Z")
    release.argtypes = (ctypes.c_void_p, ctypes.c_size_t, ctypes.c_size_t)
    release.restype = None
    rows = []
    for case in clocks:
        pair = []
        for observed in case["qt_g6_inputs"]:
            data = ctypes.c_void_p()
            number(ctypes.byref(data), math.inf if observed == "+infinity" else observed, b"g", 6)
            require(data.value, "empty QString data pointer")
            try:
                length = ctypes.c_int.from_address(data.value + 4).value
                offset = ctypes.c_ssize_t.from_address(data.value + 16).value
                require(0 <= length <= 64 and 0 < offset <= 128, "unexpected Qt5 QString layout")
                pair.append(ctypes.string_at(data.value + offset, length * 2).decode("utf-16le"))
            finally:
                refcount = ctypes.c_int.from_address(data.value).value
                require(refcount in (-1, 1), "unexpected Qt5 QString ownership")
                if refcount == 1:
                    release(data, 2, 8)
        rows.append(pair)
    expected = [["100", "125"], ["100.503", "99.5025"], ["1228.84", "76.8416"],
                ["625", "36.9004"], ["inf", "10000"]]
    require(rows == expected, "packaged Qt 6-significant-digit rendering changed")
    return {"module": "Qt5Core.dll", "sha256": QT_SHA, "export_rva": "0xaed40",
            "function": "QString::number(double, char, int)", "fd1_fd0_rendered": rows}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", required=True, type=Path)
    parser.add_argument("--windows", type=Path, help="also replay the equivalent Tool.exe prefix")
    parser.add_argument("--rea-view", type=Path, help="write a derived three-page static PE from --windows")
    parser.add_argument("--rea-reports", type=Path, help="also summarize the REA responses for that view")
    parser.add_argument("--qt-core", type=Path, help="on Windows, also check the bundled Qt5Core formatter")
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    if (args.rea_view or args.rea_reports) and not args.windows:
        parser.error("the REA view and reports require --windows")
    image = Image(args.elf, ELF_SHA)
    check_widget_strings(image)
    examples, clocks = check_elf_refresh(image)
    report = {
        "module": "OCPak_1506/octool-linux/octool",
        "sha256": ELF_SHA,
        "platform_gate": "Existing W790 non-AMD, non-GNR motherboard menu route.",
        "qt_metacall": "0xa7c570 method 0 -> w790_mb::refresh at 0xa2c390",
        "rail_calls": ["0xa2c3c4", "0xa2c3ef", "0xa2c41a"],
        "source": "Rd_ECSMB_Byte at 0x3a4180, device 0x22 and register 1, 2, 3 in order",
        "decode": "The low byte holds a sign-magnitude offset. The Qt label displays the field baseline plus 10 per signed step as a decimal integer.",
        "fields": [
            {"caption": name, "object": obj, "ui_offset": hex(offset), "baseline": base,
             "translate_string": translate, "setup_object_name": setup, "label_set_text": display}
            for (name, obj, offset, base), translate, setup, display in zip(
                RAILS, ("0xa27cb0", "0xa27d4d", "0xa27dea"), ("0xa2a7eb", "0xa2a9ba", "0xa2ab89"),
                ("0xa2c96f", "0xa2c9b9", "0xa2ca03"))
        ],
        "exhaustive_distinct_inputs_per_rail": 256,
        "representative_rail_cases": examples,
        "clock_helpers": {"fd1": "0x3a52b0 -> ui+0x1f0 d1_5 (CLK1 row)",
                          "fd0": "0x3a51e0 -> ui+0x1f8 d1_6 (CLK0 row)",
                          "scale": "0x16239c4", "numerator": "0x1622478",
                          "format_calls": ["0xa2c502", "0xa2c559"],
                          "format": "QString::number(double, 'g', 6), QLineEdit::setText",
                          "scope": "The replay observes input to Qt and setText widget routing. Qt conversion is intercepted."},
        "clock_cases": clocks,
        "ec_ram_poll_cases": check_polling(image),
        "scope": "Original native instructions in Unicorn with synthetic EC RAM/SMBus, other VRM accessors and Qt callbacks. Physical effects and units require board measurements.",
        "next": "vrm152c::rd_ll (0x3b73f0), refresh call 0xa2c47c to ui+0xb8 and decimal QLabel::setText at 0xa2c71f. Missing independent stop/start, page selection and command 0x28 word replies for recognized and unrecognized encodings.",
    }
    if args.windows:
        pe = Image(args.windows, PE_SHA)
        check_pe_refresh(pe)
        report["windows"] = {
            "module": "Tool.exe", "sha256": PE_SHA,
            "image_base": "0x140000000", "method0_metacall_rva": "0xda2770",
            "refresh_rva": "0xd5b990", "end_of_replayed_prefix_rva_exclusive": "0xd5ba2b",
            "read_helper_rva": "0x28db10", "exhaustive_distinct_inputs_per_rail": 256,
            "extent": "Three SMBus replies and three signed integer stack results. The ELF replay observes the Qt display calls."}
        if args.rea_view or args.rea_reports:
            view = make_rea_view(pe)
            if args.rea_view:
                args.rea_view.write_bytes(view)
            if args.rea_reports:
                report["rea_static"] = read_rea_evidence(args.rea_reports, view)
    if args.qt_core:
        report["qt_native_format"] = check_qt_text(args.qt_core, clocks)
    output = json.dumps(report, indent=2, allow_nan=False) + "\n"
    if args.output:
        args.output.write_text(output, encoding="utf-8", newline="\n")
    else:
        print(output, end="")


if __name__ == "__main__":
    main()

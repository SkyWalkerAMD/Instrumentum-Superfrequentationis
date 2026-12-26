#!/usr/bin/env python3
"""Replay the W790 VCore LL and FIVRA LL readbacks from the original 1506 application."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import struct

from unicorn import x86_const as x86


base = runpy.run_path(str(Path(__file__).with_name("replay-board-w790.py")))
Image, Replay, require, u64 = (base[key] for key in ("Image", "Replay", "require", "u64"))
ELF_SHA, PE_SHA = base["ELF_SHA"], base["PE_SHA"]
LL, LL2 = 0x3b73f0, 0x3b7490
WIN_LL, WIN_LL2 = 0x140438410, 0x140436cf0
STOP_EC, START_EC, WRITE_BYTE, READ_WORD = 0x3b71d0, 0x3b7220, 0x3a4770, 0x3a4250
EC_RAM_WRITE, EC_RAM_READ, COMBINE = 0x4b2950, 0x4b2920, 0x4b15c0
THRESHOLDS = (
    (0xc88b, 0xc86b, 0xc85d, 0xc84c, 0xc83f, 0xc829, 0xc814),
    (0xc87f, 0xc858, 0xc849, 0xc83a, 0xc82a, 0xc81b, 0xc80c),
)


def windows_view(pe):
    """One PE section retains all three original pages containing the two Windows readers."""
    import pefile
    src = pefile.PE(data=pe.data, fast_load=True)
    image_base = src.OPTIONAL_HEADER.ImageBase
    require(image_base == 0x140000000 and src.OPTIONAL_HEADER.FileAlignment == 512,
            "unexpected Tool.exe image layout")
    coff = src.DOS_HEADER.e_lfanew + 4
    opt = coff + 20
    section = opt + src.FILE_HEADER.SizeOfOptionalHeader
    header = bytearray(0x400)
    header[:section] = pe.data[:section]
    rva, size = 0x436000, 0x3000
    struct.pack_into("<H", header, coff + 2, 1)
    struct.pack_into("<III", header, opt + 4, size, 0, 0)
    struct.pack_into("<II", header, opt + 16, WIN_LL - image_base, rva)
    struct.pack_into("<III", header, opt + 56, rva + size, len(header), 0)
    header[opt + 112:section] = bytes(section - opt - 112)
    struct.pack_into("<8sIIIIIIHHI", header, section, b".text", size, rva, size,
                     len(header), 0, 0, 0, 0, 0x60000020)
    code = pe.read(image_base + rva, size)
    view = bytes(header) + code
    check = pefile.PE(data=view, fast_load=True)
    require(check.OPTIONAL_HEADER.ImageBase == image_base and check.get_data(rva, size) == code,
            "Windows analysis section changed address or bytes")
    check.close()
    src.close()
    return view


def exhaustive(image, windows):
    machine = Replay()
    if windows:
        ranges = ((0x14043846d, 0x1404384e3), (0x140436d4d, 0x140436dc3))
        result_register = x86.UC_X86_REG_EBX
    else:
        ranges = ((0x3b7424, 0x3b7475), (0x3b74c4, 0x3b7515))
        result_register = x86.UC_X86_REG_R12D
    fields = []
    for (start, end), thresholds in zip(ranges, THRESHOLDS):
        machine.put(start, image.read(start, end - start))
        levels = bytearray()
        for raw in range(65536):
            machine.cpu.reg_write(x86.UC_X86_REG_EAX, raw)
            # The ELF readers initialize R12D to 1 in the prologue. PE initializes
            # the result in each branch, so all successful PE paths overwrite this sentinel.
            machine.cpu.reg_write(result_register, 0xf1 if windows else 1)
            machine.cpu.emu_start(start, end, count=40)
            require(machine.cpu.reg_read(x86.UC_X86_REG_RIP) == end, "classifier missed its return path")
            level = machine.cpu.reg_read(result_register)
            require(level == 1 + sum(raw <= threshold for threshold in thresholds),
                    f"unexpected class for {start:#x}, {raw:#06x}")
            levels.append(level)
        fields.append({"from": hex(start), "until_exclusive": hex(end),
                       "results_per_level": [levels.count(level) for level in range(1, 9)],
                       "outputs_ascending_u16_sha256": hashlib.sha256(levels).hexdigest()})
    return fields


def panel_case(image, words, missing_ready=None):
    """Execute the whole refresh and both readbacks down to EC RAM, with separate word replies."""
    machine = Replay()
    cpu = machine.cpu
    panel, ui, widgets = base["PANEL"], base["UI"], base["WIDGETS"]
    controller = panel + 0x500
    cpu.mem_write(panel + 0x48, u64(ui))
    cpu.mem_write(panel + 0x30, u64(controller))
    for offset in range(0, 0x250, 8):
        cpu.mem_write(ui + offset, u64(widgets + offset))
    for address, size in (
        (base["REFRESH"], 0x949), (LL, 0x98), (LL2, 0x98), (STOP_EC, 0x40), (START_EC, 0x43),
        (WRITE_BYTE, 0x189), (READ_WORD, 0xfe), (COMBINE, 0x10), (0x3b6da0, 0x13),
    ):
        machine.put(address, image.read(address, size))
    cpu.reg_write(x86.UC_X86_REG_RSP, base["STACK"] + 0xfc8)
    cpu.reg_write(x86.UC_X86_REG_RDI, controller)
    cpu.emu_start(0x3b6da0, 0x3b6db3)  # native constructor initializes its byte address
    require(bytes(cpu.mem_read(controller + 4, 2)) == b"\xbe\x33", "vrm152c constructor layout changed")
    for address in (base["EC_READ"], *base["VRM"]):
        if address not in (LL, LL2):
            machine.put(address, bytes.fromhex("31c0c3"))
    for address in (base["FD0"], base["FD1"]):
        machine.put(address, bytes.fromhex("660fefc0c3"))
    ec_ram, strings, displayed, events, polls = {}, {}, [], [], []
    word_index = -1
    operation = 0
    delays = []

    def ram_access(uc, pc, _size, _data):
        nonlocal word_index, operation
        register = uc.reg_read(x86.UC_X86_REG_SIL)
        bank = uc.reg_read(x86.UC_X86_REG_DL)
        if pc == EC_RAM_WRITE:
            value = uc.reg_read(x86.UC_X86_REG_CL)
            if bank == 4 and register == 0:
                events.append(["EC RAM[bank 4, offset 0]", value])
                return
            require(bank == 0, "unexpected EC bank")
            ec_ram[register] = value
            if register == 0:
                operation = value
                if value == 6:
                    events.append(["select", ec_ram[2], ec_ram[3], ec_ram[4]])
                else:
                    require(value == 9, "unexpected EC protocol")
                    word_index += 1
                    polls.append(0)
                    events.append(["word", ec_ram[2], ec_ram[3]])
            return
        require(bank == 0, "unexpected reply bank")
        if register == 1:
            byte = 0x80
            if operation == 9:
                polls[word_index] += 1
                if word_index == missing_ready:
                    byte = 0
        else:
            require(operation == 9 and register in (4, 5), "unexpected reply byte/address")
            byte = (words[word_index] >> (8 * (register - 4))) & 255
        uc.reg_write(x86.UC_X86_REG_EAX, byte)

    def number(uc, pc, _size, _data):
        buffer = uc.reg_read(x86.UC_X86_REG_RDI)
        if pc == base["QT_INT"]:
            require(uc.reg_read(x86.UC_X86_REG_EDX) == 10, "unexpected decimal radix")
            strings[buffer] = uc.reg_read(x86.UC_X86_REG_ESI)
        else:
            strings[buffer] = 0
        uc.mem_write(buffer, u64(base["QDATA"]))

    def set_text(uc, _pc, _size, _data):
        offset = uc.reg_read(x86.UC_X86_REG_RDI) - widgets
        if offset in (0xb8, 0xc0):
            displayed.append((offset, strings[uc.reg_read(x86.UC_X86_REG_RSI)]))

    for pc in (EC_RAM_READ, EC_RAM_WRITE):
        machine.hook(pc, ram_access)
    for pc in (base["QT_INT"], base["QT_DOUBLE"]):
        machine.hook(pc, number)
    for pc in (base["LABEL_TEXT"], base["EDIT_TEXT"]):
        machine.hook(pc, set_text)
    machine.hook(0x14c0a0, lambda uc, *_: delays.append(uc.reg_read(x86.UC_X86_REG_EDI)))
    cpu.reg_write(x86.UC_X86_REG_RDI, panel)
    machine.run(base["REFRESH"])
    transaction = [["EC RAM[bank 4, offset 0]", 0], ["select", 0xbe, 0, 0],
                   ["word", 0xbe, 0x28], ["EC RAM[bank 4, offset 0]", 2]]
    expected = [(offset, 1 + sum(word <= t for t in thresholds))
                for offset, word, thresholds in zip((0xb8, 0xc0), words, THRESHOLDS)]
    require(displayed == expected and events == transaction * 2, "widget sink or ordered EC actions differ")
    require(polls == [52 if i == missing_ready else 1 for i in range(2)], "unexpected EC poll count")
    require(delays == [100] * (51 if missing_ready is not None else 0), "unexpected delay")
    return {"word_replies": [hex(w) for w in words], "word_poll_counts": polls,
            "labels_decimal": [value for _, value in displayed],
            "missing_ready_index": missing_ready}


def check_captions(image):
    for pc, expected in ((0xa29120, b"label_24"), (0xa291ab, b"label_25"),
                         (0xa27660, b"VCore LL"), (0xa276b2, b"FIVRA LL")):
        op = image.read(pc, 7)
        require(op[1] == 0x8d and op[2] & 0xc7 == 5, "missing original RIP-relative widget name")
        address = pc + 7 + struct.unpack_from("<i", op, 3)[0]
        require(image.read(address, len(expected) + 1) == expected + b"\0", "widget name changed")


def alternate_controller(image):
    """A single word sent through the adjacent controller discriminates the display families."""
    m = Replay()
    obj = base["PANEL"] + 0x500
    for entry, size in ((0x3b7e80, 0x13), (0x3b84d0, 0x98), (0x3b8570, 0x9b)):
        m.put(entry, image.read(entry, size))
    m.cpu.reg_write(x86.UC_X86_REG_RSP, base["STACK"] + 0xfc8)
    m.cpu.reg_write(x86.UC_X86_REG_RDI, obj)
    m.cpu.emu_start(0x3b7e80, 0x3b7e93)
    require(bytes(m.cpu.mem_read(obj + 4, 2)) == b"\xbc\x33", "unexpected vrm1528 address")
    events, results = [], []

    def access(uc, pc, *_):
        dev, command = uc.reg_read(x86.UC_X86_REG_DIL), uc.reg_read(x86.UC_X86_REG_SIL)
        if pc == WRITE_BYTE:
            events.append(("select", dev, command, uc.reg_read(x86.UC_X86_REG_DL)))
        else:
            events.append(("word", dev, command))
            uc.reg_write(x86.UC_X86_REG_EAX, 0xc880)

    for entry in (WRITE_BYTE, READ_WORD):
        m.hook(entry, access)
    for entry in (0x3b82b0, 0x3b8300):  # unrelated controller-specific EC stop/start boundaries
        m.put(entry, b"\xc3")
    for function in (0x3b84d0, 0x3b8570):
        m.cpu.reg_write(x86.UC_X86_REG_RDI, obj)
        m.run(function)
        results.append(m.cpu.reg_read(x86.UC_X86_REG_EAX))
    require(events == [("select", 0xbc, 0, 0), ("word", 0xbc, 0x28),
                       ("select", 0xbc, 0, 1), ("word", 0xbc, 0x28)] and results == [6, 6],
            "the alternate controller no longer distinguishes page and class routing")
    return {"controller": "vrm1528", "device": "0xbc", "readers": ["0x3b84d0", "0x3b8570"],
            "page_values": [0, 1], "raw_word": "0xc880", "levels": results,
            "same_word_on_vrm152c": [2, 1]}


def rea_summary(directory, view):
    def saved(name):
        data = json.loads((directory / (name + ".json")).read_text(encoding="utf-8"))
        require(not data.get("isError"), f"REA reported an error in {name}")
        return data["structuredContent"]

    digest = hashlib.sha256(view).hexdigest()
    require(saved("bound")["result"]["sha256"] == digest and saved("open")["result"]["sha256"] == digest,
            "REA results belong to a different image")
    summaries = []
    for key, entry in (("vcore", WIN_LL), ("fivra", WIN_LL2)):
        evidence = saved("instructions-" + key)
        norm = evidence["normalized_result"]
        require(int(norm["procedure"]["address"], 16) == entry, "REA resolved a different function")
        addresses = {entry + delta for delta in (0x4d, 0x58, 0x5d, 0x65, 0xc5, 0xcd, 0xd0, 0xd3)}
        decisive = [line for line in norm["instructions"] if int(line.split(":", 1)[0], 16) in addresses]
        require(len(decisive) == len(addresses), "REA missed a decisive instruction")
        summaries.append({"entry": hex(entry), "evidence_id": evidence["evidence_id"],
                          "instructions": len(norm["instructions"]), "extent": norm["procedure"]["body"]["ranges"],
                          "selected_instructions": decisive})
    dossier = saved("dossier-vcore")
    require(int(dossier["normalized_result"]["procedure"]["address"], 16) == WIN_LL, "bad dossier entry")
    return {"view_sha256": digest, "bytes": len(view), "source_pe_sha256": PE_SHA,
            "origin_rva": "0x436000", "source_page_count": 3,
            "provider": dossier["provider"], "server": json.loads((directory / "initialize.json").read_text())["serverInfo"],
            "read_function_instructions": summaries, "analyze_function": dossier["evidence_id"]}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", type=Path, required=True)
    parser.add_argument("--windows", type=Path)
    parser.add_argument("--rea-view", type=Path, help="write a temporary static PE with the original Windows bytes and VAs")
    parser.add_argument("--rea-reports", type=Path, help="summarize the independent REA results for this view")
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    if (args.rea_reports or args.rea_view) and not args.windows:
        parser.error("the REA options require --windows")
    original = Image(args.elf, ELF_SHA)
    check_captions(original)
    ranges = exhaustive(original, False)
    cases = [panel_case(original, words, missing)
             for words, missing in (((0xc880, 0xc880), None), ((0xc88b, 0xc80c), None),
                                    ((0xc88c, 0xc80d), None), ((0, 0xffff), None),
                                    ((0xffff, 0), 0), ((0xc814, 0xffff), 1))]
    report = {
        "source": "OCPak_1506/octool-linux/octool", "sha256": ELF_SHA,
        "route": "w790_mb::refresh 0xa2c390, from the existing non-AMD W790 route with GLOBAL_IS_GNR_SP clear",
        "fields": [
            {"caption": label, "object": widget, "ui_offset": offset, "function": hex(function),
             "refresh_call": caller, "decimal_qlabel_settext": setter,
             "compare_ax_sites": [hex(function + delta) for delta in (0x34, 0x40, 0x4c, 0x58, 0x64, 0x70, 0x79)],
             "descending_exclusive_lower_bounds_for_levels_1_to_7": [hex(t) for t in thresholds]}
            for label, widget, offset, function, caller, setter, thresholds in (
                ("VCore LL", "label_24", "0xb8", LL, "0xa2c47c", "0xa2c71f", THRESHOLDS[0]),
                ("FIVRA LL", "label_25", "0xc0", LL2, "0xa2c489", "0xa2c769", THRESHOLDS[1]))
        ],
        "controller": "w790_mb constructor 0xa2cda0 and 0xa2cda5 bind vrm152c to panel+0x30. At 0x3b6daf its constructor stores 0x33be at object+4. The readers use byte 0xbe.",
        "transaction_for_each_field": ["stopec at 0x3b71d0 -> EC RAM(bank=4,offset=0,data=0)",
                                      "Wr_ECSMB_Byte(0xbe,0x00,0x00) selects page zero",
                                      "Rd_ECSMB_Word(0xbe,0x28) at 0x3a4250",
                                      "startec at 0x3b7220 -> EC RAM(bank=4,offset=0,data=2)"],
        "word_layout": "Read EC RAM registers 4 and 5. comby::get_16bit at 0x4b15c0 combines the first as the low byte and the second as the high byte.",
        "classifier": "Unsigned word. Level 8 covers the smallest threshold and all smaller words. All 65536 inputs map to a display level.",
        "negative_controls": "0xc880 yields levels 2 and 1 for the two distinct 0xbe reads. A complete but never-ready read still returns the data bytes after 52 polls. A missing simulated reply is a fixture error. Panel+0x38 holds vrm1528, whose constructor stores 0xbc and whose 0x3b84d0 reader has its own thresholds.",
        "wrong_controller_replay": alternate_controller(original),
        "elf_exhaustive": ranges, "full_refresh_cases": cases,
        "scope": "Only original instructions in Unicorn and static REA. EC RAM, sleep, unrelated telemetry and Qt callbacks are simulated. Display levels have no physical unit assigned.",
    }
    if args.windows:
        pe = Image(args.windows, PE_SHA)
        report["windows"] = {"module": "Tool.exe", "sha256": PE_SHA,
                             "methods": [hex(WIN_LL), hex(WIN_LL2)], "exhaustive": exhaustive(pe, True)}
        require([r["outputs_ascending_u16_sha256"] for r in report["windows"]["exhaustive"]] ==
                [r["outputs_ascending_u16_sha256"] for r in ranges], "ELF and Windows disagree")
        if args.rea_view or args.rea_reports:
            view = windows_view(pe)
            if args.rea_view:
                args.rea_view.write_bytes(view)
            if args.rea_reports:
                report["rea"] = rea_summary(args.rea_reports, view)
    text = json.dumps(report, indent=2) + "\n"
    if args.output:
        args.output.write_text(text, encoding="utf-8", newline="\n")
    else:
        print(text, end="")


if __name__ == "__main__":
    main()

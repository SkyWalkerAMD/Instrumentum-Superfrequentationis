#!/usr/bin/env python3
"""Replay W790's two 0xbc OCP controls and their EC word transport offline."""

import argparse
import hashlib
import json
from pathlib import Path
import runpy
import struct

from unicorn import x86_const as x86


ll = runpy.run_path(str(Path(__file__).with_name("replay-w790-bc-panel.py")))
base = ll["legacy"]
Image, Replay, require, u64 = (base[k] for k in ("Image", "Replay", "require", "u64"))
READ, WRITE, SELECT = (ll[k] for k in ("READ_WORD", "WRITE_WORD", "WRITE_BYTE"))
EC_READ, EC_WRITE, DELAY = 0x4b2920, 0x4b2950, 0x14c0a0
ELF = {
    "vrm1528::rd_ocp1": (0x3b86c0, 0x45), "vrm1528::rd_ocp2": (0x3b8710, 0x48),
    "vrm1528::wr_ocp1": (0x3b8760, 0x65), "vrm1528::wr_ocp2": (0x3b87d0, 0x68),
}
PE_BASE = 0x140000000
PE = {
    "rd_ocp1": (0x140439350, 0xa8), "rd_ocp2": (0x140439810, 0xa8),
    "wr_ocp1": (0x140448f30, 0xc9), "wr_ocp2": (0x1404494c0, 0xc9),
}
LL_WORDS = (0xc99a, 0xc83c)
INITIAL = (0xa123, 0xf456)


def describe(image, objects, image_base=0):
    return {name: {"va": hex(a), "rva": hex(a - image_base), "bytes": size,
                   "sha256": hashlib.sha256(image.read(a, size)).hexdigest()}
            for name, (a, size) in objects.items()}


def bindings(elf, pe):
    def calls(image, addresses, offset):
        found = []
        for site, expected in addresses:
            op = image.read(site, 5)
            target = site + 5 + struct.unpack_from("<i", op, 1)[0]
            require(op[0] == 0xe8 and target == expected, f"unexpected call at {site:#x}")
            found.append({"call_rva": hex(site - offset), "target_rva": hex(target - offset), "bytes": op.hex()})
        return found

    def widget(pc, offset, name):
        code = elf.read(pc - 12, 19)
        require(code[:7] == b"\x4c\x89\xbb" + struct.pack("<I", offset) and code[12:15] == b"\x48\x8d\x35",
                "setupUi no longer uses the expected widget offset")
        pointer = pc + 7 + struct.unpack_from("<i", code, 15)[0]
        require(elf.read(pointer, len(name) + 1) == name.encode() + b"\0", "unexpected Qt object name")
        return {"name": name, "ui_offset": hex(offset), "setup_name_rva": hex(pc)}

    elf_calls = [(0xa2c4ca, 0x3b86c0), (0xa2c4d7, 0x3b8710),
                 (0xa2de7a, 0x3b8760), (0xa2df10, 0x3b87d0)]
    pe_calls = [(0x140d5bab1, 0x140439350), (0x140d5babd, 0x140439810),
                (0x140d5b1be, 0x140448f30), (0x140d5b22d, 0x1404494c0)]
    return {"elf_calls": calls(elf, elf_calls, 0), "windows_calls": calls(pe, pe_calls, PE_BASE),
            "widgets": [widget(0xa2a09b, 0x198, "lineEdit_22"), widget(0xa2a124, 0x1a0, "lineEdit_23"),
                        widget(0xa2a3d8, 0x1c8, "label_46"), widget(0xa2a463, 0x1d0, "label_47")]}


class OcpPanel(ll["Panel"]):
    """Execute the original metacall, Qt slot, 0x28 and 0x46 helpers against separate words."""

    def __init__(self, elf, qt, ocp=INITIAL, accepts=(True, True), **kwargs):
        super().__init__(elf, qt, LL_WORDS, **kwargs)
        self.ocp, self.accepts = list(ocp), accepts
        for a, size in (*ELF.values(), (0x1626140, 8)):
            self.machine.put(a, elf.read(a, size))

    def bus(self, cpu, pc, *_):
        if pc in (READ, WRITE) and cpu.reg_read(x86.UC_X86_REG_SIL) == 0x46:
            require(cpu.reg_read(x86.UC_X86_REG_DIL) == 0xbc and self.page in (0, 1),
                    "wrong controller or page in the OCP helper")
            if pc == READ:
                word = self.ocp[self.page]
                self.events.append(("read_ocp", self.page, word))
                cpu.reg_write(x86.UC_X86_REG_EAX, word)
            else:
                word = cpu.reg_read(x86.UC_X86_REG_DX)
                self.events.append(("write_ocp", self.page, word))
                if self.accepts[self.page]:
                    self.ocp[self.page] = word
        else:
            super().bus(cpu, pc)

    def display(self):
        return [int(self.widgets[k]) for k in (0x1c8, 0x1d0)]


def ocp_transaction(page, word, action):
    return [("ec", 0), ("select", page), (action, page, word), ("ec", 2)]


def refresh_trace(ocp):
    return [*ll["refresh_events"](LL_WORDS), *ocp_transaction(0, ocp[0], "read_ocp"),
            *ocp_transaction(1, ocp[1], "read_ocp")]


def panel_replays(elf, qt):
    rows = []
    for initial in (INITIAL, INITIAL[::-1], (0xffff, 0x1000), (0x0bff, 0x0c00), (0, 0xffff)):
        panel = OcpPanel(elf, qt, initial)
        panel.invoke(0)
        require(panel.events == refresh_trace(initial) and panel.display() == [v & 0xfff for v in initial],
                "0x46 refresh/0x28 separation")
        require([int(panel.widgets[k]) for k in (0xc8, 0xd0)] == [50, 51], "neighbouring 0xbe OCP fields changed")
        rows.append({"words": list(initial), "label_46_47": panel.display()})

    apply = []
    accepted = (True, True)
    for name, faon, ehv, allow, expected in (
        ("empty", "", "", accepted, (None, None)),
        ("page_zero", "1", "", accepted, (1, None)),
        ("page_one", "", "247", accepted, (None, 247)),
        ("both_pages", "291", "1110", accepted, (291, 1110)),
        ("zero_and_maximum", "0", "3071", accepted, (0, 3071)),
        ("clamp_edge", "3072", "3070", accepted, (3071, 3070)),
        ("uint_range", "4294967295", "4294967296", accepted, (3071, 0)),
        ("decimal_or_negative_text", "12.5", "-1", accepted, (0, 0)),
        ("whitespace", " ", "\t+0046\r", accepted, (0, 46)),
        ("first_discarded", "55", "66", (False, True), (55, 66)),
        ("second_discarded", "55", "66", (True, False), (55, 66)),
        ("both_discarded", "55", "66", (False, False), (55, 66)),
    ):
        panel = OcpPanel(elf, qt, accepts=allow)
        panel.edits = {0x198: faon, 0x1a0: ehv}
        panel.invoke(2)
        final, trace = list(INITIAL), []
        for page, word in enumerate(expected):
            if word is not None:
                trace.extend(ocp_transaction(page, word, "write_ocp"))
                if allow[page]:
                    final[page] = word
        # legacy_quirk: the slot shows Applied! before refreshing, even after discarded writes.
        trace += [("information", "Write", "Applied!"), *refresh_trace(final)]
        require(panel.events == trace and panel.display() == [v & 4095 for v in final], name)
        apply.append({"case": name, "edits": [faon, ehv], "mock_accepts": list(allow),
                      "issued_by_page": list(expected), "label_46_47": panel.display()})
    mixed = OcpPanel(elf, qt)
    mixed.edits = {0x190: "8", 0x1a0: "12"}
    mixed.invoke(2)
    writes = [e for e in mixed.events if e[0] in ("write_word", "write_ocp")]
    require(writes == [("write_word", 0, 0xc800), ("write_ocp", 1, 12)], "mixed EHV writes used the same page")
    short = OcpPanel(elf, qt, block=bytes(10))
    short.edits = {0x188: "4", 0x198: "100"}
    short.invoke(2)
    require(short.fault == (10, 10) and not any(e[0] in ("write_ocp", "information", "read_ocp") for e in short.events),
            "slot continued past the prior load-line block boundary")
    return {"refresh": rows, "apply": apply,
            "mixed": [{"case": "EHV 0x28 and 0x46", "word_writes": writes},
                      {"case": "truncated FAON load-line F2 before OCP", "range_error": short.fault,
                       "OCP_write_or_dialog": False}]}


def windows_replays(pe):
    """Run both Windows readers/writers, including their page selection and EC hold/restore."""
    m = Replay()
    for a, n in (*PE.values(), (0x140ff2d40, 16), (0x144520ab8, 8)):
        m.put(a, pe.read(a, n))
    m.put(0x140e52030, b"\xc3")  # no host stack-cookie callback
    m.cpu.mem_write(base["PANEL"] + 4, b"\xbc")
    events = []
    selected = None
    returned = 0

    def bus(cpu, pc, *_):
        nonlocal selected
        if pc == 0x1404d75e0:
            require((cpu.reg_read(x86.UC_X86_REG_DL), cpu.reg_read(x86.UC_X86_REG_R8B)) == (0, 4),
                    "Windows EC RAM selection")
            events.append(("ec", cpu.reg_read(x86.UC_X86_REG_R9B)))
            return
        dev, cmd = cpu.reg_read(x86.UC_X86_REG_CL), cpu.reg_read(x86.UC_X86_REG_DL)
        require(dev == 0xbc, "Windows controller address")
        if pc == 0x14028e4f0:
            require(cmd == 0, "Windows page selector")
            selected = cpu.reg_read(x86.UC_X86_REG_R8B)
            events.append(("select", selected))
        elif pc == 0x14028df20:
            require(cmd == 0x46, "Windows word read command")
            cpu.reg_write(x86.UC_X86_REG_EAX, returned)
            events.append(("read_ocp", selected, returned))
        else:
            require(cmd == 0x46, "Windows word write command")
            events.append(("write_ocp", selected, cpu.reg_read(x86.UC_X86_REG_R8W)))

    for addr in (0x1404d75e0, 0x14028e4f0, 0x14028df20, 0x14028e9d0):
        m.hook(addr, bus)
    rows = []
    for page in (0, 1):
        for name, value, expected in (
                ("read", 0, 0), ("read", 0xfabc, 0xabc), ("read", 0xffff, 0xfff),
                ("write", 0, 0), ("write", 3070, 3070), ("write", 3071, 3071),
                ("write", 3072, 3071), ("write", 4294967295, 3071)):
            events.clear()
            returned = value
            m.cpu.reg_write(x86.UC_X86_REG_RCX, base["PANEL"])
            m.cpu.reg_write(x86.UC_X86_REG_XMM1, int.from_bytes(struct.pack("<d", value), "little"))
            func = ("rd" if name == "read" else "wr") + "_ocp" + str(page + 1)
            m.run(PE[func][0])
            result = m.cpu.reg_read(x86.UC_X86_REG_EAX) if name == "read" else events[2][2]
            require(events == ocp_transaction(page, value if name == "read" else expected, name + "_ocp")
                    and result == expected, "Windows replay disagrees with ELF behavior")
            rows.append({"page": page, "operation": name, "input": value, "result": result})
    return rows


def transport(elf):
    m = Replay()
    for addr, size in ((READ, 0xfe), (WRITE, 0x1a1), (0x4b15c0, 16)):
        m.put(addr, elf.read(addr, size))
    # The writer logs each poll to std::cout. Only libstdc++ output and sleep are mocked.
    data = ll["DATA"]
    m.put(data, bytes(4096))
    stream, vtable, facet = data, data + 0x200, data + 0x300
    m.put(0x1c70b60, u64(stream))
    m.cpu.mem_write(stream, u64(vtable))
    m.cpu.mem_write(stream + 0xf0, u64(facet))
    m.cpu.mem_write(facet + 0x38, b"\x01")
    m.cpu.mem_write(facet + 0x43, b"\n")
    for addr in (0x14bf50, 0x14cc30, 0x14d310, 0x14d0d0):
        m.hook(addr, lambda cpu, *_: cpu.reg_write(x86.UC_X86_REG_RAX, stream))
    reads, writes, waits = [], [], []
    status = iter(())
    payload = b""

    def ram(cpu, pc, *_):
        offset = cpu.reg_read(x86.UC_X86_REG_SIL)
        require(cpu.reg_read(x86.UC_X86_REG_DL) == 0, "EC word bank")
        if pc == EC_WRITE:
            writes.append((offset, cpu.reg_read(x86.UC_X86_REG_CL)))
        else:
            reads.append(offset)
            value = next(status) if offset == 1 else payload[offset - 4]
            cpu.reg_write(x86.UC_X86_REG_EAX, value)

    m.hook(EC_WRITE, ram)
    m.hook(EC_READ, ram)
    m.hook(DELAY, lambda cpu, *_: waits.append(cpu.reg_read(x86.UC_X86_REG_EDI)))
    rows = []
    for command, entry in ((0x46, READ), (0x46, WRITE), (0x28, READ), (0x28, WRITE)):
        for case, status_bytes, attempts in (
                ("immediate", [0x80], 1), ("ready_on_poll_50", [0] * 49 + [0x80], 1),
                ("ready_on_poll_51", [0] * 50 + [0x80, 0x80], 2),
                ("ready_on_poll_52", [0] * 51 + [0x80], 1), ("no_ready", [0] * 52, 1)):
            reads.clear()
            writes.clear()
            waits.clear()
            status = iter(status_bytes)
            payload = bytes.fromhex("34fa")
            for reg, val in ((x86.UC_X86_REG_RDI, 0xbc), (x86.UC_X86_REG_RSI, command),
                             (x86.UC_X86_REG_RDX, 0x0bfe)):
                m.cpu.reg_write(reg, val)
            m.run(entry)
            req = [(2, 0xbc), (3, command)] + ([(0, 9)] if entry == READ else [(4, 0xfe), (5, 11), (0, 8)])
            # legacy_quirk: late ready at index 50 reissues the transfer, a full timeout falls through.
            require(writes == req * attempts, f"word transport request sequence: {case}")
            require(reads == [1] * len(status_bytes) + ([4, 5] if entry == READ else []), "word poll/data order")
            require(waits == [100] * min(51, status_bytes.count(0)), "word transport delay count")
            row = {"command": hex(command), "direction": "read" if entry == READ else "write", "case": case,
                   "submissions": attempts, "status_polls": len(status_bytes), "delays_100us": len(waits)}
            if entry == READ:
                value = m.cpu.reg_read(x86.UC_X86_REG_EAX)
                require(value == 0xfa34, "word byte order")
                row["word_from_EC_4_5"] = hex(value)
            rows.append(row)
    return rows


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", required=True, type=Path)
    parser.add_argument("--windows", required=True, type=Path)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--check", type=Path)
    args = parser.parse_args()
    elf = Image(args.elf, base["ELF_SHA"])
    pe = Image(args.windows, base["PE_SHA"])
    qt = runpy.run_path(str(Path(__file__).with_name("replay-tr5-qt-loadline-input.py")))["OriginalQt"](args.elf)
    require(elf.read(0x1626140, 8) == pe.read(0x140ff2d40, 8) == struct.pack("<d", 3071), "OCP ceiling")
    panel = panel_replays(elf, qt)
    windows = windows_replays(pe)
    bus = transport(elf)
    report = {"platform": "W790", "track": "A", "hardware_accessed": False,
              "elf": {"module": "octool-linux/octool", "image_base": "0x0", "sha256": base["ELF_SHA"],
                      "functions": describe(elf, {**ELF, "Rd_ECSMB_Word": (READ, 0xfe),
                                                  "Wr_ECSMB_Word": (WRITE, 0x1a1), "comby::get_16bit": (0x4b15c0, 16),
                                                  **{k: ll["ELF_FUNCTIONS"][k] for k in ("meta", "apply", "refresh")}})},
              "windows": {"module": "Tool.exe", "image_base": hex(PE_BASE), "sha256": base["PE_SHA"],
                          "functions": describe(pe, PE, PE_BASE)},
              "bindings": bindings(elf, pe),
              "scope": "Original ELF Qt metacall, parser, refresh, Apply and vrm1528 helpers; independent PE helper execution. EC and UI plumbing use memory. Both EC return bytes are required to reproduce a word. The native byte-returning accessor has no short-vector branch.",
              "legacy_quirk": {
                  "applied_after_discard": "Applied! precedes refresh even after the simulated device discards one or both words.",
                  "nonempty_invalid_edit_writes_zero": "Qt returns zero with the ok pointer null; a nonempty invalid edit issues zero.",
                  "word_timeout_uses_return_registers": "After 52 busy polls the reader still returns bytes at 4 and 5; the writer returns without acknowledgement.",
                  "word_ready_on_poll_51_reissues": "Ready on poll 51 starts a new transfer for both the word reader and writer.",
                  "mixed_ehv_loadline_page": "The older EHV 0x28 writer selects page 1 then page 0; the EHV 0x46 writer selects page 1 once."},
              "panel": panel, "windows_cases": windows, "word_transport": bus,
              "case_count": sum(map(len, panel.values())) + len(windows) + len(bus)}
    value = json.dumps(report, indent=2) + "\n"
    if args.check:
        require(json.loads(value) == json.loads(args.check.read_bytes()), "recorded W790 OCP replay differs")
    if args.output:
        args.output.write_text(value, encoding="utf-8", newline="\n")
    elif not args.check:
        print(value, end="")


if __name__ == "__main__":
    main()

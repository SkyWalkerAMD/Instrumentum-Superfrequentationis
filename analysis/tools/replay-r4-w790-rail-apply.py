#!/usr/bin/env python3
"""Replay the three W790 EC rail edits from the original Linux and Windows first Apply slots."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import struct

from unicorn import x86_const as x86


HERE = Path(__file__).resolve().parent
previous = runpy.run_path(str(HERE / "replay-w790-bc-panel.py"))
legacy = previous["legacy"]
Image, Replay, require, u64 = (legacy[key] for key in ("Image", "Replay", "require", "u64"))
OriginalQt = runpy.run_path(str(HERE / "replay-tr5-qt-loadline-input.py"))["OriginalQt"]
ELF_APPLY = 0xa2d180
PE_BASE, PE_APPLY, PE_WRITE = 0x140000000, 0x140d5b490, 0x14028e4f0
EDIT_OFFSETS = (0x210, 0x220, 0x240)
LABEL_OFFSETS = (0x200, 0x218, 0x230)
BASE_VALUES = (820, 1050, 1020)
INITIAL = (0x83, 0x04, 0xff)


class Rails:
    def __init__(self, accepts):
        self.accepts = accepts
        self.bytes = list(INITIAL)
        self.events = []

    def transfer(self, address, command, value=None):
        require(address == 0x22 and 1 <= command <= 3, "unexpected rail address or command")
        if value is None:
            self.events.append(["read", command, self.bytes[command - 1]])
            return self.bytes[command - 1]
        self.events.append(["write", command, value])
        if self.accepts[command - 1]:
            self.bytes[command - 1] = value


class LinuxPanel(previous["Panel"]):
    def __init__(self, image, qt, edits, rails):
        self.rails = rails
        super().__init__(image, qt, (0, 0))
        self.machine.put(ELF_APPLY, image.read(ELF_APPLY, 0x8f2))
        # Unrelated widgets stay empty and unrelated VRM/clock refreshes return sentinels.
        for reader in previous["READERS"]:
            self.machine.put(reader, bytes.fromhex("31c0c3"))
        self.machine.hook(legacy["EC_READ"], self.bus)
        self.edits = dict(zip(EDIT_OFFSETS, edits))

    def bus(self, cpu, pc, *_):
        device = cpu.reg_read(x86.UC_X86_REG_DIL)
        command = cpu.reg_read(x86.UC_X86_REG_SIL)
        if pc == legacy["EC_READ"]:
            cpu.reg_write(x86.UC_X86_REG_EAX, self.rails.transfer(device, command))
        else:
            require(pc == legacy["EC_WRITE"], "unexpected VRM or block transaction")
            self.rails.transfer(device, command, cpu.reg_read(x86.UC_X86_REG_DL))

    def qt_call(self, cpu, pc, *args):
        if pc == legacy["QT_INT"]:
            value = struct.unpack("<i", struct.pack("<I", cpu.reg_read(x86.UC_X86_REG_ESI)))[0]
            require(cpu.reg_read(x86.UC_X86_REG_EDX) == 10, "unexpected label radix")
            cpu.mem_write(cpu.reg_read(x86.UC_X86_REG_RDI), u64(self.string_data(str(value))))
            return
        super().qt_call(cpu, pc, *args)
        if pc == previous["QMESSAGE_INFO"]:
            self.rails.events.append(list(self.events[-1]))

    def execute(self):
        self.invoke(1)
        return [int(self.widgets[offset]) for offset in LABEL_OFFSETS]


def windows_panel(pe, qt, edits, rails):
    """Run the complete PE Apply slot into the three integer results in its refresh frame."""
    machine = Replay()
    cpu = machine.cpu
    machine.put(PE_APPLY, pe.read(PE_APPLY, 0x4fc))
    refresh, end = legacy["PE_REFRESH"], legacy["PE_AFTER_RAILS"]
    machine.put(refresh, pe.read(refresh, end - refresh))
    cpu.mem_write(legacy["PANEL"] + 0x48, u64(legacy["UI"]))
    for offset in range(0, 0x248, 8):
        cpu.mem_write(legacy["UI"] + offset, u64(legacy["WIDGETS"] + offset))
    inputs = dict(zip(EDIT_OFFSETS, edits))
    descriptors = {}
    string_table = {}

    def string(text):
        if text not in string_table:
            ptr = legacy["QDATA"] + 32 * len(string_table)
            cpu.mem_write(ptr, struct.pack("<ii", -1, len(text.encode("utf-16-le")) // 2))
            string_table[text] = ptr
            descriptors[ptr] = text
        return string_table[text]

    def get_text(qstring):
        return descriptors[struct.unpack("<Q", cpu.mem_read(qstring, 8))[0]]

    # Resolve only the imported Qt calls used by this slot, into synthetic ABI stubs.
    iat = {"text": 0xf89a98, "destroy_string": 0xf87a10, "to_uint": 0xf876f8,
           "message_ctor": 0xf89948, "size_ctor": 0xf876f0, "set_size": 0xf89998,
           "ascii": 0xf879e0, "information": 0xf89938, "message_dtor": 0xf89940}
    stubs = {}
    for i, (name, rva) in enumerate(iat.items()):
        address = legacy["TLS"] + 0x200 + 16 * i
        stubs[address] = name
        machine.put(PE_BASE + rva, u64(address))

    def qt_stub(uc, pc, *_):
        name = stubs[pc]
        a, b = uc.reg_read(x86.UC_X86_REG_RCX), uc.reg_read(x86.UC_X86_REG_RDX)
        if name == "text":
            uc.mem_write(b, u64(string(inputs.get(a - legacy["WIDGETS"], ""))))
            uc.reg_write(x86.UC_X86_REG_RAX, b)
        elif name == "to_uint":
            require(b == 0 and uc.reg_read(x86.UC_X86_REG_R8D) == 10, "unexpected Windows Qt arguments")
            uc.reg_write(x86.UC_X86_REG_EAX, qt.convert(get_text(a)))
        elif name == "ascii":
            uc.reg_write(x86.UC_X86_REG_RAX, string(pe.read(a, b).decode("ascii")))
        elif name == "information":
            rails.events.append(["information", get_text(b), get_text(uc.reg_read(x86.UC_X86_REG_R8))])
        elif name == "size_ctor":
            uc.reg_write(x86.UC_X86_REG_RAX, a)

    for address in stubs:
        machine.hook(address, qt_stub)

    def transfer(uc, pc, *_):
        device = uc.reg_read(x86.UC_X86_REG_CL)
        command = uc.reg_read(x86.UC_X86_REG_DL)
        if pc == PE_WRITE:
            rails.transfer(device, command, uc.reg_read(x86.UC_X86_REG_R8B))
        else:
            uc.reg_write(x86.UC_X86_REG_EAX, rails.transfer(device, command))

    machine.hook(PE_WRITE, transfer)
    machine.hook(legacy["PE_EC_READ"], transfer)
    cpu.reg_write(x86.UC_X86_REG_RCX, legacy["PANEL"])
    machine.run(PE_APPLY, end)
    frame = cpu.reg_read(x86.UC_X86_REG_RBP)
    return list(struct.unpack("<3i", cpu.mem_read(frame - 0x28, 12)))


def expected_write(value, baseline, windows):
    if windows:
        value = min(1800, value)
    elif value >= 0x80000000:
        value -= 0x100000000
    sign = 0x80 if value < baseline else 0
    return (sign | (abs(value - baseline) // 10)) & 0xff


def case_inputs():
    accepts = (True, True, True)
    yield "empty", ("", "", ""), accepts
    yield "non_numeric", ("bad", "-1", "1000.0"), accepts
    yield "qt_whitespace", ("\t+0880\r", "\u00a0+1000\u3000", "  "), accepts
    yield "qt_embedded_nul", ("870\0", "", "1040"), accepts
    yield "signed_transition", ("2147483647", "2147483648", "2147483649"), accepts
    yield "uint32_limits", ("4294967294", "4294967295", "4294967296"), accepts
    yield "win_cap", ("1799", "1800", "1801"), accepts
    yield "win_cap_step", ("1809", "1810", "1811"), accepts
    for delta in (-11, -10, -9, -1, 0, 1, 9, 10, 11, 1270, 1279, 1280, 1289, 2559, 2560):
        yield f"baseline_{delta:+d}", tuple(str(base + delta) for base in BASE_VALUES), accepts
    for mask in range(8):
        yield f"accept_mask_{mask}", ("790", "1110", "1040"), tuple(bool(mask & (1 << i)) for i in range(3))
    for active in range(3):
        yield f"single_edit_{active + 1}", tuple("1400" if i == active else "" for i in range(3)), accepts


def run_case(elf, pe, qt, name, edits, accepts):
    converted = [qt.convert(s) if s else None for s in edits]
    row = {"name": name, "edits": edits, "accepts": accepts, "uint32": converted}
    for build in ("linux", "windows"):
        rails = Rails(accepts)
        labels = (LinuxPanel(elf, qt, edits, rails).execute() if build == "linux"
                  else windows_panel(pe, qt, edits, rails))
        writes = [["write", i + 1, expected_write(v, BASE_VALUES[i], build == "windows")]
                  for i, v in enumerate(converted) if v is not None]
        final = list(INITIAL)
        for _, register, byte in writes:
            if accepts[register - 1]:
                final[register - 1] = byte
        require(rails.events == [*writes, ["information", "Write", "Applied!"],
                                 *[["read", i + 1, v] for i, v in enumerate(final)]],
                f"{name}/{build}: wrong transaction, widget or notification order: {rails.events}")
        require(labels == legacy["expected_rails"](final), f"{name}/{build}: wrong display")
        row[build] = {"register_bytes_requested": [event[1:] for event in writes],
                      "readback_bytes": final, "display_values": labels}
    return row


def byte_transport(elf, write, name, ready_index):
    """Run Rd/Wr_ECSMB_Byte against EC RAM, simulated time and synthetic ostream storage."""
    machine = Replay()
    cpu = machine.cpu
    start = legacy["EC_WRITE"] if write else legacy["EC_READ"]
    size = 0x189 if write else 0xcf
    machine.put(start, elf.read(start, size))
    # Write-side diagnostics use a C++ ostream. Only its output and synthetic object are mocked.
    data = 0x60010000
    machine.put(data, bytes(4096))
    machine.put(0x1c70b60, u64(data + 0x80))
    cpu.mem_write(data + 0x80, u64(data + 0x140))
    cpu.mem_write(data + 0x80 + 0xf0, u64(data + 0x300))
    cpu.mem_write(data + 0x338, b"\x01")
    writes, reads, sleeps = [], [], []
    polls = 0

    def ram(uc, pc, *_):
        nonlocal polls
        port = uc.reg_read(x86.UC_X86_REG_SIL)
        require(uc.reg_read(x86.UC_X86_REG_DL) == 0, "unexpected EC RAM bank")
        if pc == 0x4b2950:
            writes.append([port, uc.reg_read(x86.UC_X86_REG_CL)])
        else:
            reads.append(port)
            value = 0xfd
            if port == 1:
                polls += 1
                value = 0x80 if ready_index is not None and polls >= ready_index else 0
            uc.reg_write(x86.UC_X86_REG_EAX, value)

    machine.hook(0x4b2950, ram)
    machine.hook(0x4b2920, ram)
    machine.hook(0x14c0a0, lambda uc, *_: sleeps.append(uc.reg_read(x86.UC_X86_REG_EDI)))
    for func in (0x14bf50, 0x14cc30, 0x14d310, 0x14d0d0):
        machine.hook(func, lambda uc, *_: uc.reg_write(x86.UC_X86_REG_RAX, data + 0x80))
    cpu.reg_write(x86.UC_X86_REG_EDI, 0x22)
    cpu.reg_write(x86.UC_X86_REG_ESI, 2)
    cpu.reg_write(x86.UC_X86_REG_EDX, 0xa5)
    machine.run(start)
    expected_request = [[2, 0x22], [3, 2]] + ([[4, 0xa5], [0, 6]] if write else [[0, 7]])
    repetitions = 2 if ready_index == 51 else 1
    expected_polls = 52 if ready_index in (None, 51) else ready_index
    require(writes == expected_request * repetitions and reads == [1] * expected_polls + ([] if write else [4]),
            f"{name}: wrong polling/command replay")
    expected_sleeps = 51 if ready_index is None else ready_index - 1
    require(sleeps == [100] * expected_sleeps, f"{name}: wrong simulated sleep calls")
    if not write:
        require(cpu.reg_read(x86.UC_X86_REG_AL) == 0xfd, "read omitted the final data register")
    return {"procedure": "write" if write else "read", "name": name, "commands": repetitions,
            "status_reads": expected_polls, "sleep_calls_100": expected_sleeps,
            "data_register_after_polling": None if write else "0xfd"}


def evidence(image, preferred_base, records):
    return {name: {"rva": hex(va - preferred_base), "va": hex(va), "size": size,
                   "sha256": hashlib.sha256(image.read(va, size)).hexdigest()}
            for name, va, size in records}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", type=Path, required=True)
    parser.add_argument("--windows", type=Path, required=True)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--check", type=Path)
    args = parser.parse_args()
    elf, pe = Image(args.elf, legacy["ELF_SHA"]), Image(args.windows, legacy["PE_SHA"])
    qt = OriginalQt(args.elf)
    legacy["check_widget_strings"](elf)
    for site, name in zip((0xa2a91f, 0xa2aa53, 0xa2acbd), ("lineEdit_6", "lineEdit_7", "lineEdit_8")):
        insn = elf.read(site, 7)
        address = site + 7 + struct.unpack_from("<i", insn, 3)[0]
        require(insn[:3] == b"\x48\x8d\x35" and elf.read(address, len(name) + 1) == name.encode() + b"\0",
                f"unexpected Qt edit at {site:#x}")
    cases = [run_case(elf, pe, qt, *case) for case in case_inputs()]
    transport = [byte_transport(elf, write, name, index) for write in (False, True)
                 for name, index in (("immediate", 1), ("last_before_restart", 50),
                                     ("ready_at_counter_50", 51), ("ready_at_counter_51", 52),
                                     ("never_ready", None))]
    report = {
        "platform": "W790", "track": "B", "hardware_accessed": False,
        "sources": {"linux": {"module": "OCPak_1506/octool-linux/octool", "sha256": legacy["ELF_SHA"],
                    "preferred_base": "0x0", "functions": evidence(elf, 0, [
                        ("w790_mb::qt_static_metacall", 0xa7c570, 0x5d),
                        ("w790_mb::on_pushButton_clicked", ELF_APPLY, 0x8f2),
                        ("w790_mb::refresh", legacy["REFRESH"], 0x949),
                        ("Wr_ECSMB_Byte", legacy["EC_WRITE"], 0x189), ("Rd_ECSMB_Byte", legacy["EC_READ"], 0xcf),
                        ("QString::toUInt", previous["QTO_UINT"], 0x6d)])},
                    "windows": {"module": "OCPak_1506/Tool.exe", "sha256": legacy["PE_SHA"],
                    "preferred_base": hex(PE_BASE), "functions": evidence(pe, PE_BASE, [
                        ("W790 first Apply", PE_APPLY, 0x4fc), ("W790 refresh rail prefix", legacy["PE_REFRESH"], 0x9b)])}},
        "scope": "Linux executes Qt method 1 through first Apply and all of refresh, with rail labels recorded at setText. Windows executes first Apply through the three decoded integers in refresh. The Linux QString number parser supplies both Qt boundaries; Windows Qt conversion itself is outside this replay. Other edits stay empty. EC and Qt widgets are memory-backed.",
        "field_order": [
            {"edit": edit, "edit_ui_offset": hex(offset), "setup_name_rva": hex(site), "register": i + 1,
             "baseline": BASE_VALUES[i], "caption": legacy["RAILS"][i][0], "label": legacy["RAILS"][i][1],
             "elf_cmp_rva": hex(cmp), "elf_write_rvas": [hex(pc) for pc in writes], "pe_write_rva": hex(pe_site)}
            for i, (edit, offset, site, cmp, writes, pe_site) in enumerate((
                ("lineEdit_6", 0x210, 0xa2a91f, 0xa2d4ef, (0xa2d51f,), 0xd5b760),
                ("lineEdit_7", 0x220, 0xa2aa53, 0xa2d5a8, (0xa2d5d8,), 0xd5b7e3),
                ("lineEdit_8", 0x240, 0xa2acbd, 0xa2d661, (0xa2d691, 0xa2d88b), 0xd5b866)))],
        "instructions": {
            "elf": "signed JG on the returned uint32 against baseline-1, unsigned /10 of the directional 32-bit difference; low byte alone is written, with bit 7 set on the negative branch. 0xa2d6f6 shows Write/Applied!; 0xa2d742 calls refresh.",
            "windows": "At RVA 0xd5b597 R14D=1800. Unsigned JBE at 0xd5b73f / 0xd5b7c2 / 0xd5b845 bypasses the cap; larger uint32 values become 1800 before sign/magnitude encoding. Information at 0xd5b8dc; refresh at 0xd5b8fb.",
        },
        "legacy_quirk": [
            {"id": "w790_rail_unchecked_qt_input", "applies_to": "Linux and Windows slot ABI",
             "case": "non_numeric", "effect": "Nonempty invalid text requests the offset for zero; empty text skips the write."},
            {"id": "w790_rail_offset_byte_wrap", "applies_to": "Linux", "case": "baseline_+1280",
             "effect": "128 positive steps become 0x80 (negative zero) and refresh displays the baseline. The build also interprets bit 31 of a Qt uint32 as a signed input."},
            {"id": "w790_rail_applied_after_refusal", "applies_to": "Linux and Windows", "case": "accept_mask_0",
             "effect": "The first Apply shows Applied! after discarded writes, before reading the old rail bytes."},
            {"id": "w790_rail_ec_byte_timeout", "applies_to": "Linux EC helpers", "case": "never_ready",
             "effect": "After 52 unsuccessful status samples the read returns EC RAM register 4 anyway; the void writer returns without a completion result. A ready sample at counter 50 restarts the request."}],
        "initial_register_bytes": list(INITIAL), "panel_replays_per_build": len(cases),
        "panel_cases": cases, "transport_replays": len(transport), "transport_cases": transport,
    }
    encoded = json.dumps(report, indent=2) + "\n"
    if args.check:
        require(json.loads(encoded) == json.loads(args.check.read_bytes()), "W790 rail report mismatch")
    if args.output:
        args.output.write_bytes(encoded.encode("utf-8"))
    elif not args.check:
        print(encoded, end="")


if __name__ == "__main__":
    main()

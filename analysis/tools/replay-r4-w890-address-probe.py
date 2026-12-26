#!/usr/bin/env python3
"""Replay the W890 motherboard's alternate VRM-address probe and Qt visibility."""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import struct

from capstone import Cs, CS_ARCH_X86, CS_MODE_64
from unicorn.x86_const import UC_X86_REG_RBP


spec = importlib.util.spec_from_file_location("dual", Path(__file__).with_name("replay-board-w890-dual.py"))
dual = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dual)
w890 = dual.w890

PROBE = 0x3a3cb0
REFRESH = 0xa3e080
HIDDEN = 0xd2b8d0
SPANS = {k: v for k, v in dual.INIT.items() if k != "bind_target"}
SPANS.update({
    "motherboard_construct_targets": (0xa3eb40, 0xa3ec4f),
    "probe": (PROBE, 0x3a3d46),
    "set_address_wrapper": (0x3bdd60, 0x3bdd6d),
    "set_address_dispatch": (0x3bda70, 0x3bdd52),
})
# UI member, object name, setupUi member store, name literal, setObjectName.
WIDGETS = (
    (0x288, "label_49", 0xa3c60e, 0xa3c61a, 0xa3c62f),
    (0x220, "d1_5", 0xa3befd, 0xa3bf09, 0xa3bf1e),
    (0x208, "pushButton_7", 0xa3bd30, 0xa3bd3c, 0xa3bd51),
    (0x160, "label_48", 0xa3b16b, 0xa3b177, 0xa3b18c),
    (0, "d1_6", 0xa39841, 0xa39844, 0xa3985e),
)
EXPECTED_WRITES = [[0x28, 0, 0], [2, 0, 0xb4], [3, 0, 0], [0, 0, 7]]
DEFAULT_ADDRESSES = [0xa0, 0xa4, 0xa8, 0xac]
ALTERNATE_ADDRESSES = [0xa0, 0xb0, 0xb4, 0xac]


class Panel(w890.ControllerInit):
    def __init__(self, fixture, read, status, discarded_writes=()):
        # The independent VOUT_MODE replies in the four controller constructors are synthetic.
        super().__init__(fixture, read, 0x18)
        self.status = status
        self.discarded = set(discarded_writes)
        self.probing = False
        self.target = None
        self.writes = []
        self.reads = []
        self.applied_writes = []
        self.addresses_before = []
        self.hidden = []
        self.control_names = {}

    def addresses(self):
        result = []
        for i, offset in enumerate((0x30, 0x38, 0x40, 0x48)):
            parent = self.u64(self.output + offset)
            expect = 0x781 if i == 0 else 0x789
            if struct.unpack("<I", self.uc.mem_read(parent + 4, 4))[0] != expect:
                raise ValueError("Unexpected VRM_PARENT controller class")
            controller = self.u64(parent + 8)
            result.append(self.uc.mem_read(controller + (8 if i == 0 else 0x20a), 1)[0])
        return result

    def prepare(self, symbol):
        if symbol == "probe":
            self.reg("rdi", 0xb4)
            return
        self.uc.reg_write(UC_X86_REG_RBP, self.output)
        ui = self.alloc(0x290)
        self.put64(self.output + 0x50, ui)
        for offset, name, *_ in WIDGETS:
            widget = self.alloc(8)
            self.control_names[widget] = name
            self.put64(ui + offset, widget)

    def hook(self, uc, pc, size, unused):
        if pc == PROBE:
            self.probing = True
            self.target = self.reg("rdi")
        elif pc == 0xa3ebb8:
            self.addresses_before = self.addresses()
        super().hook(uc, pc, size, unused)

    def external(self, name):
        addr = int(name, 16)
        if self.probing and addr == 0x4b2950:
            args = [self.reg("rsi"), self.reg("rdx"), self.reg("rcx")]
            if len(self.writes) not in self.discarded:
                self.applied_writes.append(args)
            self.writes.append(args)
            self.ret()
        elif self.probing and addr == 0x4b2920:
            self.reads.append([self.reg("rsi"), self.reg("rdx")])
            if self.status is None:
                self.stop("missing-simulated-status")
            else:
                self.ret(self.status)
        elif addr == HIDDEN:
            self.hidden.append([self.control_names[self.reg("rdi")], self.reg("rsi")])
            self.ret()
        elif addr == REFRESH:
            if self.reg("rdi") != self.output:
                raise ValueError("Unexpected refresh receiver")
            self.stop("motherboard-refresh-entry")
        else:
            super().external(name)


def validate_widget_bindings(read):
    out = []
    for member, name, store_pc, literal_pc, set_pc in WIDGETS:
        # d1_6 is the first member, constructed in r13. The other four use r15.
        store = bytes.fromhex("4c 89 2b") if member == 0 else b"\x4c\x89\xbb" + struct.pack("<I", member)
        code = read(literal_pc, 7)
        literal = literal_pc + 7 + struct.unpack_from("<i", code, 3)[0]
        call = read(set_pc, 5)
        receiver = bytes.fromhex("4c 89 ef" if not member else "4c 89 ff")
        if (read(store_pc, len(store)) != store or code[:3] != bytes.fromhex("48 8d 35") or
                read(literal, len(name) + 1) != name.encode() + b"\x00" or
                read(set_pc - 3, 3) != receiver or call[0] != 0xe8 or
                set_pc + 5 + struct.unpack_from("<i", call, 1)[0] != 0x1532bc0):
            raise ValueError(f"Object binding mismatch for {name}")
        out.append({"ui_offset": hex(member), "object_name": name, "store_rva": hex(store_pc),
                    "literal_lea_rva": hex(literal_pc), "set_object_name_rva": hex(set_pc)})
    return out


def replay(elf):
    read = w890.elf_reader(elf)
    fixture = w890.instruction_fixture(read, SPANS)
    probe_only = w890.instruction_fixture(read, {"probe": SPANS["probe"]})
    accepted = []
    for status in range(256):
        m = Panel(probe_only, read, status)
        result = m.run("probe")
        if (result["outcome"] != "returned" or result["return_al"] != int((status & 31) == 0) or
                m.target != 0xb4 or m.writes != EXPECTED_WRITES or m.reads != [[1, 0]]):
            raise ValueError(f"Probe mismatch with status {status:#x}")
        if result["return_al"]:
            accepted.append(status)

    cases = []
    for label, status, discarded in (
            ("default-after-low-bit-status", 1, []), ("paired-addresses", 0, []),
            ("high-status-bits-only", 0xe0, []), ("all-status-bits-set", 0xff, []),
            ("discarded-writes-zero-status", 0, [0, 1, 2, 3]),
            ("discarded-selector-nonzero-status", 4, [1]), ("missing-reply", None, [])):
        m = Panel(fixture, read, status, discarded)
        result = m.run("motherboard_construct_targets", instruction_limit=30000)
        final = m.addresses()
        hidden = [[name, 1] for _, name, *_ in WIDGETS]
        if (m.addresses_before != DEFAULT_ADDRESSES or m.target != 0xb4 or
                m.writes != EXPECTED_WRITES or m.reads != [[1, 0]] or
                len(m.applied_writes) != 4 - len(discarded)):
            raise ValueError(f"Unexpected construction or EC trace in {label}")
        if status is None:
            expected = ("missing-simulated-status", DEFAULT_ADDRESSES, [])
        else:
            expected = ("motherboard-refresh-entry", ALTERNATE_ADDRESSES if status in accepted
                        else DEFAULT_ADDRESSES, hidden)
        if (result["outcome"], final, m.hidden) != expected:
            raise ValueError(f"Unexpected status result in {label}: {result['outcome']}, {final}, {m.hidden}")
        cases.append({"case": label, "status_byte": status, "discarded_mock_writes": discarded,
                      "outcome": result["outcome"], "effective_addresses": final, "set_hidden": m.hidden})

    decoder = Cs(CS_ARCH_X86, CS_MODE_64)
    evidence = []
    for pc in (0xa3eb4a, 0xa3eb68, 0xa3eb86, 0xa3eba4, 0xa3ebb8, 0xa3ebbd, 0xa3ebc2,
               0xa3ebc4, 0xa3ebc6, 0xa3ebca, 0xa3ebcf, 0xa3ebd4, 0xa3ebd8, 0xa3ebdd,
               0x3a3cdd, 0x3a3cef, 0x3a3d00, 0x3a3d11, 0x3a3d20, 0x3a3d25, 0x3a3d27,
               0x3bdd68, 0x3bdb95, 0x3bdc98, 0x3acd04, 0xa3ebf2, 0xa3ec07, 0xa3ec1c,
               0xa3ec31, 0xa3ec42, 0xa3ec4a):
        ins = next(decoder.disasm(read(pc, 15), pc, count=1))
        evidence.append({"rva": hex(pc), "bytes": ins.bytes.hex(), "instruction": f"{ins.mnemonic} {ins.op_str}"})
    # This sibling panel calls refresh immediately after constructing the four targets.
    other_start, other_end = 0xa4a5a3, 0xa4a623
    sibling = list(decoder.disasm(read(other_start, other_end - other_start), other_start))
    calls = [i.op_str for i in sibling if i.mnemonic == "call"]
    if calls != ["0x14c6b0", "0x3becb0"] * 4 + ["0xa479d0"]:
        raise ValueError("VRM-module constructor boundary differs")
    return {
        "schema": 1, "module": "original OCTool Linux x86-64 ELF",
        "source_elf_sha256": w890.base.SOURCE_SHA, "address_convention": "ELF VAs relative to image base zero (RVA)",
        "hardware_accessed": False,
        "functions": [{"name": row["symbol"], "rva": hex(row["address"]), "size": row["size"],
                       "span_sha256": row["code_sha256"]} for row in fixture["functions"]],
        "instructions": evidence, "hidden_bindings": validate_widget_bindings(read),
        "separate_panel": {"name": "w890_vrm_module", "constructor_target_slice_rva": hex(other_start),
                           "size": other_end - other_start,
                           "span_sha256": hashlib.sha256(read(other_start, other_end - other_start)).hexdigest(),
                           "calls": calls, "performs_alternate_probe": False},
        "probe": {"target": 0xb4, "write_calls_rsi_rdx_rcx": EXPECTED_WRITES, "read_calls_rsi_rdx": [[1, 0]],
                  "complete_status_byte_cases": 256, "accepted_bytes": accepted},
        "legacy_quirk": [
            {"id": "w890_b4_probe_also_routes_b0", "rva": "0xa3ebc6",
             "observation": "A successful probe at 0xb4 routes both 0xb0 and 0xb4. No "
                            "independent 0xb0 status is requested before the first refresh."},
            {"id": "w890_probe_uses_status_after_unchecked_writes", "rva": "0x3a3d20",
             "observation": "The caller tests the read status byte after four writes, with no "
                            "per-write acknowledgement. In the discarded-writes-zero-status case "
                            "the supplied status still selects both alternate addresses."},
        ],
        "panel_cases": cases, "original_instruction_case_count": 256 + len(cases),
        "scope": "The constructor slice, all four VRM_PARENT and controller constructors, address setters "
                 "and is_device_ecsmb execute original instructions. Allocations, controller setup EC data, "
                 "EC RAM calls and Qt setHidden are simulated. Execution stops on first w890_mb::refresh. "
                 "A missing status is an emulator boundary only. Discarded writes model a bus with no effect "
                 "and a separately supplied status byte. No hardware timeout behavior is inferred.",
    }


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", type=Path)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--check", type=Path)
    args = parser.parse_args()
    report = replay(args.elf)
    if args.check and report != json.loads(args.check.read_text(encoding="utf-8")):
        raise SystemExit("W890 address-probe regression")
    output = json.dumps(report, indent=2) + "\n"
    if args.output:
        args.output.write_text(output, encoding="utf-8", newline="\n")
    else:
        print(output, end="")

#!/usr/bin/env python3
"""Replay tr5_mb2 construction through the first refresh call with synthetic EC and Qt."""

import argparse
import hashlib
import json
from pathlib import Path
import runpy

from capstone import Cs, CS_ARCH_X86, CS_MODE_64
from unicorn import Uc, UC_ARCH_X86, UC_MODE_64
from unicorn.x86_const import UC_X86_REG_RAX


HERE = Path(__file__).resolve().parent
EC = runpy.run_path(str(HERE / "replay-tr5-first-enable.py"))
TRX = runpy.run_path(str(HERE / "replay-board-trx50.py"))
BASE = EC["BASE"]
READ_ELF = runpy.run_path(str(HERE / "replay-board-w890.py"))["elf_reader"]
CTOR = "tr5_mb2::tr5_mb2"
PROBE = "is_device_ecsmb"
STEP = "set_cg_fd1_stepsize"
FUNCTIONS = {
    CTOR: TRX["NATIVE"][CTOR], PROBE: TRX["NATIVE"][PROBE],
    STEP: (0x3a50a0, 0x59),
    "Rd_ECSMB_Word": TRX["NATIVE"]["Rd_ECSMB_Word"],
    "comby::get_16bit": TRX["NATIVE"]["comby::get_16bit"],
    **{name: EC["NATIVE"][name] for name in EC["REA_EXPORTS"].values()},
}
BOUNDARIES = {
    0xd44660: "QWidget", 0x25d070: "RW_MMIO_AMD", 0x14c6b0: "allocate",
    0x9c9ee0: "setupUi", 0x142ec90: "ascii", 0xd33800: "set_title",
    0xd2b8d0: "set_hidden", 0x3a4770: "Wr_ECSMB_Byte",
    0x3a4900: "Wr_ECSMB_Word", 0x9cd670: "refresh",
}
ANCHORS = (
    0x9ce293, 0x9ce2b1, 0x9ce31d, 0x9ce324, 0x9ce326, 0x9ce330, 0x9ce337,
    0x9ce339, 0x9ce340, 0x9ce367, 0x9ce373, 0x9ce37a, 0x9ce38b, 0x9ce392,
    0x3a3cdd, 0x3a3cef, 0x3a3d00, 0x3a3d11, 0x3a3d20, 0x3a3d25, 0x3a3d27,
    0x3a50b7, 0x3a50c6, 0x3a50d5, 0x3a50dc, 0x3a50f4,
    0x3a42fa, 0x3a430b, 0xa7d9d3, 0xa7d9da,
)
HIDE = {0x188: "label_45", 0x160: "d1_6"}
PAGES = {1: {0xc0: 0x1122, 0xc2: 0x3344}, 2: {0xc0: 0x2415, 0xc2: 0x7788}}
# Digests computed directly from REA read_bytes in the shared R4 sparse view.
# Replay rechecks these independently against the ELF used for execution.
REA_READS = (
    (PROBE, "304e1ccb3df978a756f520af88949cb06b3b6bd1943a39e84d108577b5133185",
     "ev_e07845bf2ad8051174f5c7affda2698b3fb4cbce6fe4795e4ccb354a34ab70b2"),
    (CTOR, "64f6f9d58cbc263f4f6ecda89d6447a84b8535302f132a236f9bb065bec4aa9f",
     "ev_93850a9e444cd7253bcd9a4d22f17fb5f4fa76775ef76986b56649d607507f4e"),
    (STEP, "e50d3a209ec61f95c0367351d1e3ba5576addc57d4ef297dae3d416257431230",
     "ev_6ac5f8a73c07d738d1818d9c745b1938e7a835aec941f7658a4184dc01053d35"),
)


def checked(condition, explanation):
    if not condition:
        raise ValueError(explanation)


def fixture(read):
    functions = []
    for name, (address, length) in FUNCTIONS.items():
        data = read(address, length)
        functions.append({"symbol": name, "address": address, "size": length, "code_hex": data.hex(),
                          "code_sha256": hashlib.sha256(data).hexdigest(), "calls": []})
    functions[0]["calls"] = [{"target": address, "symbols": [name]} for address, name in BOUNDARIES.items()]
    checked(read(0x166235a, 7) == b"TR5 MB\0", "wrong panel title")
    return {"functions": functions, "literals": [{"address": 0x166235a, "text": "TR5 MB"}], "objects": {}}


def rea_evidence(read):
    observations = []
    for name, digest, identifier in REA_READS:
        address, length = FUNCTIONS[name]
        checked(hashlib.sha256(read(address, length)).hexdigest() == digest, name + ": REA/source byte mismatch")
        observations.append({"function": name, "va": hex(address), "length": length,
                             "bytes_sha256": digest, "evidence_id": identifier})
    return {
        "provider": "REA 7.0.0 / Ghidra 12.2",
        "view": "r4-elf-panel.dll", "view_image_base": "0x100000",
        "view_sha256": "6950074da29d5dd27ea4ff8d54bed1d7829acd6370b5c1d89db36cd23164ade0",
        "read_bytes": observations,
        "inspect_native_instruction": {
            "status": "not-in-listing",
            "observations": {
                "0x3a3d25": "ev_728dd7847b04f547c17a8616b588e32e67a6fa62b4342ea2dabc43801131c6f5",
                "0x9ce326": "ev_bb3b80912a1b27e050b0acee8d5297534d4843cf78f33765ed97b8d950543b22",
                "0x3a50d5": "ev_ac58f677d954edbab229f02e050699eeef18f8f7445956ec6cc1712262b74280",
            },
        },
        "instruction_decoder": "Capstone on original ELF bytes; REA supplied bytes at matching VAs.",
    }


class Constructor(EC["FirstApply"]):
    def __init__(self, original, statuses, **options):
        super().__init__(original, [], {"initial": [], "checked": False})
        self.statuses = statuses
        self.options = options
        self.phase = ""
        self.sequence = []
        self.probes = []
        self.page = 1
        self.pages = {p: dict(words) for p, words in PAGES.items()}
        self.smb = []
        self.pending = None

    def prepare(self, symbol):
        self.panel_object = self.alloc(0xf8)
        self.uc.mem_write(self.panel_object, b"\xa5" * 0xf8)
        self.reg("rdi", self.panel_object)
        self.reg("rsi", 0)

    def hook(self, uc, pc, size, unused):
        if pc == FUNCTIONS[PROBE][0]:
            address = self.reg("rdi")
            self.phase = f"probe_{address:02x}"
            self.sequence.append(self.phase)
            self.probes.append({"address": address, "writes": [], "status": None, "read_count": 0})
        elif pc == FUNCTIONS[STEP][0]:
            self.phase = "step_size"
            self.sequence.append(self.phase)
        elif pc == 0x9cd670:
            checked(self.reg("rdi") == self.panel_object, "refresh called on a different object")
            self.sequence.append("refresh")
            self.stop("first refresh entered")
            return
        super().hook(uc, pc, size, unused)

    def output_byte(self, port, value):
        if (port == 0x62 and self.command == 0x81 and self.expect_data and self.index != 0xff
                and self.phase.startswith("probe_")):
            self.probes[-1]["writes"].append([self.bank, self.index, value])
        super().output_byte(port, value)

    def input_byte(self, pc, port):
        if (pc, port) == (0xa7d8c8, 0x66):
            return 0
        checked(self.active == ("read", 0, self.index) and self.bank == 0, "unexpected EC reply address")
        if self.phase.startswith("probe_"):
            checked(self.index == 1, "probe read a register other than status")
            idx = len(self.probes) - 1
            reply = self.statuses[idx] if idx < len(self.statuses) else None
        else:
            checked(self.phase == "step_size" and self.index in (1, 4, 5), "unexpected step-size data read")
            # The simulated word-read completes immediately at status bit 7.
            # Missing low/high data then leaves the *banked EC* OBF poll pending.
            word = self.pages[self.page][0xc0].to_bytes(2, "little")[:self.options.get("c0_bytes", 2)]
            reply = 0x80 if self.index == 1 else (word[self.index - 4] if self.index - 4 < len(word) else None)
        if (pc, port) == (0xa7d9d3, 0x66):
            self.polls += 1
            if reply is None and self.polls == 8:
                self.pending = [self.phase, self.index]
                self.stop("waiting for EC data")
            return int(reply is not None and self.polls > self.options.get("obf_delay", 0))
        checked((pc, port) == (0xa7d9e8, 0x62) and reply is not None, "unexpected data-port instruction")
        if self.phase.startswith("probe_"):
            probe = self.probes[-1]
            probe.update(status=reply, read_count=probe["read_count"] + 1, obf_polls=self.polls)
        elif self.index in (4, 5):
            self.smb.append(["read C0 low" if self.index == 4 else "read C0 high", self.page, reply])
        return reply

    def external(self, name):
        receiver, arg, extra = (self.reg(reg) for reg in ("rdi", "rsi", "rdx"))
        if name == "allocate":
            checked(receiver == 0x200, "unexpected UI allocation size")
            self.ret(self.alloc(receiver))
            return
        if name == "setupUi":
            for offset in HIDE:
                widget = self.alloc(8)
                self.widgets[widget] = offset
                self.put64(receiver + offset, widget)
        elif name == "set_title":
            checked(self.texts[self.u64(arg)] == "TR5 MB", "wrong constructor window title")
        elif name == "set_hidden":
            checked(arg == 1, "unexpected visibility request")
            self.sequence.append("hide " + HIDE[self.widgets[receiver]])
        elif name in ("Wr_ECSMB_Byte", "Wr_ECSMB_Word"):
            checked(receiver == 0xd2 and self.phase == "step_size", "wrong step-size SMB target")
            accepted = arg not in self.options.get("reject", ())
            if name == "Wr_ECSMB_Byte":
                checked((arg, extra) == (0xfd, 2), "wrong FD1 page select")
                self.smb.append(["page request", extra, accepted])
                if accepted:
                    self.page = extra
            else:
                checked(arg in (0xc0, 0xc2), "wrong FD1 word register")
                self.smb.append([f"write {arg:02X}", self.page, extra, accepted])
                if accepted:
                    self.pages[self.page][arg] = extra
        elif name == "ascii":
            super().external(name)
            return
        elif name not in ("QWidget", "RW_MMIO_AMD"):
            raise ValueError("unexpected boundary: " + name)
        self.ret()


def status_truth_table(read):
    # legacy_quirk: a returned byte of zero passes even with completion bit 7 clear.
    # Execute the actual TEST and SETE for every byte with high RAX bits nonzero.
    start = 0x3a3d25
    code = read(start, 5)
    checked(code == bytes.fromhex("a81f0f94c0"), "status predicate instructions changed")
    cpu = Uc(UC_ARCH_X86, UC_MODE_64)
    cpu.mem_map(start & ~0xfff, 0x1000)
    cpu.mem_write(start, code)
    present = []
    for value in range(256):
        cpu.reg_write(UC_X86_REG_RAX, 0x123400 | value)
        cpu.emu_start(start, start + len(code))
        result = cpu.reg_read(UC_X86_REG_RAX)
        checked(result == (0x123400 | int((value & 31) == 0)), f"unexpected result for {value:#x}")
        if result & 1:
            present.append(hex(value))
    return {"cases_passed": 256, "present_status_bytes": present}


def wrx_menu_route(read):
    menu = runpy.run_path(str(HERE / "emulate-legacy-menu-routing.py"))
    original = menu["load_fixture"]()
    for fn in original["functions"]:
        checked(read(fn["address"], fn["size"]) == bytes.fromhex(fn["code_hex"]),
                "menu fixture differs from source ELF: " + fn["symbol"])
    board = "Pro WS WRX90E-SAGE SE"
    machine = menu["MenuMachine"](original, {"vendor": 0x1022, "board": board})
    result = machine.run(menu["AMD"])
    checked(result["outcome"] == "returned" and [p["panel"] for p in machine.panels] == ["tr5_mb2"]
            and result["searches"][-1] == "WRX90E", "WRX90E fixture did not reach the shared panel")
    call_site = machine.panels[0]["call_site"]
    call_bytes = read(call_site, 5)
    checked(call_bytes[0] == 0xe8 and call_site + 5 + int.from_bytes(call_bytes[1:], "little", signed=True)
            == FUNCTIONS[CTOR][0], "menu constructor target differs")
    return {"pci_vendor": "0x1022", "dmi": board, "menu": menu["AMD"], "menu_rva": hex(machine.entries[menu["AMD"]]),
            "dmi_searches": result["searches"], "call_rva": hex(call_site), "call_bytes": call_bytes.hex(),
            "target": CTOR, "target_rva": hex(FUNCTIONS[CTOR][0])}


def exercise(original, label, statuses, **options):
    machine = Constructor(original, statuses, **options)
    native = machine.run(CTOR, instruction_limit=20000)
    d2 = (statuses[0] & 31) == 0 if statuses else None
    complete_word = options.get("c0_bytes", 2) == 2
    reaches_6c = d2 is False or (d2 is True and complete_word)
    second = (statuses[1] & 31) == 0 if reaches_6c and len(statuses) == 2 else None
    sequence = ["probe_d2"]
    if d2 is True:
        sequence.append("step_size")
    if d2 is False:
        sequence.extend(["hide label_45", "hide d1_6"])
    if reaches_6c:
        sequence.append("probe_6c")
    if second is not None:
        sequence.append("refresh")
    checked(sequence == machine.sequence, label + ": UI/transaction order")
    flags = [machine.uc.mem_read(machine.panel_object + k, 1)[0] for k in (0xe9, 0x30)]
    checked(flags == [int(d2 is False), int(second is True)], label + ": constructor flags")
    targets = [0xd2, 0x6c] if reaches_6c else [0xd2]
    checked([p["address"] for p in machine.probes] == targets, label + ": probe targets")
    for i, probe in enumerate(machine.probes):
        target = targets[i]
        checked(probe["writes"] == [[0, 0x28, 0], [0, 2, target], [0, 3, 0], [0, 0, 7]],
                label + ": EC bank/register/value sequence")
        checked(probe["status"] == (statuses[i] if i < len(statuses) else None), label + ": raw status")
        checked(probe["read_count"] == int(i < len(statuses)), label + ": single probe status read")
        if i < len(statuses):
            checked(probe["obf_polls"] == 1 + options.get("obf_delay", 0), label + ": delayed EC data")
    expected_smb = []
    pages = {p: dict(words) for p, words in PAGES.items()}
    if d2 is True:
        accepted = 0xfd not in options.get("reject", ())
        # legacy_quirk: the native helper proceeds after every returned write with no readback.
        page = 2 if accepted else 1
        expected_smb.append(["page request", 2, accepted])
        old_word = pages[page][0xc0]
        for i, byte in enumerate(old_word.to_bytes(2, "little")[:options.get("c0_bytes", 2)]):
            expected_smb.append([("read C0 low", "read C0 high")[i], page, byte])
        if complete_word:
            for reg, word in ((0xc0, old_word | 0x280), (0xc2, 0x60)):
                accepted = reg not in options.get("reject", ())
                expected_smb.append([f"write {reg:02X}", page, word, accepted])
                if accepted:
                    pages[page][reg] = word
    checked(machine.smb == expected_smb and machine.pages == pages, label + ": FD1 read/modify/write")
    expected_pending = None
    if d2 is None:
        expected_pending = ["probe_d2", 1]
    elif d2 and not complete_word:
        expected_pending = ["step_size", 4 + options["c0_bytes"]]
    elif second is None:
        expected_pending = ["probe_6c", 1]
    checked(machine.pending == expected_pending, label + ": missing capture boundary")
    checked(native["outcome"] == ("waiting for EC data" if expected_pending else "first refresh entered"),
            label + ": unexpected end of emulation")
    return {"case": label, "probe_status_prefix": statuses, **options, "calls_and_ui": machine.sequence,
            "observed_statuses": [p["status"] for p in machine.probes], "step_smb": machine.smb,
            "this_e9_30": flags, "pending_stage_reg": machine.pending, "outcome": native["outcome"]}


def replay(elf):
    read = READ_ELF(elf)
    original = fixture(read)
    cases = [
        ("both missing completion bit", [0, 0], {}),
        ("D2 absent, alternate VRM present", [0x01, 0x80], {}),
        ("D2 present, alternate VRM absent", [0x80, 0x81], {}),
        ("all ones are returned data", [0xff, 0xff], {}),
        ("unrelated upper bits and delayed EC delivery", [0x60, 0xa0], {"obf_delay": 3}),
        ("no D2 status byte", [], {}),
        ("no second status after hiding CLK0", [0x01], {}),
        ("no second status after completing step size", [0x00], {}),
        ("C0 low byte missing", [0x80, 0x00], {"c0_bytes": 0}),
        ("C0 high byte missing", [0x80, 0x00], {"c0_bytes": 1}),
        ("rejected FD select leaves step writes on previous page", [0x80, 0x81], {"reject": [0xfd]}),
        ("C0 refuses and C2 accepts", [0x80, 0x00], {"reject": [0xc0]}),
        ("C0 accepts and C2 refuses", [0x80, 0x00], {"reject": [0xc2]}),
        ("all step writes refused and 6c still probed", [0x80, 0x00], {"reject": [0xfd, 0xc0, 0xc2]}),
    ]
    decoder = Cs(CS_ARCH_X86, CS_MODE_64)
    instructions = []
    for address in ANCHORS:
        insn = next(decoder.disasm(read(address, 15), address, count=1))
        instructions.append({"rva": hex(address), "bytes": insn.bytes.hex(),
                             "instruction": f"{insn.mnemonic} {insn.op_str}"})
    widgets = runpy.run_path(str(HERE / "replay-trx50-full-refresh.py"))["verify_widget_names"](read)
    hidden_widgets = [row for row in widgets if int(row["ui_offset"], 16) in HIDE]
    checked({int(row["ui_offset"], 16): row["object"] for row in hidden_widgets} == HIDE,
            "unexpected Qt object name for a hidden widget")
    return {
        "schema": 1, "board_fixture": wrx_menu_route(read),
        "module": "OCPak_1506/octool-linux/octool", "source_sha256": BASE.SOURCE_SHA,
        "coordinates": "ELF64 ET_DYN, first PT_LOAD at zero; all RVAs here equal original link-time VAs.",
        "rea": rea_evidence(read), "hidden_object_bindings": hidden_widgets,
        "functions": [{"name": fn["symbol"], "rva": hex(fn["address"]), "bytes": fn["size"],
                       "sha256": fn["code_sha256"]} for fn in original["functions"]],
        "instructions": instructions,
        "scope": "Original constructor, is_device_ecsmb, set_cg_fd1_stepsize, word reader, "
                 "banked EC wrappers and port instructions. Qt, FD page/word writes and port data are "
                 "simulated. The first refresh is an observed call boundary. Eight empty OBF polls bound "
                 "the test of the original back edge, not a program timeout. No hardware was accessed.",
        "probe_writes_bank_reg_value": ["00:28=00", "00:02=target", "00:03=00", "00:00=07"],
        "probe_read": "00:01 once per target after those writes; OBF polls are transport-level polls.",
        "legacy_quirk": [
            {"behavior": "The probe interprets low five bits only, including a returned zero without bit 7.",
             "rva": "0x3a3d25"},
            {"behavior": "After a returned FD page/word write the constructor proceeds without verifying it. "
                         "Rejected page selection sends C0/C2 to the previous page in the simulated device.",
             "rvas": ["0x3a50b7", "0x3a50dc", "0x3a50f4", "0x9ce330"]},
        ],
        "status_predicate": status_truth_table(read),
        "constructor_cases_passed": len(cases),
        "cases": [exercise(original, label, statuses, **opts) for label, statuses, opts in cases],
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", required=True, type=Path)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--check", type=Path)
    args = parser.parse_args()
    result = replay(args.elf)
    if args.check:
        checked(result == json.loads(args.check.read_bytes()), "checked-in constructor evidence differs")
    if args.output:
        args.output.write_bytes((json.dumps(result, indent=2) + "\n").encode("utf-8"))
    print(f"{result['constructor_cases_passed']} original constructors; 256 returned probe statuses")


if __name__ == "__main__":
    main()

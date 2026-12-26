#!/usr/bin/env python3
"""Replay the W890 motherboard Vcore2 read from the original ELF through Qt publication."""
import argparse
from collections import Counter
import hashlib
import json
from pathlib import Path
import runpy
import struct

from capstone import Cs, CS_ARCH_X86, CS_MODE_64


TOOLS = Path(__file__).resolve().parent
probe = runpy.run_path(str(TOOLS / "replay-r4-w890-address-probe.py"))
w890 = probe["w890"]

MB = 0xa3e080
PARENT = 0x3cc420
READER = 0x3cc0e0
BLOCK = 0x3a55f0
WORD = 0x3a4250
GNR = 0x1c7c641
WORD_FACTOR = 0x1620910
STOP = 0x3acd20
START = 0x3acd70
UI = {0x118: "label_9", 0xc8: "label_18"}
FUNCTIONS = {
    "w890_mb::refresh": (MB, MB + 2565),
    "VRM_PARENT::rd_vcore2": (PARENT, PARENT + 350),
    "vrm1929::rd_vcore2": (READER, READER + 826),
    "Rd_ECSMB_Block": (BLOCK, BLOCK + 375),
    "Rd_ECSMB_Word": (WORD, WORD + 254),
    "comby::get_16bit": (0x4b15c0, 0x4b15d0),
}
QUIRKS = ["w890_vcore2_short_block_skips_clear_and_ec_restore",
          "w890_cd_block_ready_ignores_status_code", "w890_cd_block_ready_on_poll_51_reissues",
          "w890_cd_block_timeout_reads_four", "w890_b0_voltage_request_ignores_refused_page"]
ANCHORS = {
    0xa3eb68: "Construct the 0x78d motherboard controller",
    0x3ba22b: "Derived constructor initially puts zero in the CD-mode member",
    0x3ba2a7: "Read constructor page zero VOUT_MODE",
    0x3ba2ba: "Force the exponent to the signed range -32..-1",
    0x3ba2c0: "Save page zero exponent",
    0x3ba2cb: "Save page zero format",
    0x3ba2e4: "Read constructor page one VOUT_MODE",
    0x3ba2f7: "Save page one format", 0x3ba304: "Save page one exponent",
    0x3acd04: "Address override touches address only",
    0xa3e192: "First rd_vcore2 call, panel member 0x38",
    0x3cc574: "Class 0x789 dispatch to vrm1929",
    0x3cc12e: "Controller mode selector, independent of the VOUT_MODE exponents",
    0x3cc142: "Address of GLOBAL_IS_GNR_SP", 0x3cc14c: "Choose GNR address-dependent conversion",
    0x3cc164: "Select page one", 0x3cc18e: "Initialize CD request 00 00 00 20",
    0x3cc1c0: "Write request", 0x3cc1db: "Read four CD bytes",
    0x3a5674: "Start EC block-read command 0x0b",
    0x3a5680: "Give up waiting at counter 51", 0x3a56a1: "Only the sign bit of status is consumed",
    0x3a56a5: "Reissue when ready with counter 50", 0x3a56d4: "Rewrite requested length",
    0x3a570c: "Read a data byte from bank 4+i", 0x3a56fb: "Iterate for requested count",
    0x3cc254: "Require index 3 to exist", 0x3cc25e: "Little-endian data word at byte two",
    0x3cc27a: "Mask to twelve bits", 0x3cc281: "Multiply by five or ten",
    0x3cc28b: "Zero code returns zero", 0x3cc2a8: "Clear CD selector with four zeros",
    0x3cc2d9: "Restore EC gate to two", 0x3cc320: "Special GNR address A4",
    0x3cc331: "Special GNR address B0", 0x3cc33b: "Ten-count GNR slope",
    0x3cc368: "Controller alternate mode reads word 0x21",
    0x3cc37f: "Multiply word by fixed 3.90625", 0x3cc3b7: "Truncate to int",
    0x3cc3ef: "Failed vector index is always three", 0x3cc3fd: "Throw at short vector",
    0x16bab3: "Cold cleanup destroys byte vector", 0x16babb: "Cold cleanup resumes unwinding",
    0xa3e1c2: "Second rd_vcore2 call on the AC object",
    0xa3e22a: "Last OCP call before any Qt publication",
    0xa3e25c: "First Qt setter", 0xa3e2ac: "Second setter writes first returned Vcore2",
    0xa3e3d1: "Sixth setter writes AC Vcore2",
    0xa3abb8: "UI+0x118 objectName literal", 0xa3a551: "UI+0xc8 objectName literal",
}


class Constructor(probe["Panel"]):
    """Execute the real board constructor with distinct page zero/one VOUT_MODE bytes."""
    def __init__(self, code, read, status, modes):
        super().__init__(code, read, status)
        self.modes = modes
        self.page = {}

    def external(self, name):
        pc = int(name, 16)
        a, b, c = (self.reg(key) for key in ("rdi", "rsi", "rdx"))
        if not self.probing and pc == 0x3a4770 and b == 0:
            self.page[a] = c
        if not self.probing and pc == 0x3a4180:
            assert b == 0x20
            self.ret(0x18 if a == 0x80 else self.modes[self.page[a]])
        else:
            super().external(name)


def vout_details(blob):
    return {"controller_mode": blob[0x209], "address": blob[0x20a],
            "exponents": [struct.unpack_from("<i", blob, k)[0] for k in (0x238, 0x244)],
            "formats": [struct.unpack_from("<i", blob, k)[0] for k in (0x240, 0x24c)]}


def construct(code, read, status, modes):
    m = Constructor(code, read, status, modes)
    assert m.run("motherboard_construct_targets", instruction_limit=32000)["outcome"] == "motherboard-refresh-entry"
    members = (0x38, 0x48)
    images = [bytes(m.uc.mem_read(m.u64(m.u64(m.output + off) + 8), 0x258)) for off in members]
    expected_exp = [(v & 31) - 32 for v in modes]
    details = [vout_details(image) for image in images]
    for row, address in zip(details, (0xa4 if status & 31 else 0xb0, 0xac)):
        assert row == {"controller_mode": 1, "address": address, "exponents": expected_exp,
                       "formats": [v >> 5 for v in modes]}
    return images, {"probe_status": status, "constructor_vout_mode_at_6c": modes, "objects": details}


def input_row(name, *, probe_status=0x40, modes=(0xf8, 0x41), gnr=True, **changes):
    return {"name": name, "probe_status": probe_status, "vout_modes": list(modes),
            "global_gnr": gnr, **changes}


class Refresh(w890.base.Machine):
    """Actual panel and reader bytes; only the selected backend/Qt/allocator boundary is intercepted."""
    def __init__(self, code, read, objects, inputs):
        super().__init__(code, {})
        self.read, self.objects, self.case = read, objects, inputs
        self.ui_offsets = {}
        self.strings = {}
        self.qt = []
        self.events = []
        self.out_values = []
        self.gate = 2
        self.rail = -1
        self.devices = {}
        self.transfer = None
        self.range_error = None

    def prepare(self, symbol):
        ui = self.alloc(0x290)
        self.put64(self.output + 0x50, ui)
        for offset in range(0, 0x290, 8):
            widget = self.alloc(8)
            self.put64(ui + offset, widget)
            self.ui_offsets[widget] = offset
        self.map(GNR, 1)
        self.uc.mem_write(GNR, bytes([self.case["global_gnr"]]))
        self.map(WORD_FACTOR, 8)
        self.uc.mem_write(WORD_FACTOR, self.read(WORD_FACTOR, 8))
        for index, image in enumerate(self.objects):
            parent, chip = self.alloc(16), self.alloc(len(image))
            self.put64(self.output + (0x38 if index == 0 else 0x48), parent)
            self.put32(parent + 4, 0x789)
            self.put64(parent + 8, chip)
            self.uc.mem_write(chip, image)
            if index == 0 and self.case.get("force_word21"):
                self.uc.mem_write(chip + 0x209, bytes(1))
            for slot, expected in ((0xa0, STOP), (0x260, START)):
                entry = self.u64(chip) + slot
                value = self.read(entry, 8)
                assert struct.unpack("<Q", value)[0] == expected
                self.map(entry, 8)
                self.uc.mem_write(entry, value)
            self.devices[image[0x20a]] = self.case.get("initial_page", 0) if index == 0 else 0

    def vector(self, obj):
        start, end = self.u64(obj), self.u64(obj + 8)
        return bytes(self.uc.mem_read(start, end - start)) if start != end else b""

    def put_vector(self, obj, data):
        address = self.alloc(len(data)) if data else 0
        if data:
            self.uc.mem_write(address, data)
        self.uc.mem_write(obj, struct.pack("<QQQ", address, address + len(data), address + len(data)))

    def payload(self):
        # Each case supplies a byte vector (or EC DATA registers) for its effective page.
        rail = "first" if self.rail == 0 else "ac"
        page = self.devices[self.address]
        default = [[0x11, 0x22, 0xac, 0xf0], [0x33, 0x44, 0x55, 0x84]]
        return bytes(self.case.get(rail + "_pages", default)[page])

    def hook(self, uc, pc, size, data):
        if pc == READER:
            self.rail += 1
            self.address = self.uc.mem_read(self.reg("rdi") + 0x20a, 1)[0]
            self.events.append(["reader", self.address])
        elif pc in (0xa3e197, 0xa3e1c7):
            self.out_values.append(self.reg("rax") & 0xffffffff)
        elif pc in (BLOCK, WORD):
            first = self.rail == 0
            boundary = self.case.get("first_boundary" if first else "ac_boundary", "vector")
            if pc == BLOCK:
                assert (self.reg("rsi"), self.reg("rdx"), self.reg("rcx")) == (self.address, 0xcd, 4)
            else:
                assert (self.reg("rdi"), self.reg("rsi")) == (self.address, 0x21)
            self.events.append(["read-block" if pc == BLOCK else "read-word", self.address,
                                self.devices[self.address], boundary if pc == BLOCK else "registers"])
            if pc == BLOCK and boundary == "vector":
                destination = self.reg("rdi")
                self.put_vector(destination, self.payload())
                self.ret(destination)
                return
            if pc == BLOCK and boundary == "unobserved":
                self.stop("capture-ended-before-vector")
                return
            self.transfer = {"launches": 0, "polls": 0, "delays": 0, "data_banks": [],
                             "kind": "word" if pc == WORD else "block", "length_writes": 0}
        elif pc == 0xa3e22a and self.case.get("late_ocp_cut"):
            self.stop("capture-ended-before-final-ocp")
            return
        super().hook(uc, pc, size, data)

    def external(self, name):
        pc = int(name, 16)
        a, b, c, d = (self.reg(k) for k in ("rdi", "rsi", "rdx", "rcx"))
        if pc == 0x4b2950:
            if (b, c) == (0, 4):
                self.gate = d
                self.events.append(["gate", d])
            else:
                t = self.transfer
                assert c == 0 and b in (2, 3, 0x24, 0)
                expect = {2: self.address, 3: 0x21 if t["kind"] == "word" else 0xcd,
                          0x24: 4, 0: 9 if t["kind"] == "word" else 11}
                assert d == expect[b]
                if b == 0:
                    t["launches"] += 1
                if b == 0x24:
                    t["length_writes"] += 1
        elif pc == 0x4b2920:
            t = self.transfer
            assert c == 0
            if b == 1:
                statuses = self.case.get("statuses", [0x80])
                if t["polls"] == len(statuses):
                    self.stop("capture-ended-before-next-status")
                    return
                value = statuses[t["polls"]]
                t["polls"] += 1
            else:
                assert 4 <= b <= 7
                blob = self.payload()
                if b - 4 >= len(blob):
                    self.stop("capture-ended-before-ec-data-" + str(b))
                    return
                t["data_banks"].append(b)
                value = blob[b - 4]
            self.ret(value)
            return
        elif pc == 0x14c0a0:
            assert a == 100
            self.transfer["delays"] += 1
        elif pc == 0x3a4770:
            assert b == 0 and c == 1 and a == self.address and self.gate == 0
            accepted = self.rail == 1 or self.case.get("selection_accepted", True)
            if accepted:
                self.devices[a] = c
            self.events.append(["select", a, c, accepted, self.devices[a]])
        elif pc == 0x3a4e80:
            value = list(self.vector(c))
            assert (a, b, d, self.gate) == (self.address, 0xcd, 4, 0)
            assert value in ([0, 0, 0, 32], [0, 0, 0, 0])
            self.events.append(["write-cd", a, self.devices[a], value])
        elif pc == 0x28cdd0:
            assert b == self.u64(a + 8)
            self.put_vector(a, self.vector(a) + bytes(self.uc.mem_read(c, 1)))
        elif pc == 0x3ae590:
            self.put_vector(a, bytes(self.uc.mem_read(b, c - b)))
        elif pc == 0x14a360:
            self.range_error = {"index": b, "length": c}
            self.stop("vector-range-error")
            return
        elif pc == 0x14c6b0:
            self.ret(self.alloc(a))
            return
        elif pc == 0x14a2a0:
            pass
        elif pc in (0x3a4180, 0x3ce3a0, 0x432770, 0x3cc950, 0x3bff40, 0x3c0230):
            # Independent voltage, clock, loadline and OCP callbacks return labeled synthetic values.
            self.ret({0x3a4180: 1, 0x3ce3a0: 222, 0x432770: 333, 0x3cc950: 444,
                      0x3bff40: 555, 0x3c0230: 666}[pc])
            return
        elif pc == 0x1431cd0:
            assert c == 10
            descriptor = self.alloc(8)
            self.put32(descriptor, -1)
            self.put64(a, descriptor)
            self.strings[descriptor] = str(w890.signed32(b))
        elif pc == 0xdd6610:
            self.qt.append((self.ui_offsets[a], self.strings[self.u64(b)]))
        else:
            raise ValueError(f"Unexpected original call {pc:#x} from {self.u64(self.reg('rsp')):#x}")
        self.ret()


def sample_matrix():
    # High-level vectors run separately from the actual fixed-length EC helper.
    for status in (0x40, 0xe1):
        for gnr in (False, True):
            for modes in ((0xf8, 0x41), (0, 0xff)):
                for word in (0, 1, 0x0100, 0x0fff, 0xf000, 0xf123):
                    data = [0xee, 0x0f, word & 255, word >> 8]
                    yield input_row(f"conversion-{status:02x}-{int(gnr)}-{modes[0]:02x}-{word:04x}",
                                    probe_status=status, gnr=gnr, modes=modes, first_pages=[data, data])
        for length in range(9):
            data = [0xab, 0xda, 0x11, 0xf2, 0x98, 0x76, 0x54, 0x32][:length]
            yield input_row(f"vector-{status:02x}-len-{length}", probe_status=status, first_pages=[[], data])
        for prior in (0, 1):
            for accepted in (False, True):
                yield input_row(f"page-{status:02x}-{prior}-{int(accepted)}", probe_status=status,
                                initial_page=prior, selection_accepted=accepted)
        for reply_status in range(0x80, 0xa0):
            yield input_row(f"ready-{status:02x}-{reply_status:02x}", probe_status=status,
                            first_boundary="registers", statuses=[reply_status])
        for wait in (0, 1, 49, 50, 51, 52):
            statuses = [0x1f] * wait + [0x9f, 0xff]
            if wait == 52:
                statuses = statuses[:52]
            yield input_row(f"poll-{status:02x}-{wait}", probe_status=status,
                            first_boundary="registers", statuses=statuses)
        yield input_row(f"repeat-{status:02x}", probe_status=status, first_boundary="registers",
                        statuses=([0x7f] * 50 + [0xe1]) * 2 + [0xc0])
        yield input_row(f"missing-status-{status:02x}", probe_status=status,
                        first_boundary="registers", statuses=[0x01] * 17)
        yield input_row(f"absent-{status:02x}", probe_status=status, first_boundary="unobserved")
        for length in range(4):
            data = [5, 6, 0x11, 0xf2][:length]
            yield input_row(f"missing-register-{status:02x}-{length}", probe_status=status,
                            first_boundary="registers", first_pages=[[], data], statuses=[0xbf])
            yield input_row(f"later-ac-short-{status:02x}-{length}", probe_status=status,
                            ac_pages=[[], data])
        yield input_row(f"late-ocp-{status:02x}", probe_status=status, late_ocp_cut=True)
        for value in (0, 1, 127, 255, 256, 0x8000, 0xffff):
            data = [value & 255, value >> 8]
            yield input_row(f"counterfactual-word21-{status:02x}-{value:04x}", probe_status=status,
                            force_word21=True, first_pages=[[], data], statuses=[0x9f])


def verify(machine, case, result):
    values = machine.out_values
    by_widget = {UI[o]: val for o, val in machine.qt if o in UI}
    if result == "returned":
        assert len(machine.qt) == 19 and len(values) == 2
        assert [UI[machine.qt[i][0]] for i in (1, 5)] == ["label_9", "label_18"]
        assert by_widget == dict(zip(UI.values(), map(str, values))) and machine.gate == 2
    else:
        assert not machine.qt
    if result == "vector-range-error":
        assert machine.range_error == {"index": 3, "length": len(machine.payload())}
        assert machine.gate == 0 and machine.events[-1][0] == "read-block"
    if result.startswith("capture-ended-before-ec-data") or result == "capture-ended-before-next-status":
        assert machine.gate == 0 and not machine.range_error
    for index, raw in enumerate(values):
        end = next(e for e in machine.events if e[0] == "reader" and e[1] == (0xac if index else machine.objects[0][0x20a]))
        addr = end[1]
        pages = case.get(("first" if index == 0 else "ac") + "_pages", [[0x11, 0x22, 0xac, 0xf0], [0x33, 0x44, 0x55, 0x84]])
        page = machine.devices[addr]
        data = bytes(pages[page])
        if index == 0 and case.get("force_word21"):
            expected = int(int.from_bytes(data[:2], "little") * 3.90625)
        else:
            expected = int.from_bytes(data[2:4], "little") & 0xfff
            if expected:
                slope, offset = (10, 490) if case["global_gnr"] and addr in (0xa4, 0xb0) else (5, 245)
                expected = expected * slope + offset
            assert ["write-cd", addr, page, [0, 0, 0, 0]] in machine.events
        assert raw == expected, (case["name"], index, raw, expected)
    t = machine.transfer
    if t:
        if result == "returned":
            assert t["data_banks"] == ([4, 5] if case.get("force_word21") else [4, 5, 6, 7])
            if not case.get("force_word21"):
                assert t["length_writes"] == t["launches"] + 1
        if result == "returned" and case["name"].startswith("poll-"):
            wait = int(case["name"].split("-")[-1])
            assert t["polls"] == (52 if wait == 52 else wait + (2 if wait == 50 else 1))
            assert t["delays"] == min(wait, 51) and t["launches"] == (2 if wait == 50 else 1)
        if case["name"].startswith("repeat-"):
            assert (t["launches"], t["polls"], t["delays"]) == (3, 103, 100)
    return {"outcome": result, "gate": machine.gate, "events": machine.events, "returned_readers": values,
            "range_error": machine.range_error, "ec_read": t, "qt_setters": len(machine.qt), "published": by_widget}


def investigate(elf):
    read = w890.elf_reader(elf)
    code = w890.instruction_fixture(read, FUNCTIONS)
    init_code = w890.instruction_fixture(read, probe["SPANS"])
    assert struct.unpack("<d", read(WORD_FACTOR, 8))[0] == 3.90625
    for site, label in ((0xa3abb8, "label_9"), (0xa3a551, "label_18")):
        op = read(site, 7)
        assert read(site + 7 + struct.unpack("<i", op[3:])[0], len(label) + 1) == label.encode() + b"\x00"
    cases, constructed = [], {}
    for inputs in sample_matrix():
        pair = inputs["probe_status"], tuple(inputs["vout_modes"])
        if pair not in constructed:
            constructed[pair] = construct(init_code, read, *pair)
        m = Refresh(code, read, constructed[pair][0], inputs)
        result = m.run("w890_mb::refresh", instruction_limit=40000)["outcome"]
        cases.append({"input": inputs, "observed": verify(m, inputs, result)})
    assert len({row["input"]["name"] for row in cases}) == len(cases)
    decoder = Cs(CS_ARCH_X86, CS_MODE_64)
    instructions = []
    for addr, role in sorted(ANCHORS.items()):
        inst = next(decoder.disasm(read(addr, 15), addr))
        instructions.append({"rva": hex(addr), "bytes": inst.bytes.hex(), "instruction": inst.mnemonic + " " + inst.op_str,
                             "role": role})
    sources = {**FUNCTIONS, **probe["SPANS"], "cold Vcore2 cleanups": (0x16bab0, 0x16bad2)}
    return {"schema": 1, "platform": "W890", "track": "A", "module": "Original Linux OCTool 1.5.06 x86-64 ELF",
            "source_elf_sha256": w890.base.SOURCE_SHA, "hardware_accessed": False, "action": "board-vcore2-refresh",
            "functions": [{"name": name, "rva": hex(start), "size": end - start,
                           "sha256": hashlib.sha256(read(start, end - start)).hexdigest()} for name, (start, end) in sources.items()],
            "instructions": instructions, "constants": {"word21_scale_rva": hex(WORD_FACTOR), "word21_scale": 3.90625,
                "global_gnr_sp_rva": hex(GNR)}, "legacy_quirk": QUIRKS,
            "scope": "Whole motherboard refresh, two actual Vcore2 parent and derived reader calls, real B4 probe and "
                     "target constructors. Both the A4/B0 and AC labels update only after every getter returns. Other named "
                     "voltage, timing, OCP and loadline getters return fixed mock integers. Qt integer strings, setters, "
                     "allocator, EC register access, selection and CD writes are simulated; no hardware was used.",
            "short_reply_boundary": "Caller vector length 0..8 and absence of a recorded return are distinct injected "
                                    "helper boundaries. The real block helper itself always attempts exactly four data "
                                    "registers for this request, even after 52 not-ready polls. Truncating the observed "
                                    "EC register transcript stops before that register; it does not synthesize an exception. "
                                    "At the throw site the selector and gate are uncleared. Both cold pads only destroy "
                                    "the temporary vector and resume unwinding; no later external process state is claimed.",
            "constructor_boundary": "The actual W890 board constructor sets +0x209=1. GNR_SP and 0x78d produce the normal "
                                    "A4/B0 CD path. Clearing +0x209 explicitly exercises the general 0x21 branch as "
                                    "a counterfactual only. VOUT_MODE format/exponent members are captured from the "
                                    "constructors; neither is read by these two Vcore2 conversion branches.",
            "counts": {"constructor_replays": len(constructed), "refresh_replays": len(cases),
                       "original_replays": len(constructed) + len(cases), "outcomes": dict(Counter(row["observed"]["outcome"] for row in cases))},
            "constructors": [x[1] for x in constructed.values()], "cases": cases,
            "r7": "Trace the neighboring A4/B0/AC rd_vcore1 and the second setter's upstream regulator state on later getter failure."}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", type=Path)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    args = parser.parse_args()
    data = investigate(args.elf)
    encoded = (json.dumps(data, indent=2) + "\n").encode()
    if args.check and args.check.read_bytes() != encoded:
        raise SystemExit("R6 W890 Track A replay differs from the archived original result")
    if args.output:
        args.output.write_bytes(encoded)
    print(f"{data['counts']['refresh_replays']} W890 Vcore2 refreshes and {data['counts']['constructor_replays']} board constructions verified")


if __name__ == "__main__":
    main()

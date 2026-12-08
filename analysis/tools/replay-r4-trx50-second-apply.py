#!/usr/bin/env python3
"""Replay the TR5 second Apply, EC-backed writes and the following full panel refresh."""

import argparse
import hashlib
import json
from pathlib import Path
import runpy
import struct

from capstone import Cs, CS_ARCH_X86, CS_MODE_64


HERE = Path(__file__).resolve().parent
FULL = runpy.run_path(str(HERE / "replay-trx50-full-refresh.py"))
MENU = runpy.run_path(str(HERE / "emulate-legacy-menu-routing.py"))
LEVELS = (0xc8e1, 0xc8c3, 0xc8a7, 0xc88c, 0xc870, 0xc835, 0xc81c, 0xc801)
SECOND = "tr5_mb2::on_pushButton_2_clicked"
NATIVE = {
    SECOND: (0x9cf6d0, 0x38b), "vrm192c::wr_ll_tr5": (0x3ad6f0, 0x62),
    "Wr_ECSMB_Byte": (0x3a4770, 0x189), "Wr_ECSMB_Word": (0x3a4900, 0x1a1),
}
FULL_OUTPUTS = FULL["NAMES"]
FULL_OFFSETS = FULL["OFFSETS"]
TRX = "Pro WS TRX50-SAGE WIFI"
WRX = "Pro WS WRX90E-SAGE SE"
QUIRK = "tr5_second_apply_unconditional_notice"


def source_fixture(path):
    fixture, constants = FULL["make_fixture"](path)
    source = path.read_bytes()
    phoff, = struct.unpack_from("<Q", source, 32)
    step, count = struct.unpack_from("<HH", source, 54)
    loads = [struct.unpack_from("<II6Q", source, phoff + i * step) for i in range(count)]

    def read(va, length):
        for kind, _, pos, start, _, size, _, _ in loads:
            if kind == 1 and 0 <= va - start <= size - length:
                offset = pos + va - start
                return source[offset:offset + length]
        raise ValueError(f"unmapped linked address {va:#x}")

    base = min(start for kind, _, _, start, _, _, _, _ in loads if kind == 1)
    functions = []
    for name, (va, n) in NATIVE.items():
        data = read(va, n)
        digest = hashlib.sha256(data).hexdigest()
        functions.append({"function": name, "va": hex(va), "rva": hex(va - base), "size": n, "sha256": digest})
        fixture["functions"].append({"symbol": name, "address": va, "size": n,
                                     "code_hex": data.hex(), "code_sha256": digest, "calls": []})
    # These two register-write helpers now execute through their banked EC wrappers.
    targets = {va for va, _ in NATIVE.values()}
    calls = fixture["functions"][0]["calls"]
    calls[:] = [c for c in calls if c["target"] not in targets]
    constants.append({"address": "0x1625ff0", "size": 14, "hex": read(0x1625ff0, 14).hex()})
    decoder = Cs(CS_ARCH_X86, CS_MODE_64)
    anchors = []
    for address in (0xa79990, 0x9cf748, 0x9cf781, 0x9cf7ab, 0x9cf7da, 0x9cf818,
                    0x9cf844, 0x9cf8c8, 0x9cf914, 0x3ad728, 0x3ad739, 0x3a47f2,
                    0x3a499d, 0x3a49d4, 0x3a49d6, 0x9cdb4e, 0x9cdb5a,
                    0x9cdf8d, 0x9cdfa0):
        ins = next(decoder.disasm(read(address, 16), address, count=1))
        anchors.append({"va": hex(address), "rva": hex(address - base), "bytes": ins.bytes.hex(),
                        "instruction": (ins.mnemonic + " " + ins.op_str).strip()})
    return fixture, constants, {"elf_image_base": hex(base), "functions": functions, "instructions": anchors}


class SecondApplyPanel(FULL["FullPanel"]):
    def __init__(self, fixture, constants, config):
        super().__init__(fixture, constants, config)
        self.word_writes = []
        self.sequence = []
        self.write_status = False

    def hook(self, uc, pc, size, unused):
        if pc in (0x3a4770, 0x3a4900):
            self.write_status = True
        super().hook(uc, pc, size, unused)

    def output_byte(self, port, value):
        completed = (port == 0x62 and self.expect_data and self.command == 0x81 and
                     self.bank == 0 and self.index == 0)
        super().output_byte(port, value)
        if not completed:
            return
        target, command = self.memory[0, 2], self.memory[0, 3]
        if self.phase == "edit fields" and value == 6:
            if (command, self.memory[0, 4]) != (0, 0):
                raise AssertionError("second Apply selected a nonzero VRM page")
            self.sequence.append(["page", target, 0])
        elif value == 8:
            addresses = (0xac, 0xb0) if self.inputs["alt_vrm"] else (0x88, 0xa0)
            index = addresses.index(target)
            word = self.memory[0, 4] | (self.memory[0, 5] << 8)
            accepted = index not in self.inputs.get("reject", ())
            if command != 0x28 or self.phase != "edit fields":
                raise AssertionError("unexpected second Apply word command")
            if accepted:
                self.inputs["loadline_words"][index] = word
            self.word_writes.append([target, command, word, accepted])
            self.sequence.append(["write", target, word, accepted])

    def input_byte(self, pc, port):
        if self.write_status and pc == 0xa7d9e8 and (self.bank, self.index) == (0, 1):
            self.write_status = False
            # The native SMBus helpers test bit 7. A completed simulated command
            # can return other status bits independently of the simulated device.
            return self.inputs.get("write_status", 0x80)
        return super().input_byte(pc, port)

    def external(self, name):
        if name == "information":
            self.sequence.append(["notice"])
        super().external(name)

    def execute_second(self):
        self.prepare("")
        self.enter("constructor_presence_and_refresh")
        if self.outcome != "constructor reached initial refresh":
            raise AssertionError("constructor did not bind the VRMs")
        self.window_initialized = True
        old = {name: "previous " + name for name in FULL_OUTPUTS}
        old["checkBox"] = self.checked
        for offset, name in zip(FULL_OFFSETS, FULL_OUTPUTS):
            self.values[offset] = old[name]
        edits = self.inputs["fields"]
        for offset in FULL["EDIT_FIELDS"].values():
            self.values[offset] = edits.get(offset, "")
        self.enter("tr5_mb2::qt_static_metacall", slot=2)
        # legacy_quirk: tr5_second_apply_unconditional_notice also precedes refresh on empty/refused writes.
        if self.events[:2] != [["message", "Write", "Applied!", 0x400, 0], ["refresh"]]:
            raise AssertionError(("unexpected order of the message and refresh", self.events))
        if any(self.values[off] != edits.get(off, "") for off in FULL["EDIT_FIELDS"].values()):
            raise AssertionError("second Apply changed edit text")
        return old


def test_case(fixture, constants, menus, name, dmi, texts, requested, expected_levels,
              options=None, published=17):
    opts = options or {}
    menu = MENU["MenuMachine"](menus, {"vendor": 0x1022, "board": dmi})
    result = menu.run(MENU["AMD"])
    if result["outcome"] != "returned" or [p["panel"] for p in menu.panels] != ["tr5_mb2"]:
        raise AssertionError(("unexpected original AMD menu routing", name, menu.panels))
    if [needle for needle in result["searches"] if needle in ("WRX90E", "TRX50")] != (
            ["WRX90E"] if dmi == WRX else ["WRX90E", "TRX50"]):
        raise AssertionError(("unexpected board substring branch", name, result["searches"]))
    config = {**FULL["SAMPLE"], **opts,
              "loadline_words": [LEVELS[1], LEVELS[5]], "fields": {0x1c0: texts[0], 0x1c8: texts[1]}}
    panel = SecondApplyPanel(fixture, constants, config)
    previous = panel.execute_second()
    addresses = (0xac, 0xb0) if config["alt_vrm"] else (0x88, 0xa0)
    writes = [[addresses[i], 0x28, LEVELS[level - 1], i not in opts.get("reject", ())]
              for i, level in enumerate(requested) if level is not None]
    expected_sequence = []
    for target, _, word, accepted in writes:
        expected_sequence.extend([["page", target, 0], ["write", target, word, accepted]])
    expected_sequence.append(["notice"])
    if panel.word_writes != writes or panel.sequence != expected_sequence:
        raise AssertionError((name, writes, panel.sequence))
    expected_values = [*FULL["VALUES"][:-3], *map(str, expected_levels), False]
    expected = list(map(list, zip(FULL_OUTPUTS[:published], expected_values[:published])))
    if panel.updates != expected or panel.waiting != opts.get("stalled"):
        raise AssertionError((name, expected, panel.updates, panel.waiting))
    hidden = [FULL["OBJECTS"][offset] for offset in panel.hidden]
    if hidden != ([] if config["d2_present"] else ["label_45", "d1_6"]):
        raise AssertionError((name, "unexpected clock visibility", hidden))
    expected_stop = "waiting for EC data" if opts.get("stalled") else "returned"
    if panel.outcome != expected_stop:
        raise AssertionError((name, "unexpected original exit", panel.outcome))
    state = {n: panel.values[o] for o, n in zip(FULL_OFFSETS, FULL_OUTPUTS)}
    if state != {**previous, **dict(expected)}:
        raise AssertionError((name, "unexpected retained UI", state))
    word_reads = [r[1] for r in panel.requests if r[0] == "smb_read" and r[2] == 0x28]
    if "stalled" not in opts and word_reads != list(addresses):
        raise AssertionError((name, "wrong load-line read targets", word_reads))
    return {"case": name, "dmi": dmi, "edits": texts, "page_and_write_before_notice": panel.sequence,
            "device_words_after_apply": [hex(w) for w in config["loadline_words"]],
            "register_0x28_refresh_addresses": list(map(hex, word_reads)),
            "hidden_widgets": hidden,
            "refresh_wait": panel.waiting, "published_widgets": list(dict(expected)),
            "ll_and_enable_display": [state[n] for n in ("label_20", "label_27", "checkBox")],
            "unchanged_edits_checked": len(FULL["EDIT_FIELDS"]), "original_outcome": panel.outcome,
            "legacy_quirk": [QUIRK] if not writes or any(not w[3] for w in writes) else []}


def study(elf):
    fixture, constants, evidence = source_fixture(elf)
    menus = MENU["load_fixture"]()
    cases = []

    def case(*args):
        cases.append(test_case(fixture, constants, menus, *args))

    case("two accepted, default addresses", TRX, ["4", "8"], (4, 8), (4, 8))
    case("two accepted, alternate addresses", WRX, ["3", "2"], (3, 2), (3, 2), {"alt_vrm": True})
    case("first accepted, second refused", TRX, ["4", "8"], (4, 8), (4, 6), {"reject": (1,)})
    case("first refused, second accepted", WRX, ["4", "8"], (4, 8), (2, 8), {"reject": (0,)})
    case("both refused with completed status 0x9f", TRX, ["7", "3"], (7, 3), (2, 6),
         {"reject": (0, 1), "write_status": 0x9f})
    case("both edits empty", WRX, ["", ""], (None, None), (2, 6))
    case("first edit empty", TRX, ["", "1"], (None, 1), (2, 1))
    case("second edit empty", WRX, ["7", ""], (7, None), (7, 6))
    case("hidden CLK0 is still read", TRX, ["2", "1"], (2, 1), (2, 1), {"d2_present": False})
    for stall, prefix in (("FD1:e7", 0), ("FD0:e0", 1), ("S3:09", 2), ("SMB:22:02", 2),
                          ("SMB:88:28", 2), ("SMB:a0:28", 2), ("Enable", 16)):
        case("readback blocked at " + stall, TRX, ["3", "7"], (3, 7), (3, 6),
             {"stalled": stall, "reject": (1,)}, prefix)
    return {"schema": 1, "source": "OCPak_1506/octool-linux/octool",
            "source_elf_sha256": FULL["BASE"].SOURCE_SHA, **evidence, "hardware_accessed": False,
            "replay": "analysis/tools/replay-r4-trx50-second-apply.py --elf <original ELF>",
            "simulated_boundaries": ["PCI/DMI source and window construction",
                                     "Qt controls, conversions for decimal test inputs and modal",
                                     "EC/SMBus target state behind original port instructions",
                                     "D2/6c probe outcomes"],
            "rea_cross_references": ["docs/validation/r4-shared-rea.json", "docs/validation/r3-trx50-full-refresh-rea.json"],
            "legacy_quirk": {QUIRK: "The second Apply shows Write / Applied! even for two empty edits or refused simulated word writes, before reading actual state."},
            "cases_passed": len(cases), "cases": cases}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", required=True, type=Path)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    report = study(args.elf)
    if args.output:
        args.output.write_bytes((json.dumps(report, indent=2) + "\n").encode("utf-8"))
    print(f"{report['cases_passed']} original TR5 second Apply and full-refresh replays passed")

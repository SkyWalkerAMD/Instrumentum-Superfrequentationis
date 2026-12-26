#!/usr/bin/env python3
"""Replay the TR5 second Apply up to and across a missing EC byte on either lane."""

import argparse
from collections import Counter
import hashlib
from itertools import groupby
import json
from pathlib import Path
import runpy
import struct

from capstone import Cs, CS_ARCH_X86, CS_MODE_64


HERE = Path(__file__).resolve().parent
APPLY = runpy.run_path(str(HERE / "replay-r4-trx50-second-apply.py"))
FULL = APPLY["FULL"]
MENU = APPLY["MENU"]
READ_ELF = runpy.run_path(str(HERE / "replay-board-w890.py"))["elf_reader"]
SLOT = 0x9cf6d0
WRITE_LL = 0x3ad6f0
WR_BYTE = 0x3a4770
WR_WORD = 0x3a4900
STOP_EC = 0x3acd20
START_EC = 0x3acd70
EC_READ = 0x4b2920
INPUT_READY = 0xa7d8c8
OUTPUT_READY = 0xa7d9d3
DATA = 0xa7d9e8
PHASES = ("stop", "page", "page-status", "word", "word-status", "restore")
ISSUED = ("stop", "page", "word", "restore")
ISSUED_BEFORE_WAIT = dict(zip(PHASES, (0, 1, 2, 2, 3, 3)))
INITIAL_WORDS = (0xc8c3, 0xc835)
INITIAL_MODE = 0xa5
QUIRK = "tr5_loadline_restore_forces_ec_mode_two"
COUT = 0x1c70b60


def check(actual, expected, context):
    if actual != expected:
        raise AssertionError((context, actual, expected))


def source(elf):
    read = READ_ELF(elf)
    fixture, constants, _ = APPLY["source_fixture"](elf)
    # Only libstdc++ output is stubbed on the original SMBus polling path.
    for address in (0x14bf50, 0x14cc30, 0x14d310, 0x14d0d0):
        fixture["functions"][0]["calls"].append({"target": address, "symbols": ["ostream"]})
    constants.append({"address": hex(COUT), "size": 8, "hex": "00" * 8})
    decoder = Cs(CS_ARCH_X86, CS_MODE_64)
    anchors = []
    for pc in (0xa79990, 0x9cf781, 0x9cf7ab, 0x9cf818, 0x9cf844, 0x9cf8c8,
               0x9cf914, 0x3ad706, 0x3ad728, 0x3ad739, 0x3ad749, 0x3ad750,
               0x3acd28, 0x3acd2c, 0x3acd46, 0x3acd7a, 0x3acd7f, 0x3acd99,
               0x3a47f2, 0x3a482e, 0x3a4837, 0x3a48c3, 0x3a499d, 0x3a49d6,
               0x3a49df, 0x3a4a6b, INPUT_READY, 0xa7d8d4, OUTPUT_READY, 0xa7d9da,
               DATA, 0xa7dac0):
        ins = next(decoder.disasm(read(pc, 15), pc, count=1))
        anchors.append({"rva": hex(pc), "bytes": ins.bytes.hex(),
                        "instruction": f"{ins.mnemonic} {ins.op_str}".rstrip()})
    functions = []
    wanted = {0xa79950, SLOT, WRITE_LL, WR_BYTE, WR_WORD, STOP_EC, START_EC, 0xa7d8b0,
              0xa7d960, 0xa7da50, 0x9cd670, 0x3ad020}
    for fn in fixture["functions"]:
        if fn["address"] in wanted:
            data = read(fn["address"], fn["size"])
            check(data, bytes.fromhex(fn["code_hex"]), fn["symbol"])
            functions.append({"symbol": fn["symbol"], "rva": hex(fn["address"]),
                              "size": len(data), "sha256": hashlib.sha256(data).hexdigest()})
            wanted.remove(fn["address"])
    check(wanted, set(), "selected original functions")
    vtable = []
    for offset, handler in ((0xa0, STOP_EC), (0x260, START_EC)):
        va = FULL["VTABLE"] + offset
        value = read(va, 8)
        check(struct.unpack("<Q", value)[0], handler, "original VRM vtable slot")
        vtable.append({"rva": hex(va), "bytes": value.hex(), "target_rva": hex(handler)})
    return fixture, constants, {"functions": functions, "instruction_anchors": anchors,
                                "vtable_entries": vtable}


def route_boards():
    menus = MENU["load_fixture"]()
    routes = {}
    for board, dmi in (("trx50", APPLY["TRX"]), ("wrx90e", APPLY["WRX"])):
        original = MENU["MenuMachine"](menus, {"vendor": 0x1022, "board": dmi})
        result = original.run(MENU["AMD"])
        check(result["outcome"], "returned", dmi)
        panels = [p["panel"] for p in original.panels]
        check(panels, ["tr5_mb2"], dmi)
        routes[board] = {"dmi_product": dmi, "panels": panels,
                         "matched_board_tests": [s for s in result["searches"] if s in ("WRX90E", "TRX50")]}
    return routes


class WritePanel(APPLY["SecondApplyPanel"]):
    """Execute original port I/O against a device which can hold IBF or withhold OBF."""

    def __init__(self, fixture, constants, config, wait, statuses, limit):
        super().__init__(fixture, constants, config)
        self.addresses = (0xac, 0xb0) if config["alt_vrm"] else (0x88, 0xa0)
        self.wait = wait
        self.limit = limit
        self.statuses = {key: iter(values) for key, values in statuses.items()}
        self.status_reads = Counter()
        self.lane = None
        self.operation = None
        self.wait_polls = 0
        self.frames = []
        self.read_mode = 0
        self.mode_at_notice = None
        self.edits_read = []
        self.stream = self.alloc(0x400)
        self.put64(COUT, self.stream)
        self.put64(self.stream, self.stream + 0x200)
        self.put64(self.stream + 0xf0, self.stream + 0x300)
        self.uc.mem_write(self.stream + 0x338, b"\x01")
        self.uc.mem_write(self.stream + 0x343, b"\n")

    def hook(self, uc, pc, size, unused):
        if self.window_initialized and self.phase == "edit fields":
            if pc == WRITE_LL:
                addr = uc.mem_read(self.reg("rdi") + 8, 1)[0]
                self.lane = self.addresses.index(addr)
            elif pc == STOP_EC:
                self.operation = "stop"
            elif pc in (WR_BYTE, 0x3a47b8):
                self.operation = "page"
            elif pc == 0x3a481d:
                self.operation = "page-status"
            elif pc in (WR_WORD, 0x3a4950):
                self.operation = "word"
            elif pc == 0x3a49c5:
                self.operation = "word-status"
            elif pc == START_EC:
                self.operation = "restore"
            elif pc == EC_READ and (self.reg("rdx"), self.reg("rsi")) == (4, 0):
                self.read_mode += 1
        super().hook(uc, pc, size, unused)

    def output_byte(self, port, value):
        payload = (port == 0x62 and self.expect_data and self.command == 0x81 and self.index == 0)
        bank = self.bank
        super().output_byte(port, value)
        if not payload or self.phase != "edit fields" or not self.window_initialized:
            return
        if bank == 4:
            expected = {"stop": 0, "restore": 2}[self.operation]
            check(value, expected, self.operation)
        elif bank == 0:
            expected = {"page": 6, "word": 8}[self.operation]
            check(value, expected, self.operation)
        else:
            raise AssertionError(("unexpected command bank", bank))
        self.frames.append((self.lane, self.operation))

    def input_byte(self, pc, port):
        if self.window_initialized and self.phase == "edit fields":
            key = (self.lane, self.operation)
            status = self.operation in ("page-status", "word-status")
            if key == self.wait and port == 0x66 and pc == (OUTPUT_READY if status else INPUT_READY):
                self.wait_polls += 1
                if self.wait_polls == self.limit:
                    self.stop("pending EC port")
                return 0 if status else 2
            if status and (pc, port) == (DATA, 0x62):
                check(self.active, ("read", 0, 1), "SMBus status register")
                self.status_reads[key] += 1
                self.write_status = False
                if key in self.statuses:
                    return next(self.statuses[key])
                return 0x80
        return super().input_byte(pc, port)

    def external(self, name):
        if name == "ostream":
            self.ret(self.stream)
            return
        if self.window_initialized and self.phase == "edit fields":
            if name == "information":
                self.mode_at_notice = self.memory[4, 0]
            elif name == "line_text":
                self.edits_read.append(self.widgets[self.reg("rsi")])
        super().external(name)

    def click(self):
        self.prepare("")
        self.enter("constructor_presence_and_refresh")
        check(self.outcome, "constructor reached initial refresh", "original constructor")
        self.window_initialized = True
        self.memory[4, 0] = INITIAL_MODE
        self.before = {name: ("previous " + name) for name in FULL["NAMES"]}
        self.before["checkBox"] = self.checked
        for offset, name in zip(FULL["OFFSETS"], FULL["NAMES"]):
            self.values[offset] = self.before[name]
        for offset in FULL["EDIT_FIELDS"].values():
            self.values[offset] = self.inputs["fields"].get(offset, "")
        self.enter("tr5_mb2::qt_static_metacall", slot=2)
        for offset in FULL["EDIT_FIELDS"].values():
            check(self.values[offset], self.inputs["fields"].get(offset, ""), "unchanged Qt edit")


def run_case(fixture, constants, name, board, alternate, edits=("4", "7"), rejected=(),
             wait=None, refresh_wait=None, published=17, statuses=None, duplicate=None, limit=8):
    statuses = statuses or {}
    config = {**FULL["SAMPLE"], "fields": dict(zip((0x1c0, 0x1c8), edits)),
              "loadline_words": list(INITIAL_WORDS), "alt_vrm": alternate,
              "d2_present": board == "trx50", "reject": rejected, "stalled": refresh_wait}
    panel = WritePanel(fixture, constants, config, wait, statuses, limit)
    panel.click()
    expected_frames = []
    mode = INITIAL_MODE
    words = list(INITIAL_WORDS)
    real_wait = None
    expected_text_reads = []
    for lane, text in enumerate(edits):
        offset = (0x1c0, 0x1c8)[lane]
        expected_text_reads.append(offset)
        if not text:
            continue
        expected_text_reads.append(offset)
        ops = list(ISSUED)
        if wait and wait[0] == lane:
            ops = ops[:ISSUED_BEFORE_WAIT[wait[1]]]
            real_wait = wait
        for op in ops:
            expected_frames.append((lane, op))
            if (lane, op) == duplicate:
                expected_frames.append((lane, op))
            if op == "stop":
                mode = 0
            elif op == "restore":
                mode = 2
            elif op == "word" and lane not in rejected:
                words[lane] = APPLY["LEVELS"][int(text) - 1]
        if real_wait:
            break
    check(panel.frames, expected_frames, name)
    check(panel.read_mode, 0, name + " old EC mode reads")
    check(panel.edits_read, expected_text_reads, name + " edits read")
    check(config["loadline_words"], words, name + " committed device words")
    expected_writes = [[panel.addresses[lane], 0x28, APPLY["LEVELS"][int(edits[lane]) - 1], lane not in rejected]
                       for lane, op in expected_frames if op == "word"]
    check(panel.word_writes, expected_writes, name + " submissions")
    check(panel.wait_polls, limit if real_wait else 0, name)
    for key, values in statuses.items():
        check(panel.status_reads[key], len(values), name + " number of actual status reads")
    check(panel.mode_at_notice, None if real_wait else mode, name + " mode at dialog")
    expected_outcome = "pending EC port" if real_wait else "waiting for EC data" if refresh_wait else "returned"
    check(panel.outcome, expected_outcome, name)
    notice = [e[0] for e in panel.events if e[0] in ("message", "refresh")]
    check(notice, [] if real_wait else ["message", "refresh"], name)
    updates = [n for n, _ in panel.updates]
    check(updates, list(FULL["NAMES"][:(0 if real_wait else published)]), name)
    check(panel.waiting, None if real_wait else refresh_wait, name)
    check([FULL["OBJECTS"][off] for off in panel.hidden],
          [] if config["d2_present"] else ["label_45", "d1_6"], name)
    for key, offset in zip(FULL["NAMES"], FULL["OFFSETS"]):
        if key not in updates:
            check(panel.values[offset], panel.before[key], name + " retained " + key)
    if real_wait:
        # legacy_quirk: tr5_loadline_restore_forces_ec_mode_two. The original
        # writes a constant when resuming and never saves the incoming mode.
        check(panel.memory[4, 0], mode, name + " stopped mode")
    values = [*FULL["VALUES"][:-3], *(str(APPLY["LEVELS"].index(w) + 1) for w in words), False]
    check(panel.updates, [list(pair) for pair in zip(updates, values)], name + " Qt setter values")
    supplied_statuses = {f"lane{lane}-{op}": [[hex(byte), len(list(group))] for byte, group in groupby(values)]
                         for (lane, op), values in statuses.items()}
    return {"case": name, "board": board, "addresses": [hex(a) for a in panel.addresses],
            "edits": list(edits), "refused_words": list(rejected), "write_wait": real_wait,
            "observed_port_polls": panel.wait_polls, "write_frames": panel.frames,
            "device_words": [hex(word) for word in words], "EC_4_00_at_notice": panel.mode_at_notice,
            "EC_4_00_at_end": panel.memory[4, 0], "Apply_notice": "message" in notice,
            "refresh_entered": "refresh" in notice, "refresh_wait": panel.waiting,
            "published_count": len(updates), "retained_count": len(FULL["NAMES"]) - len(updates),
            "supplied_status_byte_runs": supplied_statuses,
            "completion_byte_reads": {f"lane{lane}-{op}": n for (lane, op), n in panel.status_reads.items()},
            "sampled_100us_delays": panel.delays, "outcome": panel.outcome}


def study(elf):
    fixture, constants, evidence = source(elf)
    routes = route_boards()
    cases = []
    for board in routes:
        for alternate in (False, True):
            for lane in (0, 1):
                for phase in PHASES:
                    cases.append(run_case(fixture, constants, f"lane {lane} {phase}", board, alternate,
                                          wait=(lane, phase), rejected=(1 if board == "trx50" else 0,)))
    for limit in (1, 32):
        cases.append(run_case(fixture, constants, f"same stop after {limit} polls", "trx50", False,
                              wait=(1, "word-status"), limit=limit))
    for edits, wait in ((("", ""), None), (("", "7"), (1, "stop")), (("4", ""), (0, "restore"))):
        cases.append(run_case(fixture, constants, "empty edits and mode", "wrx90e", True, edits, wait=wait))
    for phase in ("page", "word"):
        for name, values, repeat in (("no completion in 52 replies", [0] * 52, False),
                                     ("ready on reply 50", [0] * 49 + [0x9f], False),
                                     ("ready on reply 51", [0] * 50 + [0x9f, 0x80], True),
                                     ("ready on reply 52", [0] * 51 + [0x80], False)):
            row = run_case(fixture, constants, phase + " " + name, "wrx90e", False,
                           rejected=(1,), statuses={(1, phase + "-status"): values},
                           duplicate=(1, phase) if repeat else None)
            check(row["sampled_100us_delays"], min(51, values.count(0)), name)
            cases.append(row)
    for where, published, mode in (("FD1:e7", 0, 2), ("FD0:e4", 1, 2), ("S2:08", 2, 2),
                                   ("SMB:ac:28", 2, 0), ("SMB:b0:28", 2, 0), ("Enable", 16, 2),
                                   (None, 17, 2)):
        row = run_case(fixture, constants, "post-dialog " + str(where), "wrx90e", True,
                       rejected=(1,), refresh_wait=where, published=published)
        check(row["EC_4_00_at_end"], mode, where)
        cases.append(row)
    return {"schema": 1, "platform": "TRX50", "shared_panel": "WRX90E and TRX50, tr5_mb2",
            "source": "OCPak_1506/octool-linux/octool", "source_elf_sha256": FULL["BASE"].SOURCE_SHA,
            "address_base": "0x0", "hardware_accessed": False, **evidence,
            "replay": "analysis/tools/replay-r5-trx50-b.py --elf <original ELF>",
            "mock_boundaries": ["Qt text/formatting and dialog return, 6c/D2 constructor probe outcomes",
                                "Simulated EC/SMBus behind original IN/OUT instructions; word acceptance is independent of the completion byte",
                                "usleep and libstdc++ diagnostic output"],
            "observation_boundary": "The EC port waits have no decrement/timeout on their backedge. A finite trace ends with a pending operation; a later port response can let the caller resume.",
            "initial_EC_4_00": INITIAL_MODE, "initial_words": [hex(w) for w in INITIAL_WORDS],
            "qt_publication_order": list(FULL["NAMES"]), "frame_order": list(ISSUED),
            "legacy_quirk": {
                QUIRK: "vrm192c::wr_ll_tr5 calls stopec, then startec on return from the two SMB helpers. These unconditionally request EC[4,0]=0 and 2 without reading its incoming byte. A pending command can retain the stop value, including after an accepted word. The original never verifies actual hardware acceptance.",
                APPLY["QUIRK"]: "Once each nonempty edit returns, empty or refused writes still reach Write / Applied! before refresh.",
                "word_ready_on_poll_51_reissues": "A ready byte at counter 50 resubmits the entire word frame. Counter 51 falls through even if bit 7 is clear.",
                "w790_rail_ec_byte_timeout": "The same Wr_ECSMB_Byte also resubmits the load-line page command on reply 51. After 52 busy replies it returns to the word helper."},
            "original_routes": routes, "menu_cases": len(routes), "apply_cases": len(cases),
            "cases_passed": len(routes) + len(cases), "cases": cases,
            "r6": "Trace a simulated refused page selection against independent per-page 0x28 words for wr_ll_tr5 and rd_ll_tr5, including a second attempt with the ready byte on poll 51."}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", type=Path, required=True)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--check", type=Path)
    args = parser.parse_args()
    report = study(args.elf)
    encoded = (json.dumps(report, indent=2) + "\n").encode("utf-8")
    if args.check and args.check.read_bytes() != encoded:
        raise SystemExit("TR5 R5 second Apply results differ")
    if args.output:
        args.output.write_bytes(encoded)
    print(f"{report['apply_cases']} original TR5 second Apply executions and {report['menu_cases']} menu routes passed")

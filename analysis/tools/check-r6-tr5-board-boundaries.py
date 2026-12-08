#!/usr/bin/env python3
"""Replay cross-board TR5 captures, original menu routing and consecutive two-window device transactions."""

import argparse
from collections import Counter
from copy import deepcopy
from functools import lru_cache
import hashlib
from itertools import product
import json
from pathlib import Path
import runpy
import subprocess


HERE = Path(__file__).resolve().parent
R5 = runpy.run_path(str(HERE / "check-r5-tr5-board-boundaries.py"))
FW = runpy.run_path(str(HERE / "replay-r6-wrx90-a.py"))
CLOCK = runpy.run_path(str(HERE / "replay-r6-wrx90-b.py"))
POWER = runpy.run_path(str(HERE / "replay-r6-trx50-a.py"))
BUTTON = runpy.run_path(str(HERE / "replay-r6-trx50-b.py"))
BOARDS = R5["BOARDS"]
FIXTURES = HERE.parent / "fixtures"
SAMPLES = {
    "firmware": "r6-wrx90-indexed-writes-1405",
    "apply": "r6-wrx90-b-fch-apply",
    "clock": "r6-wrx90-b-fch-refresh",
    "external_clock": "board-wrx90e-mb2-apply-bclk-windows",
    "button": "r6-trx50-fallback-vrm-apply",
    "power": "r6-trx50-fallback-power",
    "paged": "r6-trx50-mb2-paged-apply",
}


def check(actual, expected, subject):
    if actual != expected:
        raise ValueError(f"{subject}: {actual!r} != {expected!r}")


def sha(data):
    return hashlib.sha256(data).hexdigest()


def packed(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":"), ensure_ascii=True).encode()


def sample(key):
    return R5["fixture"](SAMPLES[key])


class Captures:
    def __init__(self):
        self.rows = []
        self.native = Counter()
        self.repeats = []
        self.sequence_lengths = []

    def add(self, group, cap, panel, fields=None, hidden=None, absent=(), overrides=None):
        self.rows.append((group, deepcopy(cap), panel, fields or {}, hidden or {}, tuple(absent), overrides))
        return len(self.rows) - 1

    def run(self, probe):
        # Every line enters decodeBoardPanelCapture within the same process. Compare an
        # identical capture again after several board switches and failures in that process.
        lines = [packed(cap) + (b"\t" + packed(edits) if edits is not None else b"") + b"\n"
                 for _, cap, *_, edits in self.rows]
        encoded = b"".join(lines)
        output = iter(subprocess.check_output([str(probe)], input=encoded).decode().splitlines())
        totals = {}
        fingerprints = []
        matched_fields = 0
        for index, (group, cap, panel, wanted, hidden, absent, _overrides) in enumerate(self.rows):
            clue = (index, group, cap["board"], cap["action"], cap["dmi_product"])
            decoded = json.loads(next(output))
            status, target, edits, fields = (decoded[key] for key in ("error", "panel", "edits", "fields"))
            check(len(decoded["labels"]), len(fields), (clue, "one label per public field"))
            group_counts = totals.setdefault(group, {"accepted": 0, "rejected": 0})
            if panel is None:
                check((status < 0, edits, fields), (True, {}, []), clue)
                group_counts["rejected"] += 1
            else:
                check((status, target), (0, panel), clue)
                if cap["action"] in ("fallback-vrm-apply", "paged-loadline-apply"):
                    expected_edits = dict(cap["inputs"]["edits"])
                    expected_edits.update(_overrides or {})
                    check(edits, expected_edits, (clue, "available edits and values"))
                by_name = {}
                for control, raw, display, visible in fields:
                    by_name.setdefault(control, []).append((raw, display, visible))
                for key, value in wanted.items():
                    check([f[1] for f in by_name.get(key, [])], [str(value)], (clue, key))
                for key, value in hidden.items():
                    check([f[2] for f in by_name.get(key, [])], [not value], (clue, key))
                for key in absent:
                    check(key in by_name, False, (clue, key))
                matched_fields += len(wanted) + len(hidden) + len(absent)
                group_counts["accepted"] += 1
            fingerprints.append(sha(packed(decoded)))
        check(next(output, None), None, "stream has the exact number of public results")
        for a, b in self.repeats:
            check(fingerprints[a], fingerprints[b], ("full public result after switching boards", a, b))
        isolated = sorted({a for a, _ in self.repeats})
        for i in isolated:
            standalone = json.loads(subprocess.check_output([str(probe)], input=lines[i]))
            check(sha(packed(standalone)), fingerprints[i], ("fresh process compared to mixed stream", i))
        return dict(groups=totals, total=len(self.rows), distinct_capture_inputs=len(set(encoded.splitlines())),
                    matched_field_observations=matched_fields, same_process_full_result_pairs=len(self.repeats),
                    mixed_sequence_lengths=self.sequence_lengths, fresh_process_reference_calls=len(isolated),
                    input_sequence_sha256=sha(encoded), output_sequence_sha256=sha(packed(fingerprints)))


def menus(suite, elf, pe):
    menu = R5["MENU"]
    code = menu["load_fixture"]()
    for fn in code["functions"]:
        check(elf.read(fn["address"], fn["size"]), bytes.fromhex(fn["code_hex"]), fn["symbol"])
    rows = []
    names = [*BOARDS.values(), "TRX50-WRX90E", "WRX90E-TRX50", "Pro WS WRX90E-SAGE SE ",
             "xWRX90Ey", "WRX90", "Pro WS TrX50-SAGE WIFI", "Pro WS wrx90e-sage se",
             "x\x00TRX50", "R6 INDEPENDENT BOARD"]
    for name in names:
        for vendor, bdf, shimada, pe_flag in ((0x1022, -1, False, 0), (0x1022, 0, False, 0),
                                               (0x1022, 0x106, False, 0), (0x1022, -1, True, 0x100),
                                               (0x1002, -1, False, 1), (0x8086, 0, True, 1)):
            machine = menu["MenuMachine"](code, dict(board=name, vendor=vendor, tr5_bdf=bdf, shimada=shimada))
            check(machine.run(menu["AMD"])["outcome"], "returned", "original Linux menu")
            children = [child["panel"] for child in machine.panels]
            windows = R5["windows_menu"](pe, name, vendor, 0x14a4 if bdf == 0 else 0x4321, pe_flag)
            suite.native.update(("elf_menu", "pe_menu"))
            candidate = "wrx90e" if "WRX90E" in name else "trx50"
            for identity in BOARDS:
                for action, source in (("clock", windows["panel"]), ("paged", children[0] if children else None)):
                    cap = dict(sample(action), board=identity, dmi_product=name, pci_vendor=vendor)
                    suite.add("menu", cap, "tr5_mb2" if candidate == identity and source == "tr5_mb2" else None)
            for action in ("button", "power"):
                cap = dict(sample(action), dmi_product=name, pci_vendor=vendor)
                cap["inputs"].update(tr5_bdf=bdf, shimada=shimada)
                suite.add("menu", cap, "tr5_mb" if "tr5_mb" in children else None)
            cap = dict(sample("firmware"), dmi_product=name, pci_vendor=vendor)
            suite.add("menu", cap, "tr5_mb2" if children == ["tr5_mb2"] and name == BOARDS["wrx90e"] else None)
            if "tr5_mb" in children:
                check(children, ["tr5_mb", "am5_vrm_module", "am5_vrm_module"], "Linux auxiliary VRM windows")
            rows.append(dict(dmi=name, pci_vendor=vendor, tr5_bdf=bdf, shimada=shimada, pe_flag=pe_flag,
                             elf=children, pe=windows["panel"], pe_pci_offsets=windows["pci_word_offsets"]))
    return rows


def fch_windows(suite, elf, pe, elf_path):
    cpu = CLOCK["MANUAL"]
    number = lru_cache(maxsize=None)(cpu["NUMBER"]["QtGeneralNumber"](elf_path))
    table, _ = cpu["clock_table"](pe, True)
    panel = CLOCK["Panel"](pe, table, lru_cache(maxsize=None)(cpu["QtDouble"](elf_path)), number)
    rows = []
    for action, gate, replies in product(("apply", "refresh"), (0, 1, 0x80), (
            [], [{"status": 0, "word": 0x1e000370}],
            [{"status": 0x80000005}, {"status": 0x80000005}],
            [{"status": 0x80000005, "word": 0x00000190}, {"status": 0, "word": 0x1c000000}],
            [{"status": 0, "word": 0x1c000000}, {"status": 0x80000005, "word": 0x00000190}])):
        cfg = dict(action=action, clk1="123.4375", clk0="alternate old CLK0", refresh_clock_gate=gate,
                   initial_fch=CLOCK["INITIAL"], refused_writes=[0, 3, 7], read_replies=replies)
        original = panel.execute(cfg)["expected"]
        suite.native["pe_fch_clock"] += 1
        cap = sample("apply" if action == "apply" else "clock")
        vals = cap["inputs"]
        vals.update(edits=dict(d1_5=cfg["clk1"], d1_6=cfg["clk0"]), fch_readback=replies)
        if action == "apply":
            vals.update(fch=CLOCK["INITIAL"], refused_mmio_writes=cfg["refused_writes"])
        else:
            vals.update(refresh_clock_gate=gate, refresh_tail_reached=original["pending_sample"] is None)
        expected = {"d1_5": original["clk1_display"], "d1_6": original["clk0_display"]}
        for board, dmi in BOARDS.items():
            suite.add("fch", dict(cap, board=board, dmi_product=dmi), "tr5_mb2", expected,
                      {"d1_6": True}, ("messageBox", "power_outcome", "tmc_peripherals_1405.index"))
        alternate = dict(cap, board="tr5", dmi_product="Pro WS trx50-SAGE WIFI")
        suite.add("fch", alternate, None)
        rows.append(dict(action=action, gate=gate, replies=replies, clk1=original["clk1_display"],
                         returned=original["read_count"], pending=original["pending_sample"],
                         clock_updates=original["updated_controls"]))
    slots = CLOCK["MB2"]["linux_routes"](elf)
    suite.native["elf_mb2_metacall"] += len(slots)
    check([row["dispatch"] for row in slots if (row["slot"], row["call_type"]) == (3, 0)],
          ["closeEvent"], "ELF meta-object slot 3")
    d2 = sample("external_clock")
    ext = d2["inputs"]
    native = CLOCK["MB2"]["clock_slot"](pe, True, ext["edits"]["d1_5"], ext["edits"]["d1_6"],
                                         int(ext["scratch0"], 0), int(ext["scratch1"], 0), ext["selector"])
    suite.native["pe_d2_present_button"] += 1
    for board, dmi in BOARDS.items():
        cap = dict(d2, board=board, dmi_product=dmi)
        suite.add("clock_os_and_d2", cap, "tr5_mb2", dict(zip(("d1_5", "d1_6"), native["display"])),
                  {"d1_6": False}, ("fch_read_index", "fch_read_fraction"))
        minimal = dict(cap, inputs={"original_os": "linux"})
        suite.add("clock_os_and_d2", minimal, "tr5_mb2", {"qt_metacall": "closeEvent"},
                  absent=("d1_5", "d1_6", "fch_read_index", "fch_read_fraction"))
        for action in ("apply", "clock"):
            for os, detected in (("linux", False), ("windows", True)):
                wrong = sample(action)
                wrong.update(board=board, dmi_product=dmi)
                wrong["inputs"].update(original_os=os, responds_at_d2=detected)
                suite.add("clock_os_and_d2", wrong, None)
    return dict(internal=rows, linux_meta_slots=slots, pe_external_clock_display=native["display"])


def firmware(suite, image):
    rows = []
    for value, invalid_selector, partial in product((0x11f, 0x120, 0x150, 0x1ff, 0x200, 0xfffa),
                                                    (False, True), (False, True)):
        writes = [(0x50, 0x24)]
        if invalid_selector:
            writes.append((0x50, 0xa4))
        writes.append((0x53, value >> 8))
        if not partial:
            writes.append((0x54, value & 255))
        oracle = FW["host"](image, 0x24, writes, 0xcafe, 288, 511, 336)
        suite.native["mbec_two_page_readback"] += 1
        after = oracle["steps"][-1]["after"]
        host = dict(index=0x24, cache_word=0xcafe, lower_word=288, upper_word=511,
                    active_word=336, queued_word=0x1b4, pending_mask=0x42, service_flags=0x81,
                    writes=[dict(offset=offset, byte=byte) for offset, byte in writes])
        cap = sample("firmware")
        cap["inputs"]["tmc_peripherals_1405"] = dict(host_writes=host)
        rd = oracle["readback"]
        exp = {"index": f"0x{rd['page2_index']:02X}", "index_cache": f"0x{rd['page2_cache']:04X}",
               "request_word": f"0x{rd['page3_request']:04X}", "active_word": f"0x{after['active']:04X}",
               "queued_word": f"0x{after['queued']:04X}"}
        expected = {"tmc_peripherals_1405." + name: word for name, word in exp.items()}
        suite.add("firmware", cap, "tr5_mb2", expected)
        for board, dmi in (("wrx90e", BOARDS["wrx90e"] + " "), ("trx50", BOARDS["trx50"]),
                           ("trx50", "TRX50-WRX90E"), ("tr5", "wrx90e")):
            suite.add("firmware", dict(cap, board=board, dmi_product=dmi), None)
        wrong_action = sample("clock")
        wrong_action["inputs"]["tmc_peripherals_1405"] = dict(host_writes=host)
        suite.add("firmware", wrong_action, None)
        rows.append(dict(input=value, refused_selector=invalid_selector, high_byte_only=partial,
                         readback=rd, active=after["active"], queued=after["queued"]))
    return rows


def paired_fallback(suite, elf, elf_path):
    window = BUTTON["Window"](elf_path)
    rows = []
    for sixc, probe88, probea0, stop in product((False, True), (False, True), (False, True),
                                                ("complete", "refuse-first-page", "stopped", "short-power")):
        cfg = dict(probes=[sixc, probe88, probea0], edits=["7", "3", "65539", "4294967295", "2", "13", "8", "14"],
                   initial_page=1)
        if stop == "refuse-first-page":
            cfg["refused"] = [5]
        if stop == "stopped":
            cfg["wait_before"] = 11
        click = window.apply(cfg)
        suite.native["elf_fallback_eight_apply"] += 1
        cap = sample("button")
        val = cap["inputs"]
        val.update(probe_6c=sixc, probe_88=probe88, probe_a0=probea0,
                   edits={f"lineEdit_{k}": v for k, v in zip(BUTTON["FIELDS"], cfg["edits"])})
        for key in ("refused", "wait_before"):
            if key in cfg:
                val[key] = cfg[key]
        expected = dict(refresh_dispatch="Called" if click["refresh_calls"] else "Not reached",
                        ec_mode=str(click["final_ec_mode"]))
        for transport, addr, page, reg, word in click["words"]:
            expected[f"word_{transport}_{addr:02x}_{page}_{reg:02x}"] = str(word)
        if click["message"]:
            expected["messageBox"] = click["message"][0][1]
        suite.add("fallback_write_to_refresh", cap, "tr5_mb", expected,
                  absent=() if click["message"] else ("messageBox",))
        for board, dmi in BOARDS.items():
            suite.add("fallback_write_to_refresh", dict(cap, board=board, dmi_product=dmi), None)

        # Feed accepted register words and page latches to a fresh original refresh.
        # Unwritten physical words come from an explicit capture seed. Power probes
        # at 84/90 may differ from the fixed load-line chips at 88/a0.
        words = {"88": [0xc8e1, 0xc801], "a0": [0xc81c, 0xc88c]}
        for domain, address, page, reg, value in click["words"]:
            if domain == "ec-smb" and address in (0x88, 0xa0) and reg == 0x28:
                words[f"{address:02x}"][page] = value
        latches = {f"{address:02x}": page for (domain, address), page in window.pages.items()
                   if domain == "ec-smb" and address in (0x84, 0x88, 0xa0, 0x90)}
        for address in ("88", "a0", "84" if not probe88 else "88", "90" if not probea0 else "a0"):
            latches.setdefault(address, 1)
        cfg = dict(probe6c=sixc, probe88=probe88, probea0=probea0, words=words, initial_pages=latches,
                   reply=POWER["payload"](0xfff if probe88 else 0x7d, 0 if probea0 else -1))
        if stop == "refuse-first-page":
            cfg["refuse"] = {"ll88p0/select": [1], "lla0p0/select": [1]}
        if stop == "short-power":
            cfg["abi_length"] = {"offset": 3}
        reader = POWER["PowerPanel"](elf, cfg)
        reader.ec[4, 0] = click["final_ec_mode"]
        native = reader.execute()
        suite.native["elf_fallback_power_refresh"] += 1
        rc = sample("power")
        rv = rc["inputs"]
        rv.update(probe_6c=sixc, probe_88=probe88, probe_a0=probea0, initial_pages=latches,
                  initial_ec_mode=click["final_ec_mode"],
                  words=words, reply=deepcopy(cfg["reply"]), alternate_loadline_readback=73)
        if "refuse" in cfg:
            rv["refuse"] = cfg["refuse"]
        if "abi_length" in cfg:
            rv["reply"]["offset"] = rv["reply"]["offset"][:6]
        expected = {name: value for name, value in native["visible"].items() if name != "checkBox"}
        rv["prior_display"] = {name: "old " + name for name in native["visible"] if name.startswith("label")}
        expected["power_controllers"] = " ".join(native["constructor_addresses"])
        expected["power_ec_mode"] = str(native["final_ec_mode"])
        suite.add("fallback_write_to_refresh", rc, "tr5_mb", expected)
        for board, dmi in BOARDS.items():
            suite.add("fallback_write_to_refresh", dict(rc, board=board, dmi_product=dmi), None)
        rows.append(dict(probes=[sixc, probe88, probea0], boundary=stop, clicked_words=click["words"],
                         ec_mode_at_handoff=click["final_ec_mode"],
                         next_loadline_words=words, next_pages=latches, refresh_outcome=native["outcome"],
                         visible=native["visible"], controllers=native["constructor_addresses"]))
    return rows


def paged_shared(suite, elf_path):
    loader = POWER["LOADLINE"]
    fixture, constants, _ = loader["source"](elf_path)
    offsets = dict(zip(loader["FULL"]["NAMES"], loader["FULL"]["OFFSETS"]))
    rows = []
    for alternate, first, mode in product((False, True), (0, 1),
                                          ("refuse", "reissue", "timeout", "pending-lane0", "pending-lane1")):
        words = [[0xc81c, 0xc801], [0xc8e1, 0xc835]]
        scenario = dict(pages=[first, 1 - first], words=words,
                        refuse={"w0/page": [1], "w1/page": [1], "r0/page": [1]})
        if mode == "reissue":
            scenario["busy"] = {"w0/page": [50, 0], "r0/word": [50, 50, 0]}
        elif mode == "timeout":
            scenario["busy"] = {"w1/word": [52]}
        elif mode.startswith("pending-"):
            scenario["wait"] = "r0/word/high" if mode.endswith("0") else "r1/word/high"
        args = dict(loader["FULL"]["SAMPLE"], d2_present=True, alt_vrm=alternate,
                    loadline_words=[w[0] for w in words], fields={0x1c0: "4", 0x1c8: "8"}, reject=[])
        panel = POWER["PagedApply"](fixture, constants, args, scenario)
        panel.click()
        suite.native["elf_shared_paged_write_refresh"] += 1
        labels = {n: panel.values[offsets[n]] for n in ("label_20", "label_27")}
        check(panel.outcome, "pending 0x28 high byte" if "wait" in scenario else "returned", "original readback")
        outcome = "waiting " + scenario["wait"] if "wait" in scenario else panel.outcome
        expected = dict(labels, pushButton_2="Applied!", power_outcome=outcome)
        check(panel.mode_at_notice, 2, "completed original writes before modal")
        cap = sample("paged")
        vals = cap["inputs"]
        addr = [f"{address:02x}" for address in panel.addresses]
        vals.update(probe_status=0x20 if alternate else 0x21,
                    words=dict(zip(addr, words)), initial_pages=dict(zip(addr, scenario["pages"])))
        for key in ("refuse", "busy", "wait"):
            if key in scenario:
                vals[key] = scenario[key]
        for board, dmi in BOARDS.items():
            suite.add("shared_paged", dict(cap, board=board, dmi_product=dmi), "tr5_mb2", expected)
        wrong = dict(cap, board="tr5", dmi_product="TrX50")
        wrong["inputs"] = dict(vals, tr5_bdf=0, shimada=True)
        suite.add("shared_paged", wrong, None)
        rows.append(dict(alternate=alternate, initial_page=first, mode=mode, addresses=addr,
                         words_after=panel.word_pages, pages_after=panel.target_pages, labels=labels,
                         frames=[[f["op"], f["issue"], f["page"], f["polls"]] for f in panel.issues]))
    return rows


def interleave(suite):
    by_group = {}
    for index, (group, _cap, panel, *_rest) in enumerate(suite.rows):
        by_group.setdefault((group, panel is not None), []).append(index)
    keys = ("firmware", "shared_paged", "fallback_write_to_refresh", "fch", "menu")
    first = []
    for position in (1, 3, 5):
        for group in keys:
            for good in (True, False):
                choices = by_group[group, good]
                first.append(choices[-position])
    # Forward, reversed and rotated orders give the same decoded fields per input,
    # including the path that abandons published fields after a failed firmware gate.
    for order in (first, list(reversed(first)), first[7:] + first[:7]):
        suite.sequence_lengths.append(len(order))
        for original in order:
            _, cap, target, wanted, hidden, absent, edits = suite.rows[original]
            duplicate = suite.add("interleaved", cap, target, wanted, hidden, absent, edits)
            suite.repeats.append((original, duplicate))


def edited_windows(suite):
    for original, (_group, cap, panel, wanted, hidden, absent, _) in enumerate(list(suite.rows)):
        if panel is None or cap["action"] not in ("fallback-vrm-apply", "paged-loadline-apply"):
            continue
        if _group not in ("shared_paged", "fallback_write_to_refresh"):
            continue
        # Both original windows call their edit lineEdit_8. Give it the same captured
        # value through the public edit API, then try an edit owned by another window.
        edits = {"lineEdit_8": cap["inputs"]["edits"]["lineEdit_8"]}
        same = suite.add("window_edits", cap, panel, wanted, hidden, absent, edits)
        suite.repeats.append((original, same))
        foreign = "d1_5" if panel == "tr5_mb" else "lineEdit_15"
        suite.add("window_edits", cap, None, overrides={foreign: "7"})


def evidence(elf, pe, mbec):
    def native(image, base, sites):
        return [dict(rva=hex(rva), va=hex(base + rva), bytes=image.read(base + rva, 12).hex()) for rva in sites]
    rows = []
    for bank, site in ((0, 0x9a21), (0, 0x2571), (7, 0x668f), (7, 0x69b7), (7, 0x5cb5),
                       (7, 0x5cd5), (7, 0x6a08), (0, 0xa722)):
        rva = site if bank == 0 else bank * 0x4000 + site - 0x4000
        rows.append(dict(rva=hex(rva), code=hex(site), bank=bank, bytes=mbec[rva:rva + 8].hex()))
    return dict(
        elf=dict(sha256=CLOCK["CORE"]["ELF_SHA"], instruction_windows=native(elf, 0, (
            0x8ee612, 0x8ee63d, 0x8ee65e, 0x8ee6e1, 0x21e21a, 0x9c64b3, 0x9c660e, 0x9c6668,
            0x9c8480, 0x9c888e, 0x9c88e2, 0x9cf6d0, 0xa79978, 0x3ad020, 0x3ad6f0))),
        windows=dict(sha256=CLOCK["CORE"]["PE_SHA"], instruction_windows=native(pe, CLOCK["PE"], (
            0xbdc421, 0xbdc515, 0xbdc602, 0x60282, 0xce5a30, 0xce67c6, 0xce67ee, 0xce746d,
            0x1e2de1, 0x1e2e12, 0x1e2e30))),
        mbec=dict(sha256=FW["R4"]["MBEC_SHA"], instruction_windows=rows),
        wrx90_capsule=dict(sha256=FW["R4"]["CAP_SHA"]))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", required=True, type=Path)
    parser.add_argument("--windows", required=True, type=Path)
    parser.add_argument("--cap", required=True, type=Path)
    parser.add_argument("--probe", required=True, type=Path,
                        help="analysis/tools/r6-workstation-boundary-probe.cpp linked with the current octool_core")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    args = parser.parse_args()
    elf, pe = R5["images"](args.elf, args.windows)
    mbec = FW["R4"]["firmware"](args.cap)[0]
    suite = Captures()
    results = dict(menus=menus(suite, elf, pe), fch_clocks=fch_windows(suite, elf, pe, args.elf),
                   mbec_two_pages=firmware(suite, mbec), eight_writes_and_next_refresh=paired_fallback(suite, elf, args.elf),
                   named_window_pages=paged_shared(suite, args.elf))
    edited_windows(suite)
    interleave(suite)
    public = suite.run(args.probe)
    report = dict(schema="octool.r6.tr5-boundaries.v1", platforms=["WRX90E", "TRX50"],
                  hardware_accessed=False, originals=evidence(elf, pe, mbec), original_scenario_counts=dict(suite.native),
                  original_scenarios=sum(suite.native.values()), public_captures=public["total"],
                  public_checks=public,
                  fixture_sha256={f"analysis/fixtures/{name}.json": sha((FIXTURES / f"{name}.json").read_bytes())
                                  for name in SAMPLES.values()}, results=results,
                  legacy_quirk=["wrx90e_tmc_index24_cached_without_acceptance", "tr5_mb2_fch_clk1_read_mixes_samples",
                                "tr5_mb2_fch_clk1_ignores_read_status", "tr5_fallback_ll2_reads_other_edit",
                                "tr5_fallback_loadline_uses_fixed_88_a0", "tr5_fallback_amd_ocp_overflow_writes_zero",
                                "tr5_fallback_zero_offset_displays_out_of_range_vcore",
                                "tr5_loadline_refused_page_writes_old_page"],
                  scope=[
                      "ELF/PE menu, Qt slots and MCU code execute from pinned artifacts with simulated devices. "
                      "The Windows menu reports its first board constructor; Linux records its auxiliary windows too.",
                      "For each fallback-to-refresh pair the preceding button supplies physical pages and accepted "
                      "load-line words. Other unmodified words and all unrelated sensors are captured inputs. "
                      "A separate explicit refresh after an interrupted button is a second observation.",
                      "The WRX90E 1405 indexed replay observes page 2 and page 3 via the original read handler. "
                      "Named boards share tr5_mb2; only the exact WRX90E sample identifies this firmware.",
                      "No new quirk IDs are introduced by this cross-platform check. Full decoded ordered fields "
                      "are compared for repeated mixed inputs, including all expected rejections."],
                  r7="Trace the physical gate or routing predicate for fallback 0x84/0x90 beside the fixed "
                     "load-line chips. Keep the first and any later refresh independent after a frame interrupts.")
    output = (json.dumps(report, indent=2, ensure_ascii=True) + "\n").encode()
    if args.check:
        check(output == args.check.read_bytes(), True, "byte-identical TR5 cross-board archive")
    if args.output:
        args.output.write_bytes(output)
    print(f"{report['original_scenarios']} original scenarios, {len(suite.rows)} public in-process captures")


if __name__ == "__main__":
    main()

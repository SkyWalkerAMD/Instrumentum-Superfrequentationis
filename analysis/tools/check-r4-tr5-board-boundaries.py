#!/usr/bin/env python3
"""Compare original TR5 menu/panel paths and the WRX90E 1405 MCU against the public capture decoder."""
import argparse
import copy
import hashlib
import json
from pathlib import Path
import runpy
import subprocess

from capstone import Cs, CS_ARCH_X86, CS_MODE_64
from unicorn import UC_QUERY_TIMEOUT


HERE = Path(__file__).resolve().parent
FIXTURES = HERE.parent / "fixtures"
BOARDS = {"wrx90e": "Pro WS WRX90E-SAGE SE", "trx50": "Pro WS TRX50-SAGE WIFI"}


def fixture(name):
    return json.loads((FIXTURES / (name + ".json")).read_bytes())


def check(condition, message):
    if not condition:
        raise AssertionError(message)


def decode(probe, capture):
    output = subprocess.check_output([str(probe), "board"], input=json.dumps(capture).encode()).decode().splitlines()
    error, panel = output[0].split("\t")
    rows = []
    for line in output[2:]:
        control, label, raw, display, visible = line.split("\t")
        rows.append(dict(control=control, label=label, raw=raw, display=display, visible=visible == "1"))
    return dict(error=int(error), panel=panel, tmc=list(map(int, output[1].split())), fields=rows)


def rejected(result):
    return result["error"] < 0 and not result["fields"] and result["tmc"] == [0] * 7


def common(probe, capture):
    results = [decode(probe, dict(capture, board=board, dmi_product=dmi))
               for board, dmi in BOARDS.items()]
    check(results[0] == results[1] and results[0]["error"] == 0 and results[0]["panel"] == "tr5_mb2",
          ("same input in both normal menu routes", capture["action"], results))
    return results[0]


def routes(elf_read, probe):
    menu = runpy.run_path(str(HERE / "emulate-legacy-menu-routing.py"))
    functions = menu["load_fixture"]()
    for symbol in functions["functions"]:
        check(elf_read(symbol["address"], symbol["size"]) == bytes.fromhex(symbol["code_hex"]), symbol["symbol"])
    # Reversing the text order does not reverse the original order of the two find() calls.
    names = [BOARDS["trx50"], BOARDS["wrx90e"], "WRX90E/TRX50", "TRX50/WRX90E",
             "Pro WS WRX90EX-SAGE SE", "preTRX50suffix", "wrx90e/trx50", "WRX90\0E/TRX5O", "850 AYW OC"]
    scenarios = [(vendor, name, -1, False) for vendor in (0x1022, 0x1002) for name in names]
    for vendor in (0x8086, 0x1003, 0xffff):
        scenarios.extend((vendor, name, 0, True) for name in (BOARDS["trx50"], BOARDS["wrx90e"]))
    scenarios.extend((0x1022, name, bdf, shimada) for name in ("TRX50/WRX90E", "wrx90e/trx50")
                     for bdf, shimada in ((0, False), (-1, True), (0x100, True)))
    capture = fixture("board-wrx90e-constructor-probes")
    rows = []
    for vendor, name, bdf, shimada in scenarios:
        machine = menu["MenuMachine"](functions, dict(vendor=vendor, board=name, tr5_bdf=bdf, shimada=shimada))
        native = machine.run(menu["AMD"])
        panels = [p["panel"] for p in machine.panels]
        sites = [hex(p["call_site"]) for p in machine.panels]
        check(native["outcome"] == "returned", (name, native["outcome"]))
        matched_board = None
        if vendor not in (0x1022, 0x1002):
            check(not panels and not native["searches"] and "Not Supported!" in native["qt_texts"], name)
        elif "WRX90E" in name or "TRX50" in name:
            matched_board = "wrx90e" if "WRX90E" in name else "trx50"
            wanted = ["WRX90E"] if matched_board == "wrx90e" else ["WRX90E", "TRX50"]
            check(panels == ["tr5_mb2"] and sites == ["0x8ee65e"] and native["searches"] == wanted, name)
        elif bdf >= 0 or shimada:
            check(panels == ["tr5_mb", "am5_vrm_module", "am5_vrm_module"] and sites[0] == "0x8ee71b", name)
        else:
            check(panels == (["am5_mb4"] if "850 AYW OC" in name else ["am5_mb3"]), (name, panels))
        accepted = []
        for board in BOARDS:
            result = decode(probe, dict(capture, pci_vendor=vendor, board=board, dmi_product=name))
            if board == matched_board:
                check(result["error"] == 0 and result["panel"] == "tr5_mb2", (name, board))
                accepted.append(board)
            else:
                check(rejected(result), (name, board))
        rows.append(dict(vendor=hex(vendor), dmi=name, tr5_bdf=bdf, shimada=shimada, native_panels=panels,
                         ctor_call_rvas=sites, dmi_searches=native["searches"], accepted_capture_boards=accepted))
    return rows


def clocks(elf, probe):
    native = runpy.run_path(str(HERE / "replay-r4-trx50-clocks.py"))
    adapter = runpy.run_path(str(HERE / "check-r4-trx50-clocks.py"))
    code, constants = native["panel_fixture"](elf, native["elf_reader"](elf))
    cases = [
        ("three refused selections", {"reject_clock": ["init_page", "fd1_page", "fd0_page"]}),
        ("first word reaches old page, second refused", {"reject_clock": ["init_page", "c2", "fd0_page"]}),
        ("only low C0 byte captured", {"c0_wait_lane": 1}),
        ("low word captured after busy polls", {"c0_busy": True, "reject_clock": ["c0", "fd1_page"]}),
        ("hidden second channel waiting", {"d2_present": False, "stalled": "FD0:e0"}),
    ]
    rows = []
    for name, config in cases:
        actual = native["BoardClock"](code, constants, config).execute_action()
        oracle = dict(case=name, inputs=config, qt_method=None, **actual)
        got = common(probe, adapter["make_capture"](oracle))
        adapter["compare"](oracle, got["fields"])
        rows.append(dict(case=name, inputs=config, wait=actual["wait"], final_page=actual["selector_page"],
                         clocks=actual["ui_CLK1_CLK0"], hidden=actual["hidden"], words=actual["C0_C2_by_page"]))
    return rows


def constructor(elf_read, probe):
    native = runpy.run_path(str(HERE / "replay-r4-wrx90-constructor-probes.py"))
    code = native["fixture"](elf_read)
    rows = []
    for status in ([], [0x81], [0xff, 0x60], [0x5f, 0xbd]):
        oracle = native["exercise"](code, "cross-board " + repr(status), status)
        capture = fixture("board-wrx90e-constructor-probes")
        capture["inputs"]["probe_statuses"] = status
        fields = common(probe, capture)["fields"]
        phases = []
        for f in fields:
            if f["control"] == "is_device_ecsmb" and "reg=0x28" in f["raw"]:
                phases.append("probe_" + f["label"].removeprefix("Probe 0x"))
            elif not f["visible"]:
                phases.append("hide " + f["control"])
            elif f["label"] == "Refresh":
                phases.append("refresh")
        check(phases == oracle["calls_and_ui"], (status, phases, oracle))
        routing = [f["display"] for f in fields if f["label"] == "Load-line device addresses"]
        check(routing == ([] if len(status) < 2 else
                          ["0xac, 0xb0" if oracle["this_e9_30"][1] else "0x88, 0xa0"]), status)
        rows.append(dict(status_prefix=status, phases=phases, routing=routing, native_outcome=oracle["outcome"]))
    return rows


def second_apply(elf, probe):
    native = runpy.run_path(str(HERE / "replay-r4-trx50-second-apply.py"))
    code, constants, _ = native["source_fixture"](elf)
    full, levels = native["FULL"], native["LEVELS"]
    cases = [(True, False, (1,), None), (False, True, (0,), None), (True, True, (0, 1), "FD0:e0")]
    rows = []
    for alternate, d2, refuse, stall in cases:
        words = [levels[1], levels[5]]
        capture = fixture("board-trx50-loadline-apply-full-refresh")
        inp = capture["inputs"]
        inp.update(vcore0="7", vcore1="3", probe_status=0x20 if alternate else 0x21)
        inp["devices"] = [dict(raw=word, accepts_write=i not in refuse) for i, word in enumerate(words)]
        inp["enable_ec"]["5d"] = 0xf7
        inp["full_refresh"]["responds_at_d2"] = d2
        cfg = {**full["SAMPLE"], "alt_vrm": alternate, "d2_present": d2, "reject": refuse,
               "loadline_words": words, "fields": {0x1c0: "7", 0x1c8: "3"}}
        if stall:
            cfg["stalled"] = stall
            inp["full_refresh"]["wait"] = {"clock": "fd0", "reg": 0xe0}
        original = native["SecondApplyPanel"](code, constants, cfg)
        original.execute_second()
        got = common(probe, capture)["fields"]
        notice = next(i for i, f in enumerate(got) if f["control"] == "pushButton_2")
        check(got[notice]["display"] == "Applied!" and original.sequence[-1] == ["notice"], cfg)
        displayed = {f["control"]: f for f in got[notice+1:] if f["control"] in native["FULL_OUTPUTS"]
                     and f["display"] != "Waiting for data"}
        check(list(displayed) == [control for control, _ in original.updates], (cfg, displayed))
        for control, value in original.updates:
            if control in ("d1_5", "d1_6", "label_20", "label_27", "checkBox"):
                expected = str(value).lower() if isinstance(value, bool) else value
                check(displayed[control]["display"] == expected, (cfg, control, expected, displayed[control]))
        rows.append(dict(alternate=alternate, d2=d2, refused_channels=refuse, wait=original.waiting,
                         native_write_word_sequence=original.word_writes, published_controls=list(displayed)))
    return rows


def firmware_cases(elf, capsule, probe):
    fw = runpy.run_path(str(HERE / "replay-r4-wrx90-tmc-firmware.py"))
    host = runpy.run_path(str(HERE / "replay-wrx90-tmc.py"))
    image, _, _, _ = fw["firmware"](capsule)
    source = host["FIELDS"]["load"](elf)
    grid = host["Grid"](elf, host["native_hex_cells"](elf))
    rows = []
    for text, reject, ticks in [("412000", [], 2), ("2407", [0x6e], 5), ("2399", [0x6f], 1),
                               ("2406", [0x6e, 0x6f], 3), ("2407", [], 1)]:
        capture = fixture("board-wrx90e-tmc-firmware-1405")
        inp = capture["inputs"]
        inp["edits"]["lineEdit_17"] = text
        inp["reject_tmc_writes"] = reject
        profile = inp.pop("tmc_firmware_1405")
        profile["slot5_service_calls"] = ticks
        accepted = tuple(r not in reject for r in host["PAIR"])
        for attempt in range(2):
            original = host["TmcApply"](source, text, accepted, grid)
            try:
                host_trace = original.replay()
                break
            except ValueError:
                # The reused ELF harness has a one-second wall clock limit. Retry
                # a scheduler timeout from a fresh CPU; instruction limits and other
                # execution errors must still fail the comparison.
                if attempt or not original.uc.query(UC_QUERY_TIMEOUT):
                    raise
        plain = common(probe, capture)
        host_word = (original.memory[3, 0x6e] << 8) | original.memory[3, 0x6f]
        check(plain["tmc"][-1] == host_word and not any(f["control"].startswith("tmc_firmware")
              for f in plain["fields"]), (text, reject, plain))

        mcu = fw["Mcs51"](image)
        for addr, key in [(0x1052, "active_word"), (0xfded, "queued_word"), (0xf7ae, "lower_word"),
                          (0xf78e, "upper_word")]:
            mcu.put(addr, profile[key])
        mcu.put(0xf76e, plain["tmc"][4])
        mcu.xram[0xfdf3] = profile["pending_mask"]
        mcu.xram[0xf4d0] = profile["service_flags"]
        mcu.transaction(0xff, 3)
        for reg, value, accepted in original.writes:
            if accepted:
                mcu.transaction(reg, value)
        for _ in range(ticks):
            mcu.run(0x2033)
        inp["tmc_firmware_1405"] = profile
        modeled = decode(probe, capture)
        fields = {f["control"]: f["display"] for f in modeled["fields"]}
        state = [mcu.word(0x1052), mcu.word(0xfded), mcu.xram[0xfdf3], mcu.xram[0xf4d0]]
        observed = [int(fields["tmc_firmware_1405." + key], 16) for key in ("active", "queued", "pending", "flags")]
        check(not modeled["error"] and modeled["tmc"][-1] == mcu.word(0xf76e) and observed == state,
              (text, reject, modeled, state))
        check(fields["label_35"] == str(host_trace["all_rail_displays"][7]) and
              fields["pushButton"] == host_trace["notice"][1], (text, reject))
        check(rejected(decode(probe, dict(capture, board="trx50", dmi_product=BOARDS["trx50"]))),
              ("WRX90E-only firmware accepted on TRX50", text))
        rows.append(dict(edit=text, rejected_registers=reject, ticks=ticks, host_writes=original.writes,
                         host_stored=host_word, firmware_stored=mcu.word(0xf76e), state=state))
    return rows, fw["CAP_SHA"], fw["MBEC_SHA"]


def study(args):
    original = runpy.run_path(str(HERE / "replay-board-w890.py"))
    read = original["elf_reader"](args.elf)
    routing = routes(read, args.probe)
    startup = constructor(read, args.probe)
    frequencies = clocks(args.elf, args.probe)
    apply = second_apply(args.elf, args.probe)
    fw, capsule_sha, image_sha = firmware_cases(args.elf, args.cap, args.probe)
    capture = fixture("board-wrx90e-tmc-firmware-1405")
    near_names = ["WRX90E", "TRX50 / WRX90E", "WRX90E / TRX50", "Pro WS WRX90EX-SAGE SE",
                  BOARDS["wrx90e"] + " OTHER", BOARDS["wrx90e"] + "\0TRX50"]
    for name in near_names:
        check(rejected(decode(args.probe, dict(capture, dmi_product=name))), ("unverified firmware identity", name))
        host_only = copy.deepcopy(capture)
        del host_only["inputs"]["tmc_firmware_1405"]
        check(not decode(args.probe, dict(host_only, dmi_product=name))["error"], ("host substring match", name))
    counts = dict(original_menu=len(routing), original_constructor=len(startup), original_clock=len(frequencies),
                  original_second_apply=len(apply), original_first_apply=len(fw), original_mbec=len(fw),
                  model_routing=2 * len(routing), model_constructor=2 * len(startup),
                  model_clock=2 * len(frequencies), model_second_apply=2 * len(apply),
                  model_plain_and_firmware=4 * len(fw), model_lookalike_with_and_without_firmware=2 * len(near_names))
    disassembler = Cs(CS_ARCH_X86, CS_MODE_64)
    menu_anchors = []
    for pc in (0x8ee612, 0x8ee63d, 0x8ee646, 0x8ee65e, 0x8ee6e1, 0x8ee6ea, 0x8ee6f0,
               0x8ee6f7, 0x8ee700, 0x8ee703, 0x8ee71b):
        ins = next(disassembler.disasm(read(pc, 16), pc, count=1))
        menu_anchors.append(dict(elf_rva=hex(pc), bytes=ins.bytes.hex(), instruction=ins.mnemonic + " " + ins.op_str))
    return dict(schema=1, hardware_accessed=False, source_elf_sha256=hashlib.sha256(args.elf.read_bytes()).hexdigest(),
                wrx90e_capsule_sha256=capsule_sha, wrx90e_mbec_sha256=image_sha,
                probe="analysis/tools/r3-boundary-probe.cpp board (decodeBoardPanelCapture)",
                command="python -B analysis/tools/check-r4-tr5-board-boundaries.py --elf ORIGINAL_ELF --cap WRX90E_1405_CAP --probe R3_BOUNDARY_PROBE --check docs/validation/r4-boundary-wrx90-trx50.json",
                original_rvas={"AMD menu": "0x8ee5f0", "shared panel call": "0x8ee65e", "fallback call": "0x8ee71b",
                               "constructor": "0x9ce260", "step": "0x3a50a0", "second Apply": "0x9cf6d0",
                               "firmware bank 3": "8051 code 0x8857", "firmware service": "8051 code 0x2033"},
                menu_sha256=hashlib.sha256(read(0x8ee5f0, 0x414)).hexdigest(), menu_anchors=menu_anchors,
                original_instruction_cases=sum(v for k, v in counts.items() if k.startswith("original_")),
                native_model_invocations=sum(v for k, v in counts.items() if k.startswith("model_")),
                counts=counts, menu=routing, constructor=startup, clocks=frequencies, second_apply=apply,
                host_and_firmware=fw, host_only_dmi=near_names,
                legacy_quirk=["The second Apply notifies even after refused writes, before refresh.",
                              "D2 absence hides the second clock but still allows the shared refresh to read it.",
                              "The host notice and fixed TMC label are independent of firmware acceptance."],
                scope="Menu search follows supplied DMI bytes. Panel and MCU instructions run with simulated Qt, EC and XRAM. The external WRX90E 1405 profile is available only for its evidenced full product name. No TRX50 MCU identity, physical TMC unit or service period is inferred.",
                r5="Trace the WRX90E slot-5 active word after service to its consumer. Apply the same host byte pair to a separately identified TRX50 firmware image before associating that MCU with a conversion.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("elf", "cap", "probe"):
        parser.add_argument("--" + name, required=True, type=Path)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--check", type=Path)
    args = parser.parse_args()
    data = study(args)
    output = (json.dumps(data, indent=2) + "\n").encode()
    if args.check and args.check.read_bytes() != output:
        raise SystemExit("TR5 boundary report differs from the recorded bytes")
    if args.output:
        args.output.write_bytes(output)
    print(json.dumps(data["counts"]))

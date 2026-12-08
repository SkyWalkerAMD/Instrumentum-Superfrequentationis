#!/usr/bin/env python3
"""Compare both original AMD menus and the two TR5 windows through the public board decoder."""
import argparse
import copy
import json
from pathlib import Path
import runpy
import struct
import subprocess

from unicorn import UC_HOOK_CODE


HERE = Path(__file__).resolve().parent
R4 = runpy.run_path(str(HERE / "check-r4-tr5-board-boundaries.py"))
MB2 = runpy.run_path(str(HERE / "replay-r5-wrx90-b.py"))
MANUAL = runpy.run_path(str(HERE / "replay-r5-trx50-a.py"))
LOAD = runpy.run_path(str(HERE / "replay-r5-trx50-b.py"))
FIRMWARE = runpy.run_path(str(HERE / "replay-r5-wrx90-a.py"))
MENU = MANUAL["MENU"]
PE = MB2["PE"]
BOARDS = R4["BOARDS"]
fixture = R4["fixture"]


def expect(actual, expected, context):
    if actual != expected:
        raise AssertionError((context, actual, expected))


def windows_menu(image, dmi, vendor, device, flag):
    """Run the original PE to its first board constructor, or an unrelated menu arm."""
    machine = MB2["Replay"]()
    cpu = machine.cpu
    reg, put = MB2["get"], MB2["set_reg"]
    for rva, size in ((0xbdc3f0, 0x441), (0x4d8d40, 0x22), (0x60270, 0x42),
                      (0x10777dc, 14)):
        MB2["map_original"](machine, image, PE + rva, size)
    machine.put(PE + 0x4520ab8, bytes(8))  # Security cookie; stop before unwinding the frame.
    machine.put(PE + 0x4527e98, struct.pack("<I", flag))
    data = dmi.encode("utf-8")
    events, reads, searches, calls = [], [], [], []

    def read_pci(uc, *_):
        bdf, offset = reg(uc, "ecx"), reg(uc, "dl")
        expect(bdf, 0, "PE original queried host bridge BDF")
        reads.append(offset)
        put(uc, "eax", {0: vendor, 2: device}[offset])

    def supply_string(uc, *_):
        obj = reg(uc, "rcx")
        if len(data) < 16:
            machine.put(obj, (data + b"\0").ljust(16, b"\0"))
            capacity = 15
        else:
            buf = MB2["QDATA"] + 0x400
            machine.put(buf, data + b"\0")
            machine.put(obj, struct.pack("<Q", buf))
            capacity = len(data)
        machine.put(obj + 16, struct.pack("<QQ", len(data), capacity))
        put(uc, "rax", obj)

    def memchr(uc, *_):
        address, value, length = reg(uc, "rcx"), reg(uc, "dl"), reg(uc, "r8")
        offset = bytes(uc.mem_read(address, length)).find(bytes([value]))
        searches.append(chr(value))
        put(uc, "rax", 0 if offset < 0 else address + offset)

    machine.hook(PE + 0x68d10, read_pci)
    machine.hook(PE + 0x506d20, lambda *_: None)  # Simulated delay between the two PCI reads.
    machine.hook(PE + 0x28d440, supply_string)
    machine.hook(PE + 0xe52b64, memchr)
    machine.hook(PE + 0xe51c2c, lambda uc, *_: put(uc, "rax", MB2["UI"]))
    for rva, name in ((0xce5520, "tr5_mb2"), (0xce0000, "tr5_mb"),
                      (0xbdc42e, "unsupported vendor"), (0xbdc618, "other AMD menu")):
        def selected(uc, addr, _size, _data, panel=name):
            events.append(panel)
            if panel in ("tr5_mb", "tr5_mb2"):
                after, = struct.unpack("<Q", uc.mem_read(reg(uc, "rsp"), 8))
                calls.append(hex(after - PE - 5))
            uc.emu_stop()
        if name in ("tr5_mb", "tr5_mb2"):
            MB2["map_original"](machine, image, PE + rva, 1)
        cpu.hook_add(UC_HOOK_CODE, selected, begin=PE + rva, end=PE + rva)
    put(cpu, "rcx", MB2["PANEL"])
    put(cpu, "rsp", MB2["STACK"] + 0xfc8)
    cpu.emu_start(PE + 0xbdc3f0, MB2["STOP"], count=10000)
    expect(len(events), 1, "one first constructor or non-TR5 arm")
    return dict(panel=events[0], constructor_calls=calls, pci_word_offsets=reads,
                substring_searches="".join(searches))


def route_matrix(elf, pe):
    fixture_data = MENU["load_fixture"]()
    for func in fixture_data["functions"]:
        expect(elf.read(func["address"], func["size"]), bytes.fromhex(func["code_hex"]), func["symbol"])
    rows = []
    for name in (BOARDS["wrx90e"], BOARDS["trx50"], "TRX50/WRX90E", "WRX90E/TRX50",
                 "Pro WS WRX90EX-SAGE SE", "WRX90\0E-trX50", "X" * 22 + "TRX50",
                 "x\0WRX90E", "Pro WS TrX50-SAGE WIFI", "x"):
        for vendor, bdf, shimada, pe_flag in (
            (0x1022, -1, False, 0), (0x1022, 0, False, 0), (0x1022, 0x100, False, 0),
            (0x1022, -1, True, 1), (0x1002, 0x100, False, 0), (0x1002, -1, True, 1),
            (0x8086, 0, True, 1), (0x1022, -1, False, 0x100),
        ):
            device = 0x14a4 if bdf == 0 else 0x4321
            native = MENU["MenuMachine"](fixture_data, dict(board=name, vendor=vendor, tr5_bdf=bdf, shimada=shimada))
            outcome = native.run(MENU["AMD"])
            expect(outcome["outcome"], "returned", (vendor, name))
            panels = [p["panel"] for p in native.panels]
            windows = windows_menu(pe, name, vendor, device, pe_flag)
            shared = vendor in (0x1022, 0x1002) and ("WRX90E" in name or "TRX50" in name)
            if shared:
                expect((panels, windows["panel"]), (["tr5_mb2"], "tr5_mb2"), name)
                expect(windows["pci_word_offsets"], [0], "DMI short-circuited alternate detection")
            else:
                fallback = vendor in (0x1022, 0x1002) and (bdf != -1 or shimada)
                expect("tr5_mb" in panels, fallback, "ELF alternate route")
                fallback_pe = vendor in (0x1022, 0x1002) and ((vendor == 0x1022 and device == 0x14a4) or pe_flag != 0)
                expect(windows["panel"] == "tr5_mb", fallback_pe, "PE alternate route")
            rows.append(dict(dmi=name, vendor=hex(vendor), tr5_bdf=bdf, elf_shimada=shimada, pe_fallback_dword=pe_flag,
                             pe_host_device=hex(device), elf_panels=panels, pe=windows))
    return rows


def images(elf_path, pe_path):
    read = MB2["Image"]
    return read(elf_path, MB2["BASE"]["ELF_SHA"]), read(pe_path, MB2["BASE"]["PE_SHA"])


class PublicCaptures:
    def __init__(self, probe):
        self.probe = probe
        self.count = 0

    def __call__(self, capture, accepted=True):
        result = R4["decode"](self.probe, capture)
        self.count += 1
        context = (self.count, capture["board"], capture["action"], capture.get("dmi_product"))
        if accepted:
            expect(result["error"], 0, context)
        else:
            expect(R4["rejected"](result), True, context)
        return result


def field(result, key, label=False):
    found = [r for r in result["fields"] if r["label" if label else "control"] == key]
    expect(len(found), 1, ("unambiguous published field", key, found))
    return found[0]


def route_captures(rows, decode):
    sample = fixture("board-wrx90e-mb2-apply-bclk-windows")
    for row in rows:
        name, vendor = row["dmi"], int(row["vendor"], 16)
        for os in ("linux", "windows"):
            shared = "tr5_mb2" in row["elf_panels"] if os == "linux" else row["pe"]["panel"] == "tr5_mb2"
            fallback = "tr5_mb" in row["elf_panels"] if os == "linux" else row["pe"]["panel"] == "tr5_mb"
            for board in BOARDS:
                cap = copy.deepcopy(sample)
                cap.update(board=board, dmi_product=name, pci_vendor=vendor)
                cap["inputs"]["original_os"] = os
                accept = shared and board == ("wrx90e" if "WRX90E" in name else "trx50")
                got = decode(cap, accept)
                if accept:
                    expect(got["panel"], "tr5_mb2", (os, name))
                    expect(field(got, "qt_metacall")["display"], "closeEvent" if os == "linux" else "Apply BCLK", name)
            inputs = {"source": os, "d2_status": 0, "edits": {"d1_5": "old1", "d1_6": "old0"},
                      "pages": [{"page": 1, "fd1": 99, "fd0": 49, "fraction": 1 << 28}]}
            if os == "linux":
                inputs.update(tr5_bdf=row["tr5_bdf"], shimada=row["elf_shimada"])
            else:
                inputs.update(root_device_id=int(row["pe_host_device"], 16), tr5_menu_flag=row["pe_fallback_dword"])
            cap = dict(schema=1, board="tr5", pci_vendor=vendor, dmi_product=name,
                       action="manual-bclk-refresh", inputs=inputs)
            got = decode(cap, fallback)
            if fallback:
                expect((got["panel"], field(got, "d1_5")["display"], field(got, "d1_6")["display"]),
                       ("tr5_mb", "100", "200"), name)


def clock_paths(elf, pe, elf_path, decode):
    raw_slots = MB2["linux_routes"](elf)
    expect(next(x["dispatch"] for x in raw_slots if (x["slot"], x["call_type"]) == (3, 0)), "closeEvent", "ELF")
    constructors = [MB2["windows_construction"](pe, d2, alt) for d2 in (False, True) for alt in (False, True)]
    rows = []
    counts = {"elf_mb2_metacall": len(raw_slots), "pe_mb2_constructor": len(constructors), "pe_mb2_apply": 0,
              "elf_fallback_apply_refresh_pairs": 0, "pe_fallback_apply_refresh_pairs": 0}
    for d2 in (False, True):
        for clk1, clk0 in (("", " 96.5 "), ("bad", ""), ("100.125", "0")):
            sig1, sig0 = 0x4d43ffff, 0x42430001
            oracle = MB2["clock_slot"](pe, d2, clk1, clk0, sig1, sig0, 1)
            counts["pe_mb2_apply"] += 1
            for board, name in BOARDS.items():
                capture = fixture("board-wrx90e-mb2-apply-bclk-windows")
                capture.update(board=board, dmi_product=name)
                values = capture["inputs"]
                values.update(responds_at_d2=d2, edits={"d1_5": clk1, "d1_6": clk0},
                              accepts={"clk1": False, "clk0": False})
                if not d2:
                    values["clock_replies"]["clk1"] = 101.125
                got = decode(capture)
                expect([field(got, w)["display"] for w in ("d1_5", "d1_6")], oracle["display"], "independent readback")
                expect(field(got, "d1_6")["visible"], d2, "D2 visibility")
                expect(field(got, "clk1_setter")["display"], "Rejected by simulation", "refusal")
                expect(any(x["control"] == "clk0_setter" for x in got["fields"]), d2 and bool(clk0), "empty second edit")
                expect(any(x["display"] == "Applied!" for x in got["fields"]), False, "no modal")
                for missing in (("before_clk1", "clk1", "clk0") if d2 else ("clk1",)):
                    cut = copy.deepcopy(capture)
                    cut["inputs"]["clock_replies"][missing] = None
                    truncated = decode(cut)
                    # Stop just before the relevant original helper returns. Its setText has not run.
                    visible = [oracle["display"][0] if missing == "clk0" else clk1, clk0]
                    expect([field(truncated, w)["display"] for w in ("d1_5", "d1_6")], visible, missing)
            rows.append({"window": "PE tr5_mb2", "d2": d2, "edits": [clk1, clk0],
                         "setter_calls": [x[0] for x in oracle["events"] if "write" in x[0]],
                         "display": oracle["display"]})
    qt, fmt = MANUAL["QtDouble"](elf_path), MANUAL["NUMBER"]["QtGeneralNumber"](elf_path)
    for os, image in (("linux", elf), ("windows", pe)):
        is_pe = os == "windows"
        table, _ = MANUAL["clock_table"](image, is_pe)
        for internal in (False, True):
            cfg = {"edits": ["125.75", "160"], "internal": internal,
                   "scratch": [0x4d430001, 0x42430002], "strap": 1,
                   "refused": [] if internal else ["write-fd1/block", "write-fd0/block"]}
            native = MANUAL["execute"](image, is_pe, table, qt, fmt, cfg)
            counts[("pe" if is_pe else "elf") + "_fallback_apply_refresh_pairs"] += 1
            cap = fixture("board-tr5-manual-bclk")
            vals = cap["inputs"]
            vals.update(source=os, edits=dict(zip(("d1_5", "d1_6"), cfg["edits"])),
                        d2_status=1 if internal else 0,
                        fch={f"{addr:02x}": value for addr, value in MANUAL["FCH_INITIAL"].items()},
                        refused=cfg["refused"], root_device_id=0x14a4, tr5_menu_flag=False)
            for refresh in (False, True):
                vals["refresh_after_apply"] = refresh
                got = decode(cap)
                expect([field(got, w)["display"] for w in ("d1_5", "d1_6")],
                       native["later_display"] if refresh else cfg["edits"], (os, internal, refresh))
                expect(field(got, "d1_6")["visible"], not internal, "hidden fallback manual edit")
                expect(any(x["display"] == "Applied!" for x in got["fields"]), False, "fallback has no modal")
            rows.append({"window": os + " tr5_mb", "internal_clock": internal,
                         "apply_edits": cfg["edits"], "separate_refresh": native["later_display"],
                         "scratch_after": native["scratch_after"]})
    return counts, rows


def stalled_writes(elf_path, decode):
    code, constants, _ = LOAD["source"](elf_path)
    rows = []
    for alt in (False, True):
        for lane, phase in ((0, "stop"), (0, "restore"), (1, "stop"), (1, "page-status"),
                            (1, "word-status"), (1, "restore")):
            # Select a different D2 state for the two address layouts. Both panel identities get identical input.
            board = "trx50" if alt else "wrx90e"
            refused = [1] if phase == "restore" else [0]
            oracle = LOAD["run_case"](code, constants, "cross-board " + phase, board, alt,
                                      rejected=refused, wait=(lane, phase), limit=4)
            cap = fixture("board-trx50-loadline-write-wait")
            v = cap["inputs"]
            v.update(probe_status=0x20 if alt else 0x21, vcore0="4", vcore1="7",
                     write_wait={"channel": lane, "phase": phase},
                     devices=[{"raw": w, "accepts_write": i not in refused} for i, w in enumerate(LOAD["INITIAL_WORDS"])])
            v["full_refresh"]["responds_at_d2"] = alt
            observed = []
            for name, dmi in BOARDS.items():
                got = decode(dict(cap, board=name, dmi_product=dmi))
                words = [int(field(got, f"VCore{i} stored word", True)["display"]) for i in (0, 1)]
                expect(words, [int(w, 16) for w in oracle["device_words"]], phase)
                expect(int(field(got, "EC mode", True)["display"]), oracle["EC_4_00_at_end"], phase)
                expect(field(got, "Pending load-line write", True)["raw"], f"VCore{lane} {phase}", phase)
                expect(field(got, "d1_6")["visible"], alt, "separately gated CLK0")
                expect(any(f["control"] == "pushButton_2" for f in got["fields"]), oracle["Apply_notice"], phase)
                observed.append(got["fields"])
            expect(observed[0], observed[1], "shared panel response at EC wait")
            rows.append(dict(alternate=alt, lane=lane, phase=phase, word_refusals=refused,
                             devices=oracle["device_words"], ec_mode=oracle["EC_4_00_at_end"], notice=oracle["Apply_notice"]))
    return rows


def firmware_boundary(capsule, decode):
    code, _, _, _ = FIRMWARE["R4"]["firmware"](capsule)
    samples = []
    for request, edit in ((336, "2100"), (384, "2400"), (512, "3200")):
        for phase, irqs, scans in ((0, 2, 2), (1, 2, 0), (1, 2, 2), (3, 1, 1), (255, 1, 1)):
            native = FIRMWARE["host_to_channel"](code, request, phase, irqs, scans)
            cap = fixture("board-wrx90e-tmc-runtime-1405")
            val = cap["inputs"]
            val["edits"]["lineEdit_17"] = edit
            val["tmc_firmware_1405"]["runtime"] = dict(phase=phase, event_latch=0,
                                                       events=["timer0"] * irqs + ["dispatch"] * scans)
            got = decode(cap)
            expect(int(field(got, "tmc_firmware_1405.active")["display"], 16), native["active_after"], native)
            expect(int(field(got, "tmc_firmware_1405.service_calls")["display"]), native["service_calls"], native)
            expect(int(field(got, "tmc_firmware_1405.pending")["display"], 16), native["pending_mask_after"], native)
            expect(got["tmc"][-1], native["request_after"], native)
            for board, name, plain_valid in (("trx50", BOARDS["trx50"], True),
                                             ("wrx90e", "TRX50/WRX90E", True),
                                             ("wrx90e", BOARDS["wrx90e"] + "\0TRX50", True),
                                             ("trx50", "TRX50/WRX90E", False)):
                swapped = dict(cap, board=board, dmi_product=name)
                decode(swapped, False)
                plain = copy.deepcopy(swapped)
                del plain["inputs"]["tmc_firmware_1405"]
                host = decode(plain, plain_valid)
                if plain_valid:
                    expect(any(f["control"].startswith("tmc_firmware_1405") for f in host["fields"]), False, "host only")
                    expect(host["tmc"][-1], request, (board, "host bytes"))
            samples.append(dict(request=request, phase=phase, irqs=irqs, scans=scans,
                                final_request=native["request_after"], active=native["active_after"],
                                service_calls=native["service_calls"], pending=native["pending_mask_after"]))
    return samples


def isolation(decode, stream_probe):
    windows = fixture("board-wrx90e-mb2-apply-bclk-windows")
    firmware = fixture("board-wrx90e-tmc-runtime-1405")
    shared = fixture("board-trx50-loadline-write-wait")
    manual = fixture("board-tr5-manual-bclk-refused")
    cut = copy.deepcopy(windows)
    cut["inputs"]["clock_replies"]["clk0"] = None
    unexpected = copy.deepcopy(manual)
    unexpected["dmi_product"] = BOARDS["wrx90e"]
    captures = [(windows, True), (shared, True), (firmware, True),
                (dict(firmware, board="trx50", dmi_product=BOARDS["trx50"]), False),
                (cut, True), (manual, True), (unexpected, False),
                (dict(manual, board="wrx90e", dmi_product=BOARDS["wrx90e"]), False),
                (dict(windows, board="tr5", dmi_product="TrX50"), False),
                (windows, True), (shared, True), (firmware, True)]
    expected = []
    for cap, ok in captures:
        result = decode(cap, ok)
        expected.append((result["error"], result["panel"],
                         [[f["control"], f["raw"], f["display"], str(int(f["visible"]))] for f in result["fields"]]))
    expect(expected[:3], expected[-3:], "public replay after cross-window rejections")
    if stream_probe:
        encoded = "".join(json.dumps(cap) + "\n" for cap, _ in captures).encode()
        output = iter(subprocess.check_output([str(stream_probe)], input=encoded).decode().splitlines())
        for error, panel, fields in expected:
            err, pan, _edits, size = next(output).split("\t")
            expect((int(err), pan, int(size)), (error, panel, len(fields)), "in-process replay header")
            expect([next(output).split("\t") for _ in fields], fields, "in-process ordered fields")
        expect(next(output, None), None, "in-process trailing output")
    return [{"board": cap["board"], "action": cap["action"], "accepted": good} for cap, good in captures]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", required=True, type=Path)
    parser.add_argument("--windows", required=True, type=Path)
    parser.add_argument("--cap", required=True, type=Path)
    parser.add_argument("--probe", required=True, type=Path, help="r3-boundary-probe.cpp linked to the shared core")
    parser.add_argument("--stream-probe", type=Path, help="also compare the mixed sequence in one r4-workstation-boundary-probe.cpp process")
    parser.add_argument("--output", type=Path)
    parser.add_argument("--check", type=Path)
    args = parser.parse_args()
    elf, pe = images(args.elf, args.windows)
    decode = PublicCaptures(args.probe)
    routes = route_matrix(elf, pe)
    route_captures(routes, decode)
    counts = {"menu_core_captures": decode.count}
    original_clocks, clocks = clock_paths(elf, pe, args.elf, decode)
    counts["clock_core_captures"] = decode.count - sum(counts.values())
    holds = stalled_writes(args.elf, decode)
    counts["loadline_core_captures"] = decode.count - sum(counts.values())
    fw = firmware_boundary(args.cap, decode)
    counts["firmware_and_host_core_captures"] = decode.count - sum(counts.values())
    mixed = isolation(decode, args.stream_probe)
    counts["mixed_core_captures"] = decode.count - sum(counts.values())
    native = dict(elf_menu=len(routes), pe_menu=len(routes), **original_clocks,
                  elf_loadline_waits=len(holds), firmware_8051=len(fw))
    # Each fallback pair is one input executed through the original Apply and its separate refresh slot.
    report = dict(schema=1, platforms=["WRX90E", "TRX50", "alternate tr5_mb"],
                  original_scenario_counts=native, original_scenarios=sum(native.values()),
                  public_capture_counts=counts, public_captures=decode.count, hardware_accessed=False,
                  source_elf_sha256=MB2["BASE"]["ELF_SHA"], source_pe_sha256=MB2["BASE"]["PE_SHA"],
                  wrx90e_capsule_sha256=FIRMWARE["R4"]["CAP_SHA"], mbec_sha256=FIRMWARE["R4"]["MBEC_SHA"],
                  elf_menu=MB2["evidence"](elf, 0, [("AMD motherboard menu", 0x8ee5f0, 0x414),
                                            ("is_tr5_es", 0x21e210, 0x24)],
                                            (0x8ee612, 0x8ee63d, 0x8ee646, 0x8ee65e, 0x8ee6e1,
                                             0x8ee6ea, 0x8ee6f0, 0x8ee6f7, 0x8ee700, 0x8ee71b,
                                             0x21e218, 0x21e21a, 0x21e21f, 0x21e224, 0x21e229, 0x21e22c)),
                  pe_menu=MB2["evidence"](pe, PE, [("AMD motherboard menu", 0xbdc3f0, 0x441),
                                            ("AMD vendor gate", 0x4d8d40, 0x22),
                                            ("host 1022:14a4 gate", 0x60270, 0x42)],
                                            (0xbdc421, 0xbdc515, 0xbdc5b2, 0xbdc602, 0xbdc60f, 0xbdc660,
                                             0xbdc6a6, 0x60282, 0x6029f, 0x68d64, 0x68d66)),
                  menu_matrix=routes, clock_windows=clocks, loadline_write_boundaries=holds,
                  wrx90e_1405_cases=fw, mixed_capture_sequence=mixed,
                  sources_and_scope=[
                      "ELF: original menu DMI substring branches and first PCI search result. PE: real menu, vendor helper and BDF 0 device helper; PCI words, the DMI getter, allocator, delay and CRT memchr use synthetic inputs.",
                      "Both Windows and Linux menu results refer to the first board window. One non-TR5 Windows arm stops before the unrelated 850 query. The Windows global DWORD at RVA 0x4527e98 and the ELF Shimada flag are explicit separate captured predicates.",
                      "PE tr5_mb2 clock setter outcomes are simulated; a truncated reply is compared to the prefix of the independently executed original slot. The firmware runner operates only on the pinned WRX90E MBEC common code.",
                      "The optional stream probe compares the listed mixed captures in a single process with their separately decoded ordered field arrays. Its checks do not add to public_captures."],
                  legacy_quirk=["tr5_manual_clock_scratch_ignores_fd_refusal", "tr5_manual_internal_refresh_reads_external",
                                "tr5_windows_clock_button_blank_clk1_reaches_setter", "tr5_loadline_restore_forces_ec_mode_two",
                                "wrx90e_tmc_timer0_pending_bit_coalesces"],
                  r6="Follow the Windows fallback global DWORD producer and the selector/clock device beyond its simulated ABI, preserving the two menu predicates and the WRX90E firmware identity.")
    output = (json.dumps(report, indent=2, ensure_ascii=True) + "\n").encode()
    if args.check:
        expect(output == args.check.read_bytes(), True, "deterministic archived TR5 cross-board evidence")
    if args.output:
        args.output.write_bytes(output)
    print(f"{report['original_scenarios']} original scenarios and {decode.count} public captures passed")


if __name__ == "__main__":
    main()

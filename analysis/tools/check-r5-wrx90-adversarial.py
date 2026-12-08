#!/usr/bin/env python3
"""Compare WRX90E mixed firmware events and both original panel builds with the public decoder."""
import argparse
import hashlib
import itertools
import json
from pathlib import Path
import runpy


HERE = Path(__file__).resolve().parent
FIXTURES = HERE.parent / "fixtures"
A = runpy.run_path(str(HERE / "replay-r5-wrx90-a.py"))
B = runpy.run_path(str(HERE / "replay-r5-wrx90-b.py"))
ADAPTER = runpy.run_path(str(HERE / "check-r4-wrx90-adversarial.py"))
MENU = runpy.run_path(str(HERE / "emulate-legacy-menu-routing.py"))


def check(actual, expected, context):
    if actual != expected:
        raise AssertionError((context, actual, expected))


def capture(name):
    return json.loads((FIXTURES / name).read_bytes())


def read_panel(probe, source):
    error, panel, tmc, fields = ADAPTER["decode"](probe, source)
    check((error, panel), (0, "tr5_mb2"), source)
    return tmc, fields


def mixed_events(code, probe):
    # Use 1405 machine state as the oracle for each cut of the same session.
    # The host has no TMC edit here, so no host request can hide a firmware write.
    routines = {"timer0": 0x800b, "dispatch": 0xb0bd, "init_output": 0x0340,
                "load_defaults": 0xa661, "increase": 0xb7a0, "decrease": 0xb3fe}
    workflows = [
        ("coalesced then redelivered", 0x150, 0x159, 1, 0x20, 0x80, 0x40,
         ["timer0", "timer0", "dispatch", {"decrease": 6}, "dispatch", "timer0",
          "dispatch", "timer0", "dispatch"]),
        ("unsupported phase before folding", 0x150, 0x155, 0xff, 0x20, 0, 0x12,
         ["dispatch", "timer0", "dispatch", "timer0", "dispatch", "timer0", "dispatch"]),
        ("load defaults when already equal", 0x150, 0x158, 3, 0x20, 0x80, 0x42,
         ["load_defaults", "dispatch", "timer0", "dispatch", {"increase": 0xffff}]),
        ("fallback storage then runtime defaults", 0x120, 0x150, 3, 0x20, 0x91, 0x40,
         ["init_output", "load_defaults", "timer0", "dispatch", {"decrease": 0}]),
        ("runtime defaults then fallback storage", 0x120, 0x150, 3, 0x20, 0x91, 0x40,
         ["load_defaults", "init_output", "timer0", "dispatch", {"decrease": 0}]),
        ("stale service flag with empty pending mask", 0x180, 0x120, 1, 0, 0x90, 0x62,
         ["dispatch", {"increase": 0}, "timer0", "dispatch", "timer0", "dispatch"]),
        ("reverse movement with disjoint mirror", 0x1ef, 0x124, 3, 0x20, 0, 0x02,
         [{"decrease": 0xffff}, "dispatch", {"increase": 0xffff}, "timer0", "dispatch",
          "timer0", "dispatch", {"increase": 0}]),
    ]
    sessions = []
    for name, active, queued, phase, mask, flags, event_latch, actions in workflows:
        cpu = A["ChannelReplay"](code)
        cpu.summarize_callbacks = True
        cpu.xram[A["EVENT"]], cpu.xram[A["PHASE"]] = event_latch, phase
        cpu.xram[A["PENDING"]], cpu.xram[0xf4d0] = mask, flags
        cpu.xram[4], cpu.xram[0x1050] = 0x41, 0xc2
        for address, value in ((A["ACTIVE"], active), (A["REQUEST"], 0xabcd),
                               (A["TARGET"], queued), (0xf7ae, 0x120), (0xf78e, 0x1ff)):
            cpu.put(address, value)
        source = capture("board-wrx90e-tmc-runtime-1405.json")
        inputs = source["inputs"]
        inputs.update(edits={}, ec_tmc=[0xab, 0xcd])
        fw = inputs["tmc_firmware_1405"]
        fw.update(lower_word=0x120, upper_word=0x1ff, active_word=active,
                  queued_word=queued, pending_mask=mask, service_flags=flags)
        timeline = fw["runtime"] = dict(phase=phase, event_latch=event_latch, events=[])
        writes = irqs = 0
        snapshots = []
        for action in actions:
            kind = action if isinstance(action, str) else next(iter(action))
            begin = len(cpu.access)
            if kind == "dispatch":
                # Scan only the timer entry. Unrelated latched bits must survive.
                cpu.xram[0xfb60] = 1
                cpu.direct[0xa8] = 0x82
                cpu.run(routines[kind], 0xb128)
            elif kind in ("increase", "decrease"):
                cpu.direct[7] = 5
                cpu.direct[4], cpu.direct[5] = divmod(action[kind], 256)
                cpu.run(routines[kind])
                writes += int(any(addr == A["ACTIVE"] and rw == "write"
                                  for _, addr, rw, _ in cpu.access[begin:]))
            elif kind in ("init_output", "load_defaults"):
                timeline["init_bytes"] = dict(xdata_0004=0x41, xdata_1050=0xc2)
                cpu.run(routines[kind], 0x03ed if kind == "init_output" else 0xffff)
            else:
                cpu.run(routines[kind])
                irqs += 1
            timeline["events"].append(action)
            dispatches = cpu.entries.count(0xb2ea)
            tmc, fields = read_panel(probe, source)
            by_name = {f[0].split(".")[-1]: f for f in fields if f[0].startswith("tmc_firmware_1405.")}
            native = dict(phase=cpu.xram[A["PHASE"]], event_latch=cpu.xram[A["EVENT"]],
                          queued=cpu.word(A["TARGET"]), active=cpu.word(A["ACTIVE"]),
                          flags=cpu.xram[0xf4d0], pending=cpu.xram[A["PENDING"]],
                          timer0_irqs=irqs, service_calls=cpu.entries.count(0x2033),
                          dispatches=dispatches, adjust_writes=writes)
            for key, value in native.items():
                check(int(by_name[key][3], 0), value, (name, action, key))
            check(tmc[-1], cpu.word(A["REQUEST"]), (name, action, "request"))
            check("physical scale unknown" in by_name["active"][2], True, "physical unit boundary")
            if "init_bytes" in timeline:
                check(bytes(int(x, 16) for x in by_name["output_block"][3].split()),
                      bytes(cpu.xram[0x1050:0x1056]), name)
                check(int(by_name["selector_byte"][3], 0), cpu.xram[4], name)
                check(by_name["runtime_bounds"][3],
                      f"0x{cpu.word(0xf7ae):04X}..0x{cpu.word(0xf78e):04X}", name)
                native.update(selector_byte=cpu.xram[4], output_block=cpu.xram[0x1050:0x1056].hex())
            snapshots.append(dict(action=action, request=tmc[-1], **native))
        sessions.append(dict(case=name, initial_phase=phase, initial_mask=mask, initial_flags=flags,
                             initial_active=active, initial_queue=queued, initial_latch=event_latch,
                             snapshots=snapshots))
    return sessions


def enable_matrix(elf, pe, probe):
    result = []
    for number, (checked, gate, ready) in enumerate(itertools.product((False, True), range(6), (False, True))):
        regs = [0x58, 0x5c, 0x59, 0x5d] if checked else [0x59, 0x5d]
        reg = regs[-1 - (gate % len(regs))]
        # Vary which previous write gets through rather than always denying the immediately preceding one.
        reject = [r for i, r in enumerate(regs) if (i + gate) % 3 == 0]
        reads = 2 + (number % 5) if ready else 8
        oracle = []
        for image, windows in ((elf, False), (pe, True)):
            oracle.append(B["window_rows"](image, checked, reg, gate, reads if ready else None,
                                            reject, windows))
        check(oracle[0], oracle[1], (checked, gate, "two original builds"))
        original = oracle[0]
        source = capture("board-wrx90e-first-apply.json")
        inputs = source["inputs"]
        inputs.update(edits={}, checked=checked, enable_ec={f"{r:02x}": v for r, v in B["INITIAL"].items()},
                      reject_enable_writes=reject,
                      enable_write_capture=dict(reg=reg, stage=gate, busy_status=0xff,
                                                busy_replies=reads, ready_status=0xfd if ready else None))
        _, fields = read_panel(probe, source)
        by_name = {f[0].lower(): f[3] for f in fields}
        wire = [[int(f[2], 16), int(f[3], 16)] for f in fields if f[1] == "Enable port output"]
        accepted = [(f[1], f[3]) for f in fields if f[0] == "checkBox" and f[1] == "EC write"]
        check([f[1] == "Accepted by simulation" for f in accepted],
              [was_accepted for _, _, was_accepted in original["writes"]], (reg, gate, "writes"))
        if ready:
            sent = next(v for r, v, _ in original["writes"] if r == reg)
            check(wire, [[0x66, 0x81], [0x62, 0xff], [0x62, 2], [0x66, 0x81], [0x62, reg], [0x62, sent]], "outputs")
        else:
            check(wire, original["pending_wire_prefix"], "pending wire prefix")
        check("Applied!" in [f[3] for f in fields], original["notice"], "notice")
        for r, value in original["bank2"].items():
            check(int(by_name["enable_bank2_" + r[2:]]), value, "bank 2 bytes")
        result.append(dict(checked=checked, register=hex(reg), stage=gate, released=ready,
                           rejected=reject, outputs=wire, bank2=original["bank2"], notice=original["notice"]))
    return result


def blocked_enable_reads(image, windows, pending_register):
    """Interrupt an actual banked read before the slot can enter its writer."""
    reads, writes = [], []
    reader = B["PE"] + 0x4d2d70 if windows else 0x4b2920
    writer = B["PE"] + 0x4d75e0 if windows else 0x4b2950

    class ReadPending(Exception):
        pass

    class Observe(B["Replay"]):
        def __init__(self):
            super().__init__()
            self.cpu.hook_add(B["UC_HOOK_CODE"], lambda *_: writes.append(writer), begin=writer, end=writer)

        def hook(self, address, callback):
            def before(uc, pc, *args):
                reg = B["get"](uc, "dl" if windows else "sil")
                reads.append(reg)
                if reg == pending_register:
                    raise ReadPending
                callback(uc, pc, *args)
            return super().hook(address, before if address == reader else callback)

    native = B["window_rows"]
    origin = native.__globals__["Replay"]
    try:
        native.__globals__["Replay"] = Observe
        native(image, True, None, None, 0, [], windows)
        raise AssertionError(("expected pending original read", pending_register))
    except ReadPending:
        pass
    finally:
        native.__globals__["Replay"] = origin
    check(writes, [], "writer reached with preceding read still pending")
    return reads


def unreachable_observations(elf, pe, probe):
    rows = []
    # A per-capture gate observation must have been executed; independent
    # device refusal policies can still describe an unvisited register.
    for checked, target, early in ((False, 0x58, None), (False, 0x5c, None),
                                   (True, 0x58, 0x5c), (True, 0x5d, 0x59)):
        evidence = []
        for image, windows in ((elf, False), (pe, True)):
            if early is None:
                returned = B["window_rows"](image, False, None, None, 0, [], windows)
                registers = [r for r, _, _ in returned["writes"]]
                check(target in registers, False, "uncheck arm unexpectedly visited observed write")
                evidence.append(dict(completed_write_registers=registers))
            else:
                evidence.append(dict(read_prefix=blocked_enable_reads(image, windows, early),
                                     completed_write_registers=[]))
        check(evidence[0], evidence[1], "unreachable observation differs by host")
        src = capture("board-wrx90e-first-apply.json")
        src["inputs"].update(checked=checked, edits={}, enable_write_capture=dict(reg=target, stage=2,
                             busy_replies=6, ready_status=None))
        if early is not None:
            src["inputs"]["enable_wait"] = dict(phase="apply", reg=early)
        error, _, tmc, fields = ADAPTER["decode"](probe, src)
        check((error < 0, tmc[0], fields), (True, 0, []), src)
        rows.append(dict(checked=checked, observed_target=hex(target), earlier_read_wait=early,
                         rejected_capture=True, both_originals=evidence[0]))
    return rows


def clock_matrix(elf, pe, probe):
    # Inject independent device refusal decisions. The original clocks below are
    # helper-boundary replies, deliberately distinct from the requested values.
    result = []
    for index, (d2, clk0, strap) in enumerate(itertools.product((False, True), ("", "bad", " 96.5 "), (0, 1))):
        clk1 = ["", "bad", "100.125", "1,5"][index % 4]
        sig1 = 0x4d430012 if index % 3 else 0x4d420012
        sig0 = 0x42430102 if index % 4 else 0x42420102
        original = B["clock_slot"](pe, d2, clk1, clk0, sig1, sig0, strap)
        accepts = {key: (index + i) % 3 != 0 for i, key in enumerate(("clk1", "clk0", "scratch0", "scratch1"))}
        inputs = dict(original_os="windows", responds_at_d2=d2, edits=dict(d1_5=clk1, d1_6=clk0),
                      accepts=accepts, scratch0=f"0x{sig1:08x}", scratch1=f"0x{sig0:08x}", selector=strap,
                      clock_replies=dict(before_clk1=77, clk1=102.10005 if d2 else 101.125, clk0=93.75))
        source = dict(schema=1, board="wrx90e", pci_vendor=0x1022, dmi_product="Pro WS WRX90E-SAGE SE",
                      action="mb2-apply-bclk", inputs=inputs)
        _, fields = read_panel(probe, source)
        setters = {"write1": "clk1", "alternate_write1": "clk1", "write0": "clk0",
                   "side_effect_a": "scratch0", "side_effect_b": "scratch1"}
        writes = [(setters[e[0]], e[1]) for e in original["events"] if e[0] in setters]
        actual = [(f[0][:-7], float(f[2]), f[3].startswith("Accepted"))
                  for f in fields if f[0].endswith("_setter")]
        check(actual, [(key, value, accepts[key]) for key, value in writes], "PE setter order and arguments")
        check([f[3] for f in fields if f[0] in ("d1_5", "d1_6")], original["display"], "independent clock readbacks")
        check([f[4] for f in fields if f[0] == "d1_6"], [str(int(d2))], "secondary visibility")
        result.append(dict(d2=d2, edits=[clk1, clk0], selector=strap,
                           original_setters=[list(item) for item in writes],
                           accepted=accepts, original_display=original["display"]))
    slots = B["linux_routes"](elf)
    case = next(row for row in slots if row["slot"] == 3 and row["call_type"] == 0)
    source["inputs"] = {"original_os": "linux"}
    _, fields = read_panel(probe, source)
    check([(f[0], f[3]) for f in fields], [("qt_metacall", case["dispatch"])], "ELF slot 3")
    return result, slots


def clock_cutoffs(pe, probe):
    """Stop the PE metacall at an unanswered getter and observe only earlier side effects."""
    results = []
    getters = {0x28f060: "fd1", 0x28ee70: "fd0", 0x1e2db0: "alternate"}
    setters = {0x240f30: "clk1", 0x28f620: "clk1", 0x28f3d0: "clk0",
               0x56c50: "scratch0", 0x56ca0: "scratch1"}
    set_text_iat = B["BASE"]["TLS"] + 0x100 + 4 * 8
    for d2, missing, desired in ((False, "clk1", ("alternate", 1)),
                                 (True, "before_clk1", ("fd1", 1)),
                                 (True, "clk1", ("fd1", 2)),
                                 (True, "clk0", ("fd0", 1))):
        observed_writes, published = [], []
        reads = {}

        class ReachedGetter(Exception):
            pass

        class Prefix(B["Replay"]):
            def hook(self, address, callback):
                def observe(uc, pc, *args):
                    rva = pc - B["PE"]
                    name = getters.get(rva)
                    if name:
                        reads[name] = reads.get(name, 0) + 1
                        if (name, reads[name]) == desired:
                            raise ReachedGetter
                    if rva in setters:
                        observed_writes.append(setters[rva])
                    if pc == set_text_iat:
                        published.append(B["get"](uc, "rcx") - B["WIDGETS"])
                    callback(uc, pc, *args)
                return super().hook(address, observe)

        slot = B["clock_slot"]
        origin = slot.__globals__["Replay"]
        try:
            slot.__globals__["Replay"] = Prefix
            slot(pe, d2, "bad", " 96.5 ", 0x4d430001, 0x4243ffff, 1)
            raise AssertionError(("missing original cutoff", desired))
        except ReachedGetter:
            pass
        finally:
            slot.__globals__["Replay"] = origin
        replies = dict(before_clk1=77, clk1=102.10005 if d2 else 101.125, clk0=93.75)
        replies[missing] = None
        inputs = dict(original_os="windows", responds_at_d2=d2, edits={"d1_5": "bad", "d1_6": " 96.5 "},
                      scratch0="0x4d430001", scratch1="0x4243ffff", selector=1,
                      accepts={"clk1": False, "scratch1": False}, clock_replies=replies)
        source = dict(schema=1, board="wrx90e", pci_vendor=0x1022, dmi_product="Pro WS WRX90E-SAGE SE",
                      action="mb2-apply-bclk", inputs=inputs)
        _, fields = read_panel(probe, source)
        check([f[0][:-7] for f in fields if f[0].endswith("_setter")], observed_writes, desired)
        got = {f[0]: f[3] for f in fields}
        check(got["d1_5"], "102.1" if 0xe0 in published else "bad", desired)
        check(got["d1_6"], " 96.5 ", desired)
        check(sum(f[3] == "Awaiting reply" for f in fields), 1, desired)
        results.append(dict(d2=d2, missing=missing, original_setters=observed_writes,
                            original_published_controls=[hex(p) for p in published],
                            cutoff_display=[got["d1_5"], got["d1_6"]]))
    return results


def routing(elf, probe):
    table = MENU["load_fixture"]()
    for fn in table["functions"]:
        check(elf.read(fn["address"], fn["size"]), bytes.fromhex(fn["code_hex"]), fn["symbol"])
    scenarios = [(0x1022, "Pro WS WRX90E-SAGE SE", "wrx90e", True),
                 (0x1002, "Pro WS WRX90E-SAGE SE", "wrx90e", True),
                 (0x1022, "Pro WS WRX90EX-SAGE SE", "wrx90e", False),
                 (0x1022, "Pro WS WRX90E-SAGE SE ", "wrx90e", False),
                 (0x1022, "TRX50 + WRX90E", "wrx90e", False),
                 (0x1022, "TRX50-SAGE", "trx50", False),
                 (0x1022, "TRX50-SAGE", "wrx90e", False),
                 (0x8086, "Pro WS WRX90E-SAGE SE", "wrx90e", False)]
    results = []
    for vendor, dmi, board, allow in scenarios:
        machine = MENU["MenuMachine"](table, dict(vendor=vendor, board=dmi, tr5_bdf=-1, shimada=False))
        native = machine.run(MENU["AMD"])
        check(native["outcome"], "returned", dmi)
        panels = [p["panel"] for p in machine.panels]
        check(panels, ["tr5_mb2"] if vendor != 0x8086 else [], dmi)
        src = capture("board-wrx90e-tmc-runtime-1405.json")
        src.update(board=board, pci_vendor=vendor, dmi_product=dmi)
        error, _, tmc, fields = ADAPTER["decode"](probe, src)
        check(error == 0, allow, dmi)
        if not allow:
            check((tmc[0], fields), (0, []), "rejected capture leaked output")
        results.append(dict(vendor=hex(vendor), dmi=dmi, board=board, native_panels=panels, firmware_allowed=allow))
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("elf", "windows", "cap", "probe"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--check", type=Path)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    elf = B["Image"](args.elf, B["BASE"]["ELF_SHA"])
    pe = B["Image"](args.windows, B["BASE"]["PE_SHA"])
    code = A["R4"]["firmware"](args.cap)[0][:65536]
    mixed = mixed_events(code, args.probe)
    enable = enable_matrix(elf, pe, args.probe)
    unreachable = unreachable_observations(elf, pe, args.probe)
    clocks, linux = clock_matrix(elf, pe, args.probe)
    cutoffs = clock_cutoffs(pe, args.probe)
    boards = routing(elf, args.probe)
    prefixes = sum(len(s["snapshots"]) for s in mixed)
    anchors = {
        "8051": {hex(pc): code[pc:pc+8].hex() for pc in
                 (0x0340, 0x0d4f, 0x2033, 0x800b, 0xb0bd, 0xb2ea, 0xb3fe, 0xb7a0, 0xa661, 0xa776, 0xdae6)},
        "elf_rva": {hex(pc): elf.read(pc, 8).hex() for pc in (0x9ceef0, 0xa79978, 0xa7d8d4)},
        "pe_rva": {hex(pc): pe.read(B["PE"] + pc, 8).hex() for pc in (0x4d75e0, 0xce5a30, 0xce661a, 0xd9dcf2)},
    }
    data = dict(platform="WRX90E", hardware_accessed=False,
                sources=dict(elf=B["BASE"]["ELF_SHA"], windows=B["BASE"]["PE_SHA"], capsule=A["R4"]["CAP_SHA"],
                             mbec_common=hashlib.sha256(code).hexdigest()),
                original_instruction_bytes=anchors,
                reproducer="analysis/tools/check-r5-wrx90-adversarial.py --elf ORIGINAL_ELF --windows Tool.exe --cap WRX90E_1405_CAP --probe R3_BOUNDARY_PROBE --check docs/validation/r5-wrx90-adversarial.json",
                decoder_adapter="analysis/tools/r3-boundary-probe.cpp linked to octool_core",
                counts=dict(mixed_firmware_sessions=len(mixed), firmware_prefixes_compared=prefixes,
                            original_host_cases=2*(len(enable)+len(unreachable))+len(clocks)+len(linux)+len(boards)+len(cutoffs),
                            product_decoder_calls=prefixes+len(enable)+len(unreachable)+len(clocks)+1+len(boards)+len(cutoffs)),
                scope="Each mixed sequence executes continuously on one original 8051 state. Every prefix is replayed from an identical initial state through decodeBoardPanelCapture. The firmware dispatcher processes only Timer0 event entry 1. The two cross-ordered initialization sequences inject independent entries to distinguish stale state. Clock readbacks and write acceptance are independent simulation inputs.",
                legacy_quirk=["wrx90e_tmc_timer0_pending_bit_coalesces", "wrx90e_tmc_init_equal_active_retains_request",
                              "tr5_enable_input_buffer_wait_has_no_deadline", "tr5_windows_clock_button_blank_clk1_reaches_setter"],
                mixed_firmware=mixed, enable_both_builds=enable, rejected_enable_observations=unreachable,
                pe_clock=clocks, pe_clock_cutoffs=cutoffs,
                linux_dispatch=linux, routes=boards,
                r6="Pursue the physical slot-5 transfer function and Timer0 source clock from independent evidence. For the PE panel, trace the independent post-write clock getters down to device transactions.")
    if args.check:
        check(data, json.loads(args.check.read_bytes()), "archived adversarial report")
    if args.output:
        args.output.write_bytes((json.dumps(data, indent=2) + "\n").encode())
    print(json.dumps(data["counts"]))


if __name__ == "__main__":
    main()

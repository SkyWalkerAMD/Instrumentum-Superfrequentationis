#!/usr/bin/env python3
"""Compare original TRX50 instructions and the normal board capture decoder on compound faults."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import subprocess


HERE = Path(__file__).resolve().parent
CLOCK = runpy.run_path(str(HERE / "replay-r4-trx50-clocks.py"))
APPLY = runpy.run_path(str(HERE / "replay-r4-trx50-second-apply.py"))
PROBE = runpy.run_path(str(HERE / "replay-r4-wrx90-constructor-probes.py"))
FULL = APPLY["FULL"]
EDITED = CLOCK["EDITED"]
TRX = "Pro WS TRX50-SAGE WIFI"
ALL_WRITES = ["step-page", "step-c0", "step-c2", "fd1-page", "fd0-page"]
NATIVE_KEYS = ["init_page", "c0", "c2", "fd1_page", "fd0_page"]


def equal(actual, expected, context):
    if actual != expected:
        raise AssertionError((context, actual, expected))


def decode(executable, action, inputs, *, dmi=TRX, ok=True):
    capture = {"schema": 1, "board": "trx50", "pci_vendor": 0x1022, "dmi_product": dmi,
               "action": action, "inputs": inputs}
    p = subprocess.run([str(executable)], input=json.dumps(capture), text=True,
                       encoding="utf-8", stdout=subprocess.PIPE, check=True)
    header, *lines = p.stdout.splitlines()
    err, panel = header.split("\t")
    equal(int(err) == 0, ok, (action, dmi, header))
    if ok:
        equal(panel, "tr5_mb2", header)
    return [row.split("\t") for row in lines]


class CompletionClock(CLOCK["BoardClock"]):
    """Vary C0 status at the intercepted EC data port; count entries of the actual retry loop."""

    def __init__(self, fixture, constants, config, statuses, initial_page):
        super().__init__(fixture, constants, config)
        self.statuses = iter(statuses)
        self.next_status = next(self.statuses, None)
        self.attempts = 0
        self.page = initial_page

    def hook(self, uc, pc, size, unused):
        if self.reading_c0 and pc == 0x3a42b2:
            self.attempts += 1
        super().hook(uc, pc, size, unused)

    def input_byte(self, pc, port):
        if self.reading_c0 and self.bank == 0 and self.index == 1:
            if pc == 0xa7d9d3 and self.next_status is None:
                self.waiting = "C0 status"
                self.stop("waiting for EC data")
                return 0
            if pc == 0xa7d9e8:
                value = self.next_status
                self.next_status = next(self.statuses, None)
                return value
        return super().input_byte(pc, port)


def clock_cases(elf, read, probe):
    template = json.loads((HERE.parent / "fixtures/board-trx50-clocks-init-refresh.json").read_bytes())
    fixture, constants = CLOCK["panel_fixture"](elf, read)
    results = []
    busy = [0x1f] * 50
    # Two ready-at-delay-50 episodes in succession, a capture ending exactly at the restart,
    # and stale pages other than zero exercise history which a single status/selector cannot model.
    trials = [
        ("two restarts then error bits with bit 7 set", 1, [*busy, 0x9f, *busy, 0xe1, 0x80], 0b10111, True, None),
        ("no next status after restart", 2, [*busy, 0x80], 0b10101, True, None),
        ("no status at delay 49", 1, busy[:49], 0b00101, True, None),
        ("bit 7 clear through delay 51", 1, [0x7f] * 52, 0b11101, True, None),
        ("bit 7 set only at delay 51", 2, [0x01] * 51 + [0xff], 0b01010, True, None),
        ("two selectors rejected on initial page 1", 1, [0x80], 0b11001, True, "FD0:e5"),
        ("D2 absent, retained page 2, hidden CLK0 blocked", 2, [], 0b11000, False, "FD0:e6"),
        ("D2 absent, retained page 2, hidden CLK0 updated", 2, [], 0b11000, False, None),
        ("D2 present, fresh CLK1 blocked after page refusals", 1, [0x80], 0b11001, True, "FD1:e4"),
    ]
    for name, initial, statuses, bits, present, wait in trials:
        native = CompletionClock(fixture, constants, {"reject_clock": [k for i, k in enumerate(NATIVE_KEYS) if bits >> i & 1],
                                  "d2_present": present, "stalled": wait}, statuses, initial)
        observation = native.execute_action()
        inputs = json.loads(json.dumps(template["inputs"]))
        inputs["probe_statuses"] = [0xe0 if present else 0x81, 0x81]
        generator = inputs["clock_generator"]
        generator.update(initial_page=initial, c0_statuses=statuses,
                         reject_writes=[k for i, k in enumerate(ALL_WRITES) if bits >> i & 1],
                         prior_display=dict(zip(("d1_5", "d1_6"), EDITED)))
        if wait:
            channel, reg = wait.split(":")
            generator["wait"] = {"phase": channel.lower(), "reg": int(reg, 16)}
        fields = decode(probe, "clocks-init-refresh", inputs)
        clocks = {control: (value, visible == "1") for control, _, _, value, visible in fields if control in ("d1_5", "d1_6")}
        equal(clocks, dict(zip(("d1_5", "d1_6"),
                               zip(observation["ui_CLK1_CLK0"], [True, present]))), name)
        poll = [raw for control, label, raw, _, _ in fields if (control, label) == ("D2", "step-c0-completion")]
        equal(poll, [f"commands={native.attempts} delays_100us={native.delays}"] if present else [], name)
        requests = [raw for _, label, raw, _, _ in fields if label in ("step-c0", "step-c2")]
        expected = [f"D2 page=0x{page:02x} reg=0x{reg} request=0x{word:04x}"
                    for op, page, reg, word, accepted in (r for r in observation["bus"] if r[0] == "write16")]
        equal(requests, expected, name)
        results.append({"case": name, "commands": native.attempts, "delays_100us": native.delays,
                        "clocks": observation["ui_CLK1_CLK0"], "clk0_visible": present,
                        "pending": observation["wait"], "step_requests": requests})
    return results


def pending_probes(read, executable):
    original = PROBE["fixture"](read)
    template = json.loads((HERE.parent / "fixtures/board-trx50-clocks-init-refresh.json").read_bytes())
    results = []
    for statuses, hidden in (([], False), ([0x81], True), ([0xa0], False)):
        machine = PROBE["Constructor"](original, statuses)
        end = machine.run(PROBE["CTOR"], instruction_limit=20000)
        equal(end["outcome"], "waiting for EC data", statuses)
        equal("hide d1_6" in machine.sequence, hidden, statuses)
        equal("refresh" in machine.sequence, False, statuses)
        # There is no text setter before entering refresh. A visibility-only call leaves text intact.
        inputs = json.loads(json.dumps(template["inputs"]))
        inputs["probe_statuses"] = statuses
        if not statuses or hidden:
            # No clock generator register is read before the observed stop.
            inputs["clock_generator"] = {}
        inputs["clock_generator"]["prior_display"] = dict(zip(("d1_5", "d1_6"), EDITED))
        fields = decode(executable, "clocks-init-refresh", inputs)
        actual = {control: (value, visible == "1") for control, _, _, value, visible in fields if control in ("d1_5", "d1_6")}
        equal(actual, {"d1_5": (EDITED[0], True), "d1_6": (EDITED[1], not hidden)}, statuses)
        results.append({"statuses": statuses, "original_calls": machine.sequence, "retained": EDITED,
                        "clk0_visible": not hidden})
    return results


def second_cases(elf, executable):
    fixture, constants, _ = APPLY["source_fixture"](elf)
    cases = []
    trials = [("FD1:e5", {"clock": "fd1", "reg": 0xe5}), ("FD0:e4", {"clock": "fd0", "reg": 0xe4}),
              ("SMB:22:01", {"address": 0x22, "reg": 1})]
    for selector, reg in ((0, 8), (1, 10), (2, 7), (3, 5), (4, 8)):
        trials.append((f"S{selector}:{reg:02x}", {"selector": selector, "reg": reg}))
    trials.extend([("first VRM", None), ("second VRM", None), ("Enable", None), ("complete", None)])
    for alternate in (False, True):
        addresses = (0xac, 0xb0) if alternate else (0x88, 0xa0)
        for index, (phase, wait) in enumerate(trials):
            pair = [("4", "7"), ("", "8"), ("5", ""), ("", "")][index % 4]
            refused = ([0, 1], [1], [0], [])[index % 4]
            prior_words = [0xc8e0, 0xc81b]
            sample = FULL["SAMPLE"]
            stall = None if phase == "complete" else phase
            if phase in ("first VRM", "second VRM"):
                device = addresses[int(phase == "second VRM")]
                stall, wait = f"SMB:{device:02x}:28", {"address": device, "reg": 0x28}
            options = dict(sample, fields={0x1c0: pair[0], 0x1c8: pair[1]}, loadline_words=list(prior_words),
                           alt_vrm=alternate, reject=refused, stalled=stall, d2_present=False)
            machine = APPLY["SecondApplyPanel"](fixture, constants, options)
            old = machine.execute_second()
            inputs = {"probe_status": 0x20 if alternate else 0xff, "vcore0": pair[0], "vcore1": pair[1],
                      "devices": [{"raw": word, "accepts_write": i not in refused} for i, word in enumerate(prior_words)],
                      "ec_selector0": sample["selectors"][0],
                      "ec_selectors": {str(i): sample["selectors"][i] for i in range(1, 5)},
                      "smb_22": dict(zip(("1", "2"), sample["sideband"])),
                      "enable_ec": dict(zip(("5c", "58", "5d", "59"), sample["initial"])),
                      "full_refresh": {"responds_at_d2": False, "fd1": sample["clock_planes"][0],
                                       "fd0": sample["clock_planes"][1],
                                       "prior_display": {k: str(v).lower() if isinstance(v, bool) else v for k, v in old.items()}}}
            if wait:
                inputs["full_refresh"]["wait"] = wait
            if phase == "Enable":
                inputs["enable_wait"] = {"phase": "refresh", "reg": 0x5d}
            fields = decode(executable, "loadline-apply", inputs)
            notice = next(i for i, f in enumerate(fields) if f[:2] == ["pushButton_2", "Write"])
            equal(fields[notice][3], "Applied!", phase)
            writes = [(int(raw[:4], 16), int(raw[-6:], 16), display.startswith("Accepted"))
                      for control, _, raw, display, _ in fields[:notice] if control in ("lineEdit_8", "lineEdit_13")]
            equal(writes, [(addr, word, accepted) for addr, _, word, accepted in machine.word_writes], phase)
            displays = [f for f in fields[notice+1:] if f[0] in FULL["NAMES"] and f[1] != "Pending EC read"]
            published = [f[0] for f in displays if f[2] != "Previous display"]
            equal(published, [name for name, _ in machine.updates], phase)
            for control, _, _, value, visibility in displays:
                offset = FULL["OFFSETS"][FULL["NAMES"].index(control)]
                expected = machine.values[offset]
                equal(value, str(expected).lower() if isinstance(expected, bool) else expected, (phase, control))
                equal(visibility == "1", control != "d1_6", (phase, control))
            equal(len(displays), 17, phase)
            cases.append({"phase": phase, "addresses": list(addresses), "edits": list(pair), "refused": refused,
                          "word_writes": [list(w) for w in writes],
                          "published": len(published), "retained": 17 - len(published)})
    return cases


def route_guards(read, probe):
    menu = CLOCK["MENU"]
    original = menu["load_fixture"]()
    for fn in original["functions"]:
        equal(read(fn["address"], fn["size"]), bytes.fromhex(fn["code_hex"]), fn["symbol"])
    results = []
    for dmi, match in (("X-TRX50-dual-clock", True), ("Pro WS trx50-SAGE WIFI", False)):
        machine = menu["MenuMachine"](original, dict(vendor=0x1022, board=dmi, tr5_bdf=0x100, shimada=True))
        end = machine.run(menu["AMD"])
        equal(end["outcome"], "returned", dmi)
        actual = [p["panel"] for p in machine.panels]
        equal(actual[0], "tr5_mb2" if match else "tr5_mb", dmi)
        # A typed frequency command from the sibling window is never accepted by this panel.
        equal(decode(probe, "clocks-apply", {"CLK1": "125", "CLK0": "160"}, dmi=dmi, ok=False), [], dmi)
        results.append({"dmi": dmi, "original_panels": actual, "foreign_setter_rejected": True})
    return results


class WriteWaitPanel(APPLY["SecondApplyPanel"]):
    """Hold the simulated EC input-buffer-full bit inside the selected native SMB write helper."""
    def __init__(self, fixture, constants, config, address, helper):
        super().__init__(fixture, constants, config)
        self.fault_at = (address, helper)
        self.armed = False
        self.busy_polls = 0

    def hook(self, uc, pc, size, unused):
        if self.phase == "edit fields" and (self.reg("rdi"), pc) == self.fault_at:
            self.armed = True
        super().hook(uc, pc, size, unused)

    def input_byte(self, pc, port):
        if self.armed and (pc, port) == (0xa7d8c8, 0x66):
            self.busy_polls += 1
            if self.busy_polls == 8:
                self.stop("waiting for EC input buffer")
            return 2
        return super().input_byte(pc, port)


def native_write_waits(elf):
    fixture, constants, _ = APPLY["source_fixture"](elf)
    rows = []
    for lane, address in enumerate((0x88, 0xa0)):
        for helper in (0x3a4770, 0x3a4900):
            before = [0xc8e0, 0xc81b]
            config = dict(FULL["SAMPLE"], fields={0x1c0: "4", 0x1c8: "7"}, loadline_words=before.copy())
            panel = WriteWaitPanel(fixture, constants, config, address, helper)
            panel.prepare("")
            panel.enter("constructor_presence_and_refresh")
            equal(panel.outcome, "constructor reached initial refresh", address)
            panel.window_initialized = True
            panel.enter("tr5_mb2::qt_static_metacall", slot=2)
            equal(panel.outcome, "waiting for EC input buffer", (address, helper))
            equal(panel.busy_polls, 8, "simulated observation boundary")
            equal([event for event in panel.events if event[0] in ("message", "refresh")], [], "modal/refresh")
            equal(config["loadline_words"], ([APPLY["LEVELS"][3], before[1]] if lane else before), "persisted words")
            rows.append({"address": hex(address), "helper_rva": hex(helper), "persisted_words": config["loadline_words"],
                         "modal_delivered": False, "refresh_entered": False, "observed_busy_polls": panel.busy_polls})
    return rows


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", type=Path, required=True)
    parser.add_argument("--probe", type=Path, required=True, help="analysis/tools/board-boundary-probe.cpp linked to octool_core")
    parser.add_argument("--output", type=Path)
    parser.add_argument("--check", type=Path)
    args = parser.parse_args()
    read = CLOCK["elf_reader"](args.elf)
    evidence = CLOCK["static_evidence"](read)
    pcs = [0x8ee65e, 0x9ce326, 0x9ce392, 0x3a42b2, 0x3a42c3, 0x3a42e8, 0x9cf8c8, 0x9cf914,
           0x3ad728, 0x3ad739, 0xa7d8c8]
    decoder = CLOCK["Cs"](CLOCK["CS_ARCH_X86"], CLOCK["CS_MODE_64"])
    anchors = {hex(pc): {"bytes": ins.bytes.hex(), "instruction": f"{ins.mnemonic} {ins.op_str}"}
               for pc in pcs for ins in decoder.disasm(read(pc, 16), pc, count=1)}
    cases = {"clock_completion_and_retained_pages": clock_cases(args.elf, read, args.probe),
             "second_apply_faults": second_cases(args.elf, args.probe),
             "cross_window_guards": route_guards(read, args.probe),
             "retain_text_during_probe": pending_probes(read, args.probe)}
    count = sum(map(len, cases.values()))
    write_waits = native_write_waits(args.elf)
    report = {"schema": 1, "platform": "TRX50", "hardware_accessed": False,
              "source_elf_sha256": CLOCK["BASE"].SOURCE_SHA, "original_address_base": evidence["lowest_PT_LOAD"],
              "original_instruction_anchors": anchors, "native_entry": "decodeBoardPanelCapture via board-boundary-probe.cpp",
              "mock_boundaries": "Qt and simulated device state; source menu, constructor, selected EC helpers and second Apply execute as original x86-64 instructions.",
              "paired_cases": count, "original_instruction_cases": count + len(write_waits),
              "shared_core_cases": count, "original_only_pre_notice_waits": write_waits,
              "legacy_quirk": ["FD page refusal leaves subsequent writes on the last selected page.",
                               "The hidden CLK0 still receives refresh text. Hiding alone never replaces text.",
                               "A ready bit at delay 50 restarts C0. A clear bit after delay 51 still leads to data reads.",
                               "tr5_second_apply_unconditional_notice"],
              "r5": "Expose the second Apply's pre-modal EC write waits on the capture entry point. Native replay retains the first accepted write when the second channel stalls and does not deliver the modal.",
              "cases": cases}
    encoded = (json.dumps(report, indent=2) + "\n").encode()
    if args.check and json.loads(encoded) != json.loads(args.check.read_bytes()):
        raise ValueError("TRX50 adversarial replay differs from the archived report")
    if args.output:
        args.output.write_bytes(encoded)
    print(f"{count} TRX50 paired cases and {len(write_waits)} original pre-modal write waits passed")


if __name__ == "__main__":
    main()

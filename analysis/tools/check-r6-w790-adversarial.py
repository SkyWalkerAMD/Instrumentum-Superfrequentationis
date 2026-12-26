#!/usr/bin/env python3
"""Exercise three W790 panel actions with independent EC faults on the ELF and PE originals."""

import argparse
from copy import deepcopy
import hashlib
import json
from pathlib import Path
import runpy
import subprocess

from unicorn import x86_const as x86


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
A = runpy.run_path(str(HERE / "replay-r6-w790-a.py"))
B = runpy.run_path(str(HERE / "replay-r6-w790-b.py"))
AC = runpy.run_path(str(HERE / "check-r6-w790-dialog.py"))
BC = runpy.run_path(str(HERE / "check-r6-w790-mc-vccd.py"))
BOARD = runpy.run_path(str(HERE / "check-r5-w790-adversarial.py"))
R5A = runpy.run_path(str(HERE / "replay-r5-w790-a.py"))
R5B = runpy.run_path(str(HERE / "replay-r5-w790-b.py"))
PAGES = (0x20, 0x2f)
BUILDS = ("linux", "windows")


def packed(value):
    return json.dumps(value, separators=(",", ":"), sort_keys=True).encode("ascii")


def sha(data):
    return hashlib.sha256(data).hexdigest()


def equal(actual, expected, name):
    if actual != expected:
        raise AssertionError((name, actual, expected))


class RetainedDialog(A["Dialog"]):
    """Supply arbitrary retained controller registers and independently tagged reply vectors."""

    def run_custom(self, data, bus):
        self.bus = bus
        self.initialized = False
        return super().run(data)

    def external(self, uc, pc, size, name):
        if name == "gate" and not self.initialized:
            self.initialized = True
            for chip, address in enumerate((0xbe, 0xbc)):
                self.pages[address] = self.bus["pages"][chip]
                self.selector[address] = self.bus["selectors"][chip]
                for page, word in enumerate(self.bus["retained"][chip]):
                    self.registers[address, page, self.bus["selectors"][chip]] = word
        if name != "receive":
            return super().external(uc, pc, size, name)
        dest, device, command, count = [self.get(reg) for reg in (
            ("rcx", "rdx", "r8", "r9") if self.win else ("rdi", "rsi", "rdx", "rcx"))]
        equal((self.gate, command & 255, count & 255), (0, 0xcd, 4), "original receive boundary")
        dev = device & 255
        page, selector = self.pages[dev], self.selector[dev]
        word = self.registers[dev, page, selector]
        length = self.inputs["return_length"] if self.nreply == self.inputs["at_reply"] else 4
        head = (self.bus["header"] + self.nreply) & 255
        header = bytes((head, head ^ 255))
        reply = (header + word.to_bytes(2, "little") + bytes(range(32)))[:length]
        equal(len(reply), length, "captured vector length")
        self.nreply += 1
        self.vector(dest, reply)
        self.putreg("rax", dest)
        self.events.append(["reply", dev, page, selector, reply.hex()])


def dialog_inputs():
    patterns = ((1, [0, 2, 6, 9], [1, 4, 6, 12], 7, 3),
                (2, [0, 3, 7], [0, 4, 6, 8, 14], 8, 3),
                (3, [1, 6, 8], [0, 5, 8, 10, 15], 15, 2),
                (0, [0, 1, 7], [3, 6, 8, 11], 12, 5))
    for i, (row, refuse_page, refuse_block, short, length) in enumerate(patterns):
        for state in range(4):
            bus = {"pages": [state >> 1, state & 1], "selectors": [0xb9, 0xe2],
                   "retained": [[0x083b, 0x0797], [0x3676, 0x789a]], "header": 0xe1 + i}
            form = A["make_case"](f"chip-boundary-{i}-{state}", row, ("-1", "+1.25", "19.98", "nan")[i],
                                  vmin="905", vmax="1100", combos=[-1, -1, 13, 11],
                                  exponents=[-9, -6], reject_select=refuse_page,
                                  reject_block=refuse_block, reject_word=[state & 1],
                                  initial_registers={"0": {"1": 3, "2": 0x23, "5": 0xa8},
                                                     "2": {"1": 2, "2": 0x1a, "5": 0xc0}},
                                  at_reply=short if state % 2 else -1, return_length=length)
            yield form, bus
    # A failed first read request must leave an unrelated previously selected field active.
    # Toggle only the two header bytes while keeping all payload or short prefixes identical.
    for size in (0, 1, 2, 3, 4, 5, 9, 17):
        for header in (0, 0xfe):
            bus = {"pages": [1, 0], "selectors": [0x6c, 0x36],
                   "retained": [[0x251, 0x281], [0xd4c7, 0x2be3]], "header": header}
            yield A["make_case"](f"retained-{size}-{header}", at_reply=0, return_length=size,
                                 reject_select=[0, 2], reject_block=[0, 8]), bus
    bus = {"pages": [1, 0], "selectors": [0x77, 0x66],
           "retained": [[0x251, 0x281], [0xd4c7, 0x2be3]], "header": 0x76}
    yield A["make_case"]("shared-lineEdit_5", 1, vmax="1100"), bus
    yield A["make_case"]("shared-lineEdit_12", 2, "1"), bus


def dialog_raw_trace(events, names):
    out = []
    for kind, *args in events:
        if kind == "reply":
            dev, page, selector, payload = args
            octets = bytes.fromhex(payload)
            args = [dev, page, selector, len(octets), int.from_bytes(octets[2:4], "little")]
        elif kind in ("set_text", "set_index"):
            args[0] = names[args[0]]
        out.append(" ".join([kind] + [str(int(x) if isinstance(x, bool) else x) for x in args]))
    return "\n".join(out)


def dialog_pair(machine, source, config, bus, panel):
    native = machine.run_custom(config, bus)
    cap = AC["capture"](config, source + "-1506", panel["controls"])
    for i, device in enumerate(cap["inputs"]["devices"]):
        device.update(selected_page=bus["pages"][i], selector=bus["selectors"][i],
                      retained_replies=bus["retained"][i])
    names = {int(entry["ui_offset"], 16): entry["name"] for row in panel["controls"] for entry in row}
    rows = []
    for i in range(4):
        dev, page = (0xbe, 0xbc)[i // 2], i % 2
        rows.append([machine.words[dev, page, cmd] for cmd in (0x2b, 0x24)] +
                    [machine.registers[dev, page, n] for n in (7, 1, 2, 5)])
    return cap, dict(native=native, words=rows, trace=dialog_raw_trace(machine.events, names))


def check_dialog(got, expect, cap, panel):
    fields = {k: (raw, display) for k, raw, display, _ in got["fields"]}
    row = expect["native"]
    equal(got["panel"], "w790_vrm_module", "independent dialog")
    equal(fields["vrm_trace"][0], expect["trace"], "complete controller and setter order")
    equal(fields["vrm_refresh_state"][0], row["outcome"], "standalone refresh status")
    equal(int(fields["vrm_gate"][0]), row["gate"], "standalone EC gate")
    equal(int(fields["vrm_reply_count"][0]), row["returned_blocks"], "standalone issued reply count")
    equal(any(name.startswith("pushButton") and display == "Applied!" for name, (_, display) in fields.items()),
          row["applied"], "standalone modal")
    for r, controls in enumerate(panel["controls"]):
        equal(list(map(int, fields[f"device_row_{r}"][0].split(","))), expect["words"][r], "independent device words")
        for col, entry in enumerate(controls):
            original = row["qt_rows"][r][col]
            value = cap["inputs"]["rows"][r][col] if original is None else original
            options = () if col < 3 else panel["combos_per_row"][col - 3]
            display = value if col < 3 else options[value] if 0 <= value < len(options) else ""
            equal(fields[entry["name"]], (str(value), display), entry["name"])


def board_machine():
    BASE = R5A["common"]
    BOARD["run_case"].__globals__.update(A=R5A, B=R5B, base=BASE, ll=R5A["panel"], u64=BASE["u64"], x86=x86)

    class BoardSlot(BOARD["ElfBusHooks"], R5B["ocp"]["OcpPanel"]):
        pass

    return BoardSlot


def board_inputs():
    for i in range(8):
        cap = BOARD["normal"]()
        cap["edits"] = [""] * 8
        cap["edits"][0] = ("1.25", "7")[i % 2]
        cap["edits"][1] = "6"
        cap["edits"][4] = "1"
        cap["be"]["select_accepts"][1] = bool(i & 1)
        cap["be"]["select_accepts"][2] = bool(i & 2)
        cap["bc"]["select_accepts"][0] = bool(i & 4)
        cap["bc"]["write_accepts"][1] = bool(i & 1)
        if i == 6:
            cap["bc"]["f2_by_page"][0] = [0x78] * 11
        if i == 7:
            cap["refresh_words_returned"] = 6
        yield f"mb-two-device-{i}", cap
    cap = BOARD["normal"]()
    cap["edits"] = ["1"] + [""] * 7
    yield "shared-lineEdit_12", cap


def mc_inputs():
    for i in range(16):
        pages = [[0x9f10 + i, 0x1400 + (i * 9), 0x1320 + i],
                 [0x5510 + i, 0x7600 + (i * 13), 0xa184 + i]]
        item = {"edit": ("1191", "1216", "0", "2147483648")[i % 4],
                "initial_page": PAGES[(i >> 1) & 1], "step_limit": 4,
                "reject_select": [0, 3] if i & 1 else [2, 7],
                "reject_write": [1, 3, 5] if i & 2 else [0, 2, 6]}
        if i % 4 == 1:
            item.update(short_at=(i // 4) + 1, prefix_bytes=(i >> 2) & 1)
        yield f"mc-opposite-page-{i}", item, pages
    yield "shared-lineEdit_5", {"edit": "1100"}, [[0x1111, 0x1400, 0x1234], [0x5555, 0x1480, 0xabcd]]


def drive_window(elf, pe, qt, win, native):
    action = native.case.get("action", "apply")
    if win:
        machine = B["windows_panel"](pe, qt, native)
        B["enter"](machine, native, B["PE"] + B["PE_FUNCTIONS"][action][0], x86.UC_X86_REG_RCX)
    else:
        machine = B["LinuxPanel"](elf, qt, native).machine
        B["enter"](machine, native, B["ELF_FUNCTIONS"][action][0], x86.UC_X86_REG_RDI)


def mc_run(elf, pe, qt, win, case, pages):
    native = B["Controller"](case)
    for page_index, page in enumerate(PAGES):
        native.pages[page] = dict(zip((0x48, 0x4c, 0x50), pages[page_index], strict=True))
    drive_window(elf, pe, qt, win, native)
    cap = BC["capture"](case, "windows" if win else "linux")
    cap["inputs"]["device"]["page_words"] = pages
    return cap, native.result(True)


def read_word(image, win, cmd, statuses, switch, available):
    """Run the real poll and word concatenation. Only the EC register accessors and elapsed sleeps are supplied."""
    machine, specs = B["Replay"](), R5A["PE_SPANS" if win else "ELF_SPANS"]
    cpu = machine.cpu
    for sym in ("Rd_ECSMB_Word", "comby::get_16bit"):
        addr, size = specs[sym]
        machine.put(addr, image.read(addr, size))
    if win:
        machine.put(0x144520ab8, image.read(0x144520ab8, 8))
        machine.put(0x140e52030, b"\xc3")
    bank = 7
    commands = {0: {}, 7: {}}
    payloads = {0: 0x14c0, 7: 0x73b4}
    requests, replies, payload_banks = [], [], []
    polled = slept = 0
    pending_status = False

    def write(uc, pc, *_):
        nonlocal bank
        reg = uc.reg_read(x86.UC_X86_REG_DL if win else x86.UC_X86_REG_SIL)
        val = uc.reg_read(x86.UC_X86_REG_R8B if win else x86.UC_X86_REG_CL)
        if not win:
            bank = uc.reg_read(x86.UC_X86_REG_DL)
        if reg == 0xff:
            bank = val
        else:
            commands[bank][reg] = val
            if reg == 0:
                equal([commands[bank][2], commands[bank][3], val], [0xc4, cmd, 9], "original submission")
                requests.append(bank)

    def read(uc, pc, *_):
        nonlocal polled, bank, pending_status
        reg = uc.reg_read(x86.UC_X86_REG_DL if win else x86.UC_X86_REG_SIL)
        if not win:
            bank = uc.reg_read(x86.UC_X86_REG_DL)
        if reg == 1:
            if polled == len(statuses):
                pending_status = True
                uc.emu_stop()
                return
            value = statuses[polled]
            polled += 1
            if switch == "ready" and value & 128:
                bank = 7
        else:
            equal(reg, 4 + len(replies), "original payload register")
            payload_banks.append(bank)
            if len(replies) == available:
                uc.emu_stop()
                return
            value = (payloads[bank] >> (8 * len(replies))) & 255
            replies.append(value)
            if switch == "low" and reg == 4:
                bank = 7
        uc.reg_write(x86.UC_X86_REG_EAX, value)

    def delay(uc, pc, *_):
        nonlocal slept
        equal(uc.reg_read(x86.UC_X86_REG_ECX if win else x86.UC_X86_REG_EDI), 100, "original delay argument")
        slept += 1

    machine.hook(0x1404d85a0 if win else 0x4b2950, write)
    machine.hook(0x1404d3ef0 if win else 0x4b2920, read)
    machine.hook(0x140506d20 if win else 0x14c0a0, delay)
    cpu.reg_write(x86.UC_X86_REG_RCX if win else x86.UC_X86_REG_RDI, 0xc4)
    cpu.reg_write(x86.UC_X86_REG_RDX if win else x86.UC_X86_REG_RSI, cmd)
    cpu.reg_write(x86.UC_X86_REG_RSP, B["base"]["STACK"] + 0xfc8)
    cpu.mem_write(B["base"]["STACK"] + 0xfc8, B["u64"](B["base"]["STOP"]))
    cpu.emu_start(specs["Rd_ECSMB_Word"][0], B["base"]["STOP"], count=100000)
    equal(polled, len(statuses), "consumed status prefix")
    returned = cpu.reg_read(x86.UC_X86_REG_RIP) == B["base"]["STOP"]
    equal(returned, available == 2, "original stopped inside payload or returned")
    word = cpu.reg_read(x86.UC_X86_REG_AX) if returned else None
    if returned:
        equal(word, int.from_bytes(bytes(replies), "little"), "original assembled word")
    return dict(submission_banks=requests, polls=polled, sleeps=slept, payload_banks=payload_banks,
                bytes=replies, returned_word=word, stopped_in_status_accessor=pending_status)


def word_inputs():
    patterns = {"ready": [0x80], "ready-error-low-bits": [0x9f],
                "ready-50": [0x1d] * 49 + [0x9f],
                "ready-51-then-ready": [0] * 50 + [0x9f, 0xf4],
                "ready-51-twice": ([0] * 50 + [0x91]) * 2 + [0x80],
                "ready-52": [0] * 51 + [0x9f], "all-busy-52": [0x1d] * 52}
    for cmd in (0x4c, 0x50):
        for label, statuses in patterns.items():
            for switch, available in (("none", 2), ("ready", 2), ("low", 2), ("low", 1)):
                yield f"ec-{cmd:02x}-{label}-{switch}-{available}", cmd, statuses, switch, available
        for label, prefix in (("pending-0", []), ("pending-1", [0x1d]), ("pending-50", [0] * 50),
                              ("retry-pending", [0] * 50 + [0x9f])):
            yield f"ec-{cmd:02x}-{label}", cmd, prefix, "none", 0


def word_projection(source, cmd, native):
    flags = cmd == 0x50
    entry = {"edit": "1210"} if flags else {"action": "refresh"}
    if len(native["bytes"]) < 2:
        entry.update(short_at=int(flags), prefix_bytes=len(native["bytes"]))
    cap = BC["capture"](entry, source)
    cap["inputs"]["device"]["page_words"][int(flags)][2 if flags else 1] = int.from_bytes(bytes(native["bytes"]), "little")
    return cap


def word_in_window(elf, pe, qt, win, cmd, statuses, switch, available):
    target = int(cmd == 0x50)
    class ControllerWithOriginalWord(B["Controller"]):
        def event(self, op, address, register, value=0):
            if op != "read" or self.reads != target:
                return super().event(op, address, register, value)
            equal((address, register), (0xc4, cmd), "original voltage window reached the chosen word reader")
            self.transport = read_word(pe if win else elf, win, cmd, statuses, switch, available)
            received = self.transport["bytes"]
            if len(received) != 2:
                self.case.update(short_at=target, prefix_bytes=len(received))
            # Device storage retains its own word across this read. A Windows bank
            # change may supply a different word to the original caller.
            stored = self.pages[self.page][cmd]
            self.pages[self.page][cmd] = int.from_bytes(bytes(received), "little")
            try:
                return super().event(op, address, register, value)
            finally:
                self.pages[self.page][cmd] = stored

    case = {"edit": "1210"} if target else {"action": "refresh"}
    device = ControllerWithOriginalWord(case)
    device.pages[0x2f if target else 0x20][cmd] = 0x14c0
    drive_window(elf, pe, qt, win, device)
    return device.transport, device.result(True)


def check_word(fields, native, cmd):
    index = int(cmd == 0x50)
    reads = json.loads(fields["mc_vccd_words"][0])
    equal([*reads[index][:3], reads[index][4]], [0xc4, cmd, 9, native["bytes"]], "projected original EC byte prefix")
    if len(native["bytes"]) == 2:
        if not index:
            equal(fields["label_12"][1], str(1100 + (native["returned_word"] >> 6) * 5 // 4), "MC_VCCD refresh")
        else:
            write = next(e for e in json.loads(fields["mc_vccd_trace"][0]) if e[:3] == ["write", 47, 80])
            equal(write[3], (native["returned_word"] & 0xff3f) | 0x40, "MC_VCCD preparatory write")
    else:
        equal(fields["mc_vccd_state"][1], "missing_high_byte" if native["bytes"] else "missing_word", "partial EC word")


def originals(elf_path, windows_path):
    elf = A["COMMON"]["Image"](elf_path, A["COMMON"]["ELF_SHA"])
    pe = A["COMMON"]["Image"](windows_path, A["COMMON"]["PE_SHA"])
    qt = A["TIMING"]["QtDouble"](elf_path)
    formatter = A["TIMING"]["NUMBER"]["QtGeneralNumber"](elf_path)
    decimal, windows_decimal, unsigned, qformat, _ = A["qt_numbers"](qt, formatter, None)
    dialogs = [RetainedDialog(elf, False, decimal, unsigned, qformat), RetainedDialog(pe, True, windows_decimal, unsigned, qformat)]
    panel = json.loads((ROOT / AC["ORIGINAL"]).read_bytes())["panel"]
    work = []
    for cfg, bus in dialog_inputs():
        for i, source in enumerate(BUILDS):
            cap, observation = dialog_pair(dialogs[i], source, cfg, bus, panel)
            work.append(("dialog", cfg["name"], cap, observation))
    board = board_machine()
    for name, cfg in board_inputs():
        native = BOARD["run_case"](elf, pe, qt, cfg, board, {})
        for win, result in enumerate(native):
            cap = BOARD["public_capture"](cfg, win)
            expected = BOARD["expected_fields"](cfg, result)
            work.append(("board", name, cap, dict(fields=expected, trace=result["trace"])))
    for name, cfg, pages in mc_inputs():
        for i, source in enumerate(BUILDS):
            cap, observation = mc_run(elf, pe, qt, i, cfg, pages)
            work.append(("mc", name, cap, observation))
    for name, cmd, statuses, switch, available in word_inputs():
        for i, source in enumerate(BUILDS):
            observation, application = word_in_window(elf, pe, qt, i, cmd, statuses, switch, available)
            equal(len(observation["submission_banks"]),
                  3 if "51-twice" in name else 2 if ("51-then" in name or "retry-pending" in name) else 1,
                  "poll 51 resubmission")
            equal(observation["stopped_in_status_accessor"], "pending" in name, "prefix before any data port")
            work.append(("ec-word", name, word_projection(source, cmd, observation),
                         dict(native=observation, command=cmd, application=application)))
    return elf, pe, panel, work


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--elf", required=True, type=Path)
    ap.add_argument("--windows", required=True, type=Path)
    ap.add_argument("--probe", required=True, type=Path, help="built r6-workstation-boundary-probe")
    modes = ap.add_mutually_exclusive_group(required=True)
    modes.add_argument("--output", type=Path)
    modes.add_argument("--check", type=Path)
    args = ap.parse_args()
    elf, pe, panel, work = originals(args.elf, args.windows)
    # Interleave three independent windows before repeating a rejected request or prior label.
    work.sort(key=lambda item: (int(sha(packed(item[1]))[:8], 16), item[2]["inputs"]["source_build"]))
    capsules = [case[2] for case in work]
    negatives = []
    for idx, (kind, _, body, _) in enumerate(work):
        if kind in {"dialog", "board", "mc"} and kind not in [v[0] for v in negatives]:
            bad = deepcopy(body)
            bad["action"] = "vrm-loadline-apply" if kind != "dialog" else "mc-vccd-apply"
            negatives.append((kind, bad, idx))
    sequence = capsules + [bad for _, bad, _ in negatives] + [capsules[idx] for _, _, idx in negatives]
    done = subprocess.run([str(args.probe)], input=b"".join(packed(c) + b"\n" for c in sequence),
                          capture_output=True, check=True, timeout=90)
    if done.stderr:
        raise ValueError(done.stderr.decode(errors="replace"))
    rows = [json.loads(line) for line in done.stdout.splitlines()]
    equal(len(rows), len(sequence), "single-process public outputs")
    witnesses, counts = [], {}
    ordered_events = 0
    checked_fields = 0
    lookup = {}
    for index, (kind, name, cap, exp) in enumerate(work):
        got = rows[index]
        equal(got["error"], 0, name)
        fields = {k: (raw, display) for k, raw, display, visible in got["fields"] if visible}
        if kind == "dialog":
            check_dialog(got, exp, cap, panel)
            key = dict(outcome=exp["native"]["outcome"], raw_ll=exp["native"]["device_raw"],
                       label_ll=exp["native"]["loadline_text"], returned_blocks=exp["native"]["returned_blocks"],
                       setter_rows=exp["native"]["qt_rows"], readback_words=exp["words"])
            ordered_events += exp["native"]["total_events"]
            checked_fields += 36 + int(exp["native"]["applied"])
        elif kind == "board":
            equal(got["panel"], "w790_mb", "motherboard constructor")
            expected = [[control, raw, display, True] for control, _, raw, display in exp["fields"]]
            equal(got["fields"], expected, name + " motherboard fields")
            if "labels" in got:
                equal(got["labels"], [item[1] for item in exp["fields"]], name + " motherboard captions")
            key = dict(writes=[e[:5] for e in exp["trace"] if e[0] == "write"],
                       notified=["notice"] in exp["trace"])
            ordered_events += len(exp["trace"])
            checked_fields += len(expected)
        elif kind == "mc":
            equal(got["panel"], "w790_mb", "MC window")
            BC["compare_panel"](fields, exp, name)
            key = {k: exp[k] for k in ("status", "notice", "label_12", "pages", "step_count")}
            ordered_events += exp["trace_size"]
            checked_fields += 10 + int(exp["notice"])
        else:
            equal(got["panel"], "w790_mb", "word boundary")
            check_word(fields, exp["native"], exp["command"])
            app = exp["application"]
            equal(json.loads(fields["mc_vccd_trace"][0]), app["trace"], "complete original MC_VCCD slot with nested word reader")
            equal(fields["label_12"][1], app["label_12"], "original MC_VCCD final label")
            equal(fields["mc_vccd_state"][1], app["status"], "original MC_VCCD status")
            equal(int(fields["mc_vccd_gate"][1]), app["ec_gate"], "original MC_VCCD EC mode")
            equal("pushButton" in fields, app["notice"], "original MC_VCCD modal")
            key = dict(exp["native"], label_12=app["label_12"], status=app["status"], ec_gate=app["ec_gate"], notice=app["notice"])
            ordered_events += app["trace_size"]
            checked_fields += 5 + int(app["notice"])
        lookup[kind, name, cap["inputs"]["source_build"]] = key
        counts[kind] = counts.get(kind, 0) + 1
        witnesses.append(dict(group=kind, case=name, build=cap["inputs"]["source_build"], result=key,
                              input_sha256=sha(packed(cap)), original_sha256=sha(packed(exp)),
                              fields_sha256=sha(packed(got["fields"]))))
    for n, (_, _, idx) in enumerate(negatives):
        if rows[len(work) + n]["error"] == 0:
            raise AssertionError("mismatched action accepted")
        equal(rows[len(work) + len(negatives) + n], rows[idx], "next independent window after rejection")
    for source in ("linux-1506", "windows-1506"):
        equal(lookup["dialog", "shared-lineEdit_5", source]["readback_words"][1][1], 281,
              "lineEdit_5 in the FIVRA dialog writes 0xbe page 1, word 0x24")
        equal(lookup["mc", "shared-lineEdit_5", source]["pages"][0][1], 0,
              "lineEdit_5 in the motherboard window writes 0xc4 page 0x20, word 0x4c")
        equal(lookup["dialog", "shared-lineEdit_12", source]["raw_ll"][2], 51,
              "lineEdit_12 in the FAON dialog writes 0xbc page 0, CD id 7")
        equal([entry[1:4] for entry in lookup["board", "shared-lineEdit_12", source]["writes"]],
              [[0xbe, 0xf2, 0], [0xbe, 0x28, 0]], "lineEdit_12 in the motherboard window writes F2 and 28")
        for size in (0, 1, 2, 3, 4, 5, 9, 17):
            equal(lookup["dialog", f"retained-{size}-0", source], lookup["dialog", f"retained-{size}-254", source],
                  "different two-byte headers preserve outcome and all visible text")
        for cmd in ("4c", "50"):
            mixed = lookup["ec-word", f"ec-{cmd}-ready-low-2", source]
            equal(mixed["returned_word"], 0x73c0 if source == "windows-1506" else 0x14c0,
                  "other bank supplies the PE high byte")
    addresses = {"elf": (elf, 0, {"poll_status": 0x3a42dc, "ready_bit": 0x3a42e1, "resubmit": 0x3a42e8,
                                 "enter_data": 0x3a42f0, "read_high": 0x3a430b, "dialog_cd": 0x3d393b,
                                 "dialog_bc_publish": 0xa34e68, "mc_word": 0x3b9981, "mc_step": 0xa2d449}),
                 "windows": (pe, B["PE"], {"set_bank": 0x28df6d, "poll_status": 0x28dfb5, "ready_bit": 0x28dfbc,
                                          "poll_limit": 0x28dfc0, "read_high": 0x28dff8, "dialog_cd": 0x441629,
                                          "dialog_bc_publish": 0xd61566, "mc_word": 0x44e707, "mc_step": 0xd5b69c})}
    sources = {key: dict(sha256=sha(image.data), instruction_windows=[
        dict(site=name, rva=hex(pc), bytes=image.read(base + pc, 12).hex()) for name, pc in sites.items()])
        for key, (image, base, sites) in addresses.items()}
    out = dict(schema="octool.r6.w790.adversarial.v1", platform="W790", hardware_accessed=False,
               original_applications=sources, counts=dict(original_calls=len(work), original_groups=counts,
                   public_captures=len(sequence), accepted=len(work) + len(negatives), expected_rejections=len(negatives),
                   distinct_public_inputs=len({packed(cap) for cap in sequence}), same_process_after_rejection=len(negatives),
                   compared_field_instances=checked_fields, ordered_application_events=ordered_events,
                   original_window_calls_with_nested_ec_word=counts["ec-word"]), cases=witnesses,
               same_named_controls=[
                   dict(control="lineEdit_5", text="1100", standalone="FIVRA: 0xbe/page 1, 0x24=281",
                        motherboard="MC_VCCD: 0xc4/page 0x20, 0x4c=0",
                        cases=["dialog/shared-lineEdit_5", "mc/shared-lineEdit_5"]),
                   dict(control="lineEdit_12", text="1", standalone="FAON: 0xbc/page 0, 0xcd id 7 writes 51",
                        motherboard="VCore: 0xbe/page 0, F2 and 0x28",
                        cases=["dialog/shared-lineEdit_12", "board/shared-lineEdit_12"])],
               legacy_quirk=["w790_dialog_bc_rows_display_be", "w790_dialog_page0_dvid_uses_temp_word",
                             "w790_dialog_negative_loadline_wraps_to_u16", "w790_dialog_unselected_scale_writes_ffff",
                             *B["QUIRKS"], "w790_fivra_loadline_word_writes_page_zero", "w790_pe_ocp_read_reuses_ec_bank",
                             "word_ready_on_poll_51_reissues", "word_timeout_uses_return_registers"],
               scope=["Each input ran an original Linux or Windows slot. The 0xc4 word scenarios additionally call the "
                      "original EC transaction loop at the voltage or preparatory-word access boundary.",
                      "Qt conversion uses the original ELF numerical ABI and the established Windows Qt conversion corpus.",
                      "EC register reads, writes and sleep timing are simulated. At the word boundary the public MC model "
                      "takes the returned bytes or a missing suffix. The original controller alone determines retries, bank races and sleep counts.",
                      "The standalone dialog receives independently varied headers and extra payload bytes. The public comparison "
                      "projects the true vector length, meaningful payload bytes, and all resulting transfers and 28 Qt fields."],
               r7="Locate the EC transaction that can change bank during MC_VCCD sampling, and the provenance of the separately latched VOUT exponents.")
    raw = (json.dumps(out, indent=2, ensure_ascii=True) + "\n").encode("ascii")
    if args.output:
        args.output.write_bytes(raw)
    elif args.check.read_bytes() != raw:
        raise ValueError("independent W790 evidence differs")
    print(f"{len(work)} ELF/PE original cases; {len(rows)} public captures; {len(negatives)} expected rejections.")


if __name__ == "__main__":
    main()

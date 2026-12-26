#!/usr/bin/env python3
"""Replay W790 VRM dialog construction, mode calibration and first voltage readback."""
import argparse
from hashlib import sha256
import json
from pathlib import Path
import runpy
import struct
from zipfile import ZipFile

from capstone import CS_ARCH_X86, CS_MODE_64, Cs
from capstone.x86 import X86_OP_MEM, X86_REG_RIP
from unicorn import UC_HOOK_CODE


ROOT = Path(__file__).resolve().parents[2]
R6 = runpy.run_path(str(Path(__file__).with_name("replay-r6-w790-a.py")))
COMMON = R6["COMMON"]
check = R6["check"]
PANEL, STACK, STOP, HEAP, WIDGETS, STUB = (R6[k] for k in ("PANEL", "STACK", "STOP", "HEAP", "WIDGETS", "STUB"))
DEVICES = (0xbe, 0xbc)
OBJECTS = (0x30, 0x230)
COMMANDS = (0x2b, 0x24)
BASE_WORDS = ((256, 384), (273, 461), (500, 777), (701, 812))
FIELD_NAMES = (("lineEdit", "lineEdit_2"), ("lineEdit_4", "lineEdit_5"),
               ("lineEdit_10", "lineEdit_11"), ("lineEdit_7", "lineEdit_8"))
FORM_NAMES = {
    "elf": ((0xa3021b, 0xa303a6), (0xa2f6e0, 0xa2f844), (0xa31dd0, 0xa31f5b), (0xa310ae, 0xa31239)),
    "pe": ((0xd63167, 0xd632f3), (0xd625ad, 0xd62726), (0xd64cf6, 0xd64e89), (0xd63fdd, 0xd64165)),
}
FIELD_OFFSETS = tuple((base - 48, base - 24) for base in R6["OFFSETS"])
FIELD_AT = {offset: name for offsets, names in zip(FIELD_OFFSETS, FIELD_NAMES) for offset, name in zip(offsets, names)}
SPANS = {
    "elf": {"dialog": (0xa353f0, 7526), "vrm152c": (0x3b6da0, 0x402), "vrm1528": (0x3b7e80, 0x402),
            "mode_byte_reader": (0x3a4180, 0xcf), "refresh": (0xa34860, 0xb8f),
            "read_settings_152c": (0x3d3690, 0x9db), "read_settings_1528": (0x3d2cb0, 0x9db)},
    "pe": {"dialog": (0xd5f260, 4655), "vrm152c": (0x3f4700, 0x483), "vrm1528": (0x3f4270, 0x483),
           "mode_byte_reader": (0x28db10, 0xeb), "refresh": (0xd61090, 0x7f1), "read_settings": (0x441270, 0xc47)},
}
COORDS = {
    "elf": {"construct": (0xa35440, 0xa35454), "after_controllers": 0xa35459, "first_refresh": 0xa3695a,
            "select": (0x3b716d, 0x3b824d), "read": (0x3b717a, 0x3b825a),
            "exponent": (0x3b7187, 0x3b8267), "store_exponent": (0x3b7193, 0x3b8273),
            "store_format": (0x3b718a, 0x3b826a), "ret": (0x3b71a1, 0x3b8281),
            "scaled_mv": (0x3d37e3, 0x3d388b, 0x3d2e03, 0x3d2eab)},
    "pe": {"construct": (0xd5f2aa, 0xd5f2b7), "after_controllers": 0xd5f2bc, "first_refresh": 0xd60467,
           "select": (0x3f4b41, 0x3f46b1), "read": (0x3f4b4e, 0x3f46be),
           "exponent": (0x3f4b5b, 0x3f46cb), "store_exponent": (0x3f4b5e, 0x3f46ce),
           "store_format": (0x3f4b71, 0x3f46e1), "ret": (0x3f4b82, 0x3f46f2),
           "scaled_mv": (0x4413dd, 0x441479)},
}


def digest(data):
    return sha256(data).hexdigest()


def canonical(value):
    return json.dumps(value, separators=(",", ":"), sort_keys=True).encode()


class Member:
    def __init__(self, path):
        with ZipFile(path) as archive:
            self.data = archive.read("octool-linux/octool")

    def read_bytes(self):
        return self.data


def source(image, build):
    base = R6["PE_BASE"] if build == "pe" else 0
    decoder = Cs(CS_ARCH_X86, CS_MODE_64)
    decoder.detail = True
    spans = {key: {"rva": hex(start), "bytes": size, "sha256": digest(image.read(base + start, size))}
             for key, (start, size) in SPANS[build].items()}
    instructions = {}
    for name, addresses in COORDS[build].items():
        for addr in (addresses if isinstance(addresses, tuple) else (addresses,)):
            ins = next(decoder.disasm(image.read(base + addr, 15), base + addr))
            instructions[hex(addr)] = {"role": name, "hex": ins.bytes.hex(), "asm": (ins.mnemonic + " " + ins.op_str).strip()}
    # Bind the pointer stored in setupUi to the literal name passed to setObjectName.
    form_start, form_size = (0xd62230, 0x3100) if build == "pe" else (0xa2f370, 0x3000)
    form = list(decoder.disasm(image.read(base + form_start, form_size), base + form_start))
    index = {ins.address - base: i for i, ins in enumerate(form)}
    bindings = []
    for names, offsets, addresses in zip(FIELD_NAMES, FIELD_OFFSETS, FORM_NAMES[build], strict=True):
        row = []
        for name, offset, addr in zip(names, offsets, addresses, strict=True):
            i = index[addr]
            lea = form[i]
            operand = lea.operands[1]
            check((lea.mnemonic, operand.type, operand.mem.base), ("lea", X86_OP_MEM, X86_REG_RIP), name)
            target = lea.address + lea.size + operand.mem.disp
            check(image.read(target, len(name) + 1), name.encode() + b"\0", name)
            stores = [ins for ins in form[i - 8:i] if ins.mnemonic == "mov" and ins.operands[0].type == X86_OP_MEM
                      and ins.reg_name(ins.operands[0].mem.base) == ("r14" if build == "pe" else "rbp")
                      and ins.operands[0].mem.disp == offset]
            check(len(stores), 1, name + " pointer store")
            row.append({"name": name, "ui_offset": hex(offset), "store_rva": hex(stores[0].address - base),
                        "name_rva": hex(addr), "literal_rva": hex(target - base)})
        bindings.append(row)
    return {"sha256": digest(image.data), "image_base": hex(base), "spans": spans,
            "instruction_windows": instructions, "voltage_widgets": bindings}


def fixture(name, modes=((24, 22), (23, 25)), accepted=(True, True), initial=(1, 1),
            ready_after=(0, 0), words=BASE_WORDS):
    return {"name": name, "mode_by_chip_and_page": [list(pair) for pair in modes],
            "constructor_page_accepted": list(accepted), "initial_page": list(initial),
            "busy_before_ready": list(ready_after), "voltage_words": [list(row) for row in words]}


def cases():
    yield fixture("normal-distinct")
    yield fixture("normal-reversed-chip-calibration", modes=((23, 22), (24, 25)))
    yield fixture("page-one-modes-do-not-recalibrate", modes=((24, 0), (23, 255)))
    yield fixture("zero-low-five", modes=((0, 22), (0x60, 25)))
    yield fixture("largest-negative-step", modes=((31, 22), (0xff, 25)), words=((2, 3), (3, 4), (1, 2), (2, 4)))
    yield fixture("fractional-millivolts", modes=((0x16, 0), (0x17, 0)),
                  words=((1023, 1025), (1100, 1600), (512, 513), (691, 800)))
    yield fixture("zero-and-full-words", modes=((17, 0), (18, 0)),
                  words=((0, 65535), (32768, 65534), (0, 32767), (16384, 23803)))
    yield fixture("ordinary-delayed-completion", ready_after=(1, 2))
    for fmt in range(8):
        yield fixture("format-" + str(fmt), modes=((fmt * 32 + 24, 22), ((7 - fmt) * 32 + 23, 25)))
    for be, bc in ((False, True), (True, False), (False, False)):
        yield fixture("page-selection-" + str(int(be)) + str(int(bc)), accepted=(be, bc))
    yield fixture("refusal-with-zero-already-selected", accepted=(False, False), initial=(0, 0))
    yield fixture("await-first-mode", modes=((None, 22), (23, 25)))
    yield fixture("await-second-mode", modes=((24, 22), (None, 25)))
    yield fixture("await-retained-page", modes=((24, 22), (23, None)), accepted=(True, False))


class DialogConstruction(R6["Dialog"]):
    """The original bootstrap and refresh execute in one CPU and retain their original object memory."""

    def __init__(self, image, build):
        self.build = build
        super().__init__(image, build == "pe", None, None, lambda value: format(value, ".6g"))
        self.regs = ("rcx", "rdx", "r8", "r9") if self.win else ("rdi", "rsi", "rdx", "rcx")
        if self.win:
            imports = {0xf8a238: "widget", 0xf8a228: "window_title", 0xf876d8: "return_this",
                       0xf87fc0: "return_this", 0xf87fb8: "noop", 0xf87780: "noop", 0xf89850: "count",
                       0xf89840: "insert", 0xf875e0: "append_ascii"}
            for i, (iat, name) in enumerate(imports.items()):
                stub = STUB + 0x300 + 16 * i
                self.put64(self.base + iat, stub)
                self.bind(stub, name)
            hooks = {0xd62230: "setup", 0x4d85a0: "mode_io_write",
                     0x4d3ef0: "mode_io_read", 0x506d20: "mode_delay"}
        else:
            hooks = {0xd44660: "widget", 0xa2f370: "setup", 0xd33800: "window_title",
                     0xdc6fb0: "count", 0xdcc570: "insert", 0x142ee50: "utf8", 0x142bc50: "append_string",
                     0x153c6e0: "noop", 0x10af1b0: "noop", 0x10af1e0: "noop",
                     0x4b2920: "mode_io_read", 0x14c0a0: "mode_delay"}
        for addr, name in hooks.items():
            self.bind(self.base + addr, name)
        self.observe(SPANS[build]["mode_byte_reader"][0], self.enter_scalar)
        for i, addr in enumerate(COORDS[build]["ret"]):
            self.observe(addr, self.controller_return, i)
        for addr in COORDS[build]["scaled_mv"]:
            self.observe(addr, self.scaled_voltage)
        self.clean_registers = self.uc.context_save()

    def observe(self, addr, callback, data=None):
        self.uc.hook_add(UC_HOOK_CODE, callback, data, begin=self.base + addr, end=self.base + addr)

    def enter_scalar(self, *_):
        dev = self.get(self.regs[0]) & 255
        check((dev, self.get(self.regs[1]) & 255), (DEVICES[len(self.controllers)], 0x20), "scalar VOUT_MODE")
        self.probe = DEVICES.index(dev)
        self.polls = 0
        self.writes = []
        self.mode_status_reads.append(0)
        self.calibration_events.append(["read_mode", dev, self.pages[dev], 0x20])

    def controller_return(self, _uc, _pc, _size, chip):
        obj = PANEL + OBJECTS[chip]
        addr = self.uc.mem_read(obj + 4, 1)[0]
        mode_format = struct.unpack("<I", self.uc.mem_read(obj, 4))[0]
        exponent = struct.unpack("<i", self.uc.mem_read(obj + 0x1d0, 4))[0]
        self.controllers.append([addr, mode_format, exponent])
        self.calibration_events.append(["calibrated", addr, mode_format, exponent])
        self.probe = None

    def scaled_voltage(self, *_):
        dev, page, command, word = self.last_word
        self.physical.append([dev, page, command, word, R6["dbl"](self.get("xmm0"))])

    def mode_io(self, kind, register, value=None):
        """Fixed fields for one simulated scalar read. No generic EC or mutable register backend."""
        chip = self.probe
        dev = DEVICES[chip]
        if kind == "write":
            expected = [(2, dev), (3, 0x20), (0, 7)]
            if self.win:
                expected.insert(0, (0xff, 0))
            check((register, value), expected[len(self.writes)], "mode transaction request")
            self.writes.append((register, value))
        elif register == 1:
            ready = self.polls >= self.case["busy_before_ready"][chip]
            self.polls += 1
            self.mode_status_reads[-1] = self.polls
            self.putreg("eax", 0x80 if ready else 0)
        else:
            check((register, self.polls, len(self.writes)),
                  (4, self.case["busy_before_ready"][chip] + 1, 4 if self.win else 3), "mode data completion")
            value = self.case["mode_by_chip_and_page"][chip][self.pages[dev]]
            if value is None:
                self.outcome = "waiting-mode"
                self.calibration_events.append(["waiting_mode", dev, self.pages[dev]])
                self.uc.emu_stop()
                return
            self.putreg("eax", value)
            self.calibration_events.append(["mode_data", dev, self.pages[dev], value])

    def external(self, uc, pc, size, name):
        a, b, c, d = (self.get(reg) for reg in self.regs)
        if name == "widget":
            check(a, PANEL, "standalone QWidget")
        elif name == "setup":
            check((b, self.u64(PANEL + 0x430)), (PANEL, a), "original form allocation")
            for off in range(0, 0x330, 8):
                self.put64(a + off, WIDGETS + off)
        elif name == "window_title":
            check((a, self.strings[self.u64(b)]), (PANEL, "W790 VRM Tuners"), "window title")
        elif name == "return_this":
            self.putreg("rax", a)
        elif name == "append_ascii":
            suffix = bytes(uc.mem_read(b, 32)).split(b"\0", 1)[0].decode("ascii")
            self.put64(a, self.string(self.strings[self.u64(a)] + suffix))
            self.putreg("rax", a)
        elif name == "select" and not self.refresh:
            chip = len(self.controllers)
            dev, accepted = DEVICES[chip], self.case["constructor_page_accepted"][chip]
            check((a & 255, b & 255, c & 255), (dev, 0, 0), "constructor page-zero request")
            if accepted:
                self.pages[dev] = 0
            self.calibration_events.append(["select_zero", dev, accepted, self.pages[dev]])
            # The caller immediately continues to its byte reader after this request.
        elif name == "mode_io_write" or (name == "gate" and self.probe is not None and not self.win):
            if not self.win:
                check(c & 255, 0, "fixed mode-read EC bank")
            self.mode_io("write", b & 255, (c if self.win else d) & 255)
        elif name == "mode_io_read":
            if not self.win:
                check(c & 255, 0, "fixed mode-read EC bank")
            self.mode_io("read", b & 255)
        elif name == "mode_delay":
            check(a & 0xffffffff, 100, "simulated wait")
        else:
            if name == "write_word":
                raise AssertionError("A normal constructor and first refresh may not write voltage words")
            if name == "send":
                start = self.u64(c)
                op, field, lo, hi = uc.mem_read(start, 4)
                check((self.refresh, op, lo, hi, field in R6["IDS"]), (True, 0, 0, 0, True), "read selector")
            if name == "read_word":
                dev, cmd = a & 255, b & 255
                page = self.pages[dev]
                self.last_word = (dev, page, cmd, self.words[(dev, page, cmd)])
            if name == "integer":
                check(c & 0xffffffff, 10, "decimal rendering after original integer conversion")
            super().external(uc, pc, size, name)

    def run_case(self, case, prefix=False):
        self.uc.context_restore(self.clean_registers)
        self.uc.mem_write(PANEL, bytes([0xcc]) * 0x438)
        self.uc.mem_write(STACK - 0x1000, bytes(0x1000))
        self.case, self.next = case, HEAP
        self.pages = dict(zip(DEVICES, case["initial_page"], strict=True))
        self.probe = None
        self.refresh, self.gate = False, 2
        self.inputs = R6["make_case"]("refresh")
        self.items = {off + 24 * j: [] for off in R6["OFFSETS"] for j in range(1, 5)}
        self.words, self.registers, self.strings = {}, {}, {}
        self.selector = dict.fromkeys(DEVICES, 2)
        self.nselect = self.nsend = self.nreply = self.nword = self.nwrite = 0
        self.calibration_events, self.events, self.controllers, self.physical = [], [], [], []
        self.mode_status_reads = []
        self.visible = [""] * 4
        self.outcome = "calibrated" if prefix else "returned"
        for row in range(4):
            dev, page = DEVICES[row // 2], row % 2
            for cmd, word in zip(COMMANDS, case["voltage_words"][row], strict=True):
                self.words[(dev, page, cmd)] = word
            for field, word in zip(R6["IDS"], (R6["INIT_RAW"][row], row, row & 1, 0x12 + row), strict=True):
                self.registers[(dev, page, field)] = word
        sp = STACK - 0x38
        self.put64(sp, STOP)
        self.putreg("rsp", sp)
        self.putreg(self.regs[0], PANEL)
        end = self.base + COORDS[self.build]["after_controllers"] if prefix else STOP
        self.uc.emu_start(self.base + SPANS[self.build]["dialog"][0], end, count=200000)
        if self.outcome != "waiting-mode":
            check(self.get("rip"), end, "expected return / prefix end")
        if self.refresh:
            # Each combo receives its original count/insert calls in the normal bootstrap.
            for off in R6["OFFSETS"]:
                check([len(self.items[off + j * 24]) for j in range(1, 5)], [4, 2, 16, 16], "populated row")
        setters = [(FIELD_AT[e[1]], e[2]) for e in self.events if e[0] == "set_text" and e[1] in FIELD_AT]
        check([name for name, _ in setters], [n for row in FIELD_NAMES for n in row] if self.refresh else [],
              "original named voltage setter order and count")
        return {"outcome": self.outcome, "controllers_device_format_exponent": self.controllers,
                "calibration_events": self.calibration_events, "first_refresh_reached": self.refresh,
                "mode_status_reads": self.mode_status_reads,
                "physical_device_page_command_word_mV": self.physical, "voltage_edits": dict(setters),
                "refresh_events": len(self.events), "refresh_sha256": digest(canonical(self.events))}


def check_observation(case, result, prefix):
    states = []
    polls = []
    for chip, dev in enumerate(DEVICES):
        page = 0 if case["constructor_page_accepted"][chip] else case["initial_page"][chip]
        byte = case["mode_by_chip_and_page"][chip][page]
        polls.append(case["busy_before_ready"][chip] + 1)
        if byte is None:
            break
        states.append([dev, byte >> 5, (byte & 31) - 32])
    check(result["controllers_device_format_exponent"], states, "observed original constructor members")
    check(result["mode_status_reads"], polls, "original scalar reader status polls")
    full = len(states) == 2 and not prefix
    check(result["first_refresh_reached"], full, "calibration precedes first refresh")
    check(result["outcome"], "waiting-mode" if len(states) < 2 else ("calibrated" if prefix else "returned"),
          "completion at modeled boundary")
    physical, named = [], {}
    if full:
        for row, words in enumerate(case["voltage_words"]):
            dev, _, exp = states[row // 2]
            for cmd, word in zip(COMMANDS, words, strict=True):
                physical.append([dev, row % 2, cmd, word, word * 2.0 ** exp * 1000.0])
            for k, name in enumerate(FIELD_NAMES[row]):
                named[name] = str(int(physical[(row % 2) * 2 + k][4]))
    check(result["physical_device_page_command_word_mV"], physical, "both pages use their probed chip exponent")
    check(result["voltage_edits"], named, "eight named first-refresh setters")


def build_report(elf_file, pe_file):
    images = {"elf": COMMON["Image"](elf_file, COMMON["ELF_SHA"]), "pe": COMMON["Image"](pe_file, COMMON["PE_SHA"])}
    sources = {name: source(image, name) for name, image in images.items()}
    machines = [DialogConstruction(image, name) for name, image in images.items()]

    def paired(case, prefix=False):
        outputs = [machine.run_case(case, prefix) for machine in machines]
        for out in outputs:
            check_observation(case, out, prefix)
        check(outputs[0], outputs[1], "two builds and every ordered Qt / peripheral event")
        return outputs[0]

    # All unsigned mode-byte encodings, with a different permutation for the other controller.
    sweep = []
    for be in range(256):
        bc = (73 * be + 19) & 255
        sweep.append(paired(fixture("mode-byte", modes=((be, 22), (bc, 25))), prefix=True))
    records = [{"input": case, "observation": paired(case)} for case in cases()]
    samples = {item["input"]["name"]: item["observation"] for item in records}
    normal, be_refused, bc_refused = (samples[name] for name in ("normal-distinct", "page-selection-01", "page-selection-10"))
    physical = "physical_device_page_command_word_mV"
    check(normal[physical][:4], bc_refused[physical][:4], "changing only BC leaves BE computations intact")
    check(normal[physical][4:], be_refused[physical][4:], "changing only BE leaves BC computations intact")
    check(normal["voltage_edits"], bc_refused["voltage_edits"], "BC-only calibration change leaves all displayed values intact")
    check(normal[physical][4:] != bc_refused[physical][4:], True, "BC-only change reaches its physical outputs")
    check(normal["voltage_edits"] != be_refused["voltage_edits"], True, "BE-only change reaches displayed values")
    for name in ["page-one-modes-do-not-recalibrate", *["format-" + str(fmt) for fmt in range(8)]]:
        check(samples[name][physical], normal[physical], "same low bits and selected page: " + name)
        check(samples[name]["voltage_edits"], normal["voltage_edits"], "unchanged edit strings: " + name)
    full = sum(item["observation"]["first_refresh_reached"] for item in records)
    stopped = len(records) - full
    observations = sweep + [r["observation"] for r in records]
    return {
        "schema": "octool.r7.w790-c.original.v1", "platform": "W790", "track": "C", "baseline": "ef08469",
        "panel": "w790_vrm_module", "sources": sources, "hardware_accessed": False,
        "new_over_r6": "R6 supplied two exponent members. These runs construct both controllers and consume those same objects in the first refresh.",
        "mode_probe": {"device_order": list(DEVICES), "object_offsets": [hex(v) for v in OBJECTS],
                       "command": 32, "requested_page": 0, "format": "byte >> 5",
                       "exponent": "(byte & 31) - 32", "range": [-32, -1],
                       "storage": {"format": "this+0x0", "exponent": "this+0x1d0"},
                       "page_behavior": "One mode sample per device before setupUi. Each refresh page consumes the stored device exponent.",
                       "refusal": "After the selector returns, both original callers read VOUT_MODE without testing a success result. A typed refusal keeps the modeled device's selected page.",
                       "missing_scalar": "An unreturned typed byte suspends the replay before the helper's data register returns. There is no byte-vector length at this boundary."},
        "first_refresh": {"read_commands_min_max": list(COMMANDS), "row_titles": R6["ROW_NAMES"],
                          "widget_pairs_min_max": FIELD_NAMES,
                          "calibrated_values": "Unsigned word times 2**exponent, times 1000, with scalar float multiplications then widening. The readout records that original intermediate before formatting.",
                          "display": "The original UI truncates mV to integer text. FAON and EHV publish VCore and FIVRA values after their own device's read completes."},
        "legacy_quirk": ["w790_dialog_vout_exponent_always_negative", "w790_dialog_single_mode_scales_both_pages",
                         "w790_dialog_bc_rows_display_be"],
        "differential_witnesses": {"change_only_BE_probe_page": ["normal-distinct", "page-selection-01"],
                                   "change_only_BC_probe_page": ["normal-distinct", "page-selection-10"],
                                   "change_only_unused_page_one_modes": ["normal-distinct", "page-one-modes-do-not-recalibrate"],
                                   "vary_format_preserving_exponents": ["format-" + str(i) for i in range(8)]},
        "counts": {"builds": 2, "paired_prefix_inputs": len(sweep), "paired_lifecycle_inputs": len(records),
                   "original_entry_runs": 2 * len(observations), "original_prefix_runs": 2 * len(sweep),
                   "original_completed_dialogs": 2 * full, "original_waiting_mode_runs": 2 * stopped,
                   "original_completed_controller_constructors": 2 * sum(len(o["controllers_device_format_exponent"]) for o in observations),
                   "original_mode_byte_reader_entries": 2 * sum(len(o["mode_status_reads"]) for o in observations),
                   "original_mode_status_reads": 2 * sum(sum(o["mode_status_reads"]) for o in observations),
                   "original_voltage_word_conversions": 2 * sum(len(o["physical_device_page_command_word_mV"]) for o in observations),
                   "original_named_voltage_setters": 2 * sum(len(o["voltage_edits"]) for o in observations),
                   "ordered_refresh_events_across_builds": 2 * sum(o["refresh_events"] for o in observations)},
        "byte_sweep": {"be": "0..255", "bc": "(73*be+19)&255", "paired_observations_sha256": digest(canonical(sweep))},
        "cases": records,
        "boundaries": ["Fixed original ELF/PE bytes in Unicorn; no native driver, hardware, or output-voltage writes.",
                       "The original scalar byte reader runs to typed EC request/status/data callbacks. Busy waits use a clock callback.",
                       "Retaining a page on refusal and a missing mode byte are transport fixture conditions; the physical board's response is unknown.",
                       "setupUi supplies memory widgets at the offsets rechecked in both source images. Post-setup title, combo bootstrap, primary refresh and original setters' caller instructions execute. Qt widget methods and string formatting use typed callbacks.",
                       "Voltage word / CD telemetry, gate and page helpers are typed in-memory boundaries. Ordinary CD read requests return a complete four-byte reply.",
                       "Physical values here are binary computations from fixture words, not measurements; W790 board acceptance is pending."],
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", type=Path)
    parser.add_argument("--linux-zip", type=Path, default=ROOT / "dist/octool-linux.zip")
    parser.add_argument("--windows", type=Path, default=ROOT.parent / "octool-windows/Tool.exe")
    dest = parser.add_mutually_exclusive_group()
    dest.add_argument("--output", type=Path)
    dest.add_argument("--check", type=Path)
    args = parser.parse_args()
    report = build_report(args.elf or Member(args.linux_zip), args.windows)
    data = (json.dumps(report, indent=2, allow_nan=False) + "\n").encode()
    if args.output:
        args.output.write_bytes(data)
    if args.check and args.check.read_bytes().replace(b"\r\n", b"\n") != data:
        raise ValueError("Archived R7 W790 C report differs from replay")
    print(json.dumps(report["counts"], sort_keys=True))


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Replay the W790 MC_VCCD edit and readback from both original OCTool 1.5.06 binaries."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import struct

from unicorn import UC_HOOK_CODE
from unicorn import x86_const as x86


HERE = Path(__file__).resolve().parent
panel = runpy.run_path(str(HERE / "replay-w790-bc-panel.py"))
base = panel["legacy"]
Replay, Image, require, u64 = (base[k] for k in ("Replay", "Image", "require", "u64"))
OriginalQt = runpy.run_path(str(HERE / "replay-tr5-qt-loadline-input.py"))["OriginalQt"]
PE = 0x140000000
EDIT, VALUE = 0x38, 0x98
ADDRESS = 0xc4
ELF_FUNCTIONS = {
    "panel_ctor": (0xa2cce0, 0x1a1), "apply": (0xa2d180, 0x8f2), "refresh": (0xa2c390, 0x949),
    "read": (0x3b9440, 0x6c), "write": (0x3b98e0, 0xbd),
    "hold_ec": (0x3b93a0, 0x45), "restart_ec": (0x3b93f0, 0x48),
    "controller_ctor_prefix": (0x3b8f70, 0x13),
}
PE_FUNCTIONS = {
    "panel_ctor": (0xd5acb0, 0x145), "apply": (0xd5b490, 0x4fc), "refresh": (0xd5b990, 0x526),
    "read": (0x43da90, 0xc7), "write": (0x44e640, 0x118), "controller_ctor_prefix": (0x3f2a60, 0xe),
}
QUIRKS = (
    "w790_mc_vccd_open_loop_steps_cross_target",
    "w790_mc_vccd_linux_signed_target_windows_clamps_1800",
    "w790_mc_vccd_below_base_wraps_encoded_word",
)
# A refused page or command is an injected device outcome. The panel observes success via a later read.
FULL_EXAMPLES = {"up-off-grid", "refused-payload", "refresh-low-only", "below-base", "both-clamps-prefix"}


def digest(value):
    return hashlib.sha256(json.dumps(value, sort_keys=True, ensure_ascii=True,
                                     separators=(",", ":")).encode()).hexdigest()


class CaptureEnded(Exception):
    """An input byte or an unobserved step lies beyond the supplied recording."""


class Controller:
    def __init__(self, case):
        self.case = case
        self.page = case.get("initial_page", 0x2f)
        self.gate = 2
        self.pages = {0x20: {0x48: 0x1111, 0x4c: case.get("word_4c", 0x1400), 0x50: 0x1234},
                      0x2f: {0x48: 0x5555, 0x4c: 0x1480, 0x50: 0xabcd}}
        self.events, self.steps = [], []
        self.selects = self.reads = self.writes = 0
        self.text = case.get("edit", "1211")
        self.display, self.notice, self.qt_uint = "old MC_VCCD", False, None
        self.result_status = "returned"

    def begin_step(self, value):
        if len(self.steps) == self.case.get("step_limit"):
            self.result_status = "step_observation_limit"
            self.events.append(["next-step", value])
            raise CaptureEnded
        self.steps.append(value)
        self.events.append(["step", value])

    def event(self, op, a, b, value=0):
        if op == "gate":
            require(a == 0 and b == 4 and value in (0, 2), "unexpected EC control tuple")
            self.gate = value
            self.events.append(["gate", value])
            return 0
        require(a == ADDRESS, "another VRM touched the MC_VCCD bus")
        if op == "select":
            require(b == 0 and value in self.pages, "unexpected MC_VCCD page request")
            accepted = self.selects not in self.case.get("reject_select", ())
            self.selects += 1
            if accepted:
                self.page = value
            self.events.append(["select", value, accepted, self.page])
            return 0
        require(b in self.pages[self.page], "unexpected MC_VCCD word command")
        if op == "read":
            idx = self.reads
            self.reads += 1
            result = self.pages[self.page][b]
            if idx == self.case.get("short_at"):
                low = result & 255 if self.case.get("prefix_bytes", 1) else None
                self.events.append(["short-word", self.page, b, low])
                self.result_status = "missing_word" if low is None else "missing_high_byte"
                raise CaptureEnded
            self.events.append(["read", self.page, b, result])
            return result
        require(op == "write", "unexpected MC_VCCD transaction")
        accepted = self.writes not in self.case.get("reject_write", ())
        self.writes += 1
        if accepted:
            self.pages[self.page][b] = value
        self.events.append(["write", self.page, b, value, accepted])
        return 0

    def modal(self, title, message):
        require((title, message) == ("Write", "Applied!"), "unexpected original modal")
        self.notice = True
        self.events.append(["notice", title, message])

    def publish(self, text):
        self.display = text
        self.events.append(["label_12", text])

    def result(self, complete_trace):
        result = {"status": self.result_status, "notice": self.notice, "label_12": self.display,
                  "qt_uint": self.qt_uint, "page": self.page, "ec_gate": self.gate,
                  "step_count": len(self.steps), "first_steps": self.steps[:3], "last_steps": self.steps[-3:],
                  "step_sha256": digest(self.steps), "select_count": self.selects, "read_count": self.reads,
                  "write_count": self.writes, "trace_size": len(self.events), "trace_sha256": digest(self.events),
                  "pages": [[self.pages[p][c] for c in (0x48, 0x4c, 0x50)] for p in (0x20, 0x2f)]}
        if complete_trace:
            result["trace"] = self.events
        return result


def load(machine, image, ranges, slide=0):
    for address, size in ranges:
        machine.put(slide + address, image.read(slide + address, size))


def enter(machine, state, addr, arg_register):
    cpu = machine.cpu
    cpu.reg_write(x86.UC_X86_REG_RSP, base["STACK"] + 0xfc8)
    cpu.mem_write(base["STACK"] + 0xfc8, u64(base["STOP"]))
    cpu.reg_write(arg_register, base["PANEL"])
    try:
        cpu.emu_start(addr, base["STOP"], count=250000)
    except CaptureEnded:
        return
    require(cpu.reg_read(x86.UC_X86_REG_RIP) == base["STOP"],
            f"original slot did not return within its observation: {state.case}")


def constructor(machine, image, windows):
    # Execute the actual controller constructor through the +4 store. Container setup after this is unrelated.
    slide = PE if windows else 0
    at, size = (PE_FUNCTIONS if windows else ELF_FUNCTIONS)["controller_ctor_prefix"]
    reg = x86.UC_X86_REG_RCX if windows else x86.UC_X86_REG_RDI
    dest = base["PANEL"] + 0x700
    load(machine, image, [(at, size)], slide)
    machine.cpu.reg_write(reg, dest)
    machine.run(slide + at, slide + at + size)
    require(bytes(machine.cpu.mem_read(dest + 4, 2)) == b"\xc4\x33", "wrong vrm1310 constructor")
    machine.cpu.mem_write(base["PANEL"] + 0x40, u64(dest))


class LinuxPanel(panel["Panel"]):
    def __init__(self, image, qt, state):
        self.state = state
        super().__init__(image, qt, (0, 0))
        self.edits = {EDIT: state.text}
        for reader in panel["READERS"]:
            self.machine.put(reader, b"\x31\xc0\xc3")
        load(self.machine, image, [ELF_FUNCTIONS[key] for key in ("apply", "read", "write", "hold_ec", "restart_ec")])
        load(self.machine, image, [(0x15cd138, 8), (0x1626148, 8)])
        constructor(self.machine, image, False)
        at = ELF_FUNCTIONS["write"][0]
        self.cpu.hook_add(UC_HOOK_CODE, self.step, begin=at, end=at)

    def step(self, cpu, *_):
        self.state.begin_step(signed(cpu.reg_read(x86.UC_X86_REG_ESI)))

    def bus(self, cpu, pc, *_):
        a, b, c, d = (cpu.reg_read(r) for r in (x86.UC_X86_REG_RDI, x86.UC_X86_REG_RSI,
                                                x86.UC_X86_REG_RDX, x86.UC_X86_REG_RCX))
        if pc == 0x4b2950:
            self.state.event("gate", b & 255, c & 255, d & 255)
        elif pc == panel["WRITE_BYTE"]:
            self.state.event("select", a & 255, b & 255, c & 255)
        elif pc == panel["READ_WORD"]:
            cpu.reg_write(x86.UC_X86_REG_EAX, self.state.event("read", a & 255, b & 255))
        else:
            require(pc == panel["WRITE_WORD"], "unexpected non-word transfer")
            self.state.event("write", a & 255, b & 255, c & 65535)

    def qt_call(self, cpu, pc, *args):
        super().qt_call(cpu, pc, *args)
        if pc == panel["QTO_UINT"]:
            self.state.qt_uint = cpu.reg_read(x86.UC_X86_REG_EAX)
        elif pc == panel["QMESSAGE_INFO"]:
            self.state.modal(*self.events[-1][1:])
        elif pc == base["LABEL_TEXT"] and cpu.reg_read(x86.UC_X86_REG_RDI) == base["WIDGETS"] + VALUE:
            self.state.publish(self.widgets[VALUE])


def signed(value):
    return struct.unpack("<i", struct.pack("<I", value))[0]


def windows_panel(image, qt, state):
    machine = Replay()
    cpu = machine.cpu
    load(machine, image, [PE_FUNCTIONS[key] for key in ("apply", "read", "write", "refresh")], PE)
    load(machine, image, [(0xf91298, 8), (0xff2d30, 8), (0x4520ab8, 8)], PE)
    for rva in (0x28db10, 0x43e040, 0x43ca00, 0x43de20, 0x438410, 0x436cf0, 0x4382f0, 0x436bd0,
                0x439350, 0x439810, 0x28f060, 0x28ee70):
        machine.put(PE + rva, b"\x31\xc0\x66\x0f\xef\xc0\xc3")
    for rva in (0xe52030, 0xe51c68):
        machine.put(PE + rva, b"\xc3")
    cpu.mem_write(base["PANEL"] + 0x48, u64(base["UI"]))
    for off in range(0, 0x248, 8):
        cpu.mem_write(base["UI"] + off, u64(base["WIDGETS"] + off))
    constructor(machine, image, True)
    args = (x86.UC_X86_REG_RCX, x86.UC_X86_REG_RDX, x86.UC_X86_REG_R8, x86.UC_X86_REG_R9)

    def wire(uc, pc, *_):
        a, b, c, d = (uc.reg_read(reg) for reg in args)
        rva = pc - PE
        if rva == 0x4d75e0:
            state.event("gate", b & 255, c & 255, d & 255)
        elif rva == 0x28e4f0:
            state.event("select", a & 255, b & 255, c & 255)
        elif rva == 0x28df20:
            uc.reg_write(x86.UC_X86_REG_EAX, state.event("read", a & 255, b & 255))
        else:
            state.event("write", a & 255, b & 255, c & 65535)

    for rva in (0x4d75e0, 0x28e4f0, 0x28df20, 0x28e9d0):
        machine.hook(PE + rva, wire)
    at = PE + PE_FUNCTIONS["write"][0]
    cpu.hook_add(UC_HOOK_CODE, lambda uc, *_: state.begin_step(signed(uc.reg_read(x86.UC_X86_REG_EDX))),
                 begin=at, end=at)
    strings, reverse = {}, {}

    def intern(text):
        if text not in strings:
            address = base["QDATA"] + 32 * len(strings)
            strings[text], reverse[address] = address, text
            cpu.mem_write(address, struct.pack("<ii", -1, len(text.encode("utf-16-le")) // 2))
        return strings[text]

    def decoded(address):
        return reverse[struct.unpack("<Q", cpu.mem_read(address, 8))[0]]

    def qt_call(uc, name):
        a, b, c, _ = (uc.reg_read(reg) for reg in args)
        if name == "text":
            uc.mem_write(b, u64(intern(state.text if a == base["WIDGETS"] + EDIT else "")))
            uc.reg_write(x86.UC_X86_REG_RAX, b)
        elif name == "uint":
            require((b, c & 0xffffffff) == (0, 10), "changed Windows QString::toUInt arguments")
            state.qt_uint = qt.convert(decoded(a))
            uc.reg_write(x86.UC_X86_REG_EAX, state.qt_uint)
        elif name == "ascii":
            uc.reg_write(x86.UC_X86_REG_RAX, intern(image.read(a, b).decode("ascii")))
        elif name == "info":
            state.modal(decoded(b), decoded(c))
        elif name in ("integer", "double"):
            uc.mem_write(a, u64(intern(str(signed(b & 0xffffffff)) if name == "integer" else "clock")))
            uc.reg_write(x86.UC_X86_REG_RAX, a)
        elif name == "label" and a == base["WIDGETS"] + VALUE:
            state.publish(decoded(b))
        elif name == "size":
            uc.reg_write(x86.UC_X86_REG_RAX, a)

    imports = {0xf89a98: "text", 0xf87a10: "destroy", 0xf876f8: "uint", 0xf89948: "message-ctor",
               0xf876f0: "size", 0xf89998: "set-size", 0xf879e0: "ascii", 0xf89938: "info",
               0xf89940: "message-dtor", 0xf875f0: "double", 0xf87718: "integer",
               0xf89a90: "set-edit", 0xf8a178: "label"}
    for index, (rva, name) in enumerate(imports.items()):
        stub = base["TLS"] + 0x100 + index * 16
        machine.put(PE + rva, u64(stub))
        machine.hook(stub, lambda uc, *_, name=name: qt_call(uc, name))
    return machine


def run_case(elf, pe, qt, windows, case, full):
    state = Controller(case)
    action = case.get("action", "apply")
    if windows:
        machine = windows_panel(pe, qt, state)
        enter(machine, state, PE + PE_FUNCTIONS[action][0], x86.UC_X86_REG_RCX)
    else:
        machine = LinuxPanel(elf, qt, state).machine
        enter(machine, state, ELF_FUNCTIONS[action][0], x86.UC_X86_REG_RDI)
    return state.result(full)


def word_prefix(image, windows, command, word, available):
    """Execute Rd_ECSMB_Word through the data ports, stopping at the first unavailable byte."""
    from unicorn import UC_HOOK_INSN

    helpers = runpy.run_path(str(HERE / "replay-r5-w790-a.py"))
    if windows:
        symbols = ("Rd_ECSMB_Word", "unbanked_write", "unbanked_read", "comby::get_16bit")
        spans = helpers["PE_SPANS"]
    else:
        symbols = ("Rd_ECSMB_Word", "comby::get_16bit", "read_ec_ram", "write_ec_ram",
                   "banked_read", "banked_write", "wait_input_clear")
        spans = helpers["ELF_SPANS"]
    machine = Replay()
    cpu = machine.cpu
    load(machine, image, [spans[name] for name in symbols])
    phase, bank, register = None, 9, None
    delivered, selected, requests = [], [], []
    bank_registers = {0: {}, 9: {}}

    def output(port, value):
        nonlocal phase, bank, register
        if port == 0x66:
            require(value in (0x80, 0x81), "unexpected EC command")
            phase = ("select-read", "select-write")[value - 0x80]
        elif phase in ("select-read", "select-write"):
            require(port == 0x62, "unexpected EC register port")
            register = value
            phase = "read" if phase == "select-read" else "write"
        else:
            require(port == 0x62 and phase == "write", "unexpected EC output data")
            if register == 0xff:
                bank = value
                selected.append(value)
            else:
                ram = bank_registers[bank]
                ram[register] = value
                if register == 0 and value == 9:
                    require((ram[2], ram[3]) == (ADDRESS, command), "word submitted to another target")
                    requests.append([ram[2], ram[3], value])
            phase = None

    def input_byte(port):
        nonlocal phase
        if port == 0x66:
            return 1
        require(port == 0x62 and phase == "read" and bank == 0, "unexpected EC read phase")
        phase = None
        if register == 1:
            return 0x80
        require(register == 4 + len(delivered), "word payload byte order")
        if len(delivered) == available:
            cpu.emu_stop()
            return 0
        result = (word >> (8 * len(delivered))) & 255
        delivered.append(result)
        return result

    if windows:
        load(machine, image, [(0x4520ab8, 8)], PE)
        machine.put(PE + 0xe52030, b"\xc3")

        def win_port(uc, addr, *_):
            port = uc.reg_read(x86.UC_X86_REG_CX)
            if addr == PE + 0x68e20:
                output(port, uc.reg_read(x86.UC_X86_REG_DL))
            elif addr == PE + 0x689c0:
                result = input_byte(port)
                uc.mem_write(uc.reg_read(x86.UC_X86_REG_RDX), bytes([result]))
                uc.reg_write(x86.UC_X86_REG_EAX, 1)
            else:
                uc.reg_write(x86.UC_X86_REG_EAX, input_byte(port))

        for rva in (0x68e20, 0x689c0, 0x68920):
            machine.hook(PE + rva, win_port)
        cpu.reg_write(x86.UC_X86_REG_RCX, ADDRESS)
        cpu.reg_write(x86.UC_X86_REG_RDX, command)
        delay = PE + 0x506d20
    else:
        cpu.hook_add(UC_HOOK_INSN, lambda _uc, port, _width, _: input_byte(port),
                     None, 1, 0, x86.UC_X86_INS_IN)
        cpu.hook_add(UC_HOOK_INSN, lambda _uc, port, _width, value, _: output(port, value),
                     None, 1, 0, x86.UC_X86_INS_OUT)
        cpu.reg_write(x86.UC_X86_REG_RDI, ADDRESS)
        cpu.reg_write(x86.UC_X86_REG_RSI, command)
        delay = 0x14c0a0
    machine.put(delay, b"\xc3")
    cpu.reg_write(x86.UC_X86_REG_RSP, base["STACK"] + 0xfc8)
    cpu.mem_write(base["STACK"] + 0xfc8, u64(base["STOP"]))
    cpu.emu_start(spans["Rd_ECSMB_Word"][0], base["STOP"], count=20000)
    if cpu.reg_read(x86.UC_X86_REG_RIP) == base["STOP"]:
        require(available == 2, "incomplete word returned")
        returned = cpu.reg_read(x86.UC_X86_REG_AX)
        require(returned == word, "native transport returned another word")
    else:
        require(len(delivered) == available < 2, "unexpected original transport interruption")
        returned = None
    require(len(requests) == 1, "wrong simulated word submission count")
    return {"requests": requests, "delivered_bytes": delivered, "selected_banks": selected, "word": returned}


def scenarios():
    yield "standalone-refresh", {"action": "refresh"}
    yield "up-off-grid", {"edit": "1211"}
    yield "down-off-grid", {"edit": "1189"}
    yield "refused-payload", {"edit": "1210", "reject_write": [2]}
    yield "refresh-low-only", {"edit": "1210", "short_at": 2}
    yield "below-base", {"edit": "1099", "word_4c": 0}
    yield "both-clamps-prefix", {"edit": "1801", "word_4c": 0x8b40}
    for value in ("", " ", "0", "invalid", "-1", "+1211", " 1211 ", "1100", "1799", "1800",
                  "1801", "1817", "2380", "4294967295", "4294967296", "2147483647", "2147483648"):
        case = {"edit": value}
        if value in ("2147483647", "2147483648"):
            case["step_limit"] = 3
        yield "edit-" + ascii(value), case
    for word in (0, 1, 63, 64, 128, 191, 0x1400, 0x143f, 0x8bc0, 0xffc0, 0xffff):
        for delta in (-11, -1, 0, 1, 9, 10, 11):
            initial = 1100 + ((word >> 6) * 5 // 4)
            yield f"raw-{word:04x}-delta-{delta}", {"edit": str(initial + delta), "word_4c": word}
    for index in range(8):
        yield f"refuse-select-{index}", {"edit": "1211", "reject_select": [index]}
    for index in range(6):
        yield f"refuse-write-{index}", {"edit": "1211", "reject_write": [index]}
    for index in range(4):
        yield f"low-only-{index}", {"edit": "1211", "short_at": index}
    yield "all-writes-refused", {"edit": "1211", "reject_write": list(range(6))}
    yield "retained-alternate-page", {"edit": "1211", "reject_select": list(range(8))}
    yield "refresh-no-payload", {"action": "refresh", "short_at": 0, "prefix_bytes": 0}


def instruction_windows(image, spans, slide, anchors):
    def record(rva, size):
        raw = image.read(slide + rva, size)
        return {"rva": hex(rva), "size": size, "bytes": raw.hex()}

    entries = {name: {"rva": hex(rva), "length": size,
                      "code_sha256": hashlib.sha256(image.read(slide + rva, size)).hexdigest()}
               for name, (rva, size) in spans.items()}
    return {"functions": entries, "instructions": {name: record(at, size) for name, (at, size) in anchors.items()}}


def investigate(elf_path, windows_path):
    elf = Image(elf_path, base["ELF_SHA"])
    pe = Image(windows_path, base["PE_SHA"])
    qt = OriginalQt(elf_path)
    roles = {
        "linux": {**instruction_windows(elf, ELF_FUNCTIONS, 0, {
            "board_ctor_attaches_vrm1310": (0xa2cdd2, 9), "ctor_c4": (0x3b8f74, 15),
            "edit_name": (0xa287f3, 16), "value_name": (0xa28ed2, 7), "caption": (0xa27472, 11),
            "caption_grid_row4": (0xa28cc0, 10), "value_grid_row4_col1": (0xa28f39, 15),
            "convert_then_signed_compare": (0xa2d43f, 16), "negative_step": (0xa2d458, 19),
            "positive_step": (0xa2d770, 19), "prepare_48": (0x3b990e, 15),
            "condition_50": (0x3b9944, 16), "encode_ten_bits": (0x3b9971, 30),
            "decode_ten_bits": (0x3b946f, 26), "decimal_into_label_12": (0xa2c6c3, 23),
            "scale_double": (0x15cd138, 8), "base_double": (0x1626148, 8),
        }), "sha256": base["ELF_SHA"]},
        "windows": {**instruction_windows(pe, PE_FUNCTIONS, PE, {
            "board_ctor_attaches_vrm1310": (0xd5ad8b, 14), "ctor_c4": (0x3f2a68, 6),
            "edit_name": (0xd5cd61, 15), "label_name": (0xd5d3d9, 18),
            "caption_reference": (0xd5c09b, 7), "label_grid_row4_col1": (0xd5d427, 19),
            "clamp_constant": (0xd5b597, 6), "unsigned_clamp_1800": (0xd5b699, 16),
            "positive_step": (0xd5b6b0, 20), "negative_step": (0xd5b6d0, 18),
            "prepare_48": (0x44e69d, 13), "condition_50": (0x44e6c7, 22),
            "narrow_encode": (0x44e6ef, 39), "decode_ten_bits": (0x43daf2, 11),
            "decimal_into_label_12": (0xd5bc21, 39),
            "scale_double": (0xf91298, 8), "base_double": (0xff2d30, 8),
        }), "sha256": base["PE_SHA"]},
    }
    for at, text in ((0xa287fc, "lineEdit_5"), (0xa28ed2, "label_12"), (0xa27476, "MC_VCCD")):
        raw = elf.read(at, 7)
        target = at + 7 + struct.unpack_from("<i", raw, 3)[0]
        require(elf.read(target, len(text) + 1) == text.encode() + b"\0", "changed setupUi/retranslateUi binding")
    for at, text in ((0xd5cd69, "lineEdit_5"), (0xd5d3e4, "label_12"), (0xd5c09b, "MC_VCCD")):
        raw = pe.read(PE + at, 7)
        target = PE + at + 7 + struct.unpack_from("<i", raw, 3)[0]
        require(pe.read(target, len(text) + 1) == text.encode() + b"\0", "changed PE setupUi/retranslateUi binding")
    for image, at in ((elf, 0x15cd138), (pe, PE + 0xf91298)):
        require(struct.unpack("<d", image.read(at, 8))[0] == 1.25, "unexpected scale")
    rows = []
    by_name = {}
    for name, case in scenarios():
        row = {"name": name, "input": case}
        for os_name, windows in (("linux", False), ("windows", True)):
            result = run_case(elf, pe, qt, windows, case, name in FULL_EXAMPLES)
            row[os_name] = result
        by_name[name] = row
        rows.append(row)
    require(len(by_name) == len(rows), "duplicate scenario")
    assert by_name["up-off-grid"]["linux"]["label_12"] == "1220"
    assert by_name["below-base"]["windows"]["label_12"] == "2370"
    assert by_name["refused-payload"]["linux"]["notice"] and by_name["refused-payload"]["linux"]["label_12"] == "1200"
    assert by_name["refresh-low-only"]["windows"]["notice"] and by_name["refresh-low-only"]["windows"]["label_12"] == "old MC_VCCD"
    assert by_name["raw-0000-delta-0"]["linux"]["step_count"] == 0
    assert by_name["edit-'1801'"]["windows"]["label_12"] == "1800" and by_name["edit-'1801'"]["linux"]["label_12"] == "1810"
    assert by_name["edit-'2147483648'"]["linux"]["first_steps"] == [1190, 1180, 1170]
    assert by_name["edit-'2147483648'"]["windows"]["first_steps"] == [1210, 1220, 1230]
    assert by_name["edit-'4294967295'"]["linux"]["last_steps"][-1] == -10
    prefixes = []
    for name, image in (("linux", elf), ("windows", pe)):
        for command, word in ((0x4c, 0x1400), (0x4c, 0xfeab), (0x50, 0xabcd)):
            for available in (0, 1, 2):
                prefixes.append({"source": name, "command": command, "backing_word": word, "returned_bytes": available,
                                 **word_prefix(image, name == "windows", command, word, available)})
    return {"platform": "W790", "track": "R6 B", "hardware_accessed": False,
            "action": "mc-vccd-apply", "companion_action": "mc-vccd-refresh",
            "originals": roles, "legacy_quirk": list(QUIRKS),
            "binding": {"panel": "w790_mb", "controller": "vrm1310", "address": ADDRESS, "edit": "lineEdit_5",
                        "value": "label_12", "caption": "MC_VCCD", "row": 4,
                        "page_order": [0x20, 0x2f], "state_register_order": [0x48, 0x4c, 0x50]},
            "scope": "Complete original Apply/refresh slots and vrm1310 read/write leaves execute on each ABI. "
                     "QLabels and bus acceptance are memory-backed. Other edits are empty; other rails and clocks "
                     "return deterministic sentinels. The original ELF QString decimal conversion supplies the "
                     "Qt API boundary on both builds. Extreme Linux loops stop at an explicitly supplied writer "
                     "observation, before any further transfer. The separate native word transport uses "
                     "simulated EC ports 0x66 and 0x62 and stops before the first unavailable byte.",
            "replay_counts": {"paired_inputs": len(rows), "original_panel_executions": 2 * len(rows),
                              "original_word_transport_executions": len(prefixes)},
            "cases": rows, "original_word_prefixes": prefixes,
            "r7": "Trace adjacent EHV_1.8v_In/FAON_1.0v_In setters, their voltage clamps and the "
                  "first four Apply entries with independent controller responses."}


def verify_windows_qt(path, rows):
    """Compare actual unsigned conversions at the PE slot boundary with the original Qt DLL export."""
    import ctypes
    import os

    path = path.resolve()
    require(os.name == "nt" and struct.calcsize("P") == 8, "the original Qt5Core.dll needs 64-bit Windows")
    require(hashlib.sha256(path.read_bytes()).hexdigest() == base["QT_SHA"], "unexpected original Qt5Core.dll")
    observed = {row["input"].get("edit", "1211"): row["windows"]["qt_uint"] for row in rows
                if row["windows"]["qt_uint"] is not None}
    with os.add_dll_directory(str(path.parent)):
        library = ctypes.WinDLL(str(path))
        convert = getattr(library, "?toUInt@QString@@QEBAIPEA_NH@Z")
        pointer = ctypes.c_void_p
        convert.argtypes = (ctypes.POINTER(pointer), ctypes.POINTER(ctypes.c_bool), ctypes.c_int)
        convert.restype = ctypes.c_uint32
        require(ctypes.cast(convert, pointer).value - library._handle == 0xb68a0, "unexpected Qt export RVA")
        for text, expected in observed.items():
            raw = text.encode("utf-16-le")
            memory = ctypes.create_string_buffer(struct.pack("<iiQq", -1, len(raw) // 2, 0, 24) + raw + bytes(2))
            obj = pointer(ctypes.addressof(memory))
            require(convert(ctypes.byref(obj), None, 10) == expected, f"PE QString conversion for {text!r}")
    print(f"{len(observed)} distinct submitted strings matched the original Windows QString export")


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("elf", type=Path)
    ap.add_argument("--windows", required=True, type=Path, help="original Tool.exe")
    ap.add_argument("--verify-qt-core", type=Path, help="also check the numeric inputs using original Qt5Core.dll")
    mode = ap.add_mutually_exclusive_group()
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    args = ap.parse_args()
    report = investigate(args.elf, args.windows)
    if args.verify_qt_core:
        verify_windows_qt(args.verify_qt_core, report["cases"])
    data = (json.dumps(report, indent=2, ensure_ascii=True) + "\n").encode("utf-8")
    if args.output:
        args.output.write_bytes(data)
    if args.check:
        require(args.check.read_bytes() == data, "archived W790 MC_VCCD evidence differs")
    print(f"{report['replay_counts']['original_panel_executions']} MC_VCCD panel executions and "
          f"{len(report['original_word_prefixes'])} native EC-word executions")


if __name__ == "__main__":
    main()

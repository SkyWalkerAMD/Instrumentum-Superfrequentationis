#!/usr/bin/env python3
"""Replay the W790 VCore and FIVRA OCP controls from the vendor ELF and PE."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import struct

from unicorn import UC_HOOK_INSN
from unicorn import x86_const as x86


TOOLS = Path(__file__).resolve().parent
r4 = runpy.run_path(str(TOOLS / "replay-r4-w790-faon-ehv-ocp.py"))
common, panel = r4["base"], r4["ll"]
Image, Replay, require, u64 = (common[k] for k in ("Image", "Replay", "require", "u64"))
OriginalQt = runpy.run_path(str(TOOLS / "replay-tr5-qt-loadline-input.py"))["OriginalQt"]
PE_BASE = 0x140000000
READ = (0x3b75d0, 0x3b7620)
WRITE = (0x3b7670, 0x3b76e0)
BE_EDITS = (0x138, 0x140)
BC_EDITS = (0x198, 0x1a0)
LABELS = (0xc8, 0xd0, 0x1c8, 0x1d0)
INITIAL = {0xbe: (0xa123, 0xf456), 0xbc: (0xc789, 0xdabc)}
ELF_SPANS = {
    "vrm152c::vrm152c_address_initialization": (0x3b6da0, 0x13),
    "vrm152c::rd_ocp1": (READ[0], 0x45), "vrm152c::rd_ocp2": (READ[1], 0x48),
    "vrm152c::wr_ocp1": (WRITE[0], 0x65), "vrm152c::wr_ocp2": (WRITE[1], 0x68),
    "vrm152c::stopec": (0x3b71d0, 0x45), "vrm152c::startec": (0x3b7220, 0x48),
    "Rd_ECSMB_Word": (0x3a4250, 0xfe), "comby::get_16bit": (0x4b15c0, 16),
    "read_ec_ram": (0x4b2920, 0x19), "write_ec_ram": (0x4b2950, 0x20),
    "banked_read": (0xa7d960, 0x95), "banked_write": (0xa7da50, 0x80),
    "wait_input_clear": (0xa7d8b0, 0x35),
    **{k: panel["ELF_FUNCTIONS"][k] for k in ("meta", "apply", "refresh")},
}
PE_SPANS = {
    **r4["PE"], "apply": (0x140d5aed0, 0x41f), "refresh": (0x140d5b990, 0x526),
    "Rd_ECSMB_Word": (0x14028df20, 0x123), "unbanked_write": (0x1404d85a0, 0xdd),
    "unbanked_read": (0x1404d3ef0, 0x14c), "comby::get_16bit": (0x1404dd480, 0xc),
}


class Devices:
    """Memory-backed devices with independent page latches and per-transfer accept/reject."""
    def __init__(self, reject_select, reject_word, vcore_reader=None):
        self.words = {address: list(words) for address, words in INITIAL.items()}
        self.page = {0xbe: 1, 0xbc: 0}
        self.reject_select = set(reject_select)
        self.reject_word = set(reject_word)
        self.select_index = 0
        self.word_index = 0
        self.events = []
        self.vcore_reader = vcore_reader

    def select(self, device, command, requested):
        require(command == 0 and device in self.words and requested in (0, 1), "OCP page selector")
        if self.select_index not in self.reject_select:
            self.page[device] = requested
        self.select_index += 1
        self.events.append(["select", device, requested, self.page[device]])

    def transfer(self, device, command, value=None):
        require(command == 0x46 and device in self.words, "OCP register")
        p = self.page[device]
        if value is None:
            if self.vcore_reader is not None and device == 0xbe and p == 0:
                self.words[device][p] = self.vcore_reader()
            word = self.words[device][p]
            self.events.append(["read", device, p, word])
            return word
        if self.word_index not in self.reject_word:
            self.words[device][p] = value
        self.word_index += 1
        self.events.append(["write", device, p, value])


class ElfPanel(panel["Panel"]):
    def __init__(self, elf, qt, edits, devices):
        self.devices = devices
        super().__init__(elf, qt, (0, 0))
        for address, size in (*[ELF_SPANS[k] for k in ELF_SPANS if k.startswith("vrm152c::")],
                              *r4["ELF"].values(), (0x1626140, 8)):
            self.machine.put(address, elf.read(address, size))
        obj = common["PANEL"] + 0x600
        self.cpu.reg_write(x86.UC_X86_REG_RDI, obj)
        self.machine.run(0x3b6da0, 0x3b6db3)
        require(bytes(self.cpu.mem_read(obj + 4, 2)) == b"\xbe\x33", "VCore controller constructor")
        self.cpu.mem_write(common["PANEL"] + 0x30, u64(obj))
        for address in panel["READERS"]:  # non-OCP load-line readers, isolated on both platforms
            self.machine.put(address, bytes.fromhex("31c0c3"))
        self.edits = edits

    def bus(self, cpu, pc, *_):
        a = cpu.reg_read(x86.UC_X86_REG_DIL)
        b = cpu.reg_read(x86.UC_X86_REG_SIL)
        c = cpu.reg_read(x86.UC_X86_REG_DX)
        if pc == r4["EC_WRITE"]:
            require((b, c) == (0, 4), "ELF EC hold/restore")
            self.devices.events.append(["ec", cpu.reg_read(x86.UC_X86_REG_CL)])
        elif pc == panel["WRITE_BYTE"]:
            self.devices.select(a, b, c & 255)
        elif pc == panel["READ_WORD"]:
            cpu.reg_write(x86.UC_X86_REG_EAX, self.devices.transfer(a, b))
        elif pc == panel["WRITE_WORD"]:
            self.devices.transfer(a, b, c)
        else:
            raise AssertionError(f"unexpected EC call {pc:#x}")

    def qt_call(self, cpu, pc, *args):
        super().qt_call(cpu, pc, *args)
        if pc == panel["QMESSAGE_INFO"]:
            self.devices.events.append(list(self.events[-1]))

    def results(self, apply):
        self.invoke(2 if apply else 0)
        return [int(self.widgets[k]) for k in LABELS]


def windows_panel(pe, qt, edits, devices, apply):
    m = Replay()
    cpu = m.cpu
    for name in (*r4["PE"], "apply", "refresh"):
        a, size = PE_SPANS[name]
        m.put(a, pe.read(a, size))
    for a, size in ((0x140ff2d40, 8), (0x144520ab8, 8)):
        m.put(a, pe.read(a, size))
    m.put(0x140e52030, b"\xc3")  # stack-cookie notification
    for a in (0x14028db10, 0x14043e040, 0x14043ca00, 0x14043de20, 0x14043da90,
              0x140438410, 0x140436cf0, 0x1404382f0, 0x140436bd0, 0x14028f060, 0x14028ee70):
        m.put(a, bytes.fromhex("31c0660fefc0c3"))
    for device, offset, storage in ((0xbe, 0x30, 0x600), (0xbc, 0x38, 0x500)):
        obj = common["PANEL"] + storage
        cpu.mem_write(common["PANEL"] + offset, u64(obj))
        cpu.mem_write(obj + 4, bytes([device]))
    cpu.mem_write(common["PANEL"] + 0x48, u64(common["UI"]))
    for offset in range(0, 0x248, 8):
        cpu.mem_write(common["UI"] + offset, u64(common["WIDGETS"] + offset))
    def bus(uc, pc, *_):
        dev, cmd = uc.reg_read(x86.UC_X86_REG_CL), uc.reg_read(x86.UC_X86_REG_DL)
        if pc == 0x1404d75e0:
            require((cmd, uc.reg_read(x86.UC_X86_REG_R8B)) == (0, 4), "PE EC hold/restore")
            devices.events.append(["ec", uc.reg_read(x86.UC_X86_REG_R9B)])
        elif pc == 0x14028e4f0:
            devices.select(dev, cmd, uc.reg_read(x86.UC_X86_REG_R8B))
        elif pc == 0x14028df20:
            uc.reg_write(x86.UC_X86_REG_EAX, devices.transfer(dev, cmd))
        else:
            devices.transfer(dev, cmd, uc.reg_read(x86.UC_X86_REG_R8W))

    for a in (0x1404d75e0, 0x14028e4f0, 0x14028df20, 0x14028e9d0):
        m.hook(a, bus)
    strings, pointers, displayed = {}, {}, {}
    def string(text):
        if text not in strings:
            addr = common["QDATA"] + 32 * len(strings)
            strings[text], pointers[addr] = addr, text
            cpu.mem_write(addr, struct.pack("<ii", -1, len(text.encode("utf-16-le")) // 2))
        return strings[text]

    def text_at(pointer):
        return pointers[struct.unpack("<Q", cpu.mem_read(pointer, 8))[0]]

    imports = {0xf89a98: "text", 0xf87a10: "destroy", 0xf876f8: "uint",
               0xf89948: "message_ctor", 0xf876f0: "size_ctor", 0xf89998: "set_size",
               0xf879e0: "ascii", 0xf89938: "info", 0xf89940: "message_dtor",
               0xf875f0: "double", 0xf87718: "integer", 0xf89a90: "set_edit", 0xf8a178: "set_label"}

    def qt_stub(uc, pc, name):
        a, b = uc.reg_read(x86.UC_X86_REG_RCX), uc.reg_read(x86.UC_X86_REG_RDX)
        if name == "text":
            uc.mem_write(b, u64(string(edits.get(a - common["WIDGETS"], ""))))
            uc.reg_write(x86.UC_X86_REG_RAX, b)
        elif name == "uint":
            require(b == 0 and uc.reg_read(x86.UC_X86_REG_R8D) == 10, "PE QString::toUInt arguments")
            uc.reg_write(x86.UC_X86_REG_EAX, qt.convert(text_at(a)))
        elif name == "ascii":
            uc.reg_write(x86.UC_X86_REG_RAX, string(pe.read(a, b).decode("ascii")))
        elif name == "info":
            devices.events.append(["information", text_at(b), text_at(uc.reg_read(x86.UC_X86_REG_R8))])
        elif name in ("integer", "double"):
            result = str(b & 0xffffffff) if name == "integer" else "clock"
            uc.mem_write(a, u64(string(result)))
            uc.reg_write(x86.UC_X86_REG_RAX, a)
        elif name in ("set_label", "set_edit"):
            displayed[a - common["WIDGETS"]] = text_at(b)
        elif name == "size_ctor":
            uc.reg_write(x86.UC_X86_REG_RAX, a)

    for index, (rva, name) in enumerate(imports.items()):
        addr = common["TLS"] + 0x100 + 16 * index
        m.put(PE_BASE + rva, u64(addr))
        m.hook(addr, lambda uc, pc, *_, op=name: qt_stub(uc, pc, op))
    cpu.reg_write(x86.UC_X86_REG_RCX, common["PANEL"])
    m.run(PE_SPANS["apply" if apply else "refresh"][0])
    return [int(displayed[k]) for k in LABELS]


def panel_cases(elf, pe, qt):
    cases = [
        ("refresh", False, ("", "", "", ""), (), (), [0x123, 0x456, 0x789, 0xabc]),
        ("empty", True, ("", "", "", ""), (), (), [0x123, 0x456, 0x789, 0xabc]),
        ("before_other_device", True, ("121", "242", "363", "484"), (), (), [121, 242, 363, 484]),
        ("vcore_only", True, ("17", "", "", ""), (), (), [17, 0x456, 0x789, 0xabc]),
        ("fivra_only", True, ("", "18", "", ""), (), (), [0x123, 18, 0x789, 0xabc]),
        ("ceiling", True, ("3071", "3072", "", ""), (), (), [3071, 3071, 0x789, 0xabc]),
        ("overflow_and_last_uint", True, ("4294967296", "4294967295", "", ""), (), (), [0, 3071, 0x789, 0xabc]),
        ("bad_nonempty", True, ("1.5", "-1", "", ""), (), (), [0, 0, 0x789, 0xabc]),
        ("qt_spaces", True, ("\t+024\r", " ", "", ""), (), (), [24, 0, 0x789, 0xabc]),
        ("reject_vcore", True, ("12", "13", "", ""), (), (0,), [0x123, 13, 0x789, 0xabc]),
        ("reject_fivra", True, ("12", "13", "", ""), (), (1,), [12, 0x456, 0x789, 0xabc]),
        ("reject_both", True, ("12", "13", "", ""), (), (0, 1), [0x123, 0x456, 0x789, 0xabc]),
        ("write_old_page", True, ("55", "", "", ""), (0,), (), [0x123, 55, 0x789, 0xabc]),
        ("alias_after_refused_select", True, ("55", "66", "", ""), (1,), (), [66, 0x456, 0x789, 0xabc]),
        ("refused_read_select", False, ("", "", "", ""), (0,), (), [0x456, 0x456, 0x789, 0xabc]),
        ("independent_devices", True, ("55", "", "66", ""), (0, 1), (), [0x123, 55, 66, 0xabc]),
    ]
    rows = []
    for name, apply, entries, reject_select, reject_word, expected in cases:
        edits = dict(zip((*BE_EDITS, *BC_EDITS), entries))
        observed = {}
        for build in ("elf", "windows"):
            devices = Devices(reject_select, reject_word)
            labels = (ElfPanel(elf, qt, edits, devices).results(apply) if build == "elf" else
                      windows_panel(pe, qt, edits, devices, apply))
            require(labels == expected, f"{name} {build}: {labels} != {expected}")
            reads = [e for e in devices.events if e[0] == "read"]
            require([e[1] for e in reads] == [0xbe, 0xbe, 0xbc, 0xbc], "refresh controller order")
            expected_writes = [d for d, text in zip((0xbe, 0xbe, 0xbc, 0xbc), entries) if apply and text]
            require([e[1] for e in devices.events if e[0] == "write"] == expected_writes, "Apply controller order")
            steps = [e[0] for e in devices.events]
            require(steps == ["ec", "select", "write", "ec"] * len(expected_writes)
                    + (["information"] if apply else []) + ["ec", "select", "read", "ec"] * 4, "callback order")
            if apply:
                require(["information", "Write", "Applied!"] in devices.events, "Apply notification")
            observed[build] = devices.events
        require(observed["elf"] == observed["windows"], "PE and ELF normal board transaction order")
        rows.append({"case": name, "apply": apply, "edits": list(entries),
                     "reject_select_indices": list(reject_select), "reject_word_indices": list(reject_word),
                     "labels_26_27_46_47": expected,
                     "writes_in_order": [e[1:] for e in observed["elf"] if e[0] == "write"],
                     "same_transaction_trace_sha256": hashlib.sha256(json.dumps(observed["elf"],
                         separators=(",", ":")).encode()).hexdigest()})
    return rows


class EcPorts:
    """An EC byte protocol at 0x66/0x62, with three independent RAM banks."""
    def __init__(self, status, switch_after, missing_high_bank, address=0xbe, backing_word=0x1234):
        self.status = iter(status)
        self.switch_after = switch_after
        self.missing_high_bank = missing_high_bank
        self.bank = 9
        self.address = address
        self.ram = {0: {4: backing_word & 255, 5: backing_word >> 8}, 7: {4: 0x78, 5: 0xab}, 9: {}}
        self.phase = self.register = None
        self.operations = []
        self.polls = []
        self.submissions = 0
        self.bank_writes = 0
        self.waits = 0
        self.incomplete = False

    def out(self, port, value):
        if port == 0x66:
            require(value in (0x80, 0x81), "unexpected EC command")
            self.phase = "read_offset" if value == 0x80 else "write_offset"
        elif port == 0x62 and self.phase in ("read_offset", "write_offset"):
            self.register = value
            self.phase = "read_data" if self.phase == "read_offset" else "write_data"
        else:
            require(port == 0x62 and self.phase == "write_data", "unmatched port write")
            if self.register == 0xff:
                self.bank = value
                self.bank_writes += 1
            else:
                self.ram[self.bank][self.register] = value
                if self.register == 0 and value == 9:
                    require((self.ram[self.bank][2], self.ram[self.bank][3]) == (self.address, 0x46),
                            "simulated word submission target")
                    self.submissions += 1
            self.phase = None

    def read(self, cpu, port):
        if port == 0x66:
            return 1  # IBF clear, OBF ready; transport status is the independent register 1
        require(port == 0x62 and self.phase == "read_data", "unmatched port read")
        self.phase = None
        if self.register == 1:
            value = next(self.status)
            self.polls.append(value)
            if self.switch_after == "ready" and value & 0x80:
                self.bank = 7
            return value
        require(self.register in (4, 5), "unexpected EC payload register")
        self.operations.append([self.bank, self.register])
        if self.register == 5 and self.missing_high_bank == self.bank:
            self.incomplete = True
            cpu.emu_stop()
            return 0  # emulation ends inside this input, before the word is assembled
        value = self.ram[self.bank][self.register]
        if self.register == 4 and self.switch_after == "low":
            self.bank = 7
        return value


def word_at_ports(image, windows, status, switch_after, missing_high_bank, address=0xbe, backing_word=0x1234):
    m = Replay()
    cpu = m.cpu
    ports = EcPorts(status, switch_after, missing_high_bank, address, backing_word)
    if windows:
        for key in ("Rd_ECSMB_Word", "unbanked_write", "unbanked_read", "comby::get_16bit"):
            a, size = PE_SPANS[key]
            m.put(a, image.read(a, size))
        m.put(0x144520ab8, image.read(0x144520ab8, 8))
        m.put(0x140e52030, b"\xc3")
        def port_call(uc, pc, *_):
            port = uc.reg_read(x86.UC_X86_REG_CX)
            if pc == 0x140068e20:
                ports.out(port, uc.reg_read(x86.UC_X86_REG_DL))
            elif pc == 0x1400689c0:
                value = ports.read(uc, port)
                uc.mem_write(uc.reg_read(x86.UC_X86_REG_RDX), bytes([value]))
                uc.reg_write(x86.UC_X86_REG_EAX, 1)
            else:
                uc.reg_write(x86.UC_X86_REG_EAX, ports.read(uc, port))
        for a in (0x140068e20, 0x1400689c0, 0x140068920):
            m.hook(a, port_call)
        delay, arg = 0x140506d20, x86.UC_X86_REG_ECX
        entry = PE_SPANS["Rd_ECSMB_Word"][0]
        cpu.reg_write(x86.UC_X86_REG_RCX, address)
        cpu.reg_write(x86.UC_X86_REG_RDX, 0x46)
    else:
        for key in ("Rd_ECSMB_Word", "comby::get_16bit", "read_ec_ram", "write_ec_ram",
                    "banked_read", "banked_write", "wait_input_clear"):
            a, size = ELF_SPANS[key]
            m.put(a, image.read(a, size))
        def port_in(uc, port, width, _):
            require(width == 1, "ELF EC input width")
            return ports.read(uc, port)

        def port_out(uc, port, width, value, _):
            require(width == 1, "ELF EC output width")
            ports.out(port, value)
        cpu.hook_add(UC_HOOK_INSN, port_in, None, 1, 0, x86.UC_X86_INS_IN)
        cpu.hook_add(UC_HOOK_INSN, port_out, None, 1, 0, x86.UC_X86_INS_OUT)
        delay, arg = 0x14c0a0, x86.UC_X86_REG_EDI
        entry = ELF_SPANS["Rd_ECSMB_Word"][0]
        cpu.reg_write(x86.UC_X86_REG_RDI, address)
        cpu.reg_write(x86.UC_X86_REG_RSI, 0x46)
    def wait(uc, pc, *_):
        require(uc.reg_read(arg) == 100, "poll delay argument")
        ports.waits += 1
    m.hook(delay, wait)
    cpu.reg_write(x86.UC_X86_REG_RSP, common["STACK"] + 0xfc8)
    cpu.mem_write(common["STACK"] + 0xfc8, u64(common["STOP"]))
    cpu.emu_start(entry, common["STOP"], count=150000)
    returned = cpu.reg_read(x86.UC_X86_REG_RIP) == common["STOP"]
    require(returned != ports.incomplete and ports.polls == status, "unexpected observation boundary")
    return {"word": cpu.reg_read(x86.UC_X86_REG_AX) if returned else None,
            "payload_banks_and_registers": ports.operations, "selected_bank_writes": ports.bank_writes,
            "submissions": ports.submissions, "polls": len(ports.polls), "delays": ports.waits}


def port_cases(elf, pe):
    rows = []
    for case, status, submissions in (("first", [0x80], 1), ("ready_on_50", [0]*49 + [0x80], 1),
                                      ("ready_on_51", [0]*50 + [0x80, 0x80], 2),
                                      ("ready_on_52", [0]*51 + [0x80], 1), ("exhausted", [0]*52, 1)):
        for switch in (None, "low", "ready"):
            if switch == "ready" and (submissions != 1 or not any(status)):
                continue
            for missing in ((None, 0, 7) if case == "first" else (None,)):
                row = {"case": case, "synthetic_bank_7_switch_after": switch, "missing_high_bank": missing}
                for build, image in (("elf", elf), ("windows", pe)):
                    windows = build == "windows"
                    result = word_at_ports(image, windows, status, switch, missing)
                    low_bank = 7 if windows and switch == "ready" else 0
                    # legacy_quirk w790_pe_ocp_read_reuses_ec_bank: PE never reselects between payload bytes.
                    high_bank = 7 if windows and switch else 0
                    expected_word = ((0xab if high_bank else 0x12) << 8) | (0x78 if low_bank else 0x34)
                    expected_word = None if missing == high_bank else expected_word
                    require(result["word"] == expected_word, f"{case} {switch} {build}: {result}")
                    require(result["payload_banks_and_registers"] == [[low_bank, 4], [high_bank, 5]], "payload source")
                    require(result["selected_bank_writes"] == (1 if windows else submissions*3 + len(status) + 2),
                            "physical bank selections")
                    require(result["submissions"] == submissions and result["delays"] == min(51, status.count(0)),
                            "word poll/reissue order")
                    row[build] = result
                rows.append(row)
    return rows


def published_port_cases(elf, pe, qt):
    rows = []
    for switch, expected in ((None, 0x234), ("low", 0xb34), ("ready", 0xb78)):
        row = {"synthetic_bank_7_switch_after": switch}
        for build, image in (("elf", elf), ("windows", pe)):
            windows = build == "windows"
            def read_vcore():
                return word_at_ports(image, windows, [0x80], switch, None)["word"]
            devices = Devices((), (), vcore_reader=read_vcore)
            labels = (windows_panel(pe, qt, {}, devices, False) if windows else
                      ElfPanel(elf, qt, {}, devices).results(False))
            require(labels == [expected if windows else 0x234, 0x456, 0x789, 0xabc],
                    "physical EC high byte did not reach the original Qt label")
            row[build] = {"raw_word": devices.words[0xbe][0], "labels_26_27_46_47": labels}
        rows.append(row)
    return rows


def instruction_windows(image, base, captures):
    rows = []
    for addr, data, purpose in captures:
        require(image.read(addr, len(bytes.fromhex(data))).hex() == data, purpose)
        rows.append({"rva": hex(addr - base), "bytes": data, "meaning": purpose})
    return rows


def sites(image, base, expected):
    rows = []
    for addr, target in expected:
        code = image.read(addr, 5)
        require(code[0] == 0xe8 and addr + 5 + struct.unpack_from("<i", code, 1)[0] == target, "caller mismatch")
        rows.append({"rva": hex(addr - base), "target_rva": hex(target - base), "bytes": code.hex()})
    return rows


def widgets(elf):
    rows = []
    for addr, off, name in ((0xa29236, 0xc8, "label_26"), (0xa292c1, 0xd0, "label_27"),
                            (0xa29a25, 0x138, "lineEdit_14"), (0xa29aae, 0x140, "lineEdit_15")):
        code = elf.read(addr - 12, 19)
        require(code[:7] == b"\x4c\x89\xbb" + struct.pack("<I", off) and code[12:15] == b"\x48\x8d\x35",
                "UI constructor offset")
        target = addr + 7 + struct.unpack_from("<i", code, 15)[0]
        require(elf.read(target, len(name)+1) == name.encode("ascii") + b"\0", "UI constructor name")
        rows.append({"rva": hex(addr - 12), "bytes": code.hex(), "name": name, "ui_offset": hex(off)})
    return rows


def investigate(elf_path, win_path):
    elf = Image(elf_path, common["ELF_SHA"])
    pe = Image(win_path, common["PE_SHA"])
    require(elf.read(0x1626140, 8) == pe.read(0x140ff2d40, 8) == struct.pack("<d", 3071), "OCP ceiling")
    qt = OriginalQt(elf_path)
    cases = panel_cases(elf, pe, qt)
    ports = port_cases(elf, pe)
    end_to_end = published_port_cases(elf, pe, qt)
    return {
        "platform": "W790", "track": "A", "hardware_accessed": False,
        "originals": {"elf": {"module": "octool-linux/octool", "base": "0x0", "sha256": common["ELF_SHA"],
                              "functions": r4["describe"](elf, ELF_SPANS)},
                      "windows": {"module": "Tool.exe", "base": hex(PE_BASE), "sha256": common["PE_SHA"],
                                  "functions": r4["describe"](pe, PE_SPANS, PE_BASE)}},
        "bindings": {"elf": sites(elf, 0, ((0xa2c4b0, READ[0]), (0xa2c4bd, READ[1]),
                                           (0xa2dc34, WRITE[0]), (0xa2dcca, WRITE[1]))),
                     "windows": sites(pe, PE_BASE, ((0x140d5ba99, 0x140439350), (0x140d5baa5, 0x140439810),
                                                    (0x140d5b012, 0x140448f30), (0x140d5b081, 0x1404494c0))),
                     "widgets": widgets(elf)},
        "instruction_windows": {
            "elf": instruction_windows(elf, 0, (
                (0xa7d986, "ba62000000b8ff000000ee", "banked register read emits index ff"),
                (0xa7d996, "4c89c0ba62000000ee", "banked register read emits the requested bank"),
                (0x3a42f0, "31d2be04000000", "low-byte access passes bank zero"),
                (0x3a42ff, "31d2be05000000", "high-byte access passes bank zero"),
                (0x3b760d, "25ff0f0000", "VCore read masks the result to 12 bits"),
                (0x3b7660, "25ff0f0000", "FIVRA read masks the result to 12 bits"))),
            "windows": instruction_windows(pe, PE_BASE, (
                (0x14028df58, "b2ff", "select bank using EC register ff at entry"),
                (0x14028df6a, "4533c0e82ea62400", "write register ff with zero"),
                (0x14028dfe4, "b204488d4dc0e8015f2400", "read register four using the current bank"),
                (0x14028dfef, "b205488d4dc00fb6d8e8f35e2400", "read register five using the current bank"),
                (0x140d5bcc3, "488b98c8000000", "VCore Qt label at UI+c8"),
                (0x140d5bcf9, "488b98d0000000", "FIVRA Qt label at UI+d0")))},
        "legacy_quirk": {
            "w790_pe_ocp_read_reuses_ec_bank": "PE selects EC bank 0 once for a whole word request. ELF selects bank 0 at each register access. A simulated bank change after byte 4 produces a mixed PE word.",
            "applied_after_discard": "The existing Apply diagnostic is emitted after either or both 0xbe writes are discarded.",
            "word_ready_on_poll_51_reissues": "Both builds reissue a word read if the first ready sample is number 51.",
            "word_timeout_uses_return_registers": "After 52 busy samples both builds go on to read register 4 then 5."},
        "source_boundaries": [
            "The complete ELF and PE W790 Apply and refresh functions run against separate 0xbe and 0xbc devices. Other unrelated clock, rail and load-line reads are stubs.",
            "QString::toUInt(nullptr, 10) uses the original ELF Qt code on both ABIs. PE import arguments and native PE control flow are checked independently.",
            "The separate port replay executes both native word accessors and low-level EC routines. Only port responses, Windows driver API boundaries, delay and the PE stack guard notification are simulated.",
            "An intervening bank switch or unavailable high byte is injected externally for comparison. A missing byte terminates observation inside the read. The original function has not returned a word."],
        "panel_cases": cases, "port_cases": ports, "port_to_display_cases": end_to_end,
        "case_count": 2 * (len(cases) + len(ports) + len(end_to_end)),
        "counts": {"elf_panel": len(cases), "pe_panel": len(cases), "elf_port": len(ports), "pe_port": len(ports),
                   "elf_port_to_panel": len(end_to_end), "pe_port_to_panel": len(end_to_end)},
        "r6": "Trace the adjacent 0xbe VCore/FIVRA load-line writes through short 0xf2 blocks and determine which later OCP edits survive each abort."}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("elf", "windows", "output", "check"):
        parser.add_argument("--" + name, required=name in ("elf", "windows"), type=Path)
    args = parser.parse_args()
    report = investigate(args.elf, args.windows)
    if args.check:
        require(report == json.loads(args.check.read_bytes()), "archived W790 R5 report differs")
    data = json.dumps(report, indent=2, ensure_ascii=False) + "\n"
    if args.output:
        with args.output.open("w", encoding="utf-8", newline="\n") as out:
            out.write(data)
    else:
        print(data, end="")


if __name__ == "__main__":
    main()

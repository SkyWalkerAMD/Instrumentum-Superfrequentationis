#!/usr/bin/env python3
"""Replay the original W890 VCore panel with synthetic Qt and VRM objects."""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import struct

from capstone import Cs, CS_ARCH_X86, CS_MODE_64
from capstone.x86_const import X86_OP_IMM
from unicorn.x86_const import UC_X86_REG_XMM0, UC_X86_REG_XMM1


spec = importlib.util.spec_from_file_location(
    "dispatch", Path(__file__).with_name("emulate-legacy-dispatch.py"))
base = importlib.util.module_from_spec(spec)
spec.loader.exec_module(base)
qt_spec = importlib.util.spec_from_file_location(
    "qt_number", Path(__file__).with_name("replay-board-qt-number.py"))
qt_module = importlib.util.module_from_spec(qt_spec)
qt_spec.loader.exec_module(qt_module)

SPANS = {
    "panel_constructor": (0xa48bf0, 0xa4a5c1),
    "parent_constructor": (0x3becb0, 0x3bf5ce),
    "parent_reader": (0x3d2200, 0x3d22d0),
    "controller_reader": (0x3d1a10, 0x3d21ff),
    "refresh": (0xa479d0, 0xa47bb7),
    "range_errors": (0xa489db, 0xa48a2f),
}
TEXT_FIELDS = {0x298: "VMin", 0x2b0: "VMax", 0x2c8: "Gamer LL Override MOhms"}
SELECTORS = {0x2e0: "IOut Scale", 0x2f8: "Temp Scale",
             0x310: "DVID Slew Up", 0x328: "DVID Slew Down"}
STOP_AFTER = {0xa4a5c1: "first-target-ready", 0xa47bb7: "first-target-refreshed"}
QT_NOOP = {0xd44660, 0xd33800, 0x10af1b0, 0x10af1e0, 0x4e6070, 0x153c6e0}
INIT_SPANS = {"parent_constructor": SPANS["parent_constructor"],
              "controller_constructor": (0x3b3dc0, 0x3b41c4),
              "set_address": (0x3acc40, 0x3acc49),
              "stopec": (0x3acd20, 0x3acd65), "startec": (0x3acd70, 0x3acdb8)}


def binding_evidence(read):
    def literal(pc):
        instruction = read(pc, 7)
        if instruction[1] != 0x8d or instruction[2] & 0xc7 != 5:
            raise ValueError("Expected a RIP-relative LEA for a UI string")
        address = pc + 7 + struct.unpack_from("<i", instruction, 3)[0]
        return read(address, 48).split(b"\0", 1)[0].decode("ascii")

    label_pcs = [0xa4029b, 0xa402ea, 0xa40c22, 0xa40c78, 0xa40cce, 0xa40d24, 0xa4047a]
    widget_pcs = [0xa43cc6, 0xa43e00, 0xa43f3a, 0xa44074, 0xa441ae, 0xa442e8, 0xa44422]
    heading = literal(0xa40585)
    if heading != "VCore_1.8V_In":
        raise ValueError("Panel heading changed")
    controls = []
    for offset, label_pc, widget_pc in zip([*TEXT_FIELDS, *SELECTORS], label_pcs, widget_pcs):
        label = literal(label_pc)
        if label != {**TEXT_FIELDS, **SELECTORS}[offset]:
            raise ValueError("Unexpected label for a VCore control")
        controls.append({"offset": hex(offset), "label": label, "label_literal_at": hex(label_pc),
                         "object_name": literal(widget_pc), "object_name_at": hex(widget_pc)})
    def rect(first, last):
        return [*struct.unpack("<ii", read(first + 2, 8)),
                *struct.unpack("<ii", read(last + 2, 8))]
    return {"heading": heading, "heading_literal_at": "0xa40585", "heading_member": "0xd8",
            "heading_rect": rect(0xa4251f, 0xa4252e), "layout_member": "0x278",
            "layout_rect": rect(0xa43b58, 0xa43b67), "controls": controls,
            "refresh_calls": {"setCurrentIndex": ["0xa47a7d", "0xa47a90", "0xa47aa3", "0xa47ab5"],
                              "setText": ["0xa47ae3", "0xa47b32", "0xa47b89"]}}


def elf_reader(path):
    data = path.read_bytes()
    if hashlib.sha256(data).hexdigest() != base.SOURCE_SHA:
        raise ValueError("The supplied ELF does not match the original Linux OCTool")
    phoff = struct.unpack_from("<Q", data, 32)[0]
    entry_size, count = struct.unpack_from("<HH", data, 54)
    loads = []
    for index in range(count):
        kind, _, offset, address, _, size, _, _ = struct.unpack_from(
            "<II6Q", data, phoff + index * entry_size)
        if kind == 1:
            loads.append((address, offset, size))

    def read(address, size):
        for start, offset, length in loads:
            delta = address - start
            if 0 <= delta and delta + size <= length:
                return data[offset + delta:offset + delta + size]
        raise ValueError(f"Unmapped ELF range at {address:#x}")

    return read


def instruction_fixture(read, spans=SPANS):
    decoder = Cs(CS_ARCH_X86, CS_MODE_64)
    decoder.detail = True
    functions = []
    for name, (start, end) in spans.items():
        code = read(start, end - start)
        calls = []
        for ins in decoder.disasm(code, start):
            if ins.mnemonic == "call" and ins.operands[0].type == X86_OP_IMM:
                target = ins.operands[0].imm
                calls.append({"target": target, "symbols": [hex(target)]})
        functions.append({"symbol": name, "address": start, "size": len(code),
                          "code_hex": code.hex(), "code_sha256": hashlib.sha256(code).hexdigest(),
                          "calls": calls})
    return {"functions": functions, "objects": {}, "literals": []}


def rea_view(read):
    """Keep original ELF addresses and bytes for REA's Windows PE provider."""
    image_base = 0x10000
    sections = [(b".parent", 0x3be000, 0x2000), (b".reader", 0x3d1000, 0x2000),
                (b".panel", 0xa47000, 0x4000), (b".qlocale", 0x140e000, 0x2000),
                (b".qnumber", 0x1431000, 0x1000)]
    view = bytearray(0x400)
    view[:2] = b"MZ"
    struct.pack_into("<I", view, 0x3c, 0x80)
    view[0x80:0x84] = b"PE\x00\x00"
    struct.pack_into("<HHIIIHH", view, 0x84, 0x8664, len(sections), 0, 0, 0, 0xf0, 0x2022)
    optional = 0x98
    struct.pack_into("<H", view, optional, 0x20b)
    struct.pack_into("<I", view, optional + 4, sum(size for _, _, size in sections))
    # No entry point, imports or device runtime are included in the static view.
    struct.pack_into("<I", view, optional + 20, sections[0][1] - image_base)
    struct.pack_into("<QII", view, optional + 24, image_base, 0x1000, 0x200)
    struct.pack_into("<HH", view, optional + 40, 6, 0)
    last = sections[-1]
    struct.pack_into("<II", view, optional + 56, last[1] + last[2] - image_base, 0x400)
    struct.pack_into("<H", view, optional + 68, 3)
    struct.pack_into("<I", view, optional + 108, 16)
    for index, (name, start, size) in enumerate(sections):
        struct.pack_into("<8sIIIIIIHHI", view, optional + 0xf0 + 40 * index, name, size,
                         start - image_base, size, len(view), 0, 0, 0, 0, 0x60000020)
        view.extend(read(start, size))
    return view


def signed32(value):
    return struct.unpack("<i", struct.pack("<I", value & 0xffffffff))[0]


class ControllerInit(base.Machine):
    def __init__(self, fixture, read, reply):
        super().__init__(fixture, {})
        self.reply = reply
        self.bus_calls = []
        for address, size in ((0x1623b08, 60), (0x1620a48, 8), (0x1620910, 8)):
            self.map(address, size)
            self.uc.mem_write(address, read(address, size))

    def prepare(self, symbol):
        if symbol == "parent_constructor":
            self.reg("rsi", 0x78c)

    def external(self, name):
        address = int(name, 16)
        if address == 0x14c6b0:
            self.ret(self.alloc(self.reg("rdi")))
        elif address == 0x3a4770:
            self.bus_calls.append(["write-byte", self.reg("rdi"), self.reg("rsi"), self.reg("rdx")])
            self.ret()
        elif address == 0x3a4180:
            self.bus_calls.append(["read-byte", self.reg("rdi"), self.reg("rsi")])
            self.ret(self.reply)
        elif address == 0x4b2950:
            self.bus_calls.append(["EC::Wr_ECRAM", self.reg("rsi"), self.reg("rdx"), self.reg("rcx")])
            self.ret()
        else:
            raise ValueError(f"Unexpected constructor boundary {name}")


def replay_controller_init(binary):
    read = elf_reader(binary)
    fixture = instruction_fixture(read, INIT_SPANS)
    occurrences = [0] * 32
    vtable = 0x1c0e328
    examples = []
    for reply in range(256):
        machine = ControllerInit(fixture, read, reply)
        if machine.run("parent_constructor")["outcome"] != "returned":
            raise ValueError("VRM parent constructor did not return")
        parent = machine.output
        controller = machine.u64(parent + 8)
        observed = struct.unpack("<i", machine.uc.mem_read(controller + 0x1d4, 4))[0]
        final_address = bytes(machine.uc.mem_read(controller + 8, 1))[0]
        if (machine.u64(controller) != vtable + 16 or final_address != 0xa0 or
                bytes(machine.uc.mem_read(parent + 4, 4)) != struct.pack("<I", 0x781) or
                observed != (reply & 31) - 32 or
                machine.bus_calls != [["write-byte", 0x80, 0, 0], ["read-byte", 0x80, 0x20]]):
            raise ValueError(f"Controller construction changed for reply {reply:#x}")
        occurrences[observed + 32] += 1
        if reply in (0, 0x0f, 0x10, 0x15, 0x19, 0x1f, 0x20, 0x99, 0xff):
            examples.append({"reply": hex(reply), "exponent": observed})
    virtuals = []
    for slot, symbol, value in ((0xa0, "stopec", 0), (0x260, "startec", 2)):
        entry = struct.unpack("<Q", read(vtable + 16 + slot, 8))[0]
        machine = ControllerInit(fixture, read, 0)
        if (entry != INIT_SPANS[symbol][0] or machine.run(symbol)["outcome"] != "returned" or
                machine.bus_calls != [["EC::Wr_ECRAM", 0, 4, value]]):
            raise ValueError("Unexpected VRM virtual EC boundary")
        virtuals.append({"slot": hex(slot), "entry": hex(entry), "symbol": "vrm192c::" + symbol,
                         "calls": machine.bus_calls})
    return {"module": "octool (original Linux x86-64 ELF)", "sha256": base.SOURCE_SHA,
            "parent_selector": "0x78c", "constructor": "0x3b3dc0",
            "setup_calls": [["Wr_ECSMB_Byte", 0x80, 0, 0], ["Rd_ECSMB_Byte", 0x80, 0x20]],
            "exponent_instructions": ["0x3b41a6 call Rd_ECSMB_Byte", "0x3b41ab or eax, 0xffffffe0",
                                      "0x3b41ae mov dword ptr [rbx+0x1d4], eax"],
            "setaddress": "0x3acc40", "address_after_parent_constructor": "0xa0",
            "end_class_id": "0x781", "reply_byte_count": sum(occurrences),
            "exponent_range": [-32, -1], "reply_counts_in_exponent_order": occurrences,
            "examples": examples, "refresh_virtual_calls": virtuals,
            "scope": "Original constructors, address setter and two virtual wrappers. All EC memory and "
                     "SMBus helpers were intercepted. No physical chip, unit or bus transaction was observed."}


class Panel(base.Machine):
    def __init__(self, fixture, read, qt_number, values=(), bus=None):
        super().__init__(fixture, {})
        self.read = read
        self.qt_number = qt_number
        self.values = values
        self.bus = bus
        self.transfers = []
        self.vector_readback = []
        self.block_selector = None
        self.ui = self.alloc(0x4d0)
        self.widgets = {}
        for offset in range(0, 0x4d0, 8):
            widget = self.alloc(8)
            self.put64(self.ui + offset, widget)
            self.widgets[widget] = offset
        self.options = {}
        self.fields = {}
        self.strings = {}
        self.vrm_calls = []
        self.range_error = None
        # Original constructor jump table and the two FP constants it uses for
        # the slew-rate selectors. String helpers read only verified ELF data.
        for address, size in ((0x1623b08, 60), (0x16236e8, 8), (0x16208e8, 8)):
            self.map(address, size)
            self.uc.mem_write(address, read(address, size))
        if bus is not None:
            for address, size in ((0x15cd108, 16), (0x1622430, 4), (0x1620a60, 8), (0x1620a98, 8)):
                self.map(address, size)
                self.uc.mem_write(address, read(address, size))
            # Virtual methods before and after the original I/O sequence.
            for offset in (0xa0, 0x260):
                self.symbols[base.STOP + offset] = [hex(base.STOP + offset)]
        for address in STOP_AFTER:
            self.map(address, 1)

    def prepare(self, symbol):
        if symbol == "refresh":
            self.put64(self.output + 0x50, self.ui)
            parent = self.alloc(16)
            self.put64(self.output + 0x30, parent)
            self.put32(parent + 4, 0x781)
            controller = self.alloc(0x210)
            self.put64(parent + 8, controller)
            if self.bus is not None:
                table = self.alloc(0x268)
                self.put64(controller, table)
                for offset in (0xa0, 0x260):
                    self.put64(table + offset, base.STOP + offset)
                self.uc.mem_write(controller + 8, b"\xa0")
                self.put32(controller + 0x1d4, self.bus["exponent"])

    def hook(self, uc, pc, size, user):
        if pc in STOP_AFTER:
            self.stop(STOP_AFTER[pc])
        elif pc == 0x3d1a10 and self.bus is None:
            self.external(hex(pc))
        else:
            if pc == 0xa47a09 and self.bus is not None:
                data = self.vector_bytes(self.reg("rsp") + 0x40)
                self.vector_readback = [value for (value,) in struct.iter_unpack("<d", data)]
            super().hook(uc, pc, size, user)

    def string(self, text):
        descriptor = self.alloc(8)
        self.put32(descriptor, -1)
        self.strings[descriptor] = text
        return descriptor

    def vector_bytes(self, obj):
        first, end = self.u64(obj), self.u64(obj + 8)
        return bytes(self.uc.mem_read(first, end - first)) if first != end else b""

    def set_vector(self, obj, data):
        ptr = self.alloc(len(data))
        if data:
            self.uc.mem_write(ptr, data)
        self.uc.mem_write(obj, struct.pack("<3Q", ptr, ptr + len(data), ptr + len(data)))

    def floating(self, register):
        bits = self.uc.reg_read(register) & ((1 << 64) - 1)
        return struct.unpack("<d", struct.pack("<Q", bits))[0]

    def external(self, name):
        address = int(name, 16)
        dest, arg = self.reg("rdi"), self.reg("rsi")
        result = 0
        if address == 0x14c6b0:
            result = self.ui if dest == 0x4d0 else self.alloc(dest)
        elif address in QT_NOOP or address == 0xa41950:
            pass  # Qt constructors, destructors, setupUi and setWindowTitle
        elif address == 0x3b3dc0:
            self.vrm_calls.append(["vrm192c constructor"])
        elif address == 0x3acc40:
            self.vrm_calls.append(["vrm192c::vrm_setaddress", arg])
        elif address == 0x3d1a10:
            self.vrm_calls.append(["vrm192c::return_gamer_values"])
            self.set_vector(dest, struct.pack(f"<{len(self.values)}d", *self.values))
            result = dest
        elif address in (base.STOP + 0xa0, base.STOP + 0x260):
            self.transfers.append(["virtual", hex(address - base.STOP)])
        elif address == 0x3a4770:
            self.transfers.append(["write-byte", dest, arg, self.reg("rdx")])
        elif address == 0x3a4250:
            self.transfers.append(["read-word", dest, arg])
            result = self.bus["words"][arg]
        elif address == 0x3a4e80:
            data = self.vector_bytes(self.reg("rdx"))
            self.transfers.append(["write-block", dest, arg, self.reg("rcx"), data.hex()])
            self.block_selector = data
        elif address == 0x3a55f0:
            self.transfers.append(["read-block", arg, self.reg("rdx"), self.reg("rcx")])
            self.set_vector(dest, bytes.fromhex(self.bus["blocks"][self.block_selector.hex()]))
            result = dest
        elif address == 0x28c360:  # std::vector<double>::_M_realloc_insert
            if arg != self.u64(dest + 8):
                raise ValueError("Provider inserted away from the end of its vector")
            self.set_vector(dest, self.vector_bytes(dest) + bytes(self.uc.mem_read(self.reg("rdx"), 8)))
        elif address == 0x3ae590:  # std::vector<uint8_t>::_M_assign_aux
            self.set_vector(dest, bytes(self.uc.mem_read(arg, self.reg("rdx") - arg)))
        elif address == 0x14a2a0:
            pass  # disposable vector storage lives in the synthetic heap
        elif address == 0x14ccf0:  # pow@plt
            value = pow(self.floating(UC_X86_REG_XMM0), self.floating(UC_X86_REG_XMM1))
            self.uc.reg_write(UC_X86_REG_XMM0, struct.unpack("<Q", struct.pack("<d", value))[0])
        elif address == 0x142ec90:
            result = self.string(self.read(dest, arg).decode("ascii"))
        elif address == 0x142ee50:
            self.put64(dest, self.string(self.read(arg, self.reg("rdx")).decode("utf-8")))
        elif address == 0x142bc50:
            joined = self.strings[self.u64(dest)] + self.strings[self.u64(arg)]
            self.put64(dest, self.string(joined))
            result = dest
        elif address == 0x1431e90:
            if (arg, self.reg("rdx")) != (ord("g"), 6):
                raise ValueError("Unexpected QString::number(double) format")
            self.put64(dest, self.string(self.qt_number(self.floating(UC_X86_REG_XMM0))))
        elif address == 0x1431cd0:
            if self.reg("rdx") != 10:
                raise ValueError("Unexpected QString::number(int) radix")
            self.put64(dest, self.string(str(signed32(arg))))
        elif address == 0xdc6fb0:
            result = len(self.options.get(self.widgets[dest], []))
        elif address == 0xdcc570:
            options = self.options.setdefault(self.widgets[dest], [])
            if len(options) != arg:
                raise ValueError("Unexpected combo insertion position")
            options.append(self.strings[self.u64(self.reg("rcx"))])
        elif address == 0xdc8db0:
            self.fields[SELECTORS[self.widgets[dest]]] = signed32(arg)
        elif address == 0xddc840:
            self.fields[TEXT_FIELDS[self.widgets[dest]]] = self.strings[self.u64(arg)]
        elif address == 0x14a360:
            self.range_error = {"missing_index": arg, "vector_size": self.reg("rdx")}
            self.stop("vector-range-error")
            return
        else:
            raise ValueError(f"Unexpected call boundary {name}")
        self.ret(result)


def investigate(binary):
    read = elf_reader(binary)
    fixture = instruction_fixture(read)
    qt_number = qt_module.QtGeneralNumber(binary)
    init = Panel(fixture, read, qt_number)
    if init.run("panel_constructor", instruction_limit=65536)["outcome"] != "first-target-ready":
        raise ValueError("Panel constructor did not reach the expected first VRM target")
    parent = init.u64(init.output + 0x30)
    class_id = struct.unpack("<I", init.uc.mem_read(parent + 4, 4))[0]
    if class_id != 0x781 or init.vrm_calls != [["vrm192c constructor"], ["vrm192c::vrm_setaddress", 0xa0]]:
        raise ValueError("First VRM controller type or raw address changed")
    options = {name: init.options[offset] for offset, name in SELECTORS.items()}
    expected_options = [["100%", "75%", "50%", "25%"], ["100%", "50%"],
                        [f"{(i+1)*2.5:g}mV/uS" for i in range(16)],
                        ["Same as Up"] + [f"{i*0.25:g} of Up" for i in range(1, 16)]]
    if list(options.values()) != expected_options:
        raise ValueError("Unexpected original combo item labels or order")

    cases = []
    full = [
        ("valid", [11.9, -23.8, 1.25, 3.9, 1.5], [3, 1, 1, 0], ["11", "-23", "1.25"]),
        ("sparse-index", [12, 24, 1.23456789, 2, 165.9, 35], [2, 165, 5, 10], ["12", "24", "1.23457"]),
        ("negative", [1.9, -1.9, 0.125, -2.5, -1.9], [-2, -1, 15, 15], ["1", "-1", "0.125"]),
        ("int32-overflow", [2147483648, -2147483649, 0, 0, 2147483648],
         [0, -2147483648, 0, 0], ["-2147483648", "-2147483648", "0"]),
        ("qt-decimal-midpoint", [80, 120, 123456.5, 1, 0], [1, 0, 0, 0], ["80", "120", "123457"]),
    ]
    for label, values, requests, texts in full:
        machine = Panel(fixture, read, qt_number, values)
        outcome = machine.run("refresh")["outcome"]
        expected = dict(zip([*SELECTORS.values(), *TEXT_FIELDS.values()], requests + texts))
        if outcome != "first-target-refreshed" or machine.fields != expected:
            raise ValueError(f"Unexpected output in {label}: {machine.fields}")
        if machine.vrm_calls != [["vrm192c::return_gamer_values"]]:
            raise ValueError(f"Unexpected read boundary in {label}")
        cases.append({"name": label, "vector": values, "fields": machine.fields, "outcome": outcome})
    for length, missing in enumerate([0, 1, 3, 3, 4]):
        values = full[0][1][:length]
        machine = Panel(fixture, read, qt_number, values)
        outcome = machine.run("refresh")["outcome"]
        if (outcome != "vector-range-error" or machine.fields or
                machine.range_error != {"missing_index": missing, "vector_size": length}):
            raise ValueError(f"Unexpected range path for {length} values")
        cases.append({"name": f"truncated-{length}", "vector": values, "outcome": outcome,
                      "fields": machine.fields, **machine.range_error})
    raw_cases = []
    inputs = [
        ("nominal", 256, 1, 186, -7, None),
        ("clamped-LL-and-independent-slew", 0xffff, 165, 83, -7, None),
        ("long-block-fractional-vmin", 64, 16, 250, -11, None),
        ("short-LL-block", 256, 1, 186, -7, 0),
        ("short-iout-block", 256, 1, 186, -7, 1),
        ("short-temp-block", 256, 1, 186, -7, 2),
        ("short-slew-block", 256, 1, 186, -7, 3),
    ]
    for name, ll, temp, slew, exponent, short_index in inputs:
        values = [ll, 2, temp, slew]
        prefixes = [b"\xa5\x05", b"\xad\x01", b"\xc3\x19", b"\x59\x04"]
        selectors = ["00070000", "00010000", "00020000", "00050000"]
        blocks = {key: (prefix + struct.pack("<H", value)).hex()
                  for key, prefix, value in zip(selectors, prefixes, values)}
        if short_index is not None:
            key = selectors[short_index]
            blocks[key] = blocks[key][:-2]
        if name == "long-block-fractional-vmin":
            blocks = {key: data + "d5" for key, data in blocks.items()}
        bus = {"exponent": exponent, "words": {43: 64, 36: 128}, "blocks": blocks}
        machine = Panel(fixture, read, qt_number, bus=bus)
        outcome = machine.run("refresh")["outcome"]
        expected_transfers = [["virtual", "0xa0"], ["write-byte", 160, 0, 0],
                              ["read-word", 160, 43], ["read-word", 160, 36]]
        for selector in selectors[:short_index + 1 if short_index is not None else 4]:
            expected_transfers.extend([["write-block", 160, 205, 4, selector], ["read-block", 160, 205, 4]])
        if short_index is not None:
            if (outcome != "vector-range-error" or machine.fields or machine.vector_readback or
                    machine.range_error != {"missing_index": 3, "vector_size": 3}):
                raise ValueError(f"Unexpected response to a three-byte block in {name}")
        else:
            ll_value, vmin, vmax = {
                "nominal": (5.0, 500.0, 1000.0),
                "clamped-LL-and-independent-slew": (19.98, 500.0, 1000.0),
                "long-block-fractional-vmin": (1.25, 31.25, 62.5)}[name]
            expected_transfers.extend([["write-block", 160, 205, 4, "00000000"], ["virtual", "0x260"]])
            if (outcome != "first-target-refreshed" or
                    machine.vector_readback != [vmin, vmax, ll_value, 2, temp, slew] or
                    machine.fields != {"IOut Scale": 2, "Temp Scale": temp, "DVID Slew Up": temp & 15,
                                       "DVID Slew Down": (temp >> 4) & 15,
                                       "VMin": str(int(vmin)), "VMax": str(int(vmax)),
                                       "Gamer LL Override MOhms": f"{ll_value:g}"}):
                raise ValueError(f"Unexpected EC block decoding or UI output in {name}")
        if machine.transfers != expected_transfers:
            raise ValueError(f"Unexpected synthetic transfer sequence in {name}")
        raw_cases.append({"name": name, "input": {"controller_exponent": bus["exponent"],
                          "words": {hex(key): value for key, value in bus["words"].items()}, "blocks": blocks},
                          "calls": machine.transfers, "returned_vector": machine.vector_readback,
                          "outcome": outcome, "fields": machine.fields, "range_error": machine.range_error})
    return {"module": "octool (original Linux x86-64 ELF)", "sha256": base.SOURCE_SHA,
            "rea_static_view_sha256": hashlib.sha256(rea_view(read)).hexdigest(),
            "source_functions": {row["symbol"]: {"start": hex(row["address"]), "size": row["size"],
                                                  "span_sha256": row["code_sha256"]}
                                 for row in fixture["functions"]},
            "target": {"panel_member": "0x30", "constructor_selector": "0x78c",
                       "vrm_parent_class_id": hex(class_id), "calls": init.vrm_calls},
            "ui": binding_evidence(read),
            "scope": "Original first-target constructor, parent selection and refresh. Vector cases inject "
                     "the vrm192c return. EC cases execute the original vrm192c function with synthetic "
                     "word/block transfers and controller exponent. Original QString::number(double,'g',6) "
                     "runs in an isolated emulator. UI objects, integer formatting, Qt string assembly, "
                     "STL allocation, pow and the two boundary virtual calls are simulated. Combo values "
                     "are requested indices.",
            "qt_options": options, "cases": cases, "ec_cases": raw_cases}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", type=Path)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--controller-init", action="store_true", help="Replay setup for all 256 VOUT bytes")
    parser.add_argument("--rea-view", type=Path, help="Write an address-preserving static PE view")
    parser.add_argument("--check", type=Path, help="Compare replay output with a saved report")
    args = parser.parse_args()
    if args.rea_view:
        args.rea_view.write_bytes(rea_view(elf_reader(args.elf)))
    report = replay_controller_init(args.elf) if args.controller_init else investigate(args.elf)
    if args.check and report != json.loads(args.check.read_text(encoding="utf-8")):
        raise SystemExit("W890 replay differs from the saved report")
    output = json.dumps(report, ensure_ascii=False, indent=2) + "\n"
    if args.output:
        args.output.write_text(output, encoding="utf-8", newline="\n")
    else:
        print(output, end="")

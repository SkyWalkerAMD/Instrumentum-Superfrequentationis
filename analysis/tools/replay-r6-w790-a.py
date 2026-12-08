#!/usr/bin/env python3
"""Execute the four W790 standalone VRM Apply slots and their refresh on two memory-backed chips."""
import argparse
from functools import lru_cache
import hashlib
import json
import os
from pathlib import Path
import runpy
import struct

from capstone import Cs, CS_ARCH_X86, CS_MODE_64
from unicorn import Uc, UC_ARCH_X86, UC_HOOK_CODE, UC_MODE_64
from unicorn import x86_const as x86


TOOLS = Path(__file__).resolve().parent
COMMON = runpy.run_path(str(TOOLS / "replay-board-w790.py"))
TIMING = runpy.run_path(str(TOOLS / "replay-r5-trx50-a.py"))
PE_BASE = 0x140000000
STACK, PANEL, UI, WIDGETS, TLS, STOP, STUB = range(0x60000000, 0x60007000, 4096)
HEAP = 0x61000000
SLOTS = ((0xa37160, 0x45e, 0xd60db0, 0x2d6),
         (0xa375c0, 0x446, 0xd60520, 0x2c1),
         (0xa37a10, 0x466, 0xd60ad0, 0x2dc),
         (0xa37e80, 0x466, 0xd607f0, 0x2dc))
ROW_NAMES = ("VCore_1.8V_In", "FIVRA_1.8V_In", "FAON_1.0v_In", "EHV_1.8v_In")
EDITS = ("lineEdit_3", "lineEdit_6", "lineEdit_12", "lineEdit_9")
OFFSETS = (0x110, 0x58, 0x2b0, 0x1e8)
ELF_LL = ((0x3c5dc0, 0x12c), (0x3c6150, 0x134), (0x3c6020, 0x12c), (0x3c5c80, 0x134))
INIT_RAW = (17, 81, 178, 529)
IDS = (7, 1, 2, 5)
ELF_BOUNDARIES = {
    0x4b2950: "gate", 0x3a4770: "select", 0x3a4250: "read_word", 0x3a4900: "write_word",
    0x3a4e80: "send", 0x3a55f0: "receive", 0x14c6b0: "new", 0x14a2a0: "free",
    0x229830: "outer_append", 0x28c360: "double_append", 0x3ae590: "assign_bytes",
    0x14ccf0: "pow", 0x14a360: "bounds", 0xddc6d0: "text", 0x14318f0: "to_double",
    0x14317a0: "to_uint", 0xdc75c0: "get_index", 0xdc8db0: "set_index",
    0xe96ab0: "noop", 0xd2d610: "noop", 0xe93cd0: "noop", 0x142ec90: "ascii",
    0xe97a60: "info", 0xddc840: "set_edit", 0x1431cd0: "integer", 0x1431e90: "number",
}
PE_BOUNDARIES = {
    0x4d75e0: "gate", 0x28e4f0: "select", 0x28df20: "read_word", 0x28e9d0: "write_word",
    0x28e1d0: "send", 0x28d7c0: "receive", 0xe51c2c: "new", 0xe51c68: "free",
    0x047f50: "outer_append", 0x0485c0: "double_append", 0xe52ba0: "pow",
    0x05b520: "bounds", 0x05bc00: "bounds", 0xe52030: "noop",
}
PE_QT = {0xf89a98: "text", 0xf87a10: "noop", 0xf87678: "to_double", 0xf876f8: "to_uint",
         0xf89848: "get_index", 0xf89838: "set_index", 0xf89948: "noop", 0xf876f0: "size",
         0xf89998: "noop", 0xf879e0: "ascii", 0xf89938: "info", 0xf89940: "noop",
         0xf87718: "integer", 0xf875f0: "number", 0xf89a90: "set_edit"}
QUIRKS = ["w790_dialog_negative_loadline_wraps_to_u16", "w790_dialog_bc_rows_display_be",
          "w790_dialog_page0_dvid_uses_temp_word", "w790_dialog_unselected_scale_writes_ffff",
          "nonempty_invalid_edit_writes_zero", "applied_after_discard"]
MASK = (1 << 64) - 1


def check(actual, expected, meaning):
    if actual != expected:
        raise AssertionError((meaning, actual, expected))


def bits(value):
    return struct.unpack("<Q", struct.pack("<d", value))[0]


def dbl(value):
    return struct.unpack("<d", struct.pack("<Q", value & MASK))[0]


def digest(data):
    return hashlib.sha256(data).hexdigest()


class Dialog:
    """The original slot, register writers, page loops, bounds checks and UI setters execute in Unicorn."""

    def __init__(self, image, windows, decimal, integer, formatter):
        self.uc = Uc(UC_ARCH_X86, UC_MODE_64)
        self.base = PE_BASE if windows else 0
        self.win = windows
        self.decimal, self.integer, self.formatter = decimal, integer, formatter
        size = max(start + length for start, length, _ in image.segments) - self.base
        self.uc.mem_map(self.base, (size + 4095) & ~4095)
        for start, length, offset in image.segments:
            if length:
                self.uc.mem_write(start, image.data[offset:offset + length])
        self.uc.mem_map(STACK - 0x10000, 0x20000)
        self.uc.mem_map(HEAP, 0x40000)
        self.putreg("fs_base", TLS)
        self.put64(PANEL + 0x430, UI)
        for offset in range(0, 0x330, 8):
            self.put64(UI + offset, WIDGETS + offset)
        for offset, address in ((0x30, 0xbe), (0x230, 0xbc)):
            self.uc.mem_write(PANEL + offset + 4, bytes([address]))
        for addr, name in (PE_BOUNDARIES if windows else ELF_BOUNDARIES).items():
            self.bind(addr + self.base, name)
        if windows:
            for i, (iat, name) in enumerate(PE_QT.items()):
                stub = STUB + 16 * i
                self.put64(self.base + iat, stub)
                self.bind(stub, name)
        self.stop_at = (0xd61090 if windows else 0xa34860) + self.base
        self.uc.hook_add(UC_HOOK_CODE, self.refresh_entry, begin=self.stop_at, end=self.stop_at)

    def get(self, name):
        return self.uc.reg_read(getattr(x86, "UC_X86_REG_" + name.upper()))

    def putreg(self, name, value):
        self.uc.reg_write(getattr(x86, "UC_X86_REG_" + name.upper()), value)

    def u64(self, address):
        return struct.unpack("<Q", self.uc.mem_read(address, 8))[0]

    def put64(self, address, value):
        self.uc.mem_write(address, struct.pack("<Q", value))

    def alloc(self, size):
        address = self.next
        self.next += (size + 31) & ~15
        if self.next >= HEAP + 0x40000:
            raise ValueError("Replay exhausted its bounded scratch memory")
        self.uc.mem_write(address, bytes(max(1, size)))
        return address

    def string(self, text):
        p = self.alloc(32)
        self.uc.mem_write(p, struct.pack("<ii", -1, len(text.encode("utf-16-le")) // 2))
        self.strings[p] = text
        return p

    def bind(self, address, name):
        self.uc.mem_write(address, b"\xc3")
        self.uc.hook_add(UC_HOOK_CODE, self.external, name, begin=address, end=address)

    def refresh_entry(self, *_):
        self.refresh = True
        self.events.append(["refresh"])

    def vector(self, dest, data, reserve=0):
        p = self.alloc(max(len(data), reserve))
        if data:
            self.uc.mem_write(p, data)
        self.uc.mem_write(dest, struct.pack("<QQQ", p, p + len(data), p + max(len(data), reserve)))

    def external(self, uc, pc, _size, name):
        if self.win:
            a, b, c, d = (self.get(r) for r in ("rcx", "rdx", "r8", "r9"))
        else:
            a, b, c, d = (self.get(r) for r in ("rdi", "rsi", "rdx", "rcx"))
        if name == "new":
            self.putreg("rax", self.alloc(a))
        elif name == "count":
            self.putreg("eax", len(self.items[a - WIDGETS]))
        elif name == "insert":
            items = self.items[a - WIDGETS]
            check(b, len(items), "append at the end of the combo")
            items.append(self.strings[self.u64(d)])
        elif name == "utf8":
            self.put64(a, self.string(bytes(uc.mem_read(b, c)).decode("utf-8")))
            self.putreg("rax", a)
        elif name == "append_string":
            self.put64(a, self.string(self.strings[self.u64(a)] + self.strings[self.u64(b)]))
            self.putreg("rax", a)
        elif name in ("outer_append", "double_append"):
            width = 24 if name == "outer_append" else 8
            start, end = self.u64(a), self.u64(a + 8)
            check(b, end, "append at end of vector")
            old = bytes(uc.mem_read(start, end - start)) if start else b""
            self.vector(a, old + bytes(uc.mem_read(c, width)), 8 * width)
        elif name == "assign_bytes":
            self.vector(a, bytes(uc.mem_read(b, c - b)))
        elif name == "pow":
            self.putreg("xmm0", bits(dbl(self.get("xmm0")) ** dbl(self.get("xmm1"))))
        elif name == "gate":
            check((b & 255, c & 255), (0, 4), "EC gate register")
            self.gate = d & 255
            self.events.append(["gate", self.gate])
        elif name == "select":
            device, desired = a & 255, c & 255
            check((self.gate, b & 255), (0, 0), "page write boundary")
            take = self.nselect not in self.inputs["reject_select"]
            self.nselect += 1
            if take:
                self.pages[device] = desired
            self.events.append(["page", device, desired, take, self.pages[device]])
        elif name in ("read_word", "write_word"):
            dev, cmd = a & 255, b & 255
            page = self.pages[dev]
            check((self.gate, cmd in (0x2b, 0x24)), (0, True), "voltage word boundary")
            if name == "read_word":
                if self.nword == self.inputs["missing_word"]:
                    self.events.append(["waiting_word", dev, page, cmd])
                    self.outcome = "waiting-word"
                    uc.emu_stop()
                    return
                self.nword += 1
                self.putreg("eax", self.words[(dev, page, cmd)])
                self.events.append(["read_word", dev, page, cmd])
            else:
                accepted = self.nwrite not in self.inputs["reject_word"]
                self.nwrite += 1
                if accepted:
                    self.words[(dev, page, cmd)] = c & 0xffff
                self.events.append(["write_word", dev, page, cmd, c & 0xffff, accepted])
        elif name == "send":
            dev, cmd = a & 255, b & 255
            check((self.gate, cmd, d & 255), (0, 0xcd, 4), "send command")
            start = self.u64(c)
            check(self.u64(c + 8) - start, 4, "send length")
            op, field, lo, hi = uc.mem_read(start, 4)
            page = self.pages[dev]
            accepted = self.nsend not in self.inputs["reject_block"]
            self.nsend += 1
            self.events.append(["cd", dev, page, op, field, lo | hi << 8, accepted])
            if accepted:
                if op == 1:
                    self.registers[(dev, page, field)] = lo | hi << 8
                elif op == 0:
                    self.selector[dev] = field
                else:
                    raise AssertionError(("request bit", op))
        elif name == "receive":
            dev = b & 255
            check((self.gate, c & 255, d & 255), (0, 0xcd, 4), "read command")
            page, field = self.pages[dev], self.selector[dev]
            value = self.registers[(dev, page, field)]
            length = self.inputs["return_length"] if self.nreply == self.inputs["at_reply"] else 4
            self.nreply += 1
            data = bytes([0x55, 0xaa, value & 255, value >> 8, 0xed, 0xfe][:length])
            self.vector(a, data)
            self.putreg("rax", a)
            self.events.append(["reply", dev, page, field, data.hex()])
        elif name == "bounds":
            self.outcome = "short-block"
            uc.emu_stop()
        elif name == "text":
            dest, widget = (b, a) if self.win else (a, b)
            self.put64(dest, self.string(self.texts.get(widget - WIDGETS, "")))
            self.putreg("rax", dest)
        elif name in ("to_double", "to_uint"):
            check(b, 0, "null Qt conversion success flag")
            text = self.strings[self.u64(a)]
            if name == "to_double":
                self.putreg("xmm0", bits(self.decimal(text)))
            else:
                self.putreg("eax", self.integer(text))
        elif name == "get_index":
            self.putreg("eax", self.indices[a - WIDGETS] & 0xffffffff)
        elif name == "set_index":
            self.events.append(["set_index", a - WIDGETS, b & 0xffffffff])
        elif name == "size":
            self.putreg("rax", a)
        elif name == "ascii":
            self.putreg("rax", self.string(bytes(uc.mem_read(a, b)).decode("ascii")))
        elif name == "info":
            notice = [self.strings[self.u64(ptr)] for ptr in (b, c)]
            check(notice, ["Write", "Applied!"], "modal title/text")
            self.events.append(["notice", *notice])
            self.putreg("eax", 0x400)
        elif name in ("number", "integer"):
            if name == "number":
                value = dbl(self.get("xmm1" if self.win else "xmm0"))
                value = self.formatter(value)
            else:
                value = str(struct.unpack("<i", struct.pack("<I", b & 0xffffffff))[0])
            self.put64(a, self.string(value))
            self.putreg("rax", a)
        elif name == "set_edit":
            off = a - WIDGETS
            text = self.strings[self.u64(b)]
            self.events.append(["set_text", off, text])
            if off in OFFSETS:
                self.visible[OFFSETS.index(off)] = text
        elif name not in ("free", "noop"):
            raise AssertionError((hex(pc), name))

    def dropdowns(self):
        """Execute the original post-setup constructor, stopping just before its first refresh."""
        check(self.win, False, "ELF constructor")
        for pc, name in ((0xdc6fb0, "count"), (0xdcc570, "insert"), (0x142ee50, "utf8"),
                         (0x142bc50, "append_string"), (0xd33800, "noop"), (0x153c6e0, "noop"),
                         (0x10af1b0, "noop"), (0x10af1e0, "noop")):
            self.bind(pc, name)
        self.next, self.strings = HEAP, {}
        self.items = {off + j * 24: [] for off in OFFSETS for j in range(1, 5)}
        self.putreg("r14", PANEL)
        self.putreg("rsp", STACK - 0x108)
        self.uc.emu_start(0xa35475, 0xa3695a, count=100000)
        check(self.get("rip"), 0xa3695a, "constructor refresh site")
        return [[self.items[off + j * 24] for j in range(1, 5)] for off in OFFSETS]

    def run(self, inputs):
        row = inputs["row"]
        self.inputs = inputs
        self.next = HEAP
        self.pages = {0xbe: 1, 0xbc: 0}
        self.selector = {0xbe: 2, 0xbc: 2}
        self.gate = 2
        self.nselect = self.nsend = self.nreply = self.nword = self.nwrite = 0
        self.events, self.visible = [], ["old-" + n for n in EDITS]
        self.texts, self.indices, self.strings, self.registers, self.words = {}, {}, {}, {}, {}
        self.refresh, self.outcome = False, "returned"
        for i, off in enumerate((0x30, 0x230)):
            self.uc.mem_write(PANEL + off + 0x1d0, struct.pack("<i", inputs["exponents"][i]))
        for i, off in enumerate(OFFSETS):
            dev, page = (0xbe, 0xbc)[i // 2], i % 2
            for id_, val in zip(IDS, (INIT_RAW[i], i, i & 1, 0x12 + i), strict=True):
                self.registers[(dev, page, id_)] = val
            for key, val in inputs["initial_registers"].get(str(i), {}).items():
                self.registers[(dev, page, int(key))] = val
            for cmd in (0x2b, 0x24):
                self.words[(dev, page, cmd)] = inputs["initial_words"].get(str(i), {}).get(str(cmd), (31 + i) * cmd)
            for j, idx in enumerate(inputs["combos"]):
                self.indices[off + 24 * (j + 1)] = idx
        if row >= 0:
            self.texts = {OFFSETS[row]: inputs["loadline"], OFFSETS[row] - 48: inputs["vmin"],
                          OFFSETS[row] - 24: inputs["vmax"]}
            self.visible[row] = inputs["loadline"]
        start = self.stop_at if row < 0 else self.base + SLOTS[row][2 if self.win else 0]
        sp = STACK - 0x38
        self.put64(sp, STOP)
        self.putreg("rsp", sp)
        self.putreg("rcx" if self.win else "rdi", PANEL)
        try:
            self.uc.emu_start(start, STOP, count=100000)
        except Exception as ex:
            raise ValueError(f"Original stopped unexpectedly at {self.get('rip') - self.base:#x}, last {self.events[-3:]}") from ex
        if self.outcome == "returned":
            check(self.get("rip"), STOP, "slot return")
        issued = {e[1]: e[2] for e in self.events if e[0] in ("set_text", "set_index")}
        return {"loadline_text": list(self.visible), "gate": self.gate, "outcome": self.outcome,
                "qt_rows": [[issued.get(off + 24 * j) for j in range(-2, 5)] for off in OFFSETS],
                "device_raw": [self.registers[(dev, page, 7)] for dev in (0xbe, 0xbc) for page in range(2)],
                "event_sha256": digest(json.dumps(self.events, separators=(",", ":")).encode()),
                "total_events": len(self.events), "returned_blocks": self.nreply,
                "applied": any(e[0] == "notice" for e in self.events)}


def make_case(name, row=-1, loadline="", **values):
    data = dict(name=name, row=row, loadline=loadline, vmin="", vmax="", combos=[2, 1, 3, 7],
                at_reply=-1, return_length=4, reject_select=[], reject_block=[], reject_word=[],
                missing_word=-1, initial_registers={}, initial_words={}, exponents=[-8, -8])
    data.update(values)
    return data

def scenarios():
    yield make_case("fresh-all-four")
    yield make_case("distinguish-both-chips-and-temp-slew", initial_registers={
        "0": {"1": 3, "2": 0xa4, "5": 0x3b, "7": 9},
        "1": {"1": 2, "2": 1, "5": 0x86, "7": 32},
        "2": {"1": 1, "2": 0, "5": 0x14, "7": 768},
        "3": {"1": 0, "2": 1, "5": 0x82, "7": 1023}})
    for i in range(16):
        for length in range(7):
            yield make_case(f"block-{i}-length-{length}", at_reply=i, return_length=length)
    for i in range(8):
        yield make_case(f"missing-word-{i}", missing_word=i)
    for mask in range(1, 16):
        yield make_case(f"refresh-refused-pages-{mask}", reject_select=[i for i in range(4) if mask & 1 << i])
    for row in range(4):
        stem = "row-" + str(row)
        for i, text in enumerate(("", " ", "bad", "0", "-0", "-0.01953125", "-1", "+1.25", "1,25",
                                  "0.019531249999", "0.01953125", "19.9609375", "19.98", "19.980001",
                                  "100000", "-1e100", "inf", "-inf", "nan", "\t2.5\r")):
            yield make_case(f"{stem}-decimal-{i}", row, text)
        for i in range(8):
            yield make_case(f"{stem}-refused-page-{i}", row, "1", reject_select=[i])
        for i in range(20):
            yield make_case(f"{stem}-refused-block-{i}", row, "1", reject_block=[i])
        yield make_case(stem + "-reject-all", row, "1", reject_select=list(range(8)), reject_block=list(range(20)))
        for i, indices in enumerate(([-1, -1, -1, -1], [4, 2, 18, -3], [3, 1, 15, 15])):
            yield make_case(f"{stem}-combos-{i}", row, "", combos=indices)
        for i, (exps, vmin, vmax) in enumerate((([-8, -8], "1100", "905"), ([-8, -8], "-1", "+4294967295"),
                                                 ([-12, -7], "4294967296", "bad"), ([8, 12], "123", ""))):
            yield make_case(f"{stem}-voltages-{i}", row, "2.5", vmin=vmin, vmax=vmax, exponents=exps)
        yield make_case(stem + "-refuse-voltage", row, "2.0", vmin="1100", vmax="905", reject_word=[0, 1])
        for i in range(8):
            yield make_case(f"{stem}-partial-after-notice-{i}", row, "-1", at_reply=2 * i + 1, return_length=i % 4)


def constructor_bindings(image):
    rows = []
    all_pcs = ((0xa3021b, 0xa303a6, 0xa30531, 0xa306bc, 0xa30847, 0xa309d2, 0xa30b5d),
               (0xa2f6e0, 0xa2f844, 0xa2f9a8, 0xa2fb0c, 0xa2fc7c, 0xa2fdf8, 0xa2ff7a),
               (0xa31dd0, 0xa31f5b, 0xa320e6, 0xa32271, 0xa323fc, 0xa32587, 0xa32712),
               (0xa310ae, 0xa31239, 0xa313c4, 0xa3154f, 0xa316da, 0xa31865, 0xa319f0))
    for row, pcs in enumerate(all_pcs):
        controls = []
        for j, pc in enumerate(pcs):
            instruction = image.read(pc, 7)
            check(instruction[:3], bytes.fromhex("488d35"), "setupUi widget name instruction")
            address = pc + 7 + struct.unpack("<i", instruction[3:])[0]
            text = image.read(address, 32).split(b"\0", 1)[0].decode("ascii")
            controls.append({"ui_offset": hex(OFFSETS[row] + 24 * (j - 2)), "rva": hex(pc), "name": text})
        check(controls[2]["name"], EDITS[row], "load-line widget")
        rows.append(controls)
    return rows


def original_combo_indices(elf):
    """Track QComboBox::setCurrentIndex through the original standard model to the private Qt setter."""
    m = COMMON["Replay"]()
    get = m.cpu.reg_read
    write = m.cpu.reg_write
    for start, size in ((0xdc8db0, 0x85), (0x12a9fe0, 0xb3), (0x14da050, 0x16)):
        m.put(start, elf.read(start, size))
    for pc, size in ((0x14da057, 24), (0x12aa040, 8)):
        instr = elf.read(pc, 7)
        target = pc + 7 + struct.unpack("<i", instr[-4:])[0]
        m.put(target, elf.read(target, size))
    widget, private, model, model_private, root, root_private, vtable = [HEAP + 512 * i for i in range(7)]
    m.put(HEAP, bytes(4096))
    for addr, value in ((widget + 8, private), (private + 0x1b8, model), (model, vtable),
                        (model + 8, model_private), (model_private + 8, model),
                        (model_private + 0x98, root), (root + 8, root_private), (vtable + 0x60, 0x12a9fe0)):
        m.cpu.mem_write(addr, struct.pack("<Q", value))
    captured = []

    def deliver(uc, *_):
        check(get(x86.UC_X86_REG_RDI), private, "combo private object")
        row, column, item, owner = struct.unpack("<iiQQ", uc.mem_read(get(x86.UC_X86_REG_RSI), 24))
        if row < 0:
            check((column, item, owner), (-1, 0, 0), "invalid QModelIndex")
        else:
            check((column, item, owner), (0, root, model), "valid root index")
        captured.append(row)

    m.hook(0xdc88c0, deliver)
    out = []
    for count in (4, 2, 16):
        for request in sorted({-0x80000000, -1, 0, 1, count - 1, count, count + 1, 65535, 0x7fffffff}):
            m.cpu.mem_write(root_private + 0x20, struct.pack("<ii", count, 1))
            write(x86.UC_X86_REG_RDI, widget)
            write(x86.UC_X86_REG_ESI, request & 0xffffffff)
            m.run(0xdc8db0)
            check(captured[-1], request if 0 <= request < count else -1, "QStandardItemModel index range")
            out.append([count, request, captured[-1]])
    return out


def source_evidence(image, win):
    base = PE_BASE if win else 0
    spans = dict(refresh=(0xd61090, 0x7f1) if win else (0xa34860, 0xb8f))
    for i, (start, size, pe, pe_size) in enumerate(SLOTS):
        spans["button_" + str(i)] = (pe, pe_size) if win else (start, size)
    if win:
        spans.update({"reader": (0x441270, 0xc47), "wr_ll_page0": (0x445fa0, 0x14d),
                      "wr_ll_page1": (0x445c50, 0x14d), "copied_BE_BC_construction": (0xd5f291, 0x44),
                      "vrm152c_address": (0x3f4700, 14), "vrm1528_address": (0x3f4270, 14)})
        pcs = (0xd5f2aa, 0xd5f2b7, 0xd60f38, 0xd60696, 0xd60c5e, 0xd6097e, 0x445ca5,
               0x445cb2, 0x445cc6, 0x445d15, 0xd610c1, 0x441520, 0x441534, 0x4415fc,
               0x441606, 0x441629, 0xd61189, 0xd611a7, 0xd611c1, 0xd613f3, 0xd61480,
               0xd61494, 0xd6155f, 0xd61566)
    else:
        spans.update({"ctor_after_setup": (0xa35475, 0xa3695f - 0xa35475),
                      "QComboBox::setCurrentIndex": (0xdc8db0, 0x85),
                      "QStandardItemModel::index": (0x12a9fe0, 0xb3),
                      "post_setup_rows": (0xa353f0, 0x85), "vrm152c_address": (0x3b6da0, 0x13),
                      "vrm1528_address": (0x3b7e80, 0x13), "reader_be": (0x3d3690, 0x9db),
                      "reader_bc": (0x3d2cb0, 0x9db), "metacall": (0xa7c720, 0x65),
                      **{"wr_ll_" + str(i): span for i, span in enumerate(ELF_LL)}})
        pcs = (0xa35440, 0xa35454, 0xa35470, 0xa3695a, 0xa37493, 0xa378d8, 0xa37d4e, 0xa381be,
               0x3c6185, 0x3c61ae, 0x3c6216, 0x3c6258, 0xa373d6, 0xa37424, 0xa3489c,
               0x3d3772, 0x3d3920, 0x3d393b, 0x3d39e1, 0x3d39eb, 0x3d3a2d, 0xa34965, 0xa3497e,
               0xa3499f, 0xa34c63, 0xa34cf8, 0xa34d13, 0xa34e68, 0xa34f55, 0x3d3e82,
               0x3c5123, 0x3c5149, 0x3c514c, 0xa36466, 0xa36952,
               0xa2e7f7, 0xa2e8a3, 0xa2eb47, 0xa2ee66, 0xdc8e06, 0xdc8e0e, 0x12aa078)
    dis = Cs(CS_ARCH_X86, CS_MODE_64)
    windows = []
    for rva in pcs:
        ins = next(dis.disasm(image.read(base + rva, 15), base + rva))
        windows.append({"rva": hex(rva), "hex": ins.bytes.hex(), "asm": (ins.mnemonic + " " + ins.op_str).strip()})
    return {"image_base": hex(base), "sha256": digest(image.data), "spans": [
        {"name": name, "rva": hex(rva), "size": size, "sha256": digest(image.read(base + rva, size))}
        for name, (rva, size) in spans.items()], "instruction_windows": windows}


def paired_motherboard(elf, pe, qt):
    """Exercise the older motherboard slot with matching single-row input in both executables."""
    module = runpy.run_path(str(TOOLS / "check-r5-w790-adversarial.py"))
    a = runpy.run_path(str(TOOLS / "replay-r5-w790-a.py"))
    b = runpy.run_path(str(TOOLS / "replay-r5-w790-b.py"))
    module["run_case"].__globals__.update(A=a, B=b, base=a["common"], ll=a["panel"], u64=a["common"]["u64"], x86=x86)

    class ElfBoard(module["ElfBusHooks"], b["ocp"]["OcpPanel"]):
        pass

    result = []
    for row, edit in enumerate((0, 1, 4, 5)):
        inputs = module["normal"]()
        inputs["edits"] = ["" for _ in range(8)]
        inputs["edits"][edit] = "1"
        runs = module["run_case"](elf, pe, qt, inputs, ElfBoard, {})
        check(runs[0], runs[1], "two motherboard builds")
        events = runs[0]["trace"]
        writes = [[e[1], e[2], e[3]] for e in events if e[0] == "write"]
        check(writes[-1], [(0xbe, 0xbc)[row // 2], 0x28, 0], "motherboard word written on page zero")
        result.append({"matched_standalone_row": row, "edit": "1", "board_control": "lineEdit_" + str((12, 13, 20, 21)[row]),
                       "board_writes_device_command_actual_page": writes,
                       "board_trace_sha256": digest(json.dumps(events, separators=(",", ":")).encode()),
                       "board_elffile_and_pe_identical": True})
    return result


def inspect_observed(case, machine, result):
    row = case["row"]
    check(result["applied"], row >= 0, "notice before refresh")
    events = machine.events
    refresh = events.index(["refresh"])
    if row >= 0:
        check(events[refresh - 1], ["notice", "Write", "Applied!"], "publish order")
        before = events[:refresh - 1]
        submitted = [e[4] for e in before if e[0] == "cd"]
        check(submitted, ([7] if case["loadline"] else []) + [1, 2, 5], "independent mandatory combo writes")
        for event in before:
            if event[0] == "page":
                check((event[1], event[2]), ((0xbe, 0xbc)[row // 2], row % 2), "row selector and write address")
        if case["loadline"] == "-1":
            check(next(e[5] for e in before if e[0] == "cd" and e[4] == 7), 0xffcd, "wrapped negative raw")
        if case["combos"][:2] == [-1, -1]:
            check([e[5] for e in before if e[0] == "cd" and e[4] in (1, 2)], [65535, 65535], "unselected scales")
    reads = [e for e in events[refresh:] if e[0] == "cd"]
    check([(e[1], e[3], e[4]) for e in reads],
          [(dev, 0, field) for dev in (0xbe, 0xbc) for _page in range(2) for field in IDS][:len(reads)],
          "each chip reads both pages in its own transaction order")
    expected_end = ("waiting-word" if case["missing_word"] >= 0 else
                    "short-block" if case["at_reply"] >= 0 and case["return_length"] < 4 else "returned")
    check(result["outcome"], expected_end, "injected input boundary")
    check(result["gate"], 2 if expected_end == "returned" else 0, "EC gate at return/first absent input")
    if expected_end == "returned":
        check(result["returned_blocks"], 16, "refresh reply count")
        check(result["qt_rows"][2:], result["qt_rows"][:2], "second chip publishes saved first-chip fields")
    elif any(value is not None for value in result["qt_rows"][2]):
        raise AssertionError("second-chip setters published an incomplete result")
    if case["name"] == "distinguish-both-chips-and-temp-slew":
        check(result["qt_rows"][0][3:], [3, 0xa4, 4, 10], "page 0 splits Temp instead of Slew")
        check(result["qt_rows"][1][3:], [2, 1, 6, 8], "page 1 splits Slew")


def qt_numbers(elf_qt, elf_formatter, qt_path):
    """Compare vendor Qt numeric ABI returns and build callbacks for the two emulated slots."""
    import ctypes

    texts = sorted({s[k] for s in scenarios() for k in ("loadline", "vmin", "vmax")} |
                   {"\u00a01.25\u00a0", "\u22121.25", "1e309", "1e-999", "41943040.0", "-41943040.0", "-41943040.1"})
    linux_double = {text: bits(elf_qt(text)) for text in texts}
    windows_double = dict(linux_double)
    # The two statically pinned Qt versions return different NaN payloads for this exact corpus entry.
    check(linux_double["nan"], 0x7ff8000000000000, "Linux QString::toDouble NaN")
    windows_double["nan"] = 0x7ff0000000000001
    unsigned = {text: elf_qt.convert(text) for text in texts}
    formats = {}
    native_format = None
    if qt_path:
        check(os.name, "nt", "Windows Qt verification host")
        check(digest(qt_path.read_bytes()), COMMON["QT_SHA"], "vendor Qt5Core.dll")
        pointer = ctypes.c_void_p
        handle = ctypes.POINTER(pointer)
        library = qt_path.resolve()
        with os.add_dll_directory(str(library.parent)):
            dll = ctypes.WinDLL(str(library))
        def export(name, addr, result, *args):
            func = getattr(dll, name)
            func.argtypes, func.restype = args, result
            check(ctypes.cast(func, pointer).value - dll._handle, addr, "Qt export RVA")
            return func
        num = export("?toDouble@QString@@QEBANPEA_N@Z", 0xb5c30, ctypes.c_double, handle, ctypes.POINTER(ctypes.c_bool))
        word = export("?toUInt@QString@@QEBAIPEA_NH@Z", 0xb68a0, ctypes.c_uint32, handle, ctypes.POINTER(ctypes.c_bool), ctypes.c_int)
        fmt = export("?number@QString@@SA?AV1@NDH@Z", 0xaed40, pointer, handle, ctypes.c_double, ctypes.c_char, ctypes.c_int)
        destroy = export("??1QString@@QEAA@XZ", 0x4450, None, handle)
        for text in texts:
            raw = text.encode("utf-16-le")
            buf = ctypes.create_string_buffer(struct.pack("<iiQq", -1, len(raw) // 2, 0, 24) + raw + bytes(2))
            obj = pointer(ctypes.addressof(buf))
            check(bits(num(ctypes.byref(obj), None)), windows_double[text], "Windows toDouble " + repr(text))
            check(word(ctypes.byref(obj), None, 10), unsigned[text], "Windows toUInt " + repr(text))
        def native_format(value):
            obj = pointer()
            fmt(ctypes.byref(obj), value, b"g", 6)
            try:
                length = ctypes.c_int32.from_address(obj.value + 4).value
                offset = ctypes.c_int64.from_address(obj.value + 16).value
                if not 0 <= length <= 64:
                    raise ValueError("Unexpected size of original formatted QString")
                return ctypes.string_at(obj.value + offset, 2 * length).decode("utf-16-le")
            finally:
                destroy(ctypes.byref(obj))

    @lru_cache(maxsize=1024)
    def format_number(value):
        text = elf_formatter(value)
        if native_format:
            check(native_format(value), text, "native Windows vs ELF QString::number")
        formats[hex(bits(value))] = text
        return text

    proof = {"dll_sha256": COMMON["QT_SHA"], "windows_exports": {"QString::toDouble": "0xb5c30",
             "QString::toUInt": "0xb68a0", "QString::number(double,char,int)": "0xaed40"},
             "corpus": [[t, hex(linux_double[t]), hex(windows_double[t]), unsigned[t]] for t in texts],
             "formatted_binary64": formats,
             "check": "With the original Qt5Core.dll next to Tool.exe on 64-bit Windows, all conversion bit patterns and all recorded decimal display strings are checked against its exports. Elsewhere this harness uses the archived PE Qt NaN bit pattern and identical original ELF results for the remaining corpus."}
    return (lambda t: dbl(linux_double[t])), (lambda t: dbl(windows_double[t])), unsigned.__getitem__, format_number, proof


def investigate(elf_file, pe_file, qt_path=None):
    elf = COMMON["Image"](elf_file, COMMON["ELF_SHA"])
    pe = COMMON["Image"](pe_file, COMMON["PE_SHA"])
    qt = TIMING["QtDouble"](elf_file)
    if qt_path is None and os.name == "nt" and pe_file.with_name("Qt5Core.dll").is_file():
        qt_path = pe_file.with_name("Qt5Core.dll")
    elf_decimal, pe_decimal, integer, formatter, qt_proof = qt_numbers(qt, TIMING["NUMBER"]["QtGeneralNumber"](elf_file), qt_path)
    machines = [Dialog(elf, False, elf_decimal, integer, formatter), Dialog(pe, True, pe_decimal, integer, formatter)]
    model_indices = original_combo_indices(elf)
    dropdowns = machines[0].dropdowns()
    for options in dropdowns:
        check(list(map(len, options)), [4, 2, 16, 16], "original combo lengths")
        check(options, dropdowns[0], "four rows use identical option texts")
    cases, examples = [], {}
    names = set()
    for data in scenarios():
        if data["name"] in names:
            raise ValueError("Duplicate scenario " + data["name"])
        names.add(data["name"])
        result = machines[0].run(data)
        inspect_observed(data, machines[0], result)
        second = machines[1].run(data)
        inspect_observed(data, machines[1], second)
        check(machines[1].events, machines[0].events, "Windows and Linux ordered peripheral and Qt boundaries " + data["name"])
        check(second, result, "Windows and Linux at return or bounds " + data["name"])
        cases.append({"input": data, "observation": result})
        if data["name"] in ("fresh-all-four", "distinguish-both-chips-and-temp-slew", "row-1-decimal-6",
                            "row-2-reject-all", "block-8-length-3"):
            examples[data["name"]] = machines[0].events
    board = paired_motherboard(elf, pe, qt)
    return {"schema": 1, "platform": "W790", "track": "R6 A", "original": "OCTool 1.5.06", "hardware_accessed": False,
            "legacy_quirk": QUIRKS, "sources": {"elf": source_evidence(elf, False), "pe": source_evidence(pe, True)},
            "panel": {"original": "w790_vrm_module", "title_rvas": ["0xa2e7f7", "0xa2e8a3", "0xa2eb47", "0xa2ee66"],
                      "row_titles": ROW_NAMES, "controls": constructor_bindings(elf),
                      "object_layout": {"vrm152c_BE": "0x30", "vrm1528_BC": "0x230", "ui": "0x430"},
                      "standalone_write": "Independent page requests on BE/BC and command CD id 7. No F2 or 28 request.",
                      "refresh": "BE both pages, publish 14 controls; BC both pages, validate lengths then publish 14 saved BE values.",
                      "read_prefix": "Each page reads words 2B,24, followed by CD read commands for ids 7,1,2,5. Bytes 2..3 supply the register. The two header bytes are not checked.",
                      "qt_rows": "Rows are VCore/FIVRA/FAON/EHV. Columns are decimal Vmin, Vmax, LL, and four unmodified setCurrentIndex arguments. Null marks a setter that did not run; the Qt model determines the displayed index.",
                      "combos_per_row": dropdowns[0], "constructor_window": "ELF after setupUi through first refresh call",
                      "qt_model_indices": model_indices, "original_qt_conversions": qt_proof,
                      "initial_state": {"device_order": [190, 188], "active_pages": [1, 0], "selected_cd_id": [2, 2],
                                        "word_2b_24": "(31 + row) * command unless overridden",
                                        "id_7": INIT_RAW, "id_1": [0, 1, 2, 3], "id_2": [0, 1, 0, 1],
                                        "id_5": [18, 19, 20, 21]},
                      "limits": "Memory-backed EC word/block behavior, Qt widget access and C++ memory allocations are supplied. No physical device, native I/O or real desktop is involved."},
            "compare_motherboard": board, "case_count": len(cases),
            "counts": {"standalone_cases_per_build": len(cases), "standalone_original_calls": 2 * len(cases),
                       "motherboard_original_calls": len(board) * 2, "elf_option_constructor": 1,
                       "total_original_replays": 2 * len(cases) + len(board) * 2 + 1,
                       "additional_qt_model_indices": len(model_indices)},
            "complete_trace_examples": examples, "cases": cases,
            "r7": "Follow which calibration words the separate dialog constructors use for each VOUT exponent; verify their refusal path before constructor refresh."}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", required=True, type=Path)
    parser.add_argument("--windows", required=True, type=Path)
    parser.add_argument("--qt-core", type=Path, help="Optional original Windows Qt5Core.dll on a 64-bit Windows host; auto-detected beside Tool.exe")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    args = parser.parse_args()
    report = investigate(args.elf, args.windows, args.qt_core)
    encoded = (json.dumps(report, ensure_ascii=True, indent=2) + "\n").encode()
    if args.check:
        check(digest(args.check.read_bytes()), digest(encoded), "complete original W790 archive")
    if args.output:
        args.output.write_bytes(encoded)
    print(f"{report['counts']['total_original_replays']} W790 original runs, "
          f"{report['case_count']} matched Linux/Windows standalone scenarios")


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Replay W890's five EC byte reads through the original ELF and PE motherboard refreshes."""

import argparse
from collections import Counter
from contextlib import contextmanager
import hashlib
import json
from pathlib import Path
import runpy
import shutil
import struct
import tempfile
from zipfile import ZipFile

from capstone import Cs, CS_ARCH_X86, CS_MODE_64
from capstone.x86_const import X86_OP_MEM, X86_REG_RIP
from unicorn import UC_HOOK_CODE
from unicorn import x86_const as x86


TOOLS = Path(__file__).resolve().parent
ROOT = TOOLS.parents[1]
EVIDENCE = runpy.run_path(str(TOOLS / "check-r4-evidence.py"))
MACHINE = runpy.run_path(str(TOOLS / "replay-board-w790.py"))
QT = runpy.run_path(str(TOOLS / "replay-board-qt-number.py"))
require = EVIDENCE["require"]

# Read order. Exactly these five command bytes belong to this motherboard block.
RAILS = (
    ("PCH_V105", "label_14", 0x22, 1, 1050),
    ("PCH_V082", "label_13", 0x22, 2, 820),
    ("VNN Main", "label_16", 0x20, 3, 1020),
    ("CPU 3.3V", "label_20", 0x20, 2, 3300),
    ("PCH_V18A", "label_22", 0x20, 1, 1800),
)
PUBLISH = (1, 0, 2, 3, 4)
GETTER_NAMES = ("rd_vcore", "rd_vcore2", "rd_vcore", "rd_vcore", "rd_vcore", "rd_vcore2",
                "rd_ll", "rd_ll2", "rd_ll", "rd_ll", "rd_ocp1", "rd_ocp2", "rd_ocp1", "rd_ocp1")
GETTER_MEMBERS = (0x30, 0x38, 0x38, 0x40, 0x48, 0x48, 0x30, 0x38, 0x38, 0x40, 0x30, 0x38, 0x38, 0x40)
# UI vectors are in read order. Captions are assigned by retranslateUi, names by setupUi.
ELF = dict(
    panel=(0xa3e080, 2565), byte=(0x3a4180, 207),
    read_sites=(0xa3e0b4, 0xa3e0df, 0xa3e10a, 0xa3e135, 0xa3e160),
    staged_sites=(0xa3e0df, 0xa3e10a, 0xa3e135, 0xa3e160, 0xa3e185),
    stack_offsets=(0xc, 0x10, 0x14, 0x18, 0x1c), frame="RSP",
    ui=(0x158, 0xd8, 0xc0, 0xf8, 0xe8),
    setters=(0xa3e6a9, 0xa3e65f, 0xa3e6f3, 0xa3e73d, 0xa3e787),
    object_stores=(0xa3b0ca, 0xa3a68f, 0xa3a49e, 0xa3a91e, 0xa3a7d3),
    object_names=(0xa3b0d6, 0xa3a69b, 0xa3a4aa, 0xa3a92a, 0xa3a7df),
    caption_loads=(0xa38b22, 0xa38629, 0xa3853d, 0xa38764, 0xa386ca),
    caption_strings=(0xa38adf, 0xa38638, 0xa38552, 0xa38773, 0xa386df),
    vrm=dict(rd_vcore=0x3ce3a0, rd_vcore2=0x3cc420, rd_ll=0x432770, rd_ll2=0x3cc950,
             rd_ocp1=0x3bff40, rd_ocp2=0x3c0230),
    ec_write=0x4b2950, ec_read=0x4b2920, delay=0x14c0a0,
    number=0x1431cd0, set_text=0xdd6610,
    anchors=(0x3a41bd, 0x3a41d1, 0x3a41e2, 0x3a420c, 0x3a4211, 0x3a4215, 0x3a41f0,
             0x3a422a, 0xa3e0c5, 0xa3e0ce, 0xa3e0d4, 0xa3e22a, 0xa3e25c, 0xa3e641, 0xa3e68b),
)
PE = dict(
    panel=(0xd66680, 0x59d), byte=(0x28db10, 0xeb),
    read_sites=(0xd6669f, 0xd666cc, 0xd666f4, 0xd6671c, 0xd66747),
    staged_sites=(0xd666c8, 0xd666f0, 0xd66718, 0xd66743, 0xd6676e),
    stack_offsets=(-0x20, -0x24, -0x1c, -0x18, -0x14), frame="RBP",
    ui=(0x140, 0xf0, 0xb8, 0x148, 0xe8),
    setters=(0xd66b59, 0xd66b23, 0xd66b8f, 0xd66bc5, 0xd66bfb),
    object_stores=(0xd68fec, 0xd68996, 0xd6851f, 0xd6908c, 0xd688f2),
    object_names=(0xd68ff7, 0xd689a1, 0xd6852a, 0xd69097, 0xd688fd),
    caption_loads=(0xd67213, 0xd66f7f, 0xd66db1, 0xd67255, 0xd66f3d),
    caption_strings=(0xd67225, 0xd66f91, 0xd66dc3, 0xd67267, 0xd66f4f),
    vrm=dict(rd_vcore=0x43da80, rd_vcore2=0x43c380, rd_ll=0x437890, rd_ll2=0x436760,
             rd_ocp1=0x438ea0, rd_ocp2=0x439550),
    ec_write=0x4d85a0, ec_read=0x4d3ef0, delay=0x506d20, cookie=0xe52030,
    iat=dict(number=0xf87718, set_text=0xf8a178, destructor=0xf87a10),
    anchors=(0x28db41, 0x28db58, 0x28db7a, 0x28db8a, 0x28db99, 0x28dbac, 0x28db65,
             0x28dbb0, 0x28dbdc, 0xd666a9, 0xd666b7, 0xd666bf, 0xd6680c, 0xd66838,
             0xd66b02, 0xd66b38),
)
PE_EXPORTS = dict(number=b"?number@QString@@SA?AV1@HH@Z",
                  set_text=b"?setText@QLabel@@QEAAXAEBVQString@@@Z", destructor=b"??1QString@@QEAA@XZ")
PANEL, UI, WIDGETS, STOP, QDATA, STACK = (MACHINE[k] for k in ("PANEL", "UI", "WIDGETS", "STOP", "QDATA", "STACK"))


def read_decimal(cpu, qstring, value):
    descriptor, = struct.unpack("<Q", cpu.mem_read(qstring, 8))
    length, = struct.unpack("<I", cpu.mem_read(descriptor + 4, 4))
    require(0 < length <= 12, "unexpected signed decimal length")
    offset, = struct.unpack("<q", cpu.mem_read(descriptor + 16, 8))
    text = bytes(cpu.mem_read(descriptor + offset, length * 2)).decode("utf-16le")
    require(text == str(value), f"original QString::number({value}, 10) returned {text!r}")
    return text


class ElfDecimalNumber(QT["QtGeneralNumber"]):
    """Use the reference ELF's statically linked signed integer formatter, including its C locale."""
    def __init__(self, path):
        super().__init__(path)
        self.rendered = {}

    def format(self, val):
        if val not in self.rendered:
            rsp = QT["STACK"] + 0xffe8
            self.put64(rsp, QT["STOP"])
            for reg, value in (("RSP", rsp), ("RDI", QT["RESULT"]), ("ESI", val & 0xffffffff), ("EDX", 10)):
                self.uc.reg_write(getattr(x86, "UC_X86_REG_" + reg), value)
            self.uc.emu_start(ELF["number"], QT["STOP"], count=50000)
            require(self.uc.reg_read(x86.UC_X86_REG_RIP) == QT["STOP"], "signed decimal formatter did not return")
            self.rendered[val] = read_decimal(self.uc, QT["RESULT"], val)
        return self.rendered[val]


class PeDecimalNumber:
    """Run the pinned Qt5Core.dll int/int export with memory-only CRT callbacks."""
    def __init__(self, path):
        import pefile
        data = path.read_bytes()
        self.image = EVIDENCE["Source"]("qtcore", data, MACHINE["QT_SHA"])
        pe = pefile.PE(data=data, fast_load=True)
        pe.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_" + kind]
                                               for kind in ("EXPORT", "IMPORT", "EXCEPTION")])
        self.rva, = [s.address for s in pe.DIRECTORY_ENTRY_EXPORT.symbols if s.name == PE_EXPORTS["number"]]
        self.size, = [row.struct.EndAddress - self.rva for row in pe.DIRECTORY_ENTRY_EXCEPTION
                      if row.struct.BeginAddress == self.rva]
        self.machine = MACHINE["Replay"]()
        self.cpu = self.machine.cpu
        self.cpu.mem_map(self.image.base, (pe.OPTIONAL_HEADER.SizeOfImage + 4095) & ~4095)
        self.cpu.mem_write(self.image.base, bytes(pe.get_memory_mapped_image()))
        self.rendered, self.allocations, self.stubs = {}, {}, {}
        self.calls = Counter()
        self.heap = 0x60700000
        self.cpu.mem_map(self.heap, 0x40000)
        for library in pe.DIRECTORY_ENTRY_IMPORT:
            for entry in library.imports:
                if entry.name not in (b"malloc", b"realloc", b"memcpy", b"memmove"):
                    continue
                addr = 0x60600000 + len(self.stubs) * 16
                self.stubs[addr] = entry.name.decode("ascii")
                self.cpu.mem_write(entry.address, struct.pack("<Q", addr))
                self.machine.hook(addr, self.memory_call)
        pe.close()

    def memory_call(self, cpu, pc, size, userdata):
        name = self.stubs[pc]
        self.calls[name] += 1
        dest, source, length = (cpu.reg_read(r) for r in (x86.UC_X86_REG_RCX, x86.UC_X86_REG_RDX, x86.UC_X86_REG_R8))
        if name in ("malloc", "realloc"):
            count = dest if name == "malloc" else source
            require(0 < count <= 4096, "unexpected Qt string allocation")
            out = self.heap
            self.heap += (count + 15) & ~15
            require(self.heap <= 0x60740000, "formatter heap exhausted")
            self.allocations[out] = count
            if name == "realloc" and dest:
                cpu.mem_write(out, bytes(cpu.mem_read(dest, min(count, self.allocations.pop(dest)))))
        else:
            require(length <= 4096, "unexpected Qt string copy length")
            cpu.mem_write(dest, bytes(cpu.mem_read(source, length)))
            out = dest
        cpu.reg_write(x86.UC_X86_REG_RAX, out)

    def format(self, value):
        if value not in self.rendered:
            self.cpu.reg_write(x86.UC_X86_REG_RCX, PANEL)
            self.cpu.reg_write(x86.UC_X86_REG_EDX, value & 0xffffffff)
            self.cpu.reg_write(x86.UC_X86_REG_R8D, 10)
            self.machine.run(self.image.base + self.rva)
            self.rendered[value] = read_decimal(self.cpu, PANEL, value)
        return self.rendered[value]


def project_value(i, raw):
    magnitude = raw & 127
    return RAILS[i][4] + 10 * (-magnitude if raw & 128 else magnitude)


def ser_digest(value):
    return hashlib.sha256(json.dumps(value, sort_keys=True, separators=(",", ":")).encode()).hexdigest()


class BoardRefresh:
    """Only original refresh/read spans execute; EC, peripheral and QWidget callbacks are memory backed."""
    def __init__(self, image, spec, decimal):
        self.machine = MACHINE["Replay"]()
        self.uc, self.image, self.s, self.decimal = self.machine.cpu, image, spec, decimal
        self.base, self.pe = image.base, image.name == "windows"
        self.coverage = {"panel": Counter(), "byte": Counter()}
        self.staged_at = {r: n for n, r in enumerate(spec["staged_sites"])}
        self.return_at = {r + 5: n for n, r in enumerate(spec["read_sites"])}
        self.widgets = dict(zip(spec["ui"], range(5)))
        self.callbacks = {}
        self.named_vrm = {v: k for k, v in spec["vrm"].items()}
        for role in ("panel", "byte"):
            start, size = spec[role]
            self.machine.put(self.base + start, image.read(start, size))
            self.uc.hook_add(UC_HOOK_CODE, self.instruction, role,
                             begin=self.base + start, end=self.base + start + size - 1)
        for name in ("ec_read", "ec_write", "delay"):
            self.callbacks[self.base + spec[name]] = name
        for rva in self.named_vrm:
            self.callbacks[self.base + rva] = "vrm"
        if self.pe:
            for i, (name, rva) in enumerate(spec["iat"].items()):
                stub = 0x60500000 + 0x10 * i
                self.machine.put(self.base + rva, struct.pack("<Q", stub))
                self.callbacks[stub] = name
            self.callbacks[self.base + spec["cookie"]] = "cookie"
            self.machine.put(self.base + 0x4520ab8, image.read(0x4520ab8, 8))
        else:
            for name in ("number", "set_text"):
                self.callbacks[spec[name]] = name
        for address in self.callbacks:
            self.machine.hook(address, self.external)
        self.ptr(PANEL + 0x50, UI)
        for member in set(GETTER_MEMBERS):
            self.ptr(PANEL + member, 0x60600000 + member)
        for off in range(0, 0x290, 8):
            self.ptr(UI + off, WIDGETS + off)

    def ptr(self, loc, value):
        self.machine.put(loc, struct.pack("<Q", value))

    def reg(self, name):
        return self.uc.reg_read(getattr(x86, "UC_X86_REG_" + name))

    def setreg(self, name, value):
        self.uc.reg_write(getattr(x86, "UC_X86_REG_" + name), value)

    def callsite(self, size):
        ret, = struct.unpack("<Q", self.uc.mem_read(self.reg("RSP"), 8))
        return ret - self.base - size

    def instruction(self, uc, address, size, role):
        rva = address - self.base
        self.coverage[role][rva] += 1
        if role == "byte" and rva == self.s["byte"][0]:
            i = len(self.tx)
            require(i < 5 and self.callsite(5) == self.s["read_sites"][i], "unexpected board read call")
            addr, cmd = (self.reg("CL"), self.reg("DL")) if self.pe else (self.reg("DIL"), self.reg("SIL"))
            require((addr, cmd) == RAILS[i][2:4], "original EC request identity")
            self.tx.append(dict(address=addr, command=cmd, writes=[], polls=[], delays=0, data=None))
        if role == "panel" and rva in self.return_at:
            i = self.return_at[rva]
            value = self.reg("AL")
            require(i == len(self.returned) and self.tx[i]["data"] == value, "byte helper return")
            self.returned.append(value)
        if role == "panel" and rva in self.staged_at:
            i = self.staged_at[rva]
            slot = self.reg(self.s["frame"]) + self.s["stack_offsets"][i]
            value, = struct.unpack("<i", uc.mem_read(slot, 4))
            require(len(self.staged) == i and value == project_value(i, self.returned[i]), "converted stack value")
            self.staged.append(value)

    def stop(self, cause):
        self.boundary = cause
        self.uc.emu_stop()

    def external(self, uc, address, size, unused):
        name = self.callbacks[address]
        if name in ("cookie", "destructor"):
            return
        if name == "vrm":
            i = len(self.getters)
            method = self.named_vrm[address - self.base]
            owner = self.reg("RCX" if self.pe else "RDI") - 0x60600000
            require((owner, method) == (GETTER_MEMBERS[i], GETTER_NAMES[i]), "VRM getter/owner/order")
            require(len(self.staged) == 5 and not self.setters, "unexpected early publication")
            self.getters.append(method)
            if i == self.case.get("cut_getter"):
                self.stop("before-getter-return")
                return
            self.completed_getters += 1
            self.setreg("EAX", 7000 + i)
            return
        if name == "number":
            out, number, radix = (self.reg(n) for n in (("RCX", "EDX", "R8D") if self.pe else ("RDI", "ESI", "EDX")))
            require(radix == 10 and self.completed_getters == 14, "Qt decimal format order")
            signed, = struct.unpack("<i", struct.pack("<I", number))
            self.texts[out] = self.decimal.format(signed)
            self.ptr(out, QDATA)
            self.setreg("RAX", out)
            return
        if name == "set_text":
            widget, src = (self.reg(n) for n in (("RCX", "RDX") if self.pe else ("RDI", "RSI")))
            if len(self.setters) == self.case.get("cut_before_setter"):
                self.stop("before-qt-setter")
                return
            off = widget - WIDGETS
            self.setters.append(off)
            if off in self.widgets:
                i = self.widgets[off]
                require(len(self.setters) == 15 + PUBLISH.index(i), "rail publication order")
                require(self.callsite(6 if self.pe else 5) == self.s["setters"][i], "original setter site")
                self.display[i] = self.texts[src]
            return
        tx = self.tx[-1]
        if name == "delay":
            require(self.reg("ECX" if self.pe else "EDI") == 100, "unexpected delay argument")
            tx["delays"] += 1
            return
        register = self.reg("DL" if self.pe else "SIL")
        if not self.pe:
            require(self.reg("DL") == 0, "unexpected ELF EC RAM bank")
        if name == "ec_write":
            value = self.reg("R8B" if self.pe else "CL")
            require(register in (0, 2, 3) or self.pe and register == 0xff, "unexpected register")
            tx["writes"].append([register, value])
            return
        require(name == "ec_read", "unexpected external function")
        i = len(self.tx) - 1
        if register == 1:
            statuses = self.case["statuses"][i]
            count = len(tx["polls"])
            if count >= len(statuses):
                self.stop("capture-ended-at-status")
                return
            value = statuses[count]
            tx["polls"].append(value)
        else:
            require(register == 4 and tx["data"] is None, "unexpected EC data register")
            value = self.case["bytes"][i]
            if value is None:
                self.stop("capture-ended-at-data")
                return
            tx["data"] = value
        self.setreg("EAX", value)

    def run(self, case, prior):
        self.case, self.display = case, list(prior)
        self.tx, self.returned, self.staged = [], [], []
        self.setters, self.texts, self.getters = [], {}, []
        self.completed_getters, self.boundary = 0, "returned"
        self.setreg("RSP", STACK + 0xfc8)
        self.ptr(STACK + 0xfc8, STOP)
        self.setreg("RCX" if self.pe else "RDI", PANEL)
        self.uc.emu_start(self.base + self.s["panel"][0], STOP, count=40000)
        if self.boundary == "returned":
            require(self.reg("RIP") == STOP and len(self.setters) == 19, "incomplete ordinary refresh")
        self.check_transactions()
        return dict(boundary=self.boundary, returned=self.returned.copy(), staged=self.staged.copy(),
                    getter_calls=len(self.getters), getter_returns=self.completed_getters,
                    qt_setters=len(self.setters), rail_setters=[RAILS[self.widgets[a]][1]
                    for a in self.setters if a in self.widgets], display_in_read_order=self.display.copy(),
                    transactions=self.tx)

    def check_transactions(self):
        for row in self.tx:
            prefix = [[0xff, 0]] if self.pe else []
            writes = row["writes"][len(prefix):]
            request = [[2, row["address"]], [3, row["command"]], [0, 7]]
            require(row["writes"][:len(prefix)] == prefix and len(writes) % 3 == 0, "EC byte setup")
            require(writes == request * (len(writes) // 3), "EC launch data and order")
            row["launches"] = len(writes) // 3


def sample(name, raw=(0x81, 0x7f, 0xff, 0x80, 3), **limits):
    return dict(name=name, bytes=list(raw), statuses=[[0x80] for _ in RAILS], **limits)


def examples():
    yield sample("ordinary", (1, 0x81, 0xff, 2, 0x83))
    yield sample("both-sign-zero", (0x80, 0, 0x80, 0, 0x80))
    yield sample("both-sign-extrema", (0x7f, 0xff, 0xff, 0x7f, 0xff))
    p = sample("independent-delayed-reads")
    p["statuses"] = [[0x80], [0, 0x9f], [0x7f, 1, 0xa0], [4, 3, 2, 0xff], [8, 7, 6, 5, 0x80]]
    yield p
    for name, statuses in (("poll-50-ready", [0] * 49 + [0x80]),
                           ("poll-51-ready-reissues", [0] * 50 + [0x9f, 0x81]),
                           ("poll-52-ready", [0] * 51 + [0xff]),
                           ("poll-52-still-busy", [0] * 52)):
        p = sample(name)
        p["statuses"][4] = statuses
        yield p
    for i in range(5):
        p = sample("observation-ended-at-status-" + str(i + 1))
        p["statuses"][i] = [0x01]
        yield p
        p = sample("observation-ended-at-data-" + str(i + 1))
        p["bytes"][i] = None
        yield p
    for i in (0, 6, 13):
        yield sample("observation-ended-at-getter-" + str(i + 1), cut_getter=i)
    for count in range(14, 19):
        yield sample("observation-ended-after-setter-" + str(count), cut_before_setter=count)


def verify(case, result, prior):
    name = case["name"]
    outcome = "returned"
    returned_bytes, returned_getters, setters = 5, 14, 19
    if name.startswith("observation-ended-at-status-") or name.startswith("observation-ended-at-data-"):
        returned_bytes = int(name.rsplit("-", 1)[1]) - 1
        outcome = "capture-ended-at-" + ("status" if "-status-" in name else "data")
        returned_getters, setters = 0, 0
    elif "cut_getter" in case:
        outcome, returned_getters, setters = "before-getter-return", case["cut_getter"], 0
    elif "cut_before_setter" in case:
        outcome, setters = "before-qt-setter", case["cut_before_setter"]
    require((result["boundary"], result["getter_returns"], result["qt_setters"]) == (outcome, returned_getters, setters),
            f"publication boundary in {name}")
    expected_values = [project_value(i, raw) for i, raw in enumerate(case["bytes"][:returned_bytes])]
    require(result["returned"] == case["bytes"][:returned_bytes] and result["staged"] == expected_values,
            "staged/getter results " + name)
    displayed = max(0, setters - 14)
    visible = list(prior)
    for i in PUBLISH[:displayed]:
        visible[i] = str(expected_values[i])
    require(result["display_in_read_order"] == visible and result["rail_setters"] ==
            [RAILS[i][1] for i in PUBLISH[:displayed]], "wrong labels or prior text " + name)
    for i, t in enumerate(result["transactions"]):
        require(t["polls"] == case["statuses"][i], "supplied samples consumed in order")
        if name == "poll-51-ready-reissues" and i == 4:
            expected = (2, 50)
        else:
            expected = (1, min(51, sum(s < 128 for s in t["polls"])))
        require((t["launches"], t["delays"]) == expected, "poll, relaunch and delay " + name)


def compact(result):
    out = dict(result)
    out["transactions"] = [{k: row[k] for k in ("address", "command", "launches", "delays", "data")}
                           | {"polls": len(row["polls"])} for row in result["transactions"]]
    return out


def bindings(image, spec):
    md = Cs(CS_ARCH_X86, CS_MODE_64)
    md.detail = True
    def ins(pc):
        return next(md.disasm(image.read(pc, 15), pc, count=1))
    def rip_string(pc):
        op = ins(pc)
        mems = [o.mem for o in op.operands if o.type == X86_OP_MEM and o.mem.base == X86_REG_RIP]
        require(op.mnemonic == "lea" and len(mems) == 1, "expected RIP-relative literal")
        target = op.address + op.size + mems[0].disp
        return image.read(target, 80).split(b"\0", 1)[0].decode("ascii"), target
    rows = []
    for i, rail in enumerate(RAILS):
        off = spec["ui"][i]
        for pc, operand in ((spec["object_stores"][i], 0), (spec["caption_loads"][i], 1)):
            value = ins(pc).operands[operand]
            require(value.type == X86_OP_MEM and value.mem.disp == off, "object member binding")
        caption, caddr = rip_string(spec["caption_strings"][i])
        name, naddr = rip_string(spec["object_names"][i])
        require((caption, name) == rail[:2], "caption/name mismatch")
        rows.append(dict(caption=caption, object_name=name, ui_offset=hex(off), device=rail[2], command=rail[3],
                         baseline=rail[4], read_call=hex(spec["read_sites"][i]), read_ordinal=i+1,
                         set_text=hex(spec["setters"][i]), qt_ordinal=15+PUBLISH.index(i),
                         initial_caption_rva=hex(caddr), object_name_rva=hex(naddr)))
    pcs = sorted(set(spec["anchors"]).union(*(spec[k] for k in
                   ("read_sites", "setters", "object_stores", "object_names", "caption_loads", "caption_strings"))))
    anchors = []
    for pc in pcs:
        op = ins(pc)
        anchors.append(dict(rva=hex(pc), bytes=op.bytes.hex(), instruction=(op.mnemonic + " " + op.op_str).rstrip()))
    return rows, anchors


def pe_imports(image):
    import pefile
    pe = pefile.PE(data=image.data, fast_load=True)
    pe.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_IMPORT"],
                                          pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_EXCEPTION"]])
    imports = {imp.address - image.base: (entry.dll, imp.name)
               for entry in pe.DIRECTORY_ENTRY_IMPORT for imp in entry.imports}
    for name, addr in PE["iat"].items():
        dll, symbol = imports[addr]
        require(symbol == PE_EXPORTS[name] and dll == (b"Qt5Widgets.dll" if name == "set_text" else b"Qt5Core.dll"),
                "PE Qt import identity")
    functions = {(f.struct.BeginAddress, f.struct.EndAddress - f.struct.BeginAddress)
                 for f in pe.DIRECTORY_ENTRY_EXCEPTION}
    require(all(PE[n] in functions for n in ("panel", "byte")), "PE exception directory boundaries")
    pe.close()
    return {name: dict(rva=hex(rva), dll=imports[rva][0].decode(), symbol=imports[rva][1].decode())
            for name, rva in PE["iat"].items()}


def investigate(image, spec, decimal):
    fields, anchors = bindings(image, spec)
    machine = BoardRefresh(image, spec, decimal)
    prior = ["prior " + rail[1] for rail in RAILS]
    domain, scans, witnesses = [], [], []
    covered_raw, covered_status = [set() for _ in RAILS], [set() for _ in RAILS]
    counts = Counter()
    def observe(case, initial):
        result = machine.run(case, initial)
        verify(case, result, initial)
        counts["panel_invocations"] += 1
        counts["completed_refreshes"] += int(result["boundary"] == "returned")
        counts["bounded_observation_stops"] += int(result["boundary"] != "returned")
        counts["byte_helper_entries"] += len(result["transactions"])
        counts["byte_helper_returns"] += len(result["returned"])
        counts["vrm_callback_entries"] += result["getter_calls"]
        counts["vrm_callback_returns"] += result["getter_returns"]
        counts["qt_setter_calls_observed"] += result["qt_setters"]
        counts["rail_setter_calls_observed"] += len(result["rail_setters"])
        return result
    for n in range(256):
        raw = [n, (3*n+1) & 255, 255-n, (n+128) & 255, (5*n+7) & 255]
        case = sample(f"raw-{n:02x}", raw)
        case["statuses"] = [[128 | ((11*n + 13*i + 7) & 127)] for i in range(len(RAILS))]
        result = observe(case, prior)
        domain.append([raw, case["statuses"], result["staged"], result["display_in_read_order"], result["rail_setters"]])
        for values, v in zip(covered_raw, result["returned"], strict=True):
            values.add(v)
        for values, tx in zip(covered_status, result["transactions"], strict=True):
            values.add(tx["polls"][0])
    for case in examples():
        result = observe(case, prior)
        scans.append({"case": case["name"], "observed": compact(result)})
        if case["name"] in ("ordinary", "independent-delayed-reads", "poll-51-ready-reissues"):
            witnesses.append({"case": case["name"], "transactions": result["transactions"]})
    # Keep the actual Qt-boundary state from one complete refresh in the same synthetic window.
    first = sample("chained-prior-refresh", (0x83, 0x91, 0x21, 0xa1, 0x42))
    before = observe(first, prior)
    second = sample("chained-next-prefix", (0, 0x80, 0xff, 0, 1), cut_before_setter=16)
    after = observe(second, before["display_in_read_order"])
    chain = {"prior": compact(before), "following": compact(after)}
    require(all(len(v) == 256 for v in covered_raw) and all(len(s) == 128 for s in covered_status),
            "incomplete raw-byte or bit-7-set status domain")
    counts["raw_domain_cases"], counts["named_cases"], counts["chained_cases"] = len(domain), len(scans), 2
    spans = []
    for role, (start, size) in ((k, spec[k]) for k in ("panel", "byte")):
        code = image.read(start, size)
        all_pcs = {pc for pc, *_ in Cs(CS_ARCH_X86, CS_MODE_64).disasm_lite(code, start)}
        visited = machine.coverage[role]
        require(visited.keys() <= all_pcs, "instruction trace escaped the original span")
        spans.append(dict(name="w890_mb::refresh" if role == "panel" else "Rd_ECSMB_Byte",
                          rva=hex(start), size=size, sha256=hashlib.sha256(code).hexdigest(),
                          static_instructions=len(all_pcs), distinct_executed_instructions=len(visited),
                          executed_instructions=sum(visited.values())))
    return dict(sha256=hashlib.sha256(image.data).hexdigest(), image_base=hex(image.base), functions=spans,
                instructions=anchors, widget_bindings_in_read_order=fields,
                original_execution_counts=dict(counts),
                unique_raw_inputs_per_rail=[len(v) for v in covered_raw],
                unique_immediate_ready_statuses_per_rail=[len(v) for v in covered_status],
                full_domain_results_sha256=ser_digest(domain), named_cases=scans, chained_refreshes=chain,
                transaction_witnesses=witnesses), domain


@contextmanager
def reference_elf(args):
    if args.elf:
        yield args.elf
        return
    # The shared Qt formatter takes a filesystem path. Unpack this single member on the project drive.
    scratch = args.scratch or ROOT / ".tmp-codex/r7-12_b_w890/tmp"
    scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=scratch, prefix="w890-qt-") as td:
        elf = Path(td) / "octool.elf"
        with ZipFile(args.linux_zip) as archive, archive.open("octool-linux/octool") as src, elf.open("wb") as dst:
            shutil.copyfileobj(src, dst)
        yield elf


def build(args):
    with reference_elf(args) as elf_path:
        elf = EVIDENCE["Source"]("elf", elf_path.read_bytes())
        elf_decimal = ElfDecimalNumber(elf_path)
        pe = EVIDENCE["Source"]("windows", args.windows.read_bytes())
        pe_decimal = PeDecimalNumber(args.qt_core or args.windows.with_name("Qt5Core.dll"))
        linux, elf_domain = investigate(elf, ELF, elf_decimal)
        windows, pe_domain = investigate(pe, PE, pe_decimal)
    windows["qt_imports"] = pe_imports(pe)
    require(elf_domain == pe_domain, "ELF/PE value or named Qt publication difference")
    require(elf_decimal.rendered == pe_decimal.rendered, "packaged PE Qt and linked ELF Qt differ")
    require(linux["named_cases"] == windows["named_cases"] and linux["chained_refreshes"] == windows["chained_refreshes"],
            "ELF/PE capture-boundary difference")
    counts = {k: v + windows["original_execution_counts"][k] for k, v in linux["original_execution_counts"].items()}
    counts["source_byte_windows"] = len(linux["instructions"]) + len(windows["instructions"])
    counts["source_function_digests"] = len(linux["functions"]) + len(windows["functions"])
    counts["traced_panel_and_helper_instructions"] = sum(s["executed_instructions"] for source in (linux, windows)
                                                        for s in source["functions"])
    counts["unique_elf_qt_integer_format_replays"] = len(elf_decimal.rendered)
    counts["unique_pe_qt_integer_format_replays"] = len(pe_decimal.rendered)
    counts["original_replays"] = counts["panel_invocations"] + len(elf_decimal.rendered) + len(pe_decimal.rendered)
    qt_entry_spans = {}
    for role, img, rva, size in (("linked_elf_qt", elf, ELF["number"], 0x6d),
                                 ("qt5core_dll", pe_decimal.image, pe_decimal.rva, pe_decimal.size)):
        qt_entry_spans[role] = dict(sha256=hashlib.sha256(img.data).hexdigest(), image_base=hex(img.base),
                                    function=dict(name="QString::number(int, int)", rva=hex(rva), size=size,
                                                  sha256=hashlib.sha256(img.read(rva, size)).hexdigest()))
    counts["source_function_digests"] += len(qt_entry_spans)
    return dict(schema="octool.r7.w890-b.original.v1", platform="W890", track="B", action="board-ec-rails-refresh",
                compared_baseline="ef08469", hardware_accessed=False, counts=counts,
                source=dict(elf=linux, windows=windows),
                named_input_corpus=list(examples()),
                legacy_quirk=["w790_rail_ec_byte_timeout"],
                shared_quirk_basis="The R4 W790 marker names the very same Rd_ECSMB_Byte ELF symbol. This W890 board "
                "calls it five times; the Windows build was independently replayed at RVA 0x28db10.",
                qt_formatters=dict(sources=qt_entry_spans, windows_crt_callbacks=dict(sorted(pe_decimal.calls.items())),
                                   export=PE_EXPORTS["number"].decode(), signed_decimal_values=len(elf_decimal.rendered),
                                   ordered_pairs_sha256=ser_digest(sorted(elf_decimal.rendered.items()))),
                capture_semantics="Register callbacks supply five independent finite sequences of status bytes and data. "
                "In read order the commands are 22/01, 22/02, 20/03, 20/02, 20/01 (hex). "
                "Both original functions stage base plus ten times a signed-magnitude byte, then call fourteen VRM getters. "
                "The last five of nineteen setters publish raw-read indexes 1,0,2,3,4. Both raw zeros 00/80 display the base.",
                polling="At the selected boundaries both images launch fixed byte command 7 and poll register 1, testing "
                "bit 7 only. Ready on sample 51 reissues the fixed setup. Otherwise completion or the 52-poll limit "
                "takes data register 4. Delay argument 100 is recorded without waiting. The PE explicitly sends selector "
                "FF/00 once per byte helper before register 2/3/0. ELF banked EC calls pass zero as their bank argument. "
                "These two callback layers do not establish differences in physical bus traffic.",
                previous_evidence="rails-refresh and replay-board-boundaries.py verified final helper bytes on ELF "
                "prefix/tail slices. R6 used mock byte getters for the Vcore2 path. This replay joins the real byte "
                "helper and full ordinary panel on both binaries and follows retained labels across bounded capture stops.",
                boundaries="VRM return values are distinct mock integers. QLabel receivers and QString storage are "
                "synthetic. Each format ABI boundary uses a cached replay of that build's original "
                "QString::number(int,10) with its locale and a memory-only allocator. PE Qt import, DLL export, "
                "signed input and UTF-16 text are independently checked. "
                "A missing status/data sample or a cut at a setter/getter stops observation, without asserting an "
                "original exception or later behavior. Registers are simulated. Physical units, freshness and real EC "
                "timing are unmeasured.",
                risk_tier="Fixed readback and display replay. No native application or driver execution.",
                count_scope="Panel invocations include completed and observation-limited replays. Byte helper entries "
                "are nested within them; Qt formatter replays are separate. Dynamic instruction counts cover only the "
                "two archived application spans on each image. The 256-case combined vectors span all 256 data bytes "
                "and all 128 immediate-ready status bytes in each rail, using fixed permutations.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", type=Path)
    parser.add_argument("--linux-zip", type=Path, default=ROOT / "dist/octool-linux.zip")
    parser.add_argument("--windows", type=Path, default=ROOT.parent / "octool-windows/Tool.exe")
    parser.add_argument("--qt-core", type=Path, help="the fixed Qt5Core.dll; defaults to its location next to Tool.exe")
    parser.add_argument("--scratch", type=Path, help="project-local temporary directory for the ZIP member")
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument("--output", type=Path)
    group.add_argument("--check", type=Path)
    args = parser.parse_args()
    report = build(args)
    data = (json.dumps(report, ensure_ascii=False, indent=2) + "\n").encode()
    if args.output:
        args.output.write_bytes(data)
    else:
        require(args.check.read_bytes().replace(b"\r\n", b"\n") == data, "W890 R7-B evidence differs")
    print(json.dumps(report["counts"], sort_keys=True))


if __name__ == "__main__":
    main()

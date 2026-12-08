#!/usr/bin/env python3
"""Replay the normal Qt menu attachment, visibility and board-selection branches of OCTool 1506."""
import argparse
from collections import Counter
from functools import lru_cache
import hashlib
import itertools
import json
from pathlib import Path
import runpy
import struct
import subprocess
from zipfile import ZipFile

from capstone import Cs, CS_ARCH_X86, CS_MODE_64
from capstone.x86_const import X86_OP_IMM, X86_OP_MEM, X86_REG_RIP
import unicorn as uc
from unicorn import x86_const as xr


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
SOURCES = runpy.run_path(str(HERE / "check-r4-evidence.py"))
MENU = runpy.run_path(str(HERE / "emulate-legacy-menu-routing.py"))
DISPATCH = MENU["base"]
MASK = (1 << 64) - 1
STACK, UI, WINDOW, OBJECTS, HEAP, STOP, IMPORTS = (
    0x70010000, 0x71000000, 0x71001000, 0x72000000, 0x73000000, 0x74000000, 0x75000000)
ACTIONS = ("actionW790_MB", "actionAM5_MB_2", "actionADL_MB", "actionMemory_Timings",
           "actionControls", "actionVRM", "actionAMD_Monitor", "actionAMD_Vermeer_PM")
BASELINE = "ef0846966ca380b03d87546c1da618b506dde429"
BOARDS = {
    "w790": ("Pro WS W790-ACE", 0x8086),
    "w890": ("Pro WS W890E-SAGE SE", 0x8086),
    "wrx90": ("Pro WS WRX90E-SAGE SE", 0x1022),
    "trx50": ("Pro WS TRX50-SAGE WIFI", 0x1022),
    "z790": ("ROG MAXIMUS Z790 HERO", 0x8086),
    "x870e": ("ProArt X870E-CREATOR WIFI", 0x1022),
}
CONFIG = {
    "elf": dict(setup=(0x8e09e0, 0x8e416b), translate=(0x8de4c0, 0x8e09d3),
                attach=(0x8e2615, 0x8e2d41), init=(0x8e4267, 0x8e515b),
                accepted=0x8e4ea9, rejected=0x8e42b8, attach_reg="r12",
                meta=(0x167f2a0, 0x167ea60, 0xa72e00, 0x167e900), autoconnect=0x8e2d4f),
    "pe": dict(setup=(0xbe78d0, 0xbea5b6), translate=(0xbe5c40, 0xbe78d0),
               attach=(0xbe9e61, 0xbea58b), init=(0xbd96d1, 0xbda708),
               accepted=0xbda708, rejected=0xbd96da, attach_reg="rsi",
               meta=(0, 0x109c7a0, 0xd97800, 0xd979f0), autoconnect=0xbea5af),
}


def require(condition, label):
    if not condition:
        raise ValueError(label)


def sha(data):
    return hashlib.sha256(data).hexdigest()


class Image:
    def __init__(self, edition, raw):
        self.edition = edition
        self.reader = SOURCES["Source"]("windows" if edition == "pe" else "elf", raw)
        self.dis = Cs(CS_ARCH_X86, CS_MODE_64)
        self.dis.detail = True
        self.config = CONFIG[edition]
        self.evidence = {}

    def read(self, address, size):
        return self.reader.read(address, size)

    def string(self, address):
        return self.read(address, 180).split(b"\0", 1)[0].decode("ascii")

    @lru_cache(maxsize=None)
    def code(self, lo, hi):
        return list(self.dis.disasm(self.read(lo, hi - lo), lo))

    def span(self, name, lo, hi):
        self.evidence[name] = dict(rva=hex(lo), size=hi-lo, sha256=sha(self.read(lo, hi-lo)))


def target(ins):
    op = ins.operands[-1]
    if op.type == X86_OP_IMM:
        return op.imm
    if op.type == X86_OP_MEM and op.mem.base == X86_REG_RIP:
        return ins.address + ins.size + op.mem.disp
    return None


def memory_operand(ins, reg, destination=False):
    if ins.mnemonic != "mov" or len(ins.operands) != 2:
        return None
    op = ins.operands[0 if destination else 1]
    if op.type == X86_OP_MEM and ins.reg_name(op.mem.base) == reg and op.size == 8:
        return op.mem.disp
    return None


def literal_reference(image, ins, reg):
    if ins.mnemonic != "lea" or ins.reg_name(ins.operands[0].reg) != reg:
        return None
    address = target(ins)
    if address is None:
        return None
    try:
        return image.string(address)
    except (UnicodeDecodeError, ValueError):
        return None


def definitions(image):
    pe = image.edition == "pe"
    cfg = image.config
    setup = image.code(*cfg["setup"])
    lookup = {}
    setter = 0xf87978 if pe else 0x1532bc0
    for index, ins in enumerate(setup):
        name = literal_reference(image, ins, "rdx" if pe else "rsi")
        if not name or not name.startswith(("action", "menu")):
            continue
        member = next((m for prev in reversed(setup[max(0, index-14):index])
                       if (m := memory_operand(prev, cfg["attach_reg"], True)) is not None), None)
        bound = next((x for x in setup[index+1:index+10] if x.mnemonic == "call" and target(x) == setter), None)
        if member is not None and bound:
            lookup[member] = dict(name=name, definition=hex(ins.address), setObjectName=hex(bound.address))
    # Qt retranslateUi loads the member and the original translatable source string for every setter.
    trans = image.code(*cfg["translate"])
    for index, ins in enumerate(trans):
        if ins.mnemonic != "call" or target(ins) not in (
                (0xf885e0, 0xf88620) if pe else (0xd06940, 0xe00860)):
            continue
        before = trans[max(0, index-20):index]
        member = next((m for prev in reversed(before)
                       if (m := memory_operand(prev, "rdi" if pe else "rbx")) is not None), None)
        caption = next((v for prev in reversed(before)
                        if (v := literal_reference(image, prev, "r8" if pe else "rdx")) is not None), None)
        if member in lookup and caption is not None:
            lookup[member].update(caption=caption, setText=hex(ins.address))
    return lookup


class Machine:
    """Only explicitly added original instruction intervals or synthetic callbacks may execute."""
    def __init__(self, image):
        self.image = image
        self.pe = image.edition == "pe"
        self.cpu = uc.Uc(uc.UC_ARCH_X86, uc.UC_MODE_64)
        self.pages, self.ranges, self.callbacks, self.endpoints = set(), [], {}, {}
        self.end, self.steps, self.heap, self.last_instruction = None, 0, HEAP, 0
        self.put(STACK-0x10000, bytes(0x20000))
        self.put(UI, bytes(0x2000))
        self.put(HEAP, bytes(0x10000))
        self.put(STOP, b"\xc3")
        self.set("rsp", STACK-8)
        self.qword(STACK-8, STOP)
        self.argregs = ("rcx", "rdx", "r8", "r9") if self.pe else ("rdi", "rsi", "rdx", "rcx")
        self.cpu.hook_add(uc.UC_HOOK_CODE, self.step)
        self.cpu.hook_add(uc.UC_HOOK_MEM_READ_UNMAPPED, self.read_original_page)

    def put(self, addr, data):
        for page in range(addr & ~4095, (addr+len(data)+4095) & ~4095, 4096):
            if page not in self.pages:
                self.cpu.mem_map(page, 4096)
                self.pages.add(page)
        self.cpu.mem_write(addr, data)

    def read_original_page(self, cpu, access, addr, length, value, data):
        page = addr & ~4095
        for start, size, off in self.image.reader.ranges:
            if start <= addr < start + size:
                low, high = max(page, start), min(page + 4096, start + size)
                self.put(low, self.image.read(low, high-low))
                return True
        return False

    def reg(self, name):
        return self.cpu.reg_read(getattr(xr, "UC_X86_REG_"+name.upper()))

    def set(self, name, value):
        self.cpu.reg_write(getattr(xr, "UC_X86_REG_"+name.upper()), value & MASK)

    def args(self):
        return tuple(self.reg(r) for r in self.argregs)

    def mem(self, addr, size):
        return bytes(self.cpu.mem_read(addr, size))

    def word(self, addr):
        return struct.unpack("<Q", self.mem(addr, 8))[0]

    def qword(self, addr, value):
        self.put(addr, struct.pack("<Q", value))

    def cstring(self, addr):
        if addr < UI:
            return self.image.read(addr, 180).split(b"\0", 1)[0]
        return self.mem(addr, 180).split(b"\0", 1)[0]

    def code(self, lo, hi):
        self.put(lo, self.image.read(lo, hi-lo))
        self.ranges.append((lo, hi))

    def alloc(self, n):
        require(n < 0x1000, ("bounded allocation", n))
        addr = self.heap
        self.heap += (max(n, 1) + 15) & ~15
        require(self.heap < HEAP+0xf000, "memory fixture exhausted")
        return addr

    def cpp(self, addr, value):
        raw = value.encode("ascii")
        require(len(raw)<160, "ordinary fixture string")
        if self.pe:
            ptr = addr if len(raw)<16 else self.alloc(len(raw)+1)
            self.qword(addr+16, len(raw))
            self.qword(addr+24, max(15, len(raw)))
            if ptr != addr:
                self.qword(addr, ptr)
        else:
            ptr = addr+16 if len(raw)<16 else self.alloc(len(raw)+1)
            self.qword(addr, ptr)
            self.qword(addr+8, len(raw))
            if ptr != addr+16:
                self.qword(addr+16, len(raw))
        self.put(ptr, raw+b"\0")
        return addr

    def hook(self, address, callback):
        self.put(address, b"\xc3")
        self.callbacks[address] = callback

    def iat(self, entry, callback):
        address = IMPORTS + (entry & 0xffff)*2
        self.qword(entry, address)
        self.hook(address, callback)

    def step(self, cpu, pc, size, data):
        if pc in self.endpoints:
            self.end = self.endpoints[pc]
            cpu.emu_stop()
        elif pc in self.callbacks:
            sp = self.reg("rsp")
            after = self.word(sp)
            out = self.callbacks[pc](*self.args())
            if out is not None:
                self.set("rax", out)
            self.set("rsp", sp+8)
            self.set("rip", after)
        else:
            require(any(lo <= pc < hi for lo, hi in self.ranges), ("unbound instruction", hex(pc)))
            self.steps += 1
            self.last_instruction = pc

    def run(self, start, stops):
        self.endpoints = stops
        for addr in stops:
            if addr & ~4095 not in self.pages:
                self.put(addr, b"\xc3")
        try:
            self.cpu.emu_start(start, (1<<63)-1, count=60000)
        except uc.UcError as exc:
            raise ValueError(("original replay", self.image.edition, hex(start),
                              hex(self.last_instruction), hex(self.reg("rip")), str(exc))) from exc
        require(self.end is not None, ("instruction budget", hex(start), hex(self.reg("rip"))))
        return self.end


def qt_metadata(image, names):
    strings, meta, router, dispatch = image.config["meta"]
    pe = image.edition == "pe"
    if pe:
        # The pointers in QMetaObject identify the adjacent string/metadata tables.
        marker = struct.pack("<QQ", image.reader.base+meta, image.reader.base+router)
        raw = image.reader.data
        pos = raw.index(marker)
        require(raw.find(marker, pos+1) == -1, "unique MainWindow metaobject")
        strings = struct.unpack_from("<Q", raw, pos-8)[0]-image.reader.base
    header = struct.unpack("<14I", image.read(meta, 56))
    require(header[0] in (7, 8), "Qt5 metadata")
    result = {}
    for index in range(header[4]):
        record = meta+header[5]*4+index*20
        name_index, argc, _, _, _ = struct.unpack("<5I", image.read(record, 20))
        desc = strings+24*name_index
        _, length, _, _, displacement = struct.unpack("<iIIIq", image.read(desc, 24))
        name = image.read(desc+displacement, length).decode()
        if name not in names:
            continue
        require(argc == 0, name)
        kind = "I" if pe else "i"
        case = struct.unpack("<"+kind, image.read(dispatch+4*index,4))[0]
        if not pe:
            case += dispatch
        jmp, = image.code(case, case+5)
        require(jmp.mnemonic == "jmp", (name, hex(case)))
        result[name] = dict(index=index, router=hex(router), method_record=hex(record),
                            case=hex(case), slot=hex(target(jmp)))
    require(result.keys() == names, "registered six-board slots")
    return result


def original_tls(m):
    m.put(0x76000000, bytes(4096))
    m.set("fs_base", 0x76000000)


def menus(image):
    m = Machine(image)
    cfg = image.config
    fields = definitions(image)
    by_name = {v["name"]: off for off, v in fields.items()}
    require(all(n in by_name for n in ACTIONS+("menuBar",)), ("UI definitions", image.edition, by_name))
    methods = qt_metadata(image, {"on_"+n+"_triggered" for n in ACTIONS})
    for off in range(0, 0x320, 8):
        m.qword(UI+off, OBJECTS+off*16)
    m.set(cfg["attach_reg"], UI)
    start, finish = cfg["attach"]
    m.code(start, finish)
    edges = {}

    def attach(menu_obj, child, *_):
        parent, action = (menu_obj-OBJECTS)//16, (child-OBJECTS)//16
        require(menu_obj == OBJECTS+parent*16 and child == OBJECTS+action*16, "ordinary Qt member")
        site = m.word(m.reg("rsp")) - (6 if m.pe else 5)
        edges[action] = (parent, site)
    hook = m.iat if m.pe else m.hook
    hook(0xf88618 if m.pe else 0xe00850, lambda menu_obj, *_: menu_obj)
    hook(0xf88588 if m.pe else 0xd38040, attach)
    m.run(start, {finish: "attached"})
    out = {}
    for name in ACTIONS:
        off = by_name[name]
        if off not in edges:
            out[name] = dict(**fields[off], ui_member=hex(off), menu=None,
                             connectSlotsByName=hex(cfg["autoconnect"]),
                             **methods["on_"+name+"_triggered"])
            continue
        parent, site = edges[off]
        grandparent, top = edges[parent]
        require(grandparent == by_name["menuBar"], (name, "on menu bar"))
        rec = fields[off]
        require("caption" in rec and "caption" in fields[parent],
                (image.edition, name, "caption", fields[parent]))
        out[name] = dict(**rec, ui_member=hex(off), menu=fields[parent]["name"],
                         menu_caption=fields[parent]["caption"], menu_member=hex(parent),
                         addAction=hex(site), menuBar_addAction=hex(top),
                         connectSlotsByName=hex(cfg["autoconnect"]),
                         **methods["on_"+name+"_triggered"])
    return out, m.steps


def pe_text_callbacks(m, product, manufacturer, vrm):
    observations = dict(identity_reads=[], vrm_probes=0, pci_offsets=[])
    def provide(field, value):
        def get(out, *_):
            observations["identity_reads"].append(field)
            return m.cpp(out, value)
        return get

    def memchr(address, ch, n, _):
        require(0 <= n <= 160, "bounded string search")
        pos = m.mem(address,n).find(bytes([ch & 255]))
        return 0 if pos < 0 else address + pos

    def memcmp(left, right, n, _):
        a, b = m.mem(left,n), m.cstring(right)[:n]
        return (a>b)-(a<b)

    def check_vrm(*_):
        observations["vrm_probes"] += 1
        return vrm
    for addr, fn in ((0x28d440, provide("product", product)), (0x28d580, provide("manufacturer", manufacturer)),
                     (0xe52b64, memchr), (0xe52b6a, memcmp), (0x4afd60, check_vrm),
                     (0xe51c68, lambda *_: None), (0xe52030, lambda *_: None)):
        m.hook(addr, fn)
    m.qword(0x4520ab8, 0)
    return observations


def gate(image, fixture, product, manufacturer, vrm, pe_block=0, pe_nvl=0):
    if image.edition == "elf":
        inputs = dict(board=product, brand=manufacturer, vrm_result=vrm)
        m = MENU["MenuMachine"](fixture, inputs)
        result = m.run("_Z10is_it_asusv")
        require(result["outcome"]=="returned", "ELF manufacturer predicate")
        return dict(accepted=bool(result["return_al"]),
                    identity_reads=["product" if s.startswith("_Z7") else "manufacturer" for s in m.calls
                                    if s in ("_Z7getmoboB5cxx11v","_Z13getmobo_brandB5cxx11v")],
                    vrm_probes=m.calls.count("_Z8checkvrmv"))
    m = Machine(image)
    m.code(0x433fb0, 0x434636)
    m.put(0x4527e9c, struct.pack("<I",pe_block))
    m.put(0x45280b0, struct.pack("<I",pe_nvl))
    obs = pe_text_callbacks(m, product, manufacturer, vrm)
    m.run(0x433fb0, {STOP: "returned"})
    return dict(accepted=bool(m.reg("al")), identity_reads=obs["identity_reads"], vrm_probes=obs["vrm_probes"])


def visibility(image, members, inputs):
    cfg = image.config
    m = Machine(image)
    lo, hi = cfg["init"]
    m.code(lo, hi)
    m.qword(WINDOW+0x38, UI)
    for off in range(0,0x320,8):
        m.qword(UI+off, OBJECTS+off*16)
    seen, removed = {}, {}
    def set_visible(obj, value, *_):
        require(OBJECTS <= obj < OBJECTS+0x3200 and obj%128==0, ("QAction", hex(obj)))
        seen[(obj-OBJECTS)//16] = (bool(value&255), m.word(m.reg("rsp"))-(6 if m.pe else 5))

    def remove(parent, obj, *_):
        require(OBJECTS <= obj < OBJECTS+0x3200, "removed Qt member")
        removed[((parent-OBJECTS)//16, (obj-OBJECTS)//16)] = m.word(m.reg("rsp"))-(6 if m.pe else 5)

    amd = inputs["vendor"] in (0x1002,0x1022)
    common = dict(inputs)
    common.update(amd=amd)
    m.set("rbp", STACK+0x60)
    m.set("rsp", STACK-0x20)
    if m.pe:
        m.set("rdi", WINDOW)
        for addr, val in ((0x44fa7c8, image.read(0x44fa7c8,2)),
                          (0x45280ac, struct.pack("<I", inputs["pe_gnr_at_filter"])),
                          (0x4528840, b"\0"), (0x4527bf0, bytes(4)), (0x454dd70, b"\0")):
            m.put(addr, val)
        pe_text_callbacks(m, inputs["product"], inputs["manufacturer"], inputs["vrm"])
        for addr, pred in ((0x433fb0,"accepted"),(0x4d8d40,"amd"),(0x278110,"arl"),
                           (0x278140,"gnr"),(0x5f790,"shimada"),(0x5f730,"granite")):
            m.hook(addr,lambda *_, key=pred: int(common.get(key,False)))
        m.hook(0x4e5d80, lambda *_: 0)  # Ancillary startup dialog predicate.
        m.iat(0xf88918, remove)
        m.iat(0xf88920, set_visible)
        m.iat(0xf88618, lambda menu, *_: menu)
    else:
        original_tls(m)
        m.set("r14", WINDOW)
        m.set("rbx", WINDOW)
        m.put(0x1c71508, image.read(0x1c71508,2))
        m.put(0x1c7c500, bytes(0x180))
        for addr, pred in ((0x4b9e10,"amd"),(0x378ba0,"arl"),(0x390410,"gnr"),(0x378b30,"adl"),
                           (0x378aa0,"nvl"),(0x3b2000,"accepted"),(0x21e290,"pheonix"),
                           (0x225510,"granite"),(0x225560,"shimada"),(0x2255b0,"gpt")):
            m.hook(addr,lambda *_, key=pred: int(common.get(key,False)))
        m.hook(0x4b9e30, lambda *_: 0)  # No hardware helper is executed.
        m.hook(0x3a2bf0, lambda out,*_: m.cpp(out,inputs["product"]))
        m.hook(0x14ae40, lambda obj, key, pos, n: m.mem(m.word(obj),m.word(obj+8)).find(m.cstring(key)[:n],pos))
        m.hook(0x14a2a0, lambda *_: 0)
        m.hook(0xd37d70, remove)
        m.hook(0xd06dd0, set_visible)
        m.hook(0xe00850, lambda menu, *_: menu)
    state=m.run(lo,{cfg["accepted"]:"ready", cfg["rejected"]:"unsupported warning and exit"})
    result = {}
    for name, row in members.items():
        member = int(row["ui_member"],16)
        menu = int(row["menu_member"],16) if row["menu"] else None
        visible, hidden_at = seen.get(member,(True,None))
        parent_visible, parent_at = seen.get(menu,(True,None))
        cut = removed.get((menu,member))
        result[name] = dict(reachable=state=="ready" and menu is not None and visible and parent_visible and cut is None)
        if hidden_at is not None:
            result[name]["action_visibility_call"] = hex(hidden_at)
        if parent_at is not None:
            result[name]["menu_visibility_call"] = hex(parent_at)
        if cut is not None:
            result[name]["remove_from_owning_menu"] = hex(cut)
    return dict(outcome=state, actions=result)


def pe_panel_names(image, constructors):
    result = {}
    for at, expected in constructors.items():
        for ins in image.code(at, at+180):
            if ins.mnemonic != "lea" or ins.operands[-1].type != X86_OP_MEM:
                continue
            vtable = target(ins)
            if vtable is None:
                continue
            try:
                locator = struct.unpack("<Q", image.read(vtable-8,8))[0]-image.reader.base
                signature, offset, cd, typ, hierarchy, self_rva = struct.unpack("<6I",image.read(locator,24))
                name = image.string(typ+16)
                if (signature==1 and self_rva==locator and offset==0 and name.startswith(".?AV")
                        and name.endswith("@@") and (expected is None or name==".?AV"+expected+"@@")):
                    result[hex(at)] = dict(panel=name[4:-2], vtable_lea=hex(ins.address), type_descriptor=hex(typ))
                    break
            except (ValueError, UnicodeDecodeError):
                pass
        require(hex(at) in result, ("constructor RTTI", expected, hex(at)))
    return result


AMD_CTORS = {0x53ede0:"am5_mb4", 0x53b350:"am5_mb3", 0xce5520:"tr5_mb2", 0xce0000:"tr5_mb", 0x545dc0:"am5_vrm_module"}


def pe_amd_menu(image, inputs):
    m = Machine(image)
    for lo, hi in ((0xbdc3f0,0xbdc831),(0x4d8d40,0x4d8d62),(0x60270,0x602b2),(0x434640,0x434835)):
        m.code(lo,hi)
    obs = pe_text_callbacks(m, inputs["product"], inputs["manufacturer"], inputs["vrm"])
    m.put(0x4527e98, struct.pack("<I",inputs.get("pe_tr5_flag",0)))
    qt_strings, windows, show, titles = {}, {}, [], {}
    def pci(bdf, offset, *_):
        require(bdf == 0 and offset in (0,2), "normal root-bridge observation")
        obs["pci_offsets"].append(offset)
        return inputs["vendor"] if offset==0 else inputs.get("device",0)
    m.hook(0x68d10,pci)
    m.hook(0x506d20,lambda *_: 0)
    m.hook(0xe51c2c,lambda n,*_: m.alloc(n))
    for addr, name in AMD_CTORS.items():
        def ctor(obj,parent,*_,panel=name):
            require(parent==0 and obj not in windows, "new unparented window")
            windows[obj]=dict(panel=panel, constructor_call=hex(m.word(m.reg("rsp"))-5), attributes=[])
            return obj
        m.hook(addr, ctor)
    def convert(ptr, n, *_):
        text=m.cstring(ptr)[:n].decode()
        qt_strings[ptr]=text
        return ptr
    def title(obj, ref, *_):
        titles[obj] = qt_strings[m.word(ref)]
    def shown(obj, *_):
        row = windows[obj]
        if obj in titles:
            row.update(title=titles[obj], member_38=m.mem(obj+0x38,1)[0])
        show.append(row)
    for iat, fn in ((0xf879e0,convert),(0xf8a228,title),(0xf896b0,shown),
                    (0xf89698,lambda obj,key,val,_:windows[obj]["attributes"].append([key,val&255])),
                    (0xf87a10,lambda *_: 0)):
        m.iat(iat,fn)
    out=m.run(0xbdc3f0,{0xbdc42e:"unsupported vendor", STOP:"returned"})
    if out=="returned":
        require(all(w["attributes"]==[[76,1],[55,1]] for w in show) and len(show)==len(windows),
                "show and two attributes on every PE panel")
    return dict(windows=show, outcome=out, identity_reads=obs["identity_reads"], pci_offsets=obs["pci_offsets"])


def identity_field(image, manufacturer, product, field, reversed_indices=False):
    """Read a baseboard record from a complete, synthetic SMBIOS string set."""
    m = Machine(image)
    record = HEAP+0x4000
    indices = (2, 1) if reversed_indices else (1, 2)
    values = (product, manufacturer) if reversed_indices else (manufacturer, product)
    # One ordinary type 1 entry precedes the Linux table's type 2 entry.
    system = bytes([1,8,1,0,1,2,0,0])+b"System maker\0Unrelated system product\0\0"
    baseboard = bytes([2,15,2,0,*indices,0,0,0,0,0,0,0,0,0])+b"\0".join(values)+b"\0\0"
    m.put(record,system+baseboard+bytes([127,4,0xff,0xff,0,0]))
    if m.pe:
        # Enter after an ordinary firmware-table reply and stop at the first ordinary
        # type 2 assignment. No enumeration after that assignment is part of the observation.
        pos = record+len(system)
        start, stop = (0x28d4f5,0x28d520) if field=="product" else (0x28d635,0x28d660)
        m.code(start,stop)
        m.code(0x28d3b0,0x28d43b)
        m.set("rbx",pos)
        m.set("rsi",UI)
        m.run(start,{stop:"type 2 assignment"})
        ptr, size=m.reg("rdx"),m.reg("r8")
        return m.mem(ptr,size).decode("ascii")
    original_tls(m)
    m.put(0x1c7c5e0,bytes(16))
    for lo,hi in ((0x3a2e50,0x3a2f02),(0x3a2f10,0x3a2f7e),(0x3a2f80,0x3a307a)):
        m.code(lo,hi)
    m.hook(0x14ab50, lambda text,*_:len(m.cstring(text)))
    m.hook(0x14ddd0, lambda n,*_:m.alloc(n))
    def copy(dst,src,n,_):
        m.put(dst,m.mem(src,n))
        return dst
    m.hook(0x14c610,copy)
    for reg,value in (("rdi",record),("rsi",len(system+baseboard)+6),("rdx",3),("rcx",0x0305),
                      ("r8",0),("r9",int(field=="product"))):
        m.set(reg,value)
    m.run(0x3a2f80,{STOP:"returned"})
    return m.cstring(m.reg("rax")).decode("ascii")


def activation_cases(image, bindings):
    records={}
    pe=image.edition=="pe"
    for name, info in bindings.items():
        m=Machine(image)
        if pe:
            m.code(0xd97800,0xd979ed)
            m.put(0xd979f0,image.read(0xd979f0,89*4))
            m.set("rcx",WINDOW)
            m.set("r8",info["index"])
        else:
            m.code(0xa72e00,0xa72e21)
            m.code(0xa72b30,0xa72df6)
            m.put(0x167e900,image.read(0x167e900,84*4))
            m.set("rdi",WINDOW)
            m.set("rdx",info["index"])
        m.run(int(info["router"],16),{int(info["slot"],16):name})
        records[name]=m.steps
    return records


def auxiliary_info(image, members):
    """Disassemble the normal client, timing and VRM menu routes to their actual constructors."""
    locations = {
        "elf": {
            "MainWindow in QApplication": [(0x217d44,0x8e4170),(0x217d4c,0xd3fdc0),(0x217d51,0xd0ae00),
                                           (0x8e421d,0x8e09e0)],
            "DMI primary source": [(0x3a2c1c,0x3a3390),(0x3a2d09,0x3a3390),(0x3a33ee,0x3a3840),
                                   (0x3a35e9,0x3a32d0),(0x3a3031,None),(0x3a305a,0x3a2f10),
                                   (0x3a2f60,None),(0x3a2f70,None)],
            "AMD Monitor": [(0x8e5c80,0x21e210),(0x8e5cce,0x2c7910),(0x8e5cdb,0x2365c0),
                            (0x8e5d01,0x6c3180),(0x8e5eff,0x6c5d50)],
            "Z client board": [(0x8e6597,0x6a5af0), (0x8e65fa,0x504840), (0x8e6660,0x6605d0)],
            "Intel Controls": [(0x8ec1e0,None)],
            "X870 Raw VRM": [(0x8e83ab,0x3b22a0),(0x8e83b8,0x43bc10),(0x8e83d7,0x21e210),
                             (0x8e9ea3,0x3a2bf0),(0x8e9eb9,0x14ae40),(0x8ea013,0x14a4a0),
                             (0x8e9fab,0xa1da00),(0x8e9fbb,0xd3fdc0)]},
        "pe": {
            "MainWindow in QApplication": [(0xbd8a58,0xbd9630),(0xbd8a65,0xf896b0),(0xbd8a6b,None),
                                          (0xbd96a0,0xbe78d0)],
            "SMBIOS firmware table": [(0x28d497,0xf86270),(0x28d4ac,0xf86270),
                                      (0x28d4f5,None),(0x28d4fa,None),(0x28d501,0x28d3b0),
                                      (0x28d5d7,0xf86270),(0x28d5ec,0xf86270),(0x28d63a,None)],
            "AMD Monitor": [(0xbdc9d4,0x60270),(0xbdcac2,0x7b460),(0xbdcad3,0x244060),
                            (0xbdcb0b,0x54fa70),(0xbdca7e,0x5522a0)],
            "Z client board": [(int(members["actionADL_MB"]["slot"],16),None)],
            "Intel Controls": [(0xbddd1a,0x4c83c0),(0xbddd25,0x2780a0),(0xbddd2e,0x4e87d0),
                               (0xbddd4b,0x8030c0),(0xbddd68,0x7eb760)],
            "X870 Raw VRM": [(0xbe4132,0x434640),(0xbe429f,0x4afd60),(0xbe4c11,0x60270),
                             (0xbe4c32,0x28d440),(0xbe4c75,0x4a380),(0xbe4ca4,0x4a380),
                             (0xbe5064,0xd4b370),(0xbe506f,0xf896b0)]}
    }
    out={}
    for group, regions in locations[image.edition].items():
        items=[]
        for address,dest in regions:
            ins = image.code(address,address+16)[0]
            if dest is not None:
                require(ins.mnemonic=="call" and target(ins)==dest,(group,hex(address)))
            items.append(dict(rva=hex(address), bytes=ins.bytes.hex(), instruction=ins.mnemonic+" "+ins.op_str))
        out[group]=items
    refs=([0x8e9eb2,0x8ea009,0x8e9ed0,0x8e9ee7,0x8e9efb,0x8e9f0f] if image.edition=="elf" else
          [0xbe4c61,0xbe4c97,0xbe4f7b,0xbe4f8d,0xbe4f9f,0xbe4fb1])
    labels=[]
    for ref,expected in zip(refs,("X670","X870","VCore","SOC","VDDIO","VMisc")):
        ins=image.code(ref,ref+16)[0]
        require(ins.mnemonic=="lea" and image.string(target(ins))==expected,("VRM literal",hex(ref)))
        labels.append(dict(lea=hex(ref),literal_rva=hex(target(ins)),value=expected))
    out["Raw VRM original board keys and rail captions"]=labels
    return out


def ordinary_vrm(image, inputs):
    """Replay from the menu entry to a selected label block or earlier independent constructor branch."""
    m=Machine(image)
    product=inputs["product"]
    var=inputs.get
    if m.pe:
        m.code(0xbe27d0,0xbe5133)
        m.code(0x434640,0x434835)
        m.code(0x60270,0x602b2)
        pe_text_callbacks(m,product,"",var("vrm",1))
        m.put(0x45280ac,struct.pack("<II",var("gnr",0),0))
        m.put(0x4527e98,struct.pack("<I",var("pe_tr5_flag",0)))
        m.hook(0x68d10,lambda bdf,off,*_: (var("vendor",0x1022) if off==0 else var("device",0)))
        m.hook(0x506d20,lambda *_: None)
        def search(text,n,pos,needle):
            length=m.word(m.reg("rsp")+0x28)
            return m.mem(text,n).find(m.cstring(needle)[:length],pos)
        m.hook(0x4a380,search)
        start=0xbe27d0
        stops={0xbe4f7b:"four X670/X870 labels",0xbe4cb3:"next board test",0xbe413f:"AYW branch",
               0xbe42a8:"unsupported VRM",0xbe50b3:"TR5 branch"}
    else:
        m.code(0x8e7e70,0x8ea7b3)
        original_tls(m)
        m.put(0x1c7c630,b"\0")
        m.put(0x1c7c502,bytes([bool(var("shimada",0))]))
        m.hook(0x3b22a0,lambda *_:int(all(x in product for x in ("850","AYW","OC"))))
        m.hook(0x43bc10,lambda *_:var("vrm",1))
        m.hook(0x21e210,lambda *_:int(var("tr5_bdf",-1)!=-1))
        m.hook(0x3a2bf0,lambda out,*_:m.cpp(out,product))
        def search(obj,needle,pos,n):
            word=m.cstring(needle)
            return m.mem(m.word(obj),m.word(obj+8)).find(word,pos)
        m.hook(0x14ae40,search)
        m.hook(0x14a4a0,search)
        start=0x8e7e70
        stops={0x8e9ec8:"four X670/X870 labels",0x8ea022:"next board test",0x8e8960:"AYW branch",
               0x8e94d0:"unsupported VRM",0x8e83f0:"TR5 branch"}
    return m.run(start,stops)


def monitor_window(image, inputs, topology_bytes):
    """Trace the visible AMD Monitor action through the generic logger to its first panel."""
    m=Machine(image)
    calls=[]
    def topology(out,*_):
        offset=0x38 if m.pe else 0x40
        m.qword(out+offset,HEAP+0x9000)
        m.qword(out+offset+8,HEAP+0x9000+topology_bytes)
        return out
    def logger(obj,*_):
        calls.append("logger constructor")
        return obj
    def start_logger(obj,*_):
        calls.append("start monitor")
        return 33
    if m.pe:
        m.code(0xbdc9c0,0xbdcb1c)
        m.code(0x60270,0x602b2)
        m.put(0x4527e98,struct.pack("<I",inputs.get("pe_tr5_flag",0)))
        m.hook(0x68d10,lambda bdf,off,*_: inputs["vendor"] if off==0 else inputs["device"])
        m.hook(0x506d20,lambda *_:None)
        m.hook(0x4b8440,topology)
        m.hook(0xe51c2c,lambda n,*_:m.alloc(n))
        m.hook(0xe50b2e,lambda obj,*_:obj)  # mutex constructor boundary
        m.hook(0x7b460,logger)
        m.hook(0x244060,start_logger)
        start=0xbdc9c0
        stops={0x54fa70:"amd_am3",0x5522a0:"amd_am4"}
    else:
        original_tls(m)
        m.code(0x8e5c50,0x8e5f4a)
        m.hook(0x4cdad0,topology)
        m.hook(0x21e210,lambda *_:int(inputs.get("tr5_bdf",-1)!=-1))
        m.hook(0x14c6b0,lambda n,*_:m.alloc(n))
        m.hook(0x2c7910,logger)
        m.hook(0x2365c0,start_logger)
        start=0x8e5c50
        stops={0x6c3180:"amd_am3",0x6c5d50:"amd_am4"}
    selected=m.run(start,stops)
    require(calls==["logger constructor","start monitor"] and m.args()[3]==33,
            "monitor result supplied to the first window")
    return selected


INTEL_CTORS = {
    0xd5acb0:"w790_mb",0xd5f260:"w790_vrm_module",0xd65920:"w890_mb",0xd6a820:"w890_vrm_module",0x7a6330:None,
    0xc30290:"nvl_memtime",0x5d17f0:"arl_memtime",0x7a0600:"gnr_memtime",0x9346b0:"intel_memtime",0x50b660:"adl_timings",
    0x8e9440:"intel_ctl6",0x8cfbf0:"intel_ctl5",0x85eed0:"intel_ctl3",0x8030c0:"intel_ctl2",0x7eb760:"intel_ctl",
    0xc28040:None,0xc2d350:None,0xc21240:None,0xc34a70:None,0x5cbda0:None,0x5453d0:None,0x5d6f20:None,0x507570:"adl_mb"}


def pe_intel(image, constructors, action, inputs):
    m=Machine(image)
    cfg={"actionControls":(0xbddae0,0xbdddc0), "actionMemory_Timings":(0xbe0900,0xbe0af5),
         "actionW790_MB":(0xbe5960,0xbe5b74), "actionADL_MB":(0xbdc040,0xbdc3e7)}
    lo,hi=cfg[action]
    m.code(lo,hi)
    m.code(0x4d8d40,0x4d8d62)
    m.put(0x45280ac,struct.pack("<II",int(inputs.get("gnr",False)),int(inputs.get("nvl",False))))
    m.put(0x4528840,bytes([bool(inputs.get("arl"))]))
    pe_text_callbacks(m,inputs["product"],"",inputs.get("vrm",1))
    m.set("rcx",WINDOW)
    m.hook(0xe51c2c,lambda n,*_:m.alloc(n))
    callbacks={0x68d10:lambda *_:inputs["vendor"],0x2780a0:lambda *_:bool(inputs.get("adl")),
               0x278220:lambda *_:bool(inputs.get("rkl")),0x4e87d0:lambda *_:inputs.get("hedt_bdf",-1),
               0x1eae50:lambda *_:1,0x4b8240:lambda ptr,*_:ptr,0x4ca7e0:lambda *_:None,
               0x4f14f0:lambda *_:int(inputs.get("pe_extra_probe",False))}
    def cores(obj,*_):
        m.put(obj+0x2c,struct.pack("<I",inputs.get("cores",24)))
        return obj
    callbacks[0x4c83c0]=cores
    for addr,fn in callbacks.items():
        m.hook(addr,fn)
    by_obj={}
    for addr in INTEL_CTORS:
        def ctor(obj,parent,*_,rva=addr):
            by_obj[obj]=constructors[hex(rva)]["panel"]
            return obj
        m.hook(addr,ctor)
    show=[]
    def shown(obj,*_):
        show.append(by_obj[obj])
    m.iat(0xf896b0,shown)
    m.iat(0xf89698,lambda *_:None)
    m.iat(0xf879e0,lambda text,*_:text)
    m.iat(0xf8a228,lambda *_:None)
    m.iat(0xf87a10,lambda *_:None)
    stops={STOP:"returned"}
    # No window is constructed on the unsupported-message arms.
    stops.update({"actionControls":{0xbddb00:"unsupported"}, "actionMemory_Timings":{0xbe09a1:"unsupported"},
                  "actionW790_MB":{0xbe5976:"unsupported"}, "actionADL_MB":{}}[action])
    out=m.run(lo,stops)
    return dict(outcome=out, windows=show)


def elf_intel(fixture, action, inputs):
    args=dict(inputs,board=inputs["product"])
    if inputs.get("rkl"):
        args["rkl_matches"]={0x4c43:0}
    if action=="actionControls":
        machine=DISPATCH.Machine(fixture,args)
        result=machine.run(DISPATCH.CONTROLS)
        if result["outcome"]=="panel-constructor-boundary":
            return ["intel_ctl"+result["panel"].split("intel_ctl",1)[1].split("C",1)[0]]
        require(result["outcome"]=="returned" and "Not Supported!" in result["qt_texts"],"ELF Controls exit")
        return []
    symbol={"actionW790_MB":MENU["W790"], "actionADL_MB":MENU["ADL"], "actionMemory_Timings":MENU["TIMINGS"]}[action]
    machine=MENU["MenuMachine"](fixture,args)
    require(machine.run(symbol)["outcome"]=="returned", symbol)
    return [p["panel"] for p in machine.panels]


def fixture_data():
    rows=[]
    for key,(product,vendor) in BOARDS.items():
        rows.append(dict(id=key,product=product,manufacturer="ASUSTeK COMPUTER INC.",vendor=vendor,vrm=1,
                         gnr=key=="w890",adl=key=="z790",device=0xa700 if key=="z790" else 0x14a4 if key in
                         ("wrx90","trx50") else 0x14d8 if key=="x870e" else 0x3258 if key=="w890" else 0,
                         cores=24,pe_gnr_at_filter=0,tr5_bdf=0 if key in ("wrx90","trx50") else -1,
                         shimada=key in ("wrx90","trx50"),pe_tr5_flag=0,granite=key=="x870e"))
    return rows


def source_comparison():
    paths={
        "gui/core/board_panel.cpp":("Board disagrees with the original PCI vendor / Granite Rapids selector",
                                    'if (result.board == "z790")', "matchTr5Board(result.pciVendor"),
        "gui/core/board_tr5.cpp":('dmi.find("WRX90E")','dmi.find("TRX50")'),
        "gui/core/r5_trx50_a.cpp":("void checkTr5FallbackRoute", 'inputs.at("tr5_menu_flag")','inputs.at("tr5_bdf")'),
        "gui/core/r6_z790_b.cpp":("Expected original Z790 A700 non-HEDT menu",),
        "gui/main.cpp":('"PM telemetry"','"Memory / Motherboard"','"SMU / curves"'),
        "gui/platformpanels.cpp":('"Original board panel"', '"boardPanelOpen"', "Compare HOB and PM table"),
        "gui/intelmemorypanel.cpp":("Open snapshot",),
        "gui/amdpmpanel.cpp":("Open PM snapshot",),
        "cli/commands.cpp":('} else if (c.name == "board-panel-decode")', '} else if (c.name == "intel-memory-decode")',
                            'const bool offline = c.name == "amd-pm-decode";','c.name == "amd-core-status-decode"'),
    }
    baseline={}
    for path,needles in paths.items():
        stored=subprocess.check_output(["git","show",BASELINE+":"+path],cwd=ROOT)
        lines=stored.decode("utf-8-sig").splitlines()
        baseline[path]=dict(sha256=sha(stored), lines={needle:next(i+1 for i,line in enumerate(lines)
                                                                  if needle in line) for needle in needles})
    return dict(baseline_commit=BASELINE, baseline_sources=baseline,
                inventories={k:sha((ROOT/"docs/validation"/("r7-"+k+"-inventory.json")).read_bytes())
                             for k in sorted(BOARDS)},
                priors=["docs/validation/r6-boundary-w790-w890.json","docs/validation/r6-boundary-wrx90-trx50.json",
                        "docs/validation/r6-z790-b-rea.json","docs/validation/r6-platform-summary.md"],
                r6_to_r7=[
                    "R6 ran the workstation slot and stopped the Windows AMD board slot at the first constructor or at 0xbdc618. R7 reads the Qt action object name, translated caption, parent menu, parent attachment to menuBar, meta-method record, dispatch case and post-setup visibility before invoking a board route.",
                    "The Windows ordinary AMD menu returns after showing am5_mb3 or am5_mb4, or shows both TR5 auxiliary windows with member +0x38 values 0x84 and 0x90 and original titles. The AYW test rereads the baseboard product. The Linux fallback uses a PCI device search, while Windows reads the root bridge and a distinct cached DWORD.",
                    "Six independent normal product/PCI/family captures connect admission and constructor visibility to the action. The standalone Vermeer PM QAction has a translated caption and metacall slot in both editions. Executing every original generated addAction instruction and the post-setup filters finds no attachment for it in this MainWindow.",
                    "The offline application owns its own GUI tabs and file decoders. W790/W890 board captures use PCI vendor and GNR, named TR5 uses uppercase substring identity, and the alternate tr5 capture checks the edition-specific family condition. Z790 ratio captures bind Intel A700/non-HEDT. Offline snapshot files for X870E use the PM format/version and HOB inputs separately."
                ],
                public_entries={
                    "w790/w890/wrx90/trx50/z790 capture":["Memory / Motherboard > Original board panel > Open board capture","board-panel-decode --file"],
                    "z790 timing":["Intel Controls > Memory timings > Open snapshot","intel-memory-decode --file"],
                    "x870e telemetry":["AMD tuning > PM telemetry > Open PM snapshot","amd-pm-decode --file"],
                    "x870e paired files":["AMD tuning > SMU / curves > Compare HOB and PM table","amd-core-status-decode"]},
                scope="Source comparison is pinned for reproducibility. The public capture buttons are offline imports. Their presence does not establish a byte-for-byte replica of the original main menu or a physical machine's SMBIOS.")


def other_family_routes(elf,pe,fixture,ctors,counts):
    rows=[]
    for params in (
            dict(name="Z790 label outside ADL device set",device=0xa781,cores=32),
            dict(name="ADL with HEDT observation",device=0xa700,adl=True,hedt_bdf=0),
            dict(name="ARL",arl=True),
            dict(name="ARL with secondary VRM probe",arl=True,vrm=0x13),
            dict(name="ordinary NVL",nvl=True),
            dict(name="NVL VZEDC",nvl=True,product="prefix VZEDC suffix"),
            dict(name="NVL lower-case",nvl=True,product="vzedc"),
            dict(name="NVL extra PE board probe",nvl=True,pe_extra_probe=True),
            dict(name="NVL secondary VRM probe",nvl=True,vrm=0x17),
            dict(name="NVL + ARL + GNR",nvl=True,arl=True,gnr=True),
            dict(name="GNR + ARL",arl=True,gnr=True),
            dict(name="all non-AMD identifiers share the workstation gate",vendor=0xffff,gnr=True),
            dict(name="cross-vendor W action",vendor=0x1002,gnr=True),
            dict(name="Rocket Lake timing response",rkl=True)):
        inputs=dict(product=BOARDS["z790"][0],vendor=0x8086,device=0,vrm=1)
        inputs.update(params)
        e,p={},{}
        for action in ("actionW790_MB","actionADL_MB","actionControls","actionMemory_Timings"):
            e[action]=elf_intel(fixture,action,inputs)
            p[action]=pe_intel(pe,ctors,action,inputs)["windows"]
        counts["independent_intel_family_slot_runs"]+=8
        expected_board=("w890" if inputs.get("gnr") else "w790")
        win=[] if inputs["vendor"] in (0x1002,0x1022) else [expected_board+"_mb",expected_board+"_vrm_module"]
        require(e["actionW790_MB"]==win and p["actionW790_MB"]==win+(["gnr_tuners"] if win and inputs.get("gnr") else []),
                ("independent W board",params,e,p))
        require(e["actionControls"]==p["actionControls"] and e["actionMemory_Timings"]==p["actionMemory_Timings"],
                ("independent Controls and timing",params,e,p))
        if inputs.get("nvl"):
            if "VZEDC" in inputs["product"]:
                want_e=want_p=["nvl_mb2"]
            else:
                want_e=["nvl_mb","nvl_tuners"]
                want_p=["nvl_mb3"] if inputs.get("pe_extra_probe") or inputs["vrm"]==0x17 else want_e
        elif inputs.get("arl"):
            want_e=["arl_mb"]
            want_p=want_e+(["am5_vrm_module"] if inputs["vrm"]==0x13 else [])+["arl_tuners"]
        else:
            want_e=want_p=["adl_mb"]
        require(e["actionADL_MB"]==want_e and p["actionADL_MB"]==want_p,("independent Z board",params,e,p))
        rows.append(dict(input=inputs,elf=e,pe=p))
    return rows


def suite(elf,pe):
    fixture=MENU["load_fixture"]()
    for f in fixture["functions"]:
        require(elf.read(f["address"],f["size"])==bytes.fromhex(f["code_hex"]),f["symbol"])
    for s in fixture["literals"]:
        require(elf.string(s["address"])==s["text"],s["text"])
    definitions_raw={im.edition:menus(im) for im in (elf,pe)}
    bound={k:v[0] for k,v in definitions_raw.items()}
    for name in ACTIONS:
        require(bound["elf"][name]["menu"]==bound["pe"][name]["menu"],name)
    counts=Counter()
    counts["attachment_instruction_runs"]=2
    meta={im.edition:activation_cases(im,bound[im.edition]) for im in (elf,pe)}
    counts["meta_method_invocations"]=sum(len(v) for v in meta.values())
    ctors=pe_panel_names(pe,{**AMD_CTORS,**INTEL_CTORS,0xd4b370:"vrmread_free_ecram",
                             0x54fa70:"amd_am3",0x5522a0:"amd_am4"})
    observations=[]
    for profile in fixture_data():
        row=dict(input=profile.copy())
        require(profile["id"] in BOARDS,"platform")
        for im in (elf,pe):
            ed=im.edition
            record={}
            for field in ("product","manufacturer"):
                record[field]=identity_field(im,profile["manufacturer"].encode(),profile["product"].encode(),field)
                require(record[field]==profile[field],(ed,field))
            counts["smbios_field_extractions"]+=2
            admitted=gate(im,fixture,record["product"],record["manufacturer"],profile["vrm"])
            counts["manufacturer_predicate_runs"]+=1
            profile_input=dict(profile,accepted=admitted["accepted"])
            visible=visibility(im,bound[ed],profile_input)
            counts["constructor_filter_runs"]+=1
            observed=dict(identity=record,identity_predicate=admitted,constructor=visible)
            require(visible["outcome"]=="ready",profile["id"])
            dispatch={}
            for name in ("actionW790_MB","actionADL_MB","actionControls","actionMemory_Timings"):
                if not visible["actions"][name]["reachable"]:
                    continue
                panels=(elf_intel(fixture,name,profile) if ed=="elf" else pe_intel(im,ctors,name,profile)["windows"])
                dispatch[name]=panels
                counts["visible_intel_slot_runs"]+=1
            if visible["actions"]["actionAM5_MB_2"]["reachable"]:
                if ed=="elf":
                    m=MENU["MenuMachine"](fixture,dict(profile,board=profile["product"]))
                    require(m.run(MENU["AMD"])["outcome"]=="returned",profile["id"])
                    panels=[p["panel"] for p in m.panels]
                else:
                    panels=[p["panel"] for p in pe_amd_menu(im,profile)["windows"]]
                dispatch["actionAM5_MB_2"]=panels
                counts["visible_amd_board_slot_runs"]+=1
            if profile["id"]=="x870e" and visible["actions"]["actionVRM"]["reachable"]:
                dispatch["actionVRM"]=ordinary_vrm(im,profile)
                counts["raw_vrm_slot_prefixes"]+=1
            if visible["actions"]["actionAMD_Monitor"]["reachable"]:
                dispatch["actionAMD_Monitor"]=monitor_window(im,profile,16)
                counts["visible_amd_monitor_to_first_constructor"]+=1
            platform=profile["id"]
            amd=profile["vendor"]==0x1022
            want_visible=({"actionVRM","actionAM5_MB_2","actionAMD_Monitor"} if amd else
                          {"actionVRM","actionW790_MB","actionADL_MB","actionControls","actionMemory_Timings"})
            require({k for k,v in visible["actions"].items() if v["reachable"]}==want_visible,(ed,platform,"normal menu"))
            if amd:
                want={"actionAM5_MB_2":["am5_mb3" if platform=="x870e" else "tr5_mb2"],"actionAMD_Monitor":"amd_am3"}
                if platform=="x870e":
                    want["actionVRM"]="four X670/X870 labels"
            else:
                ws="w890" if platform=="w890" else "w790"
                wpanel=[ws+"_mb",ws+"_vrm_module"]+(["gnr_tuners"] if ws=="w890" and ed=="pe" else [])
                timing={"w890":["gnr_memtime"],"w790":[],"z790":["intel_memtime","adl_timings"]}[platform]
                want=dict(actionW790_MB=wpanel,actionADL_MB=["adl_mb"],actionMemory_Timings=timing,
                          actionControls=["intel_ctl5" if platform=="w890" else "intel_ctl"])
            require(dispatch==want, (ed,platform,dispatch,want))
            observed["visible_board_and_intel_routes"]=dispatch
            row[ed]=observed
        observations.append(row)
    cases=[]
    for product,manufacturer,vrm in [
            ("ordinary","unlisted",1),("ordinary","ASUSTeK COMPUTER INC.",0),
            ("ordinary","ASUSTeK COMPUTER INC.",1),("ordinary","rog",1),("ordinary","STRIX",1),
            ("ROG MANGO","",0),("MANGO GNR","ASUS",1),("OHTANI","",0),("GNR","",0),
            ("STRIX","",0),("ASUS","",0),("ASus","ASus",1)]:
        results={im.edition:gate(im,fixture,product,manufacturer,vrm) for im in (elf,pe)}
        require(results["elf"]==results["pe"],("ordinary admissions",product,manufacturer,vrm,results))
        cases.append(dict(product=product,manufacturer=manufacturer,vrm=vrm,**results))
        counts["manufacturer_predicate_runs"]+=2
    extras=[]
    for ban,nvl,prod,brand,vrm in [(1,0,"ROG","ASUS",1),(0,1,"ordinary","ASUS",0),
                                  (0,1,"ordinary","unknown",1),(0,0,"ordinary","ASUS",0)]:
        res=gate(pe,fixture,prod,brand,vrm,ban,nvl)
        extras.append(dict(pe_initial_block=ban,pe_nvl=nvl,product=prod,manufacturer=brand,vrm=vrm,**res))
        counts["manufacturer_predicate_runs"]+=1
    for im in (elf,pe):
        for rev,field in itertools.product((False,True),("manufacturer","product")):
            actual=identity_field(im,b"Test\x7fVendor",b"Pro\tWS TRX50",field,rev)
            require(actual==("Test.Vendor" if field=="manufacturer" else "Pro.WS TRX50"),"ASCII field treatment")
            counts["smbios_field_extractions"]+=1
    matrix=[]
    # Direct slot characterizations are labeled separately from the end-to-end visibility test above.
    for name in ("Pro WS WRX90E-SAGE SE","Pro WS TRX50-SAGE WIFI","prefix TRX50 suffix",
                 "TRX50 / WRX90E","WRX90EX","WRX90","trx50","WrX90E","ProArt X870E-CREATOR WIFI",
                 "850 AYW OC","OC.AYW.850","850 ayw OC","850 AYW oc","850 OC",""):
        for vendor,bdf,shimada,device,flag in [(0x1022,-1,False,0,0),(0x1022,0,False,0x14a4,0),
                (0x1002,0x100,False,0x14a4,0),(0x1022,-1,True,0,256),(0x8086,-1,False,0,0)]:
            inputs=dict(product=name,manufacturer="",vrm=1,vendor=vendor,tr5_bdf=bdf,shimada=shimada,
                        device=device,pe_tr5_flag=flag)
            linux=MENU["MenuMachine"](fixture,dict(inputs,board=name))
            res=linux.run(MENU["AMD"])
            require(res["outcome"]=="returned","Linux AMD board menu")
            e=[r["panel"] for r in linux.panels]
            w=pe_amd_menu(pe,inputs)
            p=[r["panel"] for r in w["windows"]]
            if vendor not in (0x1022,0x1002):
                exp_elf=exp_pe=[]
            elif "WRX90E" in name or "TRX50" in name:
                exp_elf=exp_pe=["tr5_mb2"]
            else:
                ordinary=["am5_mb4" if all(k in name for k in ("850","AYW","OC")) else "am5_mb3"]
                fallback=["tr5_mb","am5_vrm_module","am5_vrm_module"]
                exp_elf=fallback if bdf!=-1 or shimada else ordinary
                exp_pe=fallback if (vendor==0x1022 and device==0x14a4) or flag else ordinary
            require(e==exp_elf and p==exp_pe,(inputs,e,p))
            matrix.append(dict(product=name,pci_vendor=hex(vendor),elf_bdf=bdf,elf_shimada=shimada,
                               pe_device=hex(device),pe_flag=flag,elf=e,pe=p,elf_searches=res["searches"],
                               elf_product_reads=linux.calls.count("_Z7getmoboB5cxx11v"),
                               pe_identity_reads=w["identity_reads"],pe_pci_offsets=w["pci_offsets"]))
            counts["independent_amd_board_slot_runs"]+=2
    vrm_rows=[]
    for name,vrm,bdf,flag,out in [
            ("X870",1,-1,0,"four X670/X870 labels"),("X670",1,-1,0,"four X670/X870 labels"),
            ("X870E",1,-1,0,"four X670/X870 labels"),("x870e",1,-1,0,"next board test"),
            ("X870 / 850 AYW OC",1,-1,0,"AYW branch"),("ProArt X870E",0,-1,0,"unsupported VRM"),
            ("ProArt X870E",1,0,1,"TR5 branch")]:
        inputs=dict(product=name,vrm=vrm,tr5_bdf=bdf,device=0x14a4 if bdf==0 else 0,pe_tr5_flag=flag)
        results={im.edition:ordinary_vrm(im,inputs) for im in (elf,pe)}
        require(set(results.values())=={out},(inputs,results))
        vrm_rows.append(dict(inputs=inputs,**results))
        counts["raw_vrm_slot_prefixes"]+=2
    monitor_rows=[]
    for bdf,flag,n,elf_want,pe_want in ((-1,0,24,"amd_am3","amd_am3"),(0,0,16,"amd_am3","amd_am3"),
                  (0,0,20,"amd_am4","amd_am4"),(-1,1,20,"amd_am3","amd_am4")):
        capture=dict(vendor=0x1022,device=0x14a4 if bdf==0 else 0,pe_tr5_flag=flag,tr5_bdf=bdf)
        outputs={im.edition:monitor_window(im,capture,n) for im in (elf,pe)}
        require((outputs["elf"],outputs["pe"])==(elf_want,pe_want),outputs)
        monitor_rows.append(dict(inputs=capture,topology_vector_span_bytes=n,**outputs))
        counts["independent_amd_monitor_to_first_constructor"]+=2
    filter_rows=[]
    for profile in fixture_data():
        for accepted,earlier in ((False,0),(True,1)):
            result={}
            for im in (elf,pe):
                result[im.edition]=visibility(im,bound[im.edition],dict(profile,accepted=accepted,pe_gnr_at_filter=earlier))
                if not accepted:
                    require(not any(a["reachable"] for a in result[im.edition]["actions"].values()),"warning blocks all menus")
                counts["constructor_filter_runs"]+=1
            filter_rows.append(dict(platform=profile["id"],admitted=accepted,pe_gnr_before_filter=earlier,**result))
    for im in (elf,pe):
        cfg=im.config
        for key in ("setup","translate","attach","init"):
            im.span("main_window_"+key,*cfg[key])
        for label,lo,hi in ([
            ("manufacturer_and_product_qualifier",0x3b2000,0x3b2293),
            ("type2_table",0x3a2f80,0x3a307a),("type2_field",0x3a2f10,0x3a2f7e),("dmi_ascii",0x3a2e50,0x3a2f02),
            ("raw_vrm_route",0x8e7e70,0x8ea7b3)] if im.edition=="elf" else [
            ("manufacturer_and_product_qualifier",0x433fb0,0x434635),
            ("type2_product",0x28d440,0x28d573),("type2_manufacturer",0x28d580,0x28d6b2),("dmi_ascii",0x28d3b0,0x28d43b),
            ("amd_board",0xbdc3f0,0xbdc831),("ayw",0x434640,0x434835),("raw_vrm_route",0xbe27d0,0xbe5133)]):
            im.span(label,lo,hi)
    fallback=pe_amd_menu(pe,dict(product="Pro WS trx50",manufacturer="",vrm=1,vendor=0x1022,pe_tr5_flag=1))
    counts["independent_amd_board_slot_runs"]+=1
    family_rows=other_family_routes(elf,pe,fixture,ctors,counts)
    return dict(schema="octool.r7.global-route.v1",baseline=BASELINE,
                originals={im.edition:dict(sha256=sha(im.reader.data),bytes=len(im.reader.data),
                                           image_base=hex(im.reader.base),spans=im.evidence) for im in (elf,pe)},
                coordinate_convention="ELF VAs and PE RVAs. All addresses in this report are relative to the module image.",
                hardware_accessed=False,original_process_executed=False,
                counts=dict(sorted(counts.items())),total_original_invocations=sum(counts.values()),
                count_basis="Each category counts separate invocations of bounded original instructions. Six paired captures traverse multiple stages. Branch assertions, SHA windows, source reads and synthetic callbacks are not counted as original invocations.",
                method=[
                    "Use only the fixed Linux zip member and Windows PE. Read ELF PT_LOAD and PE file-backed ranges. Original QAction definitions and retranslation locate the exact visible text. Run every generated menu-attachment instruction against unique mock objects. Parse the Qt5 metadata and run the real metacall index into each selected slot.",
                    "Run the original baseboard type 2 field selector on well-formed synthetic records. Windows stops at the first assignment. Product is byte +5 and manufacturer +4. The Linux getter passes selector 1 or 0 to test_dmi_get_mb, reads the SMBIOS entry point and follows the DMI table. Windows requests RSMB via GetSystemFirmwareTable. Both string helpers preserve printable ASCII and replace a non-printable byte with '.'.",
                    "Run both original board-admission predicates with abstract VRM results. Start the constructor's ordinary branch after frontend setup, combine linked QAction/QMenu objects with each actual setVisible/removeAction receiver, and stop at the unsupported warning or successful dialog-ready epilogue. No original setup privilege code, logger implementation, VRM or hardware helper is called.",
                    "Separate direct slot scenarios vary one input independently of menu visibility. Calls to Qt, heap functions, PCI, topology and device detection use memory-backed callbacks. PE panel names come from complete object locator / type-descriptor RTTI, ELF panel names from the names attached to original calls."
                ],
                risk_tiers={"low":"Read-only binary structure, action attachment, DMI identity and ordinary GUI route replay.",
                            "medium":"Original family/device-dependent branches use captured synthetic selector results.",
                            "high":"All physical device handling and privileged process startup remain outside these observations."},
                source_comparison=source_comparison(),bindings=bound,meta_original_instructions=meta,
                menu_attachment_original_instructions={ed:v[1] for ed,v in definitions_raw.items()},
                pe_constructor_types=ctors,platform_matrix=observations,admission_cases=cases,pe_admission_cases=extras,
                additional_constructor_visibility=filter_rows,direct_amd_board_cases=matrix,
                direct_intel_family_cases=family_rows,
                raw_vrm_prefix_cases=vrm_rows,pe_fallback_windows=fallback,monitor_prefix_cases=monitor_rows,
                other_slot_instruction_anchors={im.edition:auxiliary_info(im,bound[im.edition]) for im in (elf,pe)},
                interpretation=[
                    "Board names in the six-profile table are named synthetic type 2 records. Family flags, host-bridge values, VRM responses and topology are separate input columns. A W790/W890 DMI name alone cannot select the workstation constructors. The visible Intel W MB action also opens W790 panels on the simulated Z790 with its GNR flag clear.",
                    "Both editions search WRX90E first, TRX50 second as case-sensitive substrings. Either result selects the same tr5_mb2 only. The separate family fallback opens tr5_mb and two auxiliary am5_vrm_module windows. The first auxiliary window uses title TR5 VCore0 Tuners with member +0x38 set to 0x84, and the second uses TR5 VCore1 Tuners with 0x90.",
                    "With neither main TR5 test nor alternate-family fallback, AMD board selection reads product again and requires substrings 850, AYW and OC, in any order, for am5_mb4. Remaining inputs open am5_mb3. In the six-profile X870E capture, CPU > AMD Monitor opens a generic AMD logger and amd_am3. Separate Board Functions > Raw VRM reaches the shared X670/X870 branch with VCore, SOC, VDDIO and VMisc. This branch is distinct from a physical ProArt SKU/rail claim or a registered PM snapshot importer.",
                    "ASUS, ROG and STRIX in the product are tested before MANGO. MANGO rejects before OHTANI/GNR. Otherwise a matching manufacturer substring and a nonzero abstract checkvrm result can admit the board. The PE predicate has an earlier nonzero DWORD rejection and can admit a matching manufacturer on the cached NVL branch without checkvrm. Product and manufacturer spelling is case-sensitive.",
                    "VRM and family inputs can change the route before an X870 search. Firmware capture 2503, SMU/MP5 version, physical core correspondence and same-boot association do not follow from a Qt name, menu visibility or a substring."
                ],
                unresolved=[
                    "All six physical boards' actual SMBIOS strings, host-bridge captures, family flags, VRM recognition and device initialization are unverified. A topology-vector span is an explicit fixture and has no inferred physical-core count.",
                    "The PE admission DWORD 0x4527e9c, early GNR state at the constructor filters and separate TR5 DWORD 0x4527e98 are explicit observations. Their complete runtime producer history is outside this report.",
                    "Raw VRM is shown on all six synthetic profiles. The instrumented menu prefix is the X670/X870 or competing ordinary branch. The remaining device-specific Raw VRM windows and their electrical effects are not attributed to a motherboard by name.",
                    "Windows SMBIOS observations stop at the ordinary first type 2 field assignment. End-to-end firmware table acquisition and physical devices were not exercised. Firmware decoders and current offline GUI/CLI imports are covered by their own platform inventories."
                ])


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--linux-zip",type=Path,default=ROOT/"dist/octool-linux.zip")
    parser.add_argument("--windows",type=Path,default=ROOT.parent/"octool-windows/Tool.exe")
    group=parser.add_mutually_exclusive_group(required=True)
    group.add_argument("--output",type=Path)
    group.add_argument("--check",type=Path)
    args=parser.parse_args()
    with ZipFile(args.linux_zip) as archive:
        elf=Image("elf",archive.read("octool-linux/octool"))
    pe=Image("pe",args.windows.read_bytes())
    result=suite(elf,pe)
    data=(json.dumps(result,indent=2,ensure_ascii=True)+"\n").encode()
    if args.check:
        require(args.check.read_bytes()==data,"archived GUI route evidence differs")
    else:
        args.output.write_bytes(data)
    print(json.dumps(result["counts"],sort_keys=True),sha(data))


if __name__=="__main__":
    main()

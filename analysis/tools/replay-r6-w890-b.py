#!/usr/bin/env python3
"""Execute the four non-MC W890 VRM rail buttons and the following ordered refresh."""
import argparse
from copy import deepcopy
import hashlib
import json
from pathlib import Path
import runpy
import struct

from capstone import Cs, CS_ARCH_X86, CS_MODE_64
from unicorn import x86_const as x86


HERE = Path(__file__).resolve().parent
r5 = runpy.run_path(str(HERE / "replay-r5-w890-a.py"))
mc, w890 = r5["mc"], r5["w890"]
pm = runpy.run_path(str(HERE / "replay-board-w790.py"))
PE_BASE = 0x140000000
FIXTURES = HERE.parent / "fixtures"
# Button, ELF slot and size, PE slot, parent member, write page, read device.
RAILS = {
    "vcore": ("pushButton", 0xa4ade0, 0x456, 0xd6d280, 0x30, 0, 0xa0),
    "faon": ("pushButton_4", 0xa4b240, 0x456, 0xd6c9b0, 0x38, 0, 0xa4),
    "ehv": ("pushButton_3", 0xa4b6a0, 0x456, 0xd6c6c0, 0x40, 0, 0xa8),
    "fivra": ("pushButton_2", 0xa4bf60, 0x436, 0xd6c3e0, 0x38, 1, 0xa4),
}
OFFSETS = {"vcore": tuple(w890.TEXT_FIELDS) + tuple(w890.SELECTORS),
           "faon": mc.dual.OFFSETS[0], "fivra": mc.dual.OFFSETS[1], "ehv": mc.ehv.OFFSETS,
           "mc0": mc.OFFSETS[0], "mc1": mc.OFFSETS[1]}
WIDGETS = {offset: (rail, index) for rail, fields in OFFSETS.items() for index, offset in enumerate(fields)}
TRACE_FILES = ("board-w890-vrm-ec-refresh.json", "board-w890-vrm-dual-ec-refresh.json",
               "board-w890-ehv-ec-refresh.json", "board-w890-vrm-mc-ec-refresh.json")
SPANS = {**mc.SPANS, **{k: mc.BIND[k] for k in ("stopec", "startec")},
         "vcore_reader": w890.SPANS["controller_reader"]}
for rail, (_, addr, size, *_) in RAILS.items():
    SPANS[rail] = (addr, addr + size)
for page, writers in enumerate(r5["WRITERS"]):
    for field, (addr, size) in zip(r5["FIELDS"], writers, strict=True):
        SPANS[field + str(page)] = (addr, addr + size)
BIND = {**mc.BIND, "dialog_bind": (0xa4a5a3, 0xa4a623)}
QUIRK = "w890_faon_ehv_apply_alias_base_page_zero"
READ_ORDER = ("vcore", "faon", "fivra", "ehv", "mc0", "mc1")


class Constructor(mc.dual.Init):
    def prepare(self, _):
        self.uc.reg_write(x86.UC_X86_REG_R14, self.output)
        self.pages_selected = {}

    def hook(self, uc, pc, size, _):
        if pc == 0xa479d0:
            self.stop("entered-refresh")
        else:
            w890.base.Machine.hook(self, uc, pc, size, _)


def controller_images(code, read, mode):
    reader = Constructor(code, read, {(0x80, 0): mode, (0x6c, 0): 0x99, (0x6c, 1): 0x98})
    assert reader.run("dialog_bind")["outcome"] == "entered-refresh"
    images = {}
    for member, device in zip((0x30, 0x38, 0x40, 0x48), (0xa0, 0xa4, 0xa8, 0xac), strict=True):
        parent = reader.u64(reader.output + member)
        obj = reader.u64(parent + 8)
        size = 0x210 if member == 0x30 else 0x258
        image = bytes(reader.uc.mem_read(obj, size))
        assert image[8] == (0xa0 if member == 0x30 else 0x80)
        assert struct.unpack_from("<i", image, 0x1d4)[0] == (mode & 31) - 32
        if member != 0x30:
            assert image[0x209:0x20b] == bytes([1, device])
            assert [struct.unpack_from("<i", image, i)[0] for i in (0x238, 0x244)] == [-7, -8]
        images[member] = image
    return images


def baseline_trace():
    traces = [json.loads((FIXTURES / name).read_bytes())["inputs"]["ec_trace"]["transactions"]
              for name in TRACE_FILES]
    # The standalone VCore fixture stops at the virtual calls. Run their real
    # methods here, including both EC bank 0 / index 4 writes.
    def gate(v):
        return {"op": "write-ecram", "bank": 0, "index": 4, "value": v}
    return [gate(0), *traces[0], gate(2), *traces[1], *traces[2], *traces[3]]


class Rail(w890.Panel):
    """Original button, gate helpers, six writers, all readers, and Qt publication sites."""

    def __init__(self, code, read, numbers, qt, images, rail, edits, combos, trace, device, refused):
        super().__init__(code, read, qt)
        self.images, self.rail, self.numbers = images, rail, numbers
        self.edits, self.combos = edits, combos
        self.trace, self.count = trace, 0
        self.device, self.refused = device, refused
        self.requests, self.published, self.reader_calls = [], [], []
        self.entered_refresh = False
        self.notice = None
        self.map(mc.END, 1)
        for addr, size in ((0x15cd108, 16), (0x1622430, 4), (0x1620a60, 8), (0x1620a98, 8), (0x1626168, 8)):
            self.map(addr, size)
            self.uc.mem_write(addr, read(addr, size))

    def prepare(self, _):
        self.put64(self.output + 0x50, self.ui)
        self.objects_by_member = {}
        for member, image in self.images.items():
            parent, obj = self.alloc(16), self.alloc(len(image))
            self.put64(self.output + member, parent)
            self.put32(parent + 4, 0x781 if member == 0x30 else 0x789)
            self.put64(parent + 8, obj)
            self.objects_by_member[member] = obj
            self.uc.mem_write(obj, image)
            vtable = self.u64(obj)
            for off, original in zip((0xa0, 0x260), (0x3acd20, 0x3acd70), strict=True):
                bind = self.read(vtable + off, 8)
                assert struct.unpack("<Q", bind)[0] == original
                self.map(vtable + off, 8)
                self.uc.mem_write(vtable + off, bind)

    def hook(self, uc, pc, size, user):
        if pc == 0xa479d0:
            assert self.notice == ["Write", "Applied!"]
            self.entered_refresh = True
        if pc == mc.END:
            self.stop("refreshed")
            return
        if pc in (0x3d1a10, 0x3d4070, 0x3d1190):
            expected = (0x30, 0x38, 0x40, 0x48)[len(self.reader_calls)]
            assert self.reg("rsi") == self.objects_by_member[expected]
            self.reader_calls.append(expected)
        for addr, _ in r5["WRITERS"][RAILS[self.rail][5]]:
            if pc == addr:
                assert self.reg("rdi") == self.objects_by_member[RAILS[self.rail][4]]
        # Parent convenience classes deliberately intercept the individual
        # readers. Here every dispatched reader executes its original bytes.
        w890.base.Machine.hook(self, uc, pc, size, user)

    def transaction(self, **expected):
        record = self.trace[self.count]
        assert all(record.get(key) == value for key, value in expected.items()), (self.count, record, expected)
        self.count += 1
        return record

    def record_write(self, op, addr, command, value):
        accept = len(self.requests) not in self.refused
        self.requests.append([op, addr, command, value, accept])
        if not accept:
            return
        if op == "gate":
            self.device["gate"] = value
        elif op == "page":
            self.device["pages"][addr] = value
        elif op == "word" or value[0] == 1:
            field = command if op == "word" else value[1]
            raw = value if op == "word" else int.from_bytes(value[2:], "little")
            self.device["data"][addr, self.device["pages"][addr], op, field] = raw

    def external(self, name):
        pc = int(name, 16)
        a, b, c, d = (self.reg(reg) for reg in ("rdi", "rsi", "rdx", "rcx"))
        if self.entered_refresh and pc in mc.EC_BOUNDARIES:
            if pc != 0x229830 and self.count == len(self.trace):
                self.stop("capture-ended")
                return
            mc.ec.DualReader.external(self, name)
            return
        if pc == 0xddc6d0:
            idx = OFFSETS[self.rail].index(self.widgets[b])
            text = self.edits[idx]
            pointer = self.string(text)
            self.put32(pointer + 4, len(text.encode("utf-16-le")) // 2)
            self.put64(a, pointer)
            self.ret(a)
        elif pc == 0x14317a0:
            assert (b, c) == (0, 10)
            self.ret(self.numbers.convert(self.strings[self.u64(a)]))
        elif pc == 0x14318f0:
            assert b == 0
            self.uc.reg_write(x86.UC_X86_REG_XMM0, self.numbers.decimal(self.strings[self.u64(a)]))
            self.ret()
        elif pc == 0xdc75c0:
            self.ret(self.combos[OFFSETS[self.rail].index(self.widgets[a]) - 3])
        elif pc in (0xdc8db0, 0xddc840):
            rail, idx = WIDGETS[self.widgets[a]]
            value = w890.signed32(b) if pc == 0xdc8db0 else self.strings[self.u64(b)]
            self.published.append([rail, idx, value])
            self.ret()
        elif pc == 0x4b2950:
            assert (b, c) == (0, 4)
            self.record_write("gate", 4, 0, d)
            self.ret()
        elif pc in (0x3a4770, 0x3a4900):
            self.record_write("page" if pc == 0x3a4770 else "word", a, b, c)
            self.ret()
        elif pc == 0x3a4e80:
            assert d == 4
            self.record_write("block", a, b, list(self.vector_bytes(c)))
            self.ret()
        elif pc in (0xe96ab0, 0xd2d610):
            self.ret()
        elif pc == 0xe97a60:
            self.notice = [self.strings[self.u64(b)], self.strings[self.u64(c)]]
            self.ret(0x400)
        else:
            super().external(name)


def new_device(page=1):
    return {"gate": 2, "pages": {0x80: page, 0xa0: page}, "data": {}}


def evidence(read, addrs):
    decoder = Cs(CS_ARCH_X86, CS_MODE_64)
    result = []
    for addr in addrs:
        ins = next(decoder.disasm(read(addr, 15), addr, 1))
        result.append({"rva": hex(addr), "bytes": ins.bytes.hex(),
                       "instruction": (ins.mnemonic + " " + ins.op_str).rstrip()})
    return result

PE_METHODS = {
    0x44fe40: 0x88, 0x44fb40: 0x88, 0x44fcc0: 0x88, 0x44f9c0: 0x88,
    0x4460f0: 0x1f1, 0x445da0: 0x1f1, 0x446970: 0x1d2, 0x446650: 0x1d2,
    0x44cf20: 0x1d2, 0x44cc00: 0x1d2, 0x44bbb0: 0x1cd, 0x44b890: 0x1cd,
    0x445000: 0x4f, 0x244350: 0x4f,
}
PE_SLOTS = (0x1a0, 0x1a8, 0x1b0, 0x1b8, 0x210, 0x218, 0x1e0, 0x1e8, 0x1f0, 0x1f8,
            0x200, 0x208, 0xa0, 0x260)
PE_BUTTON_SIZES = (0x2ef, 0x2ef, 0x2ef, 0x2da)
PE_IAT = (0xf89a98, 0xf87a10, 0xf876f8, 0xf87678, 0xf89848, 0xf89938, 0xf89940,
          0xf89948, 0xf89998, 0xf876f0, 0xf879e0, 0xf8a860)



PE_CTORS = {0xd6c23c: 0x83, 0x3f1d20: 0x797, 0x3f4d40: 0x48d, 0x3f4b90: 0x1a1,
            0x254aa0: 4, 0x4450e0: 7}


def pe_controller_images(image, mode):
    machine = pm["Replay"]()
    cpu, pack = machine.cpu, pm["u64"]
    def reg(name, value=None):
        code = getattr(x86, "UC_X86_REG_" + name.upper())
        if value is None:
            return cpu.reg_read(code)
        cpu.reg_write(code, value)
    def ptr(loc):
        return struct.unpack("<Q", cpu.mem_read(loc, 8))[0]
    def original(loc, size):
        machine.put(PE_BASE + loc, image.read(PE_BASE + loc, size))
    for rva, size in (*PE_CTORS.items(), (0x4520ab8, 8), (0xfeed68, 0x268), (0xfef0b0, 0x268)):
        original(rva, size)
    heap = 0x60500000
    pages = {}
    def hook(uc, address, *_):
        nonlocal heap
        op = address - PE_BASE
        if op == 0xe51c2c:
            size = reg("rcx")
            assert size in (0x10, 0x210, 0x260)
            reg("rax", heap)
            machine.put(heap, bytes(size))
            heap += (size + 15) & ~15
        elif op == 0x28e4f0:
            assert reg("dl") == 0
            pages[reg("cl")] = reg("r8b")
        elif op == 0x28db10:
            assert reg("dl") == 0x20
            reg("eax", {(0x80, 0): mode, (0x6c, 0): 0x99, (0x6c, 1): 0x98}[reg("cl"), pages[reg("cl")]])
        elif op == 0x4d75e0:
            assert reg("edx") == 0 and reg("r8b") == 4 and reg("r9b") in (0, 2)
        elif op == 0xe52030:
            assert reg("rcx") == ptr(PE_BASE + 0x4520ab8)
    for rva in (0xe51c2c, 0x28e4f0, 0x28db10, 0x4d75e0, 0xe52030):
        machine.hook(PE_BASE + rva, hook)
    reg("r14", pm["PANEL"])
    reg("rbp", pm["STACK"] + 0xd00)
    reg("rsp", pm["STACK"] + 0xc00)
    end = PE_BASE + 0xd6c2bf
    cpu.emu_start(PE_BASE + 0xd6c23c, end, count=20000)
    assert reg("rip") == end and reg("rcx") == pm["PANEL"]
    result = {}
    for member, address in zip((0x30, 0x38, 0x40, 0x48), (0xa0, 0xa4, 0xa8, 0xac), strict=True):
        parent = ptr(pm["PANEL"] + member)
        obj = ptr(parent + 8)
        size = 0x210 if member == 0x30 else 0x260
        assert struct.unpack("<I", cpu.mem_read(parent + 4, 4))[0] == (0x781 if member == 0x30 else 0x789)
        assert ptr(obj) == PE_BASE + (0xfeed68 if member == 0x30 else 0xfef0b0)
        buf = bytes(cpu.mem_read(obj, size))
        assert buf[8] == (0xa0 if member == 0x30 else 0x80)
        assert struct.unpack_from("<i", buf, 0x1d4)[0] == (mode & 31) - 32
        if member != 0x30:
            assert buf[0x210:0x212] == bytes([1, address])
            assert [struct.unpack_from("<i", buf, off)[0] for off in (0x240, 0x24c)] == [-7, -8]
        result[member] = buf
    return result


def pe_replay(image, rail, edits, combos, images, numbers):
    """Dispatch a real Qt PE slot and run the MSVC writer bytes through refresh entry."""
    machine = pm["Replay"]()
    cpu, pair = machine.cpu, pm["u64"]
    panel, ui, widgets = (pm[k] for k in ("PANEL", "UI", "WIDGETS"))
    parent, obj, heap = 0x60601000, 0x60602000, 0x60603000
    pe_slot, owner = RAILS[rail][3:5]
    def read(rva, length):
        return image.read(PE_BASE + rva, length)
    def original(rva, length):
        machine.put(PE_BASE + rva, read(rva, length))
    def reg(name, value=None):
        r = getattr(x86, "UC_X86_REG_" + name.upper())
        if value is None:
            return cpu.reg_read(r)
        cpu.reg_write(r, value)
    def ptr(addr):
        return struct.unpack("<Q", cpu.mem_read(addr, 8))[0]

    # Read the actual machine pointers from both independent RTTI-backed tables.
    tables = (0xfeed68, 0xfef0b0)
    for table in tables:
        original(table, 0x268)
        for off, method in zip(PE_SLOTS, PE_METHODS, strict=True):
            assert ptr(PE_BASE + table + off) == PE_BASE + method
    for addr, size in PE_METHODS.items():
        original(addr, size)
    original(pe_slot, PE_BUTTON_SIZES[list(RAILS).index(rail)])
    original(0xda2b40, 0x78)
    for loc, size in ((0xffe080, 24), (0x4520ab8, 8), (0xf912a0, 16),
                      (0xfc9a08, 4), (0xfc9790, 8), (0xfc9980, 8)):
        original(loc, size)
    machine.put(panel + 0x50, pair(ui))
    machine.put(panel + owner, pair(parent))
    machine.put(parent + 8, pair(obj))
    machine.put(obj, images[owner])
    for off in OFFSETS[rail]:
        machine.put(ui + off, pair(widgets + off))

    releases = []
    requests = []
    notice = []
    callbacks = {}
    strings = {}
    def allocate(size):
        nonlocal heap
        result = heap
        heap += (max(size, 8) + 7) & ~7
        machine.put(result, bytes(size))
        return result

    def callback(uc, addr, _size, _):
        code = callbacks[addr]
        a, b, c, d = (reg(n) for n in ("rcx", "rdx", "r8", "r9"))
        if code == 0xf89a98:
            index = OFFSETS[rail].index(a - widgets)
            text = edits[index]
            q = allocate(8)
            machine.put(q, struct.pack("<ii", -1, len(text.encode("utf-16-le")) // 2))
            strings[q] = text
            machine.put(b, pair(q))
            reg("rax", b)
        elif code == 0xf876f8:
            assert b == 0 and c == 10
            reg("eax", numbers.convert(strings[ptr(a)]))
        elif code == 0xf87678:
            assert b == 0
            reg("xmm0", numbers.decimal(strings[ptr(a)]))
        elif code == 0xf89848:
            reg("eax", combos[OFFSETS[rail].index(a - widgets) - 3] & 0xffffffff)
        elif code == 0xf879e0:
            q = allocate(8)
            strings[q] = bytes(uc.mem_read(a, b)).decode("ascii")
            reg("rax", q)
        elif code == 0xf89938:
            notice.extend((strings[ptr(b)], strings[ptr(c)]))
            reg("eax", 0x400)
        elif code == 0x4d75e0:
            assert reg("edx") == 0 and reg("r8b") == 4
            requests.append(["gate", 4, 0, reg("r9b")])
        elif code == 0x28e4f0:
            requests.append(["page", reg("cl"), reg("dl"), reg("r8b")])
        elif code == 0x28e9d0:
            requests.append(["word", reg("cl"), reg("dl"), reg("r8w")])
        elif code == 0x28e1d0:
            begin, end = ptr(c), ptr(c + 8)
            assert end - begin == reg("r9b") == 4
            requests.append(["block", reg("cl"), reg("dl"), list(uc.mem_read(begin, 4))])
        elif code == 0xe52ba0:
            def fp(name):
                return struct.unpack("<d", pair(reg(name) & ((1 << 64) - 1)))[0]
            v = 2.0 ** fp("xmm1")
            assert fp("xmm0") == 2.0
            reg("xmm0", struct.unpack("<Q", struct.pack("<d", v))[0])
        elif code == 0xe51c2c:
            assert a == 4
            reg("rax", allocate(a))
        elif code == 0xe51c68:
            releases.append(a)
        elif code == 0xe52030:
            assert a == ptr(PE_BASE + 0x4520ab8)
        elif code == 0xf876f0:
            reg("rax", a)
        elif code not in (0xf87a10, 0xf89940, 0xf89948, 0xf89998):
            raise ValueError(f"Unexpected PE runtime boundary {code:#x}")
    for index, addr in enumerate(PE_IAT):
        stub = 0x60700000 + 16 * index
        machine.put(PE_BASE + addr, pair(stub))
        callbacks[stub] = addr
    for addr in (0x4d75e0, 0x28e4f0, 0x28e9d0, 0x28e1d0, 0xe52ba0, 0xe51c2c,
                 0xe51c68, 0xe52030, 0x5b520):
        callbacks[PE_BASE + addr] = addr
    for addr in callbacks:
        machine.hook(addr, callback)
    # Method IDs are in the original moc table at 0x451cee8/0xda2b98.
    reg("rcx", panel)
    reg("edx", 0)
    reg("r8d", {"vcore": 1, "fivra": 2, "faon": 3, "ehv": 4}[rail])
    reg("rsp", pm["STACK"] + 0xfc8)
    machine.put(reg("rsp"), pair(pm["STOP"]))
    refresh = PE_BASE + 0xd6d570
    machine.put(refresh, b"\xc3")
    cpu.emu_start(PE_BASE + 0xda2b40, refresh, count=15000)
    assert reg("rip") == refresh and reg("rcx") == panel and notice == ["Write", "Applied!"]
    assert len(releases) == sum(row[0] == "block" and row[3][0] == 1 for row in requests)
    return requests

MODE_QUIRK = "w890_vcore_apply_uses_mode_probed_at_0x80"


def bindings(read, qt):
    vcore = w890.binding_evidence(read)
    dual = mc.dual.geometry(read)
    ehv = mc.ehv.geometry(read, qt)
    groups = {"vcore": vcore["controls"], "faon": dual[0]["controls"],
              "fivra": dual[1]["controls"], "ehv": ehv["fields"]}
    result = {}
    for rail, defs in groups.items():
        selected = []
        for field, expected in zip(defs, OFFSETS[rail], strict=True):
            addr = field.get("object_name_at", field.get("name_reference"))
            name = field.get("object_name", field.get("object"))
            off = field.get("offset", field.get("ui_offset", field.get("member")))
            assert int(off, 16) == expected and name and addr, field
            selected.append({"name": name, "ui_offset": hex(expected), "object_name_at": addr})
        result[rail] = selected
    return result


def check_sources(read, pe):
    pe_read = lambda a, n: pe.read(PE_BASE + a, n)
    for table, locator, descriptor, name in (
            (0xfeed68, 0x43aafc0, 0x4522738, b".?AVvrm192c@@"),
            (0xfef0b0, 0x43ab038, 0x4522758, b".?AVvrm1929@@")):
        assert struct.unpack("<Q", pe_read(table - 8, 8))[0] == PE_BASE + locator
        signature, offset, ctor_offset, type_rva, _, self_rva = struct.unpack("<6I", pe_read(locator, 24))
        assert (signature, offset, ctor_offset, type_rva, self_rva) == (1, 0, 0, descriptor, locator)
        assert pe_read(descriptor + 16, len(name) + 1) == name + bytes(1)
    anchors = [0xa4a5a3, 0xa4a5c1, 0xa4a5df, 0x3b3dda, 0x3b41a2, 0x3b41ae, 0x3acc40,
               0x3acd04, 0xa4ae99, 0xa4af30, 0xa4afbc, 0xa4b02f, 0xa4b097, 0xa4b0e5,
               0xa4b41c, 0xa4b48f, 0xa4b87c, 0xa4b8ef, 0xa4c12a, 0xa4c19a,
               0x3adca8, 0x3addc8, 0x3d1a5a, 0x3d4177, 0xa47a04, 0xa47bc0, 0xa47f76, 0xa481ab]
    pe_anchors = [0xd6c252, 0xd6c272, 0xd6c292, 0xd6c2b2, 0x3f2263, 0x3f2298, 0x3f22bd, 0x3f22e2,
                  0x3f22e4, 0x254aa0, 0x4450e0, 0x3f5193, 0x3f51a2, 0x3f51ad, 0x3f4c6d,
                  0xd6d307, 0xd6d310, 0xd6d409, 0xd6d49a, 0xd6d524, 0xd6d54b, 0x44fe5f, 0x44fe6d,
                  0x44fe91, 0xd6d59d, 0xd6d6f7, 0xd6d9fd, 0xd6dc21]
    pe_strings = (b"w890_vrm_module\0refresh\0\0on_pushButton_clicked\0on_pushButton_2_clicked\0"
                  b"on_pushButton_4_clicked\0on_pushButton_3_clicked\0")
    assert pe_read(0x451cee8, len(pe_strings)) == pe_strings
    pe_ranges = {**PE_CTORS, **PE_METHODS, 0xda2b40: 0x78, 0xfeed68: 0x268, 0xfef0b0: 0x268,
                 0x451cee8: len(pe_strings)}
    for (_, _, _, slot, *_), size in zip(RAILS.values(), PE_BUTTON_SIZES, strict=True):
        pe_ranges[slot] = size
    def span(read_bytes, addr, size):
        return {"rva": hex(addr), "size": size, "sha256": hashlib.sha256(read_bytes(addr, size)).hexdigest()}
    return {"elf": {"sha256": w890.base.SOURCE_SHA, "basis": "ELF RVA, lowest load VA zero",
                    "instructions": evidence(read, anchors),
                    "spans": {name: span(read, a, b-a) for name, (a, b) in {**BIND, **SPANS}.items()}},
            "pe": {"sha256": pm["PE_SHA"], "basis": "Windows RVA from 0x140000000",
                   "instructions": evidence(pe_read, pe_anchors),
                   "spans": [span(pe_read, a, size) for a, size in pe_ranges.items()]}}


def investigate(elf, windows):
    if not __debug__:
        raise RuntimeError("Instruction replay assertions must be enabled")
    read = w890.elf_reader(elf)
    pe = pm["Image"](windows, pm["PE_SHA"])
    code, bind = (w890.instruction_fixture(read, spans) for spans in (SPANS, BIND))
    numbers = r5["Numbers"](elf)
    formatter = w890.qt_module.QtGeneralNumber(elf)
    nominal = baseline_trace()
    blocks = [i for i, event in enumerate(nominal) if event["op"] == "read-block"]
    restores = [i + 1 for i, event in enumerate(nominal)
                if event["op"] == "write-ecram" and event["value"] == 2]
    assert len(nominal) == 76 and len(blocks) == 24 and len(restores) == 4
    cases, pe_cases, images, pe_images = [], [], {}, {}
    nominal_fields = {}
    sequence = []
    edits_default, combos_default = ("500", "1200", "1.25"), (2, 1, 4, 13)

    def simulate(case, rail, *, edits=edits_default, combos=combos_default, mode=0xf7,
                 refused=(), short=None, cut=None, device=None, check_pe=False, full=False):
        if mode not in images:
            images[mode] = controller_images(bind, read, mode)
            pe_images[mode] = pe_controller_images(pe, mode)
        if device is None:
            device = new_device(1 - RAILS[rail][5])
        initial_page = device["pages"][0xa0 if rail == "vcore" else 0x80]
        trace = nominal
        if short is not None:
            trace = deepcopy(trace)
            i, length = short
            trace[blocks[i]]["bytes"] = trace[blocks[i]]["bytes"][:length]
        if cut is not None:
            trace = trace[:cut]
        m = Rail(code, read, numbers, formatter, images[mode], rail, edits, combos,
                 trace, device, set(refused))
        outcome = m.run(rail, instruction_limit=100000)["outcome"]
        assert m.notice == ["Write", "Applied!"] and m.entered_refresh
        raw = [e[:4] for e in m.requests]
        values = [numbers.convert(text) if index < 2 else
                  struct.unpack("<d", struct.pack("<Q", numbers.decimal(text)))[0]
                  for index, text in enumerate(edits)]
        values = tuple(value if edits[index] else None for index, value in enumerate(values))
        page = RAILS[rail][5]
        expected = r5["expected_requests"](page, values, [combos, combos], (mode & 31) - 32)
        write_addr = 0xa0 if rail == "vcore" else 0x80
        for req in expected:
            if req[0] != "gate":
                req[1] = write_addr
        assert raw == expected, (case, raw, expected)
        assert [i for i, req in enumerate(m.requests) if not req[-1]] == list(refused)
        # Qt publishes each group's vector after its reader returns. The A4
        # two-page reader publishes neither page until both pages have returned.
        count = blocks[short[0]] + 1 if short is not None else len(trace)
        assert m.count == count
        published = sum(n for stop, n in zip(restores, (7, 14, 7, 14), strict=True) if stop <= count)
        assert len(m.published) == published
        stopped = "vector-range-error" if short is not None else "capture-ended" if count < 76 else "refreshed"
        assert outcome == stopped
        if short is not None:
            assert m.range_error == {"missing_index": 3, "vector_size": short[1]}, (case, m.range_error)
        if mode in nominal_fields:
            assert m.published == nominal_fields[mode][:published]
        else:
            assert published == 42
            nominal_fields[mode] = m.published
        words = r5["requested_words"](m.requests)
        entry = {"case": case, "rail": rail, "button": RAILS[rail][0], "mode_reply_at_80": mode,
                 "edits": list(edits), "combos": list(combos), "initial_write_page": initial_page,
                 "refused_apply_transfers": list(refused), "requested_words": words,
                 "apply_transfers": len(raw), "refresh_transfers": m.count, "published_setters": published,
                 "outcome": outcome, "final_write_page": device["pages"][write_addr]}
        if short is not None:
            entry["short_block"] = list(short)
        if cut is not None:
            entry["capture_limit"] = cut
        if full:
            entry.update(ordered_apply_requests=m.requests, notice=m.notice, ordered_setters=m.published,
                         device_state=[[addr, page, kind, cmd, value] for (addr, page, kind, cmd), value
                                       in sorted(device["data"].items())])
        if check_pe:
            pe_raw = pe_replay(pe, rail, edits, combos, pe_images[mode], numbers)
            assert pe_raw == raw, (case, pe_raw, raw)
            pe_cases.append(case)
        cases.append(entry)
        return entry

    for rail in RAILS:
        simulate(rail + "-nominal", rail, full=True, check_pe=True)
        for mask in range(7):
            edits = tuple(v if mask & (1 << i) else "" for i, v in enumerate(edits_default))
            simulate(f"{rail}-edit-mask-{mask}", rail, edits=edits, check_pe=True)
        for i, (edits, combos, mode) in enumerate((
                (("invalid", "-1", "bad"), (-1, -1, -1, -1), 0xf7),
                ((" +123 ", "4294967295", "-0.125"), (0, 0, 1, 14), 0xf7),
                (("2147483648", "4294967296", "19.98"), (3, 1, 15, 2), 0xf7),
                (("2147483647", "0", "19.999"), (1, 0, 13, 3), 0xf7),
                (("4294967295", "1", "nan"), (-1, 1, -1, 6), 0xff),
                (("1", "500", "inf"), (3, -1, 9, -1), 0xe0),
                (("5", "750", "1e-1"), (0, 0, 2, 11), 0xf9))):
            simulate(f"{rail}-number-{i}", rail, edits=edits, combos=combos, mode=mode, check_pe=True)
        # Change only the captured 0x80 exponent. VCore's address is already
        # A0 during both the button and the following first reader.
        for mode in (0xf9, 0xe0, 0xff):
            simulate(f"{rail}-mode-{mode:02x}", rail, mode=mode, check_pe=True)
        for index in range(28):
            simulate(f"{rail}-refused-{index}", rail, refused=(index,))
        simulate(rail + "-all-refused", rail, refused=tuple(range(28)), full=True)
        for index in range(len(blocks)):
            for length in range(4):
                simulate(f"{rail}-short-{index}-{length}", rail, short=(index, length))
        for limit in range(76):
            simulate(f"{rail}-cut-{limit}", rail, cut=limit)

    for rail_pair in (("faon", "ehv"), ("ehv", "faon"), ("faon", "fivra"), ("vcore", "ehv")):
        device = new_device(1)
        edits = (("500", "1250", "1.25"), ("1000", "750", "2.5"))
        pair = []
        for i, selected in enumerate(rail_pair):
            entry = simulate("-".join(rail_pair) + f"-step-{i + 1}", selected, edits=edits[i],
                             combos=(i + 1, 1 - i, 2 + i, 13 - i), device=device, full=True)
            pair.append(entry["case"])
        num = len(device["data"])
        assert num == (6 if set(rail_pair) == {"faon", "ehv"} else 12)
        sequence.append({"rails": list(rail_pair), "cases": pair, "distinct_final_registers": num})
    vc_nominal = next(r for r in cases if r["case"] == "vcore-nominal")
    vc_mode = next(r for r in cases if r["case"] == "vcore-mode-f9")
    assert vc_nominal["requested_words"]["vmin"] == 256 and vc_mode["requested_words"]["vmin"] == 64
    return {"schema": 1, "platform": "W890", "track": "R6 B", "hardware_accessed": False,
            "scope": "The original ELF constructs all four targets and executes each selected button, six writers, "
                     "the shared refresh, four EC readers and 42 setter sites through the last MC1 control. "
                     "The original Windows PE constructs the four targets, dispatches the Qt slots and executes "
                     "the twelve writer methods in the native vtables through entry to refresh. PE Qt numeric "
                     "imports use original ELF Qt conversion results. The PE refresh controller call sites are "
                     "verified statically. All EC and UI boundaries use memory-backed fixtures. The fault matrix "
                     "truncates a supplied response or leaves the next call without a reply.",
            "sources": check_sources(read, pe),
            "bindings": bindings(read, formatter),
            "buttons": {rail: {"object": button, "elf_rva": hex(slot), "pe_rva": hex(win_slot),
                               "dialog_member": hex(member), "write_address": hex(0xa0 if member == 0x30 else 0x80),
                               "write_page": page, "read_address": hex(device)}
                        for rail, (button, slot, _, win_slot, member, page, device) in RAILS.items()},
            "registers": {"orders": ["vmin", "vmax", "gamer_loadline", "iout", "temp", "slew"],
                          "write_commands": ["0x2b", "0x24", "0xcd/0x07", "0xcd/0x01", "0xcd/0x02", "0xcd/0x05"],
                          "read_order": ["0xa0", "0xa4", "0xa8", "0xac"], "publish_thresholds": restores,
                          "elf_base_address": "+0x8", "elf_derived_address": "+0x20a",
                          "pe_base_address": "+0x8", "pe_derived_address": "+0x211"},
            "fixture_sha256": {"analysis/fixtures/" + file: hashlib.sha256((FIXTURES/file).read_bytes()).hexdigest()
                               for file in TRACE_FILES},
            "legacy_quirk": [QUIRK, MODE_QUIRK, "w890_dialog_vmin_uses_base_address_80"],
            "legacy_quirk_evidence": {QUIRK: "FAON and EHV write the same base device 0x80 page 0 for all six "
                                          "fields. Sequential operations overwrite all six. Their A4/A8 readbacks "
                                          "remain independent; FIVRA page 1 and VCore device A0 are controls.",
                                      MODE_QUIRK: "The constructor reads VOUT_MODE at 0x80 page 0 before binding A0. "
                                                  "At A0 page 0, identical VMin 500 requests become 256 or 64 with "
                                                  "simulated 0x80 mode bytes f7/f9 in both binaries."},
            "case_counts": {"elf_buttons_with_refresh": len(cases), "pe_buttons_through_refresh_entry": len(pe_cases),
                            "elf_four_controller_constructions": len(images),
                            "pe_four_controller_constructions": len(pe_images), "extra_widget_constructor": 1},
            "original_instruction_case_count": len(cases) + len(pe_cases) + len(images) + len(pe_images) + 1,
            "nominal_readback_by_mode": {hex(k): v for k, v in nominal_fields.items()},
            "pe_matched_elf_requests": pe_cases, "shared_write_device_sequences": sequence,
            "cases": cases,
            "r7": "Trace the Windows refresh body past all four controller calls, including MSVC vector "
                  "failure and the Qt setters, and inspect the remaining independent addresses with distinct "
                  "base and derived mode operands."}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", type=Path)
    parser.add_argument("--pe", type=Path, required=True)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    args = parser.parse_args()
    report = investigate(args.elf, args.pe)
    encoded = (json.dumps(report, indent=2) + "\n").encode("utf-8")
    if args.check and encoded != args.check.read_bytes():
        raise SystemExit("W890 rail Apply replay differs from archived evidence")
    if args.output:
        args.output.write_bytes(encoded)
    print(f"{report['original_instruction_case_count']} original W890 instruction cases", report["case_counts"])


if __name__ == "__main__":
    main()

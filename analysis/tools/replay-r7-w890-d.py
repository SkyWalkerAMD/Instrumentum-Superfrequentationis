#!/usr/bin/env python3
"""Replay the W890 mainboard's primary voltage Apply through independent label publication."""

import argparse
from collections import Counter
import hashlib
import json
from pathlib import Path
import runpy
import struct

from capstone import Cs, CS_ARCH_X86, CS_MODE_64
from capstone.x86_const import X86_OP_MEM, X86_REG_RIP
from unicorn import UC_HOOK_CODE
from unicorn import x86_const as x86


TOOLS = Path(__file__).resolve().parent
ROOT = TOOLS.parents[1]
B = runpy.run_path(str(TOOLS / "replay-r7-w890-b.py"))
QT = runpy.run_path(str(TOOLS / "replay-r7-w790-a.py"))
M = B["MACHINE"]
Source, require = B["EVIDENCE"]["Source"], B["require"]
PANEL, UI, WIDGETS, STACK, STOP = (M[k] for k in ("PANEL", "UI", "WIDGETS", "STACK", "STOP"))
EDITS = ("lineEdit", "lineEdit_2", "lineEdit_3", "lineEdit_4", "lineEdit_5", "lineEdit_9")
LABELS = ("label_8", "label_9", "label_10", "label_11", "label_12", "label_18")
OTHER = ("lineEdit_6", "lineEdit_7", "lineEdit_8", "lineEdit_10", "lineEdit_11")
UI_EDITS = (0x48, 0x50, 0x58, 0x60, 0x68, 0x70)
UI_OTHER = (0x90, 0x98, 0x78, 0x80, 0x88)
MEMBERS = (0x30, 0x38, 0x38, 0x40, 0x48, 0x48)
WRITERS = ("wr_vcore", "wr_vcore2", "wr_vcore", "wr_vcore", "wr_vcore", "wr_vcore2")
CAPS = (2800, 2800, 1800, 2800, 1800, 1800)
CAPTIONS = ("VCore_1.8V_In", "FIVRA_1.8V_In", "FAON_1.0v_In", "EHV_1.8v_In", "MC_VCCD0", "MC_VCCD1")
NORMAL = ("1765", "1775", "995", "1815", "1090", "1120")
READS = (1741, 1753, 987, 1799, 1079, 1103)

ELF = dict(
    router=(0xa7c910, 0xa7c965), table=0x168dc88, jump=0xa7c960,
    apply=(0xa3ed30, 0xa3f0db), notice_tail=(0xa3f4a5, 0xa3f57f),
    empty_branches=(0xa3f11c, 0xa3f1e0, 0xa3f2a1, 0xa3f35e, 0xa3f41d),
    translate=(0xa382f0, 0xa39764), setup=(0xa39770, 18417), setup_reg="rbx",
    labels=(0x128, 0x118, 0xb8, 0x140, 0xb0, 0xc8),
    names=(0xa39ce3, 0xa39d5d, 0xa39dd7, 0xa39e51, 0xa39ecb, 0xa39f45,
           0xa3ad02, 0xa3abb8, 0xa3a405, 0xa3aeea, 0xa3a360, 0xa3a551, 0xa3bdd7, 0xa3be70),
    write_sites=(0xa3ede8, 0xa3ee7e, 0xa3ef14, 0xa3efaa, 0xa3f040, 0xa3f0d6),
    clamp_values=(0xa3edd7, 0xa3ee6d, 0xa3ef03, 0xa3ef99, 0xa3f02f, 0xa3f0c5),
    clamp_selects=(0xa3ede3, 0xa3ee79, 0xa3ef0f, 0xa3efa5, 0xa3f03b, 0xa3f0d1),
    read_sites=(0xa3e185, 0xa3e192, 0xa3e19e, 0xa3e1aa, 0xa3e1b6, 0xa3e1c2),
    setters=(0xa3e25c, 0xa3e2ac, 0xa3e2f5, 0xa3e33e, 0xa3e387, 0xa3e3d1),
    notice=0xa3f505, refresh_call=0xa3f551,
    set_name=0x1532bc0, add_widget=0xd17e90,
    methods=dict(wr_vcore=0x3cf550, wr_vcore2=0x3cec90, edit=0xddc6d0, uint=0x14317a0,
                 ascii=0x142ec90, notice=0xe97a60, dialog=0xe96ab0, size=0xd2d610,
                 destroy=0xe93cd0, translate=0x150f900, title=0xd33800, caption=0xdbb0c0))
PE = dict(
    router=(0xda29f0, 0xda2a3c), table=0xda2a3c, jump=0xda2a16,
    apply=(0xd66010, 0xd66291), notice_tail=(0xd66519, 0xd665ce),
    empty_branches=(0xd662b8, 0xd66339, 0xd663b7, 0xd66435, 0xd664bd),
    translate=(0xd66c20, 0xd67811), setup=(0xd67820, 12273), setup_reg="r14",
    labels=(0xd8, 0x158, 0x120, 0xc8, 0x118, 0x100),
    names=(0xd67dc9, 0xd67e48, 0xd67ec7, 0xd67f46, 0xd67fc5, 0xd68044,
           0xd687b7, 0xd691d6, 0xd68d76, 0xd68670, 0xd68cd2, 0xd68ae8, 0xd69ea6, 0xd69f34),
    write_sites=(0xd6608f, 0xd660f5, 0xd6615e, 0xd661c4, 0xd66228, 0xd6628c),
    clamp_values=(0xd6604a, 0xd6604a, 0xd6611c, 0xd6604a, 0xd6611c, 0xd6611c),
    clamp_selects=(0xd66085, 0xd660eb, 0xd66155, 0xd661ba, 0xd6621f, 0xd66283),
    read_sites=(0xd66772, 0xd6677d, 0xd66788, 0xd66794, 0xd667a0, 0xd667ac),
    setters=(0xd66838, 0xd66871, 0xd668a7, 0xd668dd, 0xd66913, 0xd66949),
    notice=0xd6658a, refresh_call=0xd665a9,
    set_name=0xf87978, add_widget=0xf8a1e8,
    methods=dict(wr_vcore=0x44e630, wr_vcore2=0x44d100),
    iat=dict(edit=0xf89a98, uint=0xf876f8, ascii=0xf879e0, notice=0xf89938,
             dialog=0xf89948, qsize=0xf876f0, size=0xf89998, destroy=0xf89940,
             translate=0xf87918, title=0xf8a228, caption=0xf8a200))


def digest(value):
    return hashlib.sha256(value).hexdigest()


def json_digest(value):
    return digest(json.dumps(value, sort_keys=True, separators=(",", ":")).encode())


def ptr(value):
    return struct.pack("<Q", value)


def target(op):
    arg = op.operands[0]
    if arg.type == X86_OP_MEM:
        require(arg.mem.base == X86_REG_RIP, "unexpected indirect call")
        return op.address + op.size + arg.mem.disp
    return arg.imm


class Panel:
    def __init__(self, image, spec, parser, decimal):
        self.image, self.s, self.parser, self.decimal = image, spec, parser, decimal
        self.base, self.win = image.base, bool(image.base)
        self.readspec = B["PE" if self.win else "ELF"]
        self.m = M["Replay"]()
        self.cpu, self.md = self.m.cpu, Cs(CS_ARCH_X86, CS_MODE_64)
        self.md.detail = True
        self.spans = {k: spec[k] for k in ("router", "translate", "apply", "notice_tail")}
        # Map only the empty branch of each additional, unrelated editor.
        start = spec["apply"][1]
        for name, pc in zip(OTHER, spec["empty_branches"], strict=True):
            op = self.op(pc)
            require(op.mnemonic == "je", f"{name} empty guard")
            self.spans["empty " + name] = (start, pc + op.size)
            start = target(op)
        require(start == spec["notice_tail"][0], "last empty guard reaches dialog construction")
        refresh, length = self.readspec["panel"]
        self.spans["refresh"] = (refresh, refresh + length)
        self.counts = {name: Counter() for name in self.spans}
        for name, (start, end) in self.spans.items():
            self.m.put(self.base + start, image.read(start, end - start))
            self.cpu.hook_add(UC_HOOK_CODE, self.visit, name, begin=self.base + start, end=self.base + end - 1)
        self.m.put(self.base + spec["table"], image.read(spec["table"], 24))
        self.methods = {}
        for role, pc in {**spec["methods"], **self.readspec["vrm"], "byte": self.readspec["byte"][0]}.items():
            self.hook(self.base + pc, role)
        if self.win:
            for i, (role, pc) in enumerate({**spec["iat"], **self.readspec["iat"]}.items()):
                stub = 0x60800000 + 16 * i
                self.m.put(self.base + pc, ptr(stub))
                self.hook(stub, role)
        else:
            for role in ("number", "set_text"):
                self.hook(self.readspec[role], role)
        self.m.put(PANEL + 0x50, ptr(UI))
        for off in range(0, 0x2a0, 8):
            self.m.put(UI + off, ptr(WIDGETS + off))
        self.parents = {0x60900000 + off: off for off in set(MEMBERS)}
        for obj, off in self.parents.items():
            self.m.put(PANEL + off, ptr(obj))
        self.edit_names = dict(zip((*UI_EDITS, *UI_OTHER), (*EDITS, *OTHER), strict=True))
        self.sites = {}
        self.parse_count = 0
        self.qt_values = {}
        self.strings, self.text_at = {}, {}

    def op(self, pc):
        return next(self.md.disasm(self.image.read(pc, 15), pc, count=1))

    def hook(self, addr, role):
        require(addr not in self.methods, "aliased callback")
        self.methods[addr] = role
        self.m.hook(addr, self.external)

    def reg(self, name, value=None):
        reg = getattr(x86, "UC_X86_REG_" + name.upper())
        if value is None:
            return self.cpu.reg_read(reg)
        self.cpu.reg_write(reg, value)

    def u64(self, addr):
        return struct.unpack("<Q", self.cpu.mem_read(addr, 8))[0]

    def cstring(self, addr):
        return self.image.read(addr - self.base, 160).split(b"\0", 1)[0].decode("utf-8")

    def intern(self, value):
        if value not in self.strings:
            entry = 0x60500000 + 16 * len(self.strings)
            self.m.put(entry, struct.pack("<ii", -1, len(value.encode("utf-16le")) // 2))
            self.strings[value], self.text_at[entry] = entry, value
        return self.strings[value]

    def qtext(self, obj):
        return self.text_at[self.u64(obj)]

    def result(self, dest, value):
        self.m.put(dest, ptr(self.intern(value)))
        self.reg("rax", dest)

    def abs_site(self, size):
        return self.u64(self.reg("rsp")) - self.base - size

    def site(self, kind, size):
        pc = self.abs_site(size)
        require(self.sites.setdefault(kind, pc) == pc, "call site changed: " + kind)
        return pc

    def visit(self, _uc, addr, _size, role):
        pc = addr - self.base
        self.counts[role][pc] += 1
        if role == "refresh" and pc == self.readspec["panel"][0]:
            require(self.abs_site(5) == self.s["refresh_call"], "nested refresh caller")
            self.events.append(["refresh"])

    def stop(self, label):
        self.boundary = label
        self.cpu.emu_stop()

    def external(self, _uc, addr, _size, _userdata):
        op = self.methods[addr]
        a, b, c, d = (self.reg(r) for r in (("rcx", "rdx", "r8", "r9") if self.win else ("rdi", "rsi", "rdx", "rcx")))
        size = 6 if self.win else 5
        if op == "translate":
            require(self.cstring(b) == "w890_mb", "translation context")
            self.current_translation = (c - self.base, self.abs_site(size))
            self.result(a, self.cstring(c))
        elif self.translating and op in ("title", "caption", "set_text"):
            if a != PANEL:
                self.captions[a - WIDGETS] = (self.qtext(b), *self.current_translation, self.abs_site(size))
        elif op in ("destructor", "destroy", "dialog", "size"):
            pass
        elif op == "qsize":
            require(b == c == 600, "dialog size")
            self.reg("rax", a)
        elif op == "edit":
            obj, dest = (a, b) if self.win else (b, a)
            name = self.edit_names[obj - WIDGETS]
            self.seen[name] += 1
            ordinal = self.seen[name]
            require(ordinal <= (1 if name in OTHER else 2), "unexpected edit read")
            self.site(name + " text " + str(ordinal), size)
            text = "" if name in OTHER else self.case["first" if ordinal == 1 else "second"][EDITS.index(name)]
            self.events.append(["text", name, ordinal, text])
            self.result(dest, text)
        elif op == "uint":
            require((b, c) == (0, 10), "QString::toUInt arguments")
            name, text = self.events[-1][1], self.qtext(a)
            require(self.events[-1] == ["text", name, 2, text], "parse source")
            self.site(name + " toUInt", size)
            value = self.parser.convert(text)
            require(self.qt_values.setdefault(text, value) == value, "repeat Qt conversion")
            self.parse_count += 1
            self.reg("eax", value)
            self.events.append(["parse", name, value])
        elif op in ("wr_vcore", "wr_vcore2"):
            i = self.s["write_sites"].index(self.abs_site(5))
            owner, value = self.parents[a], b & 0xffffffff
            require((op, owner) == (WRITERS[i], MEMBERS[i]), "typed voltage write routing")
            self.events.append(["request", EDITS[i], hex(owner), op, value])
            if self.case["cut"] == "request-" + str(i):
                self.stop(self.case["cut"])
            self.reg("eax", self.case["helper_result"])
        elif op == "ascii":
            self.reg("rax", self.intern(self.image.read(a - self.base, b).decode("ascii")))
        elif op == "notice":
            require(self.abs_site(size) == self.s["notice"] and a == PANEL and d == 0x400, "information dialog")
            self.events.append(["notice", self.qtext(b), self.qtext(c)])
            if self.case["cut"] == "notice":
                self.stop("notice")
            self.reg("eax", 0x400)
        elif op == "byte":
            i = self.byte_count
            require(self.abs_site(5) == self.readspec["read_sites"][i], "unrelated byte read call order")
            self.byte_count += 1
            self.events.append(["byte-read", i + 1])
            self.reg("eax", 0)  # A fixed independent read observation.
        elif op in self.readspec["vrm"]:
            i = self.getter_count
            require((op, self.parents[a]) == (B["GETTER_NAMES"][i], B["GETTER_MEMBERS"][i]), "typed readback routing")
            if i < 6:
                require(self.abs_site(5) == self.s["read_sites"][i], "voltage readback site")
            self.events.append(["getter", op, hex(self.parents[a])])
            self.getter_count += 1
            if self.case["cut"] == "getter-" + str(i):
                self.stop(self.case["cut"])
            self.reg("eax", self.case["readback"][i] if i < 6 else 80 + i)
        elif op == "number":
            require(c == 10 and self.getter_count == 14, "decimal publication order")
            self.result(a, self.decimal.format(b & 0xffffffff))
        elif op == "set_text":
            i = self.setter_count
            if self.case["cut"] == "setter-" + str(i):
                self.stop(self.case["cut"])
                return
            if i < 6:
                require(a == WIDGETS + self.s["labels"][i] and self.abs_site(size) == self.s["setters"][i],
                        "readback label receiver and site")
                self.visible[i] = self.qtext(b)
                self.events.append(["publish", LABELS[i], self.visible[i]])
            self.setter_count += 1
        else:
            raise ValueError(f"Unexpected original callback {op}")

    def start(self, rva, args):
        argnames = ("rcx", "rdx", "r8", "r9") if self.win else ("rdi", "rsi", "rdx", "rcx")
        for reg, value in zip(argnames, args):
            self.reg(reg, value)
        self.reg("rsp", STACK + 0xfc8)
        self.m.put(STACK + 0xfc8, ptr(STOP))
        self.cpu.emu_start(self.base + rva, STOP, count=6000)
        require(self.boundary != "returned" or self.reg("rip") == STOP, "original function did not return")

    def translate(self):
        self.translating, self.boundary, self.captions = True, "returned", {}
        self.start(self.s["translate"][0], (UI, PANEL))
        self.translating = False
        captions = list(CAPTIONS)
        if self.win:
            captions[2] = "FAON_0.77v_In"
        require([self.captions[off][0] for off in (*self.s["labels"], 0x210, 0x218)] == [*captions, "MV", "Apply"],
                "six original rail captions, unit and primary button")

    def run(self, case):
        self.case, self.boundary, self.seen, self.events = case, "returned", Counter(), []
        self.byte_count = self.getter_count = self.setter_count = 0
        self.visible = list(case["prior"])
        self.start(self.s["router"][0], (PANEL, 0, 1, 0))
        return dict(events=self.events, display=self.visible, setters=self.setter_count, boundary=self.boundary)

    def source(self):
        start, size = self.s["setup"]
        ops = list(self.md.disasm(self.image.read(start, size), start))
        pos = {op.address: i for i, op in enumerate(ops)}
        bindings = {}
        anchors = {*self.sites.values(), *self.s["empty_branches"], *self.s["write_sites"], *self.s["read_sites"],
                   *self.s["setters"], self.s["jump"], self.s["notice"], self.s["refresh_call"]}
        for name, off, rva in zip((*EDITS, *LABELS, "label_15", "pushButton"), (*UI_EDITS, *self.s["labels"], 0x210, 0x218),
                                  self.s["names"], strict=True):
            i = pos[rva]
            atom = ops[i]
            literal = atom.address + atom.size + atom.operands[1].mem.disp
            require(atom.mnemonic == "lea" and atom.operands[1].mem.base == X86_REG_RIP and
                    self.cstring(self.base + literal) == name, "setupUi objectName literal " + name)
            def member(arg):
                return (arg.type == X86_OP_MEM and atom.reg_name(arg.mem.base) == self.s["setup_reg"] and
                        arg.mem.disp == off and arg.size == 8)
            stores = [o for o in ops[i-5:i] if o.mnemonic == "mov" and member(o.operands[0])]
            assigns = [o for o in ops[i:i+12] if o.mnemonic == "call" and target(o) == self.s["set_name"]]
            require(len(stores) == len(assigns) == 1, f"setupUi store and setObjectName for {name}")
            binding = dict(ui_member=hex(off), store=hex(stores[0].address), name_reference=hex(rva),
                           name_literal=hex(literal), set_object_name=hex(assigns[0].address))
            anchors.update([rva, stores[0].address, assigns[0].address])
            if name in EDITS:
                additions = [j for j in range(i+1, i+42) if ops[j].mnemonic == "call" and target(ops[j]) == self.s["add_widget"]]
                require(len(additions) == 1, "edit vertical layout add")
                j = additions[0]
                loads = [o for o in ops[j-5:j] if o.mnemonic == "mov" and member(o.operands[1])]
                owner_loads = [o for o in ops[j-5:j] if o.mnemonic == "mov" and o.operands[1].type == X86_OP_MEM and
                               atom.reg_name(o.operands[1].mem.base) == self.s["setup_reg"] and o.operands[1].mem.disp == 0x40]
                require(len(loads) == len(owner_loads) == 1, "editor and common vertical layout receiver")
                binding.update(layout_member="0x40", append_call=hex(ops[j].address))
                row = EDITS.index(name)
                cap_site, cmov = self.s["clamp_values"][row], self.s["clamp_selects"][row]
                limit = self.op(cap_site)
                require(limit.mnemonic == "mov" and limit.operands[1].imm == CAPS[row], "editor limit")
                require(self.op(cmov).mnemonic == ("cmova" if self.win else "cmovbe"), "unsigned select")
                require(target(self.op(self.s["write_sites"][row])) == self.s["methods"][WRITERS[row]],
                        "typed helper target")
                binding.update(maximum_literal_instruction=hex(cap_site), unsigned_select=hex(cmov))
                anchors.update([ops[j].address, cap_site, cmov])
            else:
                caption, text, call, publish = self.captions[off]
                binding.update(caption=caption, caption_literal=hex(text), translate_call=hex(call), text_setter=hex(publish))
                anchors.update([call, publish])
            bindings[name] = binding
        code = {}
        for label, (begin, end) in self.spans.items():
            seen = self.counts[label]
            require(bool(seen), "unvisited slice " + label)
            code[label] = dict(start=hex(begin), end_exclusive=hex(end), sha256=digest(self.image.read(begin,end-begin)),
                               instruction_visits=sum(seen.values()), distinct_instructions=len(seen))
        instructions = []
        for pc in sorted(anchors):
            op = self.op(pc)
            instructions.append(dict(rva=hex(pc), bytes=op.bytes.hex(), instruction=f"{op.mnemonic} {op.op_str}"))
        return dict(sha256=digest(self.image.data), image_base=hex(self.base), slices=code, bindings=bindings,
                    instruction_anchors=instructions,
                    edit_and_parser_sites={k: hex(v) for k, v in sorted(self.sites.items())}, router_jump=hex(self.s["jump"]),
                    helper_entries={k: hex(self.s["methods"][k]) for k in sorted(set(WRITERS))},
                    helper_call_sites=list(map(hex,self.s["write_sites"])), notice=hex(self.s["notice"]),
                    nested_refresh_call=hex(self.s["refresh_call"]), voltage_getters=list(map(hex,self.s["read_sites"])),
                    voltage_setters=list(map(hex,self.s["setters"])))


def sample(name, first=NORMAL, second=None, readback=READS, cut=None, helper_result=0, prior=None):
    return dict(name=name, first=list(first), second=list(first if second is None else second),
                readback=list(readback), prior=list(prior or ("old-" + w for w in LABELS)),
                cut=cut, helper_result=helper_result)


def inputs():
    for mask in range(64):
        first = [text if mask & 1 << i else "" for i, text in enumerate(NORMAL)]
        yield sample(f"presence-{mask:02x}", first)
    for delta in (-1, 0, 1):
        yield sample(f"all-six-at-caller-cap{delta:+d}", [str(v + delta) for v in CAPS])
    yield sample("ordinary-decimal-notation", second=("  +01777 ", "+001810", "0995", "1811", "\t1091", "1109\u3000"))
    yield sample("first-observation-only-gates", first=("appeared", " ", "again", " ", "again", "again"),
                 second=("1790", "1802", "1001", "1797", "1087", "1107"))
    yield sample("empty-first-hides-later-text", first=("",) * 6, second=NORMAL)
    yield sample("missing-conversion-flag", second=("invalid", "", "1.8", "-1", " ", "4294967296"))
    yield sample("unsigned-maximum-at-typed-boundary", second=("4294967295",) * 6)
    yield sample("independent-readbacks", readback=(1699, 1837, 1007, 1763, 1151, 1093))
    yield sample("different-helper-return-register", helper_result=1)
    for row in range(6):
        yield sample("stopped-at-typed-request-" + str(row), cut="request-" + str(row))
    yield sample("dialog-open", cut="notice")
    for row in (0, 5, 13):
        yield sample("read-observation-ended-" + str(row), cut="getter-" + str(row))
    for count in range(7):
        yield sample("after-voltage-setters-" + str(count), cut="setter-" + str(count))


def expected(case):
    """Independent finite-input oracle for the observable caller and publication boundaries."""
    events, visible = [], list(case["prior"])
    def result(count=0, boundary=None):
        return dict(events=events, display=visible, setters=count, boundary=boundary or "returned")
    for i, (first, second) in enumerate(zip(case["first"], case["second"], strict=True)):
        name = EDITS[i]
        events.append(["text", name, 1, first])
        if not first:
            continue
        # The original parsers run on every observed second read. This oracle covers only our fixed strings.
        value = 0 if second in ("invalid", "", "1.8", "-1", " ", "4294967296") else int(second.strip(), 10)
        events.extend((["text", name, 2, second], ["parse", name, value],
                       ["request", name, hex(MEMBERS[i]), WRITERS[i], min(value, CAPS[i])]))
        if case["cut"] == "request-" + str(i):
            return result(boundary=case["cut"])
    events.extend(["text", name, 1, ""] for name in OTHER)
    events.append(["notice", "Write", "Applied!"])
    if case["cut"] == "notice":
        return result(boundary="notice")
    events.append(["refresh"])
    events.extend(["byte-read", i + 1] for i in range(5))
    for i, (role, off) in enumerate(zip(B["GETTER_NAMES"], B["GETTER_MEMBERS"], strict=True)):
        events.append(["getter", role, hex(off)])
        if case["cut"] == "getter-" + str(i):
            return result(boundary=case["cut"])
    for i in range(19):
        if case["cut"] == "setter-" + str(i):
            return result(i, case["cut"])
        if i < 6:
            visible[i] = str(case["readback"][i])
            events.append(["publish", LABELS[i], visible[i]])
    return result(19)


def source_identities(elf, pe):
    wanted = {0xa3ed30: "_ZN7w890_mb21on_pushButton_clickedEv", 0xa3e080: "_ZN7w890_mb7refreshEv",
              0x3cf550: "_ZN10VRM_PARENT8wr_vcoreEi", 0x3cec90: "_ZN10VRM_PARENT9wr_vcore2Ei",
              0x14317a0: "_ZNK7QString6toUIntEPbi", 0xa382f0: "_ZN10Ui_w890_mb13retranslateUiEP7QWidget"}
    data = elf.data
    shoff, = struct.unpack_from("<Q", data, 40)
    stride, count = struct.unpack_from("<HH", data, 58)
    sections = [struct.unpack_from("<IIQQQQIIQQ", data, shoff + i * stride) for i in range(count)]
    symtab, = [s for s in sections if s[1] == 2]
    names = sections[symtab[6]][4]
    symbols = {}
    for pos in range(symtab[4], symtab[4] + symtab[5], symtab[9]):
        name, _, _, _, addr, size = struct.unpack_from("<IBBHQQ", data, pos)
        if addr in wanted and data[names + name:data.index(0, names + name)].decode() == wanted[addr]:
            symbols[hex(addr)] = dict(symbol=wanted[addr], size=size)
    require(len(symbols) == len(wanted), "ELF symbol table")
    import pefile
    with pefile.PE(data=pe.data, fast_load=True) as raw:
        raw.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_IMPORT"]])
        imports = {i.address - pe.base: (m.dll.decode(), i.name.decode() if i.name else "")
                   for m in raw.DIRECTORY_ENTRY_IMPORT for i in m.imports}
    stems = dict(edit="?text@QLineEdit@", uint="?toUInt@QString@", notice="?information@QMessageBox@",
                 translate="?translate@QCoreApplication@", set_name="?setObjectName@QObject@",
                 add_widget="?addWidget@QBoxLayout@", number="?number@QString@@SA?AV1@HH",
                 set_text="?setText@QLabel@")
    selected = {}
    for name, prefix in stems.items():
        loc = {**PE["iat"], **B["PE"]["iat"], "set_name": PE["set_name"], "add_widget": PE["add_widget"]}[name]
        dll, exported = imports[loc]
        require(exported.startswith(prefix), "Tool.exe import " + name)
        selected[name] = dict(iat=hex(loc), dll=dll, symbol=exported)
    return dict(elf_symbols=symbols, pe_imports=selected)


def build(args):
    qt = args.qt_core or args.windows.with_name("Qt5Core.dll")
    with B["reference_elf"](args) as elf_path:
        elf = Source("elf", elf_path.read_bytes())
        pe = Source("windows", args.windows.read_bytes())
        boards = [Panel(elf, ELF, QT["OriginalQt"](elf_path), B["ElfDecimalNumber"](elf_path)),
                  Panel(pe, PE, QT["WindowsQtUnsigned"](qt), B["PeDecimalNumber"](qt))]
        for board in boards:
            board.translate()
        counts, ledger, examples = Counter(), [], []
        choose = {"presence-00", "presence-25", "ordinary-decimal-notation", "missing-conversion-flag",
                  "independent-readbacks", "dialog-open", "continued-after-two-published"}
        def observe(case):
            results = [board.run(case) for board in boards]
            require(results[0] == results[1] == expected(case), "original edition or oracle mismatch: " + case["name"])
            for outcome in results:
                counts["primary_apply_entries"] += 1
                counts["returned_primary_apply"] += int(outcome["boundary"] == "returned")
                counts["total_refresh_setters"] += outcome["setters"]
                for event in outcome["events"]:
                    counts[event[0]] += 1
            ledger.append(dict(name=case["name"], input_sha256=json_digest(case), observation_sha256=json_digest(results[0])))
            if case["name"] in choose:
                examples.append(dict(input=case, observation=results[0]))
            return results[0]["display"]
        for case in inputs():
            observe(case)
        old = observe(sample("prior-complete-first"))
        changed = (1803, 1827, 1013, 1861, 1127, 1143)
        held = observe(sample("prior-observation-ends-at-final-OCP", readback=changed, prior=old, cut="getter-13"))
        require(held == old, "prior display retained before final OCP returns")
        mixed = observe(sample("continued-after-two-published", readback=changed, prior=held, cut="setter-2"))
        require(mixed == [str(changed[0]), str(changed[1]), *old[2:]], "partial independent readback")
        for board in boards:
            require(board.parse_count == counts["parse"] // 2 and board.counts["router"][board.s["jump"]] == len(ledger),
                    "actual Qt conversions and Qt method dispatches")
        require(boards[0].qt_values == boards[1].qt_values, "per-edition numeric conversions")
        require(boards[0].decimal.rendered == boards[1].decimal.rendered, "edition decimal labels")
        sources = {k: b.source() for k, b in zip(("elf","pe"), boards)}
        counts["distinct_paired_fixtures"] = len(ledger)
        counts["original_form_translation_entries"] = len(boards)
        counts["original_router_entries"] = counts["primary_apply_entries"]
        counts["distinct_original_qt_decimal_conversions"] = sum(len(b.decimal.rendered) for b in boards)
        counts["original_replays"] = (counts["primary_apply_entries"] + counts["original_form_translation_entries"] +
                                      counts["parse"] + counts["distinct_original_qt_decimal_conversions"])
        counts["source_instruction_windows"] = sum(len(s["instruction_anchors"]) for s in sources.values())
        counts["source_byte_slices"] = sum(len(b.spans) for b in boards)
        counts["original_instruction_visits_in_listed_slices"] = sum(sum(v.values()) for b in boards for v in b.counts.values())
        counts["distinct_original_instructions_in_listed_slices"] = sum(len(v) for b in boards for v in b.counts.values())
        counts["physical_writes"] = 0
        return dict(schema="octool.r7.w890-d.original.v1", baseline="ef08469", platform="W890", track="D",
                    hardware_accessed=False, counts=dict(sorted(counts.items())),
                    source_identities=source_identities(elf, pe), sources=sources,
                    windows_qt=dict(sha256=digest(qt.read_bytes()), to_uint_export_rva="0xb68a0",
                                    signed_decimal_export_rva=hex(boards[1].decimal.rva)),
                    rows=[dict(edit=e, caption_elf=boards[0].captions[ELF["labels"][i]][0],
                               caption_pe=boards[1].captions[PE["labels"][i]][0], display=LABELS[i], units="mV",
                               parent_member=hex(MEMBERS[i]), helper=WRITERS[i], maximum_mv=CAPS[i],
                               read_helper=B["GETTER_NAMES"][i], getter_ordinal=i+6, setter_ordinal=i+1)
                          for i,e in enumerate(EDITS)],
                    apply="The first text() result gates by UTF-16 length. A nonempty result causes a second text() and QString::toUInt(nullptr,10). The unsigned caller clamps that converted value to the row's maximum. Empty first reads skip the helper. The six typed helpers end at opaque callbacks. Every later direct-EC editor is blank.",
                    publication="After checking all eleven editors the slot shows Write / Applied! even when they are all empty. Refresh starts after the information dialog returns. Five separate byte reads, six voltage getters, four load-line getters and four OCP getters precede all setters. The first six setters display independent voltage readbacks in edit order.",
                    legacy_quirks=dict(
                        w890_board_primary_faon_caption_depends_on_edition="The third edit has the same owner, helper, upper limit and readback label in both builds. The original Linux label_10 translation is FAON_1.0v_In and Windows is FAON_0.77v_In.",
                        w890_board_primary_blank_apply_still_notifies_and_reads="A joint all-empty capture reaches the same notice and independently publishes all six readbacks on both builds.",
                        w890_board_primary_nonempty_parse_failure_reaches_zero_argument="A failed second conversion supplies zero at the typed helper boundary. The caller uses a null success pointer and an unsigned upper clamp."),
                    baseline_comparison="R6 documented the separate VRM tuning window and two motherboard voltage readbacks. The primary board Apply six-edit map, clamps, caller ordering and build-specific form caption extend that baseline.",
                    limits="Only the fixed original ELF and PE, pinned Qt numeric conversion and Qt integer formatting, and normalized bounded fixtures. The compiler's symbols identify the ELF parents. The stripped PE counterparts are matched by both ABI call sites and the same paired readback owners. QWidget objects, dialog answers and all hardware-facing parents and readers are synthetic. Reports stop at typed arguments. No physical setting, device confirmation, direct-EC write body, persistence or calibration is inferred. Capture endpoints represent observation prefixes.",
                    count_scope="Original replays include one per external method-router invocation, one per UI translation, every native Qt parse, and each distinct native decimal conversion. Nested refresh entries are reported separately. Instruction visits count only the listed panel/router/translation slices. Source instruction windows are distinct per-image original instruction coordinates. Total setters include unrelated fields, and publish counts named voltage labels.",
                    later_empty_fields=list(OTHER), qt_parser_values=boards[0].qt_values,
                    examples=examples, paired_fixture_digests=ledger)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--elf", type=Path)
    p.add_argument("--linux-zip", type=Path, default=ROOT / "dist/octool-linux.zip")
    p.add_argument("--windows", type=Path, default=ROOT.parent / "octool-windows/Tool.exe")
    p.add_argument("--qt-core", type=Path)
    p.add_argument("--scratch", type=Path, default=ROOT / ".tmp-codex/r7-35_d_w890/tmp")
    mode = p.add_mutually_exclusive_group(required=True)
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    args = p.parse_args()
    result = build(args)
    raw = (json.dumps(result, ensure_ascii=False, indent=2) + "\n").encode("utf-8")
    if args.output:
        args.output.write_bytes(raw)
    else:
        require(args.check.read_bytes().replace(b"\r\n", b"\n") == raw, "archived W890-D report differs")
    print(json.dumps(result["counts"], sort_keys=True))


if __name__ == "__main__":
    main()

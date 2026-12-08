#!/usr/bin/env python3
"""Replay the original named TR5 panel's ordered readout/Enable publication on both builds."""

import argparse
from collections import Counter
import hashlib
import json
from pathlib import Path
import runpy
import struct

from capstone import Cs, CS_ARCH_X86, CS_MODE_64
from capstone.x86_const import X86_OP_MEM, X86_REG_R14, X86_REG_RIP
import pefile
from unicorn import UC_HOOK_CODE
from unicorn import x86_const as x86


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
WIN = runpy.run_path(str(HERE / "replay-r7-wrx90-c.py"))
ELF_UI = runpy.run_path(str(HERE / "replay-trx50-full-refresh.py"))
COMMON = WIN["COMMON"]
Image, Replay, u64 = (COMMON[key] for key in ("Image", "Replay", "u64"))
STACK, PANEL, UI, WIDGETS, QDATA, STOP = (COMMON[key] for key in ("STACK", "PANEL", "UI", "WIDGETS", "QDATA", "STOP"))
PE = WIN["PE"]
ELF_META, ELF_CTOR, ELF_REFRESH, ELF_PUBLISH = 0xa79950, 0x9ce260, 0x9cd670, 0x9cdb63
ELF_END = 0x9ce259
LABELS = tuple(ELF_UI["NAMES"][2:-1])
OFFSETS = {name: offset for offset, name in ELF_UI["OBJECTS"].items()}
CONTROL = {offset: name for name, offset in OFFSETS.items()}
MEMBERS = {name: offset for offset, name in WIN["MEMBERS"].items()}
EDIT_FOR = {f.label: f.edit for f in WIN["FIELDS"]}
EDIT_FOR["label_35"] = "lineEdit_17"
BOARDS = ("Pro WS TRX50-SAGE WIFI", "Pro WS WRX90E-SAGE SE")
# The 13 changeable outputs are pairwise distinguishable in each complete sample.
CAPTURES = {
    "display-a": {"selectors": [(160, 7, 0), (153, 8, 1), (167, 9, 0), (181, 10, 1), (285, 0, 1)],
                  "smb": [0x85, 3], "loadline": [2, 3, 4, 5], "clocks": [100.5, 100, 101], "enable": 0x28},
    "display-b": {"selectors": [(170, 11, 1), (155, 12, 0), (180, 13, 1), (164, 14, 0), (293, 0, 0)],
                  "smb": [6, 0x83], "loadline": [6, 7, 8, 1], "clocks": [101.5, 102, 103], "enable": 0x60},
}
QT_IMPORTS = {0xf87718: "?number@QString@@SA?AV1@HH@Z", 0xf8a178: "?setText@QLabel@@QEAAXAEBVQString@@@Z",
              0xf89690: "?setChecked@QAbstractButton@@QEAAX_N@Z", 0xf87978: "?setObjectName@QObject@@QEAAXAEBVQString@@@Z"}


def equal(actual, expected, where):
    if actual != expected:
        raise ValueError(f"{where}: {actual!r} != {expected!r}")


def digest(data):
    return hashlib.sha256(data).hexdigest()


def series_digest(items):
    return digest(json.dumps(items, sort_keys=True, separators=(",", ":")).encode())


def code_span(image, base, start, end):
    return {"rva": hex(start), "size": end - start, "sha256": digest(image.read(base + start, end - start))}


def initial_captions(image, abi, original, widgets):
    """Replay both actual retranslateUi bodies so a held first refresh starts with their source text."""
    windows = abi == "pe"
    base = PE if windows else 0
    fn = original["retranslate"]
    start, size = int(fn["rva"], 16), fn["size"]
    body = image.read(base + start, size)
    equal(digest(body), fn["sha256"], "original retranslateUi span")
    machine = Replay()
    cpu = machine.cpu
    machine.put(base + start, body)
    for obj in widgets.values():
        if "offset" in obj:
            offset = int(obj["offset"], 16)
            machine.put(UI + offset, u64(WIDGETS + offset))
    live, observed, count = {}, {}, Counter()

    def callback(op):
        def perform(_uc, _pc, _size, _data):
            regs = ("RCX", "RDX", "R8") if windows else ("RDI", "RSI", "RDX")
            dest, arg, arg2 = (cpu.reg_read(getattr(x86, "UC_X86_REG_" + r)) for r in regs)
            if op == "translate":
                equal(image.read(arg, 8), b"tr5_mb2\0", "source translation context")
                text = image.read(arg2, 80).split(b"\0", 1)[0].decode("ascii")
                live[dest] = (text, hex(arg2 - base))
                machine.put(dest, u64(QDATA))
                cpu.reg_write(x86.UC_X86_REG_RAX, dest)
                count["translations"] += 1
            elif op != "destroy":
                count["setters"] += 1
                name = CONTROL.get(dest - WIDGETS)
                if name in (*LABELS, "checkBox"):
                    ret, = struct.unpack("<Q", cpu.mem_read(cpu.reg_read(x86.UC_X86_REG_RSP), 8))
                    site = hex(ret - base - (6 if windows else 5))
                    equal(site, widgets[name][abi + "_setCaption"], "startup setter in both original captures")
                    equal(op, "button" if name == "checkBox" else "label", "startup widget type")
                    text, literal = live[arg]
                    equal(text, widgets[name]["caption"], "default translated source text")
                    observed[name] = {"text": text, "literal": literal, "setter": site}
        return perform

    hooks = ((0xf87918, "translate"), (0xf87a10, "destroy"), (0xf8a178, "label"), (0xf8a200, "button"), (0xf8a228, "title")) if windows else (
         (0x150f900, "translate"), (0xdd6610, "label"), (0xdbb0c0, "button"), (0xd33800, "title"))
    for index, (slot, op) in enumerate(hooks):
        addr = slot
        if windows:
            addr = 0x60300000 + 16 * index
            machine.put(base + slot, u64(addr))
        machine.hook(addr, callback(op))
    cpu.reg_write(x86.UC_X86_REG_RCX if windows else x86.UC_X86_REG_RDI, UI)
    cpu.reg_write(x86.UC_X86_REG_RDX if windows else x86.UC_X86_REG_RSI, PANEL)
    machine.run(base + start)
    equal(dict(count), {"translations": 36, "setters": 36}, "complete startup translation and setter count")
    equal(set(observed), {*LABELS, "checkBox"}, "startup text for all 15 display controls")
    return {"span": fn, "returned": True, "translations": count["translations"], "setters": count["setters"], "controls": observed}


def read_source(pe, elf):
    archive = json.loads((ROOT / "docs/validation/r7-trx50-inventory.json").read_bytes())["panels"]["tr5_mb2"]
    rows = {r["display_widget"]: r for r in archive["rows"]}
    widgets = {r["object"]: r for r in archive["objects"]}
    equal(tuple(rows), LABELS, "inventory layout row order")
    setup = {abi: initial_captions(img, abi, archive["original"][abi], widgets) for abi, img in (("pe", pe), ("elf", elf))}
    for name in LABELS:
        equal([setup[abi]["controls"][name]["text"] for abi in ("pe", "elf")], [rows[name]["display_initial_text"]] * 2, "independent pre-refresh texts")
    with pefile.PE(data=pe.data, fast_load=True) as parsed:
        parsed.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_IMPORT"]])
        resolved = {e.address - PE: [dll.dll.decode(), e.name.decode()] for dll in parsed.DIRECTORY_ENTRY_IMPORT
                    for e in dll.imports if e.address - PE in QT_IMPORTS}
    equal({iat: entry[1] for iat, entry in resolved.items()}, QT_IMPORTS, "PE Qt imports")
    decoder = Cs(CS_ARCH_X86, CS_MODE_64)
    decoder.detail = True

    def decode(img, base, first, last):
        return list(decoder.disasm(img.read(base + first, last - first), first))

    def slot(ins):
        if ins.mnemonic != "call":
            return None
        op = ins.operands[0]
        if op.type == X86_OP_MEM and op.mem.base == X86_REG_RIP:
            return ins.address + ins.size + op.mem.disp
        return None

    form = decode(pe, PE, 0xce7e00, 0xce7e00 + 8815)
    found = {}
    for i, ins in enumerate(form):
        if slot(ins) != 0xf87978:
            continue
        prev = form[max(0, i - 14):i]
        stores = [a for a in prev if a.mnemonic == "mov" and a.operands[0].type == X86_OP_MEM
                  and a.operands[0].mem.base == X86_REG_R14 and a.op_str.endswith(", rdi")]
        if not stores or not any(a.mnemonic == "mov" and a.op_str == "rcx, rdi" for a in prev[-5:]):
            continue
        store = stores[-1]
        offset = store.operands[0].mem.disp
        if offset not in CONTROL or CONTROL[offset] not in (*LABELS, "checkBox"):
            continue
        literal = next(a for a in reversed(prev) if a.mnemonic == "lea" and a.op_str.startswith("rdx, [rip"))
        addr = literal.address + literal.size + literal.operands[1].mem.disp
        name = CONTROL[offset]
        equal(pe.read(PE + addr, len(name) + 1), name.encode() + b"\0", "original PE widget name")
        equal(hex(ins.address), widgets[name]["pe_setObjectName"], "observed setupUi call site")
        found[name] = {"store": hex(store.address), "literal": hex(addr), "setObjectName": hex(ins.address)}
    expected_names = {*LABELS, "checkBox"}
    equal(set(found), expected_names, "all Windows publication widget bindings")
    names_elf = {row["object"]: row for row in ELF_UI["verify_widget_names"](elf.read)}
    code = decode(pe, PE, WIN["SHARED"], 0xce74a8)
    number_sites = [i for i, ins in enumerate(code) if slot(ins) == 0xf87718]
    setter_sites = [i for i, ins in enumerate(code) if slot(ins) == 0xf8a178]
    equal((len(number_sites), len(setter_sites)), (14, 14), "complete Windows publication")
    linux_code = decode(elf, 0, ELF_PUBLISH, ELF_END)
    linux_numbers = [i for i in linux_code if i.mnemonic == "call" and i.op_str == "0x1431cd0"]
    linux_setters = [i for i in linux_code if i.mnemonic == "call" and i.op_str == "0xdd6610"]
    equal((len(linux_numbers), len(linux_setters)), (14, 14), "complete Linux publication")
    result = []
    for name, i, j, ln, ls in zip(LABELS, number_sites, setter_sites, linux_numbers, linux_setters):
        control, base, source = code[i - 4:i - 1]
        equal((control.operands[1].mem.disp, base.op_str, source.operands[1].mem.disp),
              (OFFSETS[name], "r8d, 0xa", MEMBERS[name]), "PE source, base and destination pairing")
        equal([x.mnemonic for x in code[i:j + 1]], ["call", "nop", "mov", "mov", "call"], "PE conversion-to-setter path")
        equal((code[i + 2].op_str, code[i + 3].op_str), ("rdx, rax", "rcx, rbx"), "Qt setter receives formatted string and widget")
        equal((rows[name]["edit_widget"], int(widgets[name]["offset"], 16), names_elf[name]["setObjectName"]),
              (EDIT_FOR[name], OFFSETS[name], widgets[name]["elf_setObjectName"]), "cross-build form identity")
        result.append({"widget": name, "caption": rows[name]["caption"], "setup_text": rows[name]["display_initial_text"],
                       "edit": EDIT_FOR[name], "ui_offset": hex(OFFSETS[name]), "pe_member": hex(MEMBERS[name]),
                       "pe_load": hex(source.address), "pe_number": hex(code[i].address), "pe_set": hex(code[j].address),
                       "elf_number": hex(ln.address), "elf_set": hex(ls.address),
                       "pe_binding": found[name], "elf_binding": names_elf[name]})
    checkbox = {"widget": "checkBox", "caption": widgets["checkBox"]["caption"], "ui_offset": hex(OFFSETS["checkBox"]),
                "bank": 2, "register": "0x5d", "mask": "0x08", "pe_binding": found["checkBox"],
                "elf_binding": names_elf["checkBox"], "pe_read": "0xce744a", "pe_test": "0xce745d", "pe_set": "0xce7467",
                "elf_read": "0x9cdf8d", "elf_test": "0x9cdfa0", "elf_set_true": "0x9cdfa9", "elf_set_false": "0x9cdff2"}
    for insns, tests in ((code, {0xce744a: "0x4d2d70", 0xce745d: "al, 8"}),
                         (linux_code, {0x9cdf8d: "0x4b2920", 0x9cdfa0: "al, 8", 0x9cdd7f: "esi, 0x960"})):
        for address, operand in tests.items():
            equal(next(i.op_str for i in insns if i.address == address), operand, "fixed native tail operand")
    init, = decode(pe, PE, 0xce55bc, 0xce55c6)
    equal((init.mnemonic, init.op_str), ("mov", "dword ptr [rdi + 0x164], 0x960"), "PE ordinary constructor TMC")
    anchors = {}
    for name, img, base, addresses in (("pe", pe, PE, (0xce55bc, 0xce70ca, 0xce7294, 0xce7390, 0xce7442, 0xce745d, 0xce7467)),
                                      ("elf", elf, 0, (0x9ce340, 0x9cdb63, 0x9cdd7f, 0x9cdf80, 0x9cdfa0, 0x9cdff0))):
        anchors[name] = [{"rva": hex(address), "size": 16, "hex": img.read(base + address, 16).hex()} for address in addresses]
    return {"rows": result, "checkbox": checkbox, "initial_retranslate": setup,
            "byte_windows": anchors,
            "tmc": {"pe_constructor_2400": "0xce55bc", "pe_cached_int_load": "0xce7294", "elf_immediate_2400": "0x9cdd7f"},
            "pe_imports": {hex(k): v for k, v in sorted(resolved.items())},
            "spans": {"pe_refresh": code_span(pe, PE, WIN["REFRESH"], 0xce74a8),
                      "pe_publication_through_return": code_span(pe, PE, WIN["SHARED"], 0xce74a8),
                      "pe_menu_named_constructor_call": code_span(pe, PE, 0xbdc660, 0xbdc665),
                      "elf_refresh": code_span(elf, 0, ELF_REFRESH, ELF_END),
                      "elf_constructor": code_span(elf, 0, ELF_CTOR, ELF_CTOR + 0x17d),
                      "elf_publication_and_cleanup": code_span(elf, 0, ELF_PUBLISH, ELF_END),
                      "elf_meta": code_span(elf, 0, ELF_META, ELF_META + 0x56),
                      "elf_menu_named_constructor_call": code_span(elf, 0, 0x8ee65e, 0x8ee663)}}


class View:
    """Synthetic Qt effects applied in one place for either original ABI and both board names."""

    def __init__(self, rows):
        self.values = {r["widget"]: r["setup_text"] for r in rows}
        self.checked = None  # first observation begins before any refresh has published the widget

    def begin(self):
        self.initial = [*self.values.values(), self.checked]
        self.events, self.before, self.sites, self.pauses = [], [], [], []

    def snapshot(self):
        return [*self.values.values(), self.checked]

    def event(self, kind, name, value, site):
        self.before.append(self.snapshot())
        self.events.append([kind, name, value])
        self.sites.append(site)
        if kind == "label":
            self.values[name] = value
        elif kind == "checked":
            self.checked = value

    def hold(self, event):
        self.pauses.append({"before": event, "completed_events": len(self.events), "view": self.snapshot()})

    def verify(self, labels, raw, sites):
        expected = [["label", name, str(labels[name])] for name in LABELS]
        expected.extend([["read", "EC[2,0x5d]", raw], ["checked", "checkBox", bool(raw & 8)]])
        equal(self.events, expected, "all native destinations and arguments in order")
        equal(self.sites, sites, "native call sites for the trace")
        state = self.initial.copy()
        for i, view in enumerate(self.before):
            equal(view, state, f"visible prefix at callback {i}")
            if i < len(LABELS):
                state[i] = expected[i][2]
            elif i == len(LABELS) + 1:
                state[-1] = bool(raw & 8)
        equal(self.snapshot(), state, "state after checkbox setter returned")
        for hold in self.pauses:
            equal(hold["view"], self.before[hold["completed_events"]], "resume the same native callback")


class WindowsPanel(WIN["Panel"]):
    def __init__(self, image, d2, alt, rows):
        self.view = View(rows)
        super().__init__(image, d2, alt)

    def callback(self, uc, pc, size, data):
        name = self.search[pc]
        a, b = self.reg("RCX"), self.reg("RDX")
        event = None
        if name == "set_label":
            event = ("label", CONTROL[a - WIDGETS], self.qstrings[b])
        elif name == "ec_read" and (self.reg("R8B"), self.reg("DL")) == (2, 0x5d):
            event = ("read", "EC[2,0x5d]", self.capture["enable"])
        elif name == "set_checked":
            equal(self.reg("DL") in (0, 1), True, "Qt boolean argument")
            event = ("checked", CONTROL[a - WIDGETS], bool(self.reg("DL")))
        if event:
            native_label_pause = "label/" + event[1]
            if event[0] == "label" and self.wait_for == native_label_pause:
                self.view.hold(native_label_pause)
                self.boundary(native_label_pause)
                return
            hold = {"read": "checkbox/read", "checked": "checkbox/set"}.get(event[0])
            if hold and self.wait_for == hold:
                self.view.hold(hold)
            else:
                # The native return address also distinguishes the five-byte EC call from six-byte IAT calls.
                width = 5 if event[0] == "read" else 6
                site = self.word(self.reg("RSP"), 8) - PE - width
                self.view.event(*event, hex(site))
        super().callback(uc, pc, size, data)


class LinuxPanel:
    def __init__(self, image, d2, alternate, rows):
        self.m, self.view = Replay(), View(rows)
        self.cpu = self.m.cpu
        self.instructions = 0
        self.seen = set()
        self.probes = {0xd2: d2, 0x6c: alternate}
        self.m.put(0x1620910, image.read(0x1620910, 8))
        equal(image.read(0x166235a, 7), b"TR5 MB\0", "Linux constructor title")
        for start, length in ((ELF_META, 0x56), (ELF_CTOR, 0x17d), (ELF_REFRESH, ELF_END - ELF_REFRESH)):
            self.m.put(start, image.read(start, length))
            self.cpu.hook_add(UC_HOOK_CODE, self.count, begin=start, end=start + length - 1)
        for address in (0x3a52b0, 0x3a51e0, 0x1431e90, 0xddc840, 0x4b2950, 0x4b2920,
                        0x3a4180, 0x3b3dc0, 0x3ad020, 0x3b41d0, 0x1431cd0, 0xdd6610, 0xdbc390,
                        0xd44660, 0x25d070, 0x14c6b0, 0x9c9ee0, 0x142ec90, 0xd33800, 0x3a3cb0, 0x3a50a0, 0xd2b8d0):
            self.m.hook(address, self.callback)

    def count(self, _uc, pc, _size, _data):
        self.instructions += 1
        self.seen.add(pc)

    def reg(self, name):
        return self.cpu.reg_read(getattr(x86, "UC_X86_REG_" + name))

    def set(self, name, value):
        self.cpu.reg_write(getattr(x86, "UC_X86_REG_" + name), value)

    def observe(self, event):
        tag = {"read": "checkbox/read", "checked": "checkbox/set"}.get(event[0], "label/" + event[1])
        if tag == self.hold:
            self.view.hold(tag)
            self.hold = None
            self.cpu.emu_stop()
            return False
        ret, = struct.unpack("<Q", self.cpu.mem_read(self.reg("RSP"), 8))
        self.view.event(*event, hex(ret - 5))
        return True

    def callback(self, _uc, pc, _size, _data):
        a, b, c = (self.reg(r) for r in ("RDI", "RSI", "RDX"))
        capture = self.capture
        if pc == 0x14c6b0:
            equal(a, 0x200, "form allocation size")
            self.set("RAX", UI)
        elif pc == 0x9c9ee0:
            equal((a, b), (UI, PANEL), "Linux setupUi")
            for offset in OFFSETS.values():
                self.m.put(UI + offset, u64(WIDGETS + offset))
        elif pc == 0x142ec90:
            equal((a, b), (0x166235a, 6), "Linux window title")
            self.set("RAX", QDATA)
        elif pc == 0x3a3cb0:
            self.set("EAX", int(self.probes[a]))
        elif pc == 0xd2b8d0:
            equal(b, 1, "hidden constructor widget")
            self.hidden.append(CONTROL[a - WIDGETS])
        elif pc in (0x3a52b0, 0x3a51e0):
            value = capture["clocks"][0 if pc == 0x3a52b0 else 1]
            self.set("XMM0", int.from_bytes(struct.pack("<d", value), "little"))
        elif pc in (0x1431e90, 0x1431cd0):
            if pc == 0x1431cd0:
                equal(c, 10, "Linux Qt integer base")
                self.texts[a] = str(struct.unpack("<i", struct.pack("<I", b & 0xffffffff))[0])
            else:
                equal((b, c), (ord("g"), 6), "Linux clock format")
                self.texts[a] = format(struct.unpack("<d", u64(self.reg("XMM0") & ((1 << 64) - 1)))[0], ".6g")
            self.m.put(a, u64(QDATA))
            self.set("RAX", a)
        elif pc == 0xddc840:
            self.clock_updates.append(CONTROL[a - WIDGETS])
        elif pc == 0x4b2950:
            equal(a, PANEL + 0xe8, "Linux selector object")
            if (c, b) == (4, 2):
                self.selected = self.reg("ECX")
                equal(self.selected in range(5), True, "fixed read selector")
            else:
                equal((c, b, self.reg("ECX")), (0, 0x28, 0), "fixed read mode")
        elif pc == 0x4b2920:
            equal(a, PANEL + 0xe8, "Linux EC reader")
            if (c, b) == (2, 0x5d):
                if not self.observe(("read", "EC[2,0x5d]", capture["enable"])):
                    return
                value = capture["enable"]
            else:
                equal(c, 4, "captured rail bank")
                volt, offset, mode = capture["selectors"][self.selected]
                value = {5: mode, 7: volt >> 8, 8: volt & 255, 9: offset >> 8, 10: offset & 255}[b]
            self.set("EAX", value)
        elif pc == 0x3a4180:
            equal((a, b in (1, 2)), (0x22, True), "captured SMB read")
            self.set("EAX", capture["smb"][b - 1])
        elif pc == 0x3ad020:
            addr = self.cpu.mem_read(a + 8, 1)[0]
            self.set("EAX", capture["loadline"][WIN["LL_ADDRESS"].index(addr)])
        elif pc == 0xdd6610:
            self.observe(("label", CONTROL[a - WIDGETS], self.texts[b]))
        elif pc == 0xdbc390:
            equal(b in (0, 1), True, "Linux Qt boolean argument")
            self.observe(("checked", CONTROL[a - WIDGETS], bool(b)))
        elif pc not in (0x3b3dc0, 0x3b41d0, 0xd44660, 0x25d070, 0xd33800, 0x3a50a0):
            raise ValueError(f"unexpected callback {pc:#x}")

    def refresh(self, opening, capture, hold):
        self.capture, self.hold, self.texts, self.clock_updates, self.hidden = capture, hold, {}, [], []
        self.view.begin()
        self.set("RSP", STACK + 0xec8)
        self.m.put(STACK + 0xec8, u64(STOP))
        self.set("RDI", PANEL)
        self.set("RSI", 0)
        self.set("RDX", 0)
        self.cpu.emu_start(ELF_CTOR if opening else ELF_META, STOP, count=10000)
        if hold:
            equal(len(self.view.pauses), 1, "Linux source reached requested observation")
            self.cpu.emu_start(self.reg("RIP"), STOP, count=10000)
        equal(self.reg("RIP"), STOP, "original Linux constructor or method 0 returned")
        equal(self.hidden, ["label_45", "d1_6"] if opening and not self.probes[0xd2] else [], "Linux early visibility")
        equal(self.clock_updates, ["d1_5", "d1_6"], "Linux early clock setters")


def board_routes(pe, elf):
    routes = runpy.run_path(str(HERE / "check-r5-tr5-board-boundaries.py"))
    menu = routes["MENU"]
    fixture = menu["load_fixture"]()
    for fn in fixture["functions"]:
        equal(elf.read(fn["address"], fn["size"]), bytes.fromhex(fn["code_hex"]), "Linux menu fixture from original")
    samples = [(BOARDS[0], 0x1022, -1, 0, "tr5_mb2"), (BOARDS[1], 0x1022, -1, 0, "tr5_mb2"),
               ("WRX90E/TRX50", 0x1002, -1, 0, "tr5_mb2"),
               ("Pro WS trx50-SAGE WIFI", 0x1022, 0, 0x14a4, "tr5_mb"),
               (BOARDS[0], 0x8086, 0, 0x14a4, "unsupported vendor")]
    results = []
    for dmi, vendor, bdf, device, expected in samples:
        machine = menu["MenuMachine"](fixture, dict(board=dmi, vendor=vendor, tr5_bdf=bdf, shimada=False))
        equal(machine.run(menu["AMD"])["outcome"], "returned", "Linux AMD menu")
        win = routes["windows_menu"](pe, dmi, vendor, device, 0)
        linux = machine.panels
        equal(win["panel"], expected, "Windows product route")
        equal(linux[0]["panel"] if linux else "unsupported vendor", expected, "Linux product route")
        if expected == "tr5_mb2":
            equal(([p["call_site"] for p in linux], win["constructor_calls"]), ([0x8ee65e], ["0xbdc660"]), "shared constructor")
        results.append({"product": dmi, "vendor": hex(vendor), "pe_root_device": hex(device), "elf_search_bdf": bdf,
                        "selected": expected, "elf_constructor_calls": [hex(p["call_site"]) for p in linux],
                        "pe_constructor_calls": win["constructor_calls"], "publication_case": dmi in BOARDS and expected == "tr5_mb2"})
    return results


def run(pe_path, elf_path):
    pe, elf = Image(pe_path, COMMON["PE_SHA"]), Image(elf_path, COMMON["ELF_SHA"])
    source = read_source(pe, elf)
    routes = board_routes(pe, elf)
    # Expected text is independently tabulated for these fixed sensor returns, in form order.
    expected_a = [1045, 1010, 1150, 1830, 1080, 1113, 975, 2400, 35, 40, 50, 45]
    expected_b = [1095, 1020, 1065, 1770, 1145, 1144, 1030, 2400, 55, 60, 70, 65]
    captures = {**CAPTURES, "display-a-clear": dict(CAPTURES["display-a"], enable=0x20),
                "display-b-set": dict(CAPTURES["display-b"], enable=0x68)}
    WIN["CAPTURES"].update(captures)
    all_edits = dict.fromkeys(WIN["EDITS"], "1")
    series = [("open", "display-a", {}, "label/label_35"), ("empty", "display-b", {}, "checkbox/read"),
              ("three-edits", "display-b-set", {"lineEdit_5": "1100", "lineEdit_21": "12", "lineEdit_8": "6"}, "checkbox/set"),
              ("all-b", "display-b", all_edits, "label/label_47"),
              ("tmc-edit-only", "display-a-clear", {"lineEdit_17": "2600"}, "label/label_8"),
              ("all-a", "display-a", all_edits, "label/label_27")]
    counts = Counter()
    examples, cases, traces, seen = [], [], {}, {"pe": set(), "elf": set()}
    for d2, alternate in ((False, False), (True, True)):
        panels = {name: (WindowsPanel(pe, d2, alternate, source["rows"]), LinuxPanel(elf, d2, alternate, source["rows"])) for name in BOARDS}
        previous = {}
        for index, (kind, capture_name, edits, hold) in enumerate(series):
            opening = index == 0
            capture = captures[capture_name]
            is_a = capture_name in ("display-a", "display-a-clear")
            fixed = (expected_a if is_a else expected_b) + capture["loadline"][2 * alternate:2 * alternate + 2]
            equal(len(set(fixed)), 14, "individually distinguishable complete source fields")
            fresh = dict(zip(LABELS, fixed))
            matched = []
            for board in BOARDS:
                windows, linux = panels[board]
                windows.view.begin()
                pe_row = windows.invoke(opening, capture_name, edits, hold)
                linux.refresh(opening, capture, hold)
                cached = dict(previous.get(board, fresh))
                if not opening:
                    for name in LABELS:
                        if name != "label_35" and EDIT_FOR[name] in edits:
                            cached[name] = fresh[name]
                previous[board] = cached
                equal(pe_row["cache_at_shared_publication"], cached, "independent ordinary Windows entry values")
                checks = ("pe", windows.view, cached), ("elf", linux.view, fresh)
                for abi, view, values in checks:
                    chk = source["checkbox"]
                    checked_site = chk["pe_set"] if abi == "pe" else chk["elf_set_true" if capture["enable"] & 8 else "elf_set_false"]
                    sites = [r[abi + "_set"] for r in source["rows"]] + [chk[abi + "_read"], checked_site]
                    view.verify(values, capture["enable"], sites)
                    counts[abi + "_returned_refreshes"] += 1
                    counts[abi + ("_constructors_including_refresh" if opening else "_method_0_dispatches")] += 1
                    counts[abi + "_label_setters"] += sum(e[0] == "label" for e in view.events)
                    counts[abi + "_enable_reads"] += sum(e[0] == "read" for e in view.events)
                    counts[abi + "_checkbox_setters"] += sum(e[0] == "checked" for e in view.events)
                    counts[abi + "_verified_callback_prefixes"] += len(view.before)
                    counts[abi + "_resumed_mock_callbacks"] += len(view.pauses)
                equal([(e[0], e[1]) for e in windows.view.events], [(e[0], e[1]) for e in linux.view.events], "dual-build destination order")
                changed = [name for name in LABELS if cached[name] != fresh[name]]
                equal(len(changed), {"open": 0, "empty": 13, "three-edits": 10, "all-b": 0, "tmc-edit-only": 13, "all-a": 0}[kind], "expected cross-build value differences")
                counts["dual_build_order_comparisons"] += 1
                counts["dual_build_equal_complete_traces"] += int(not changed)
                counts["dual_build_different_complete_traces"] += int(bool(changed))
                item = {"step": kind, "capture": capture_name, "different_widgets": changed,
                        "pe_trace_sha256": series_digest(windows.view.events), "elf_trace_sha256": series_digest(linux.view.events)}
                for view in (windows.view, linux.view):
                    traces[series_digest(view.events)] = view.events
                matched.append(item)
                cases.append({"board": board, "d2": d2, "probe_6c": alternate, **item})
                if board == BOARDS[0] and not alternate:
                    examples.append({"step": kind, "edits": edits, "pe_gate_before_checkbox_return": pe_row["gate_before_checkbox_return"],
                                     "labels_pe": list(windows.view.values.values()), "labels_elf": list(linux.view.values.values()),
                                     "enable_byte": capture["enable"], "final_checked": windows.view.checked,
                                     "pe_clock_setters": windows.clock_updates, "elf_clock_setters": linux.clock_updates,
                                     "pe_pauses": windows.view.pauses, "elf_pauses": linux.view.pauses,
                                     "pe_initial_view": windows.view.initial, "elf_initial_view": linux.view.initial})
            equal(matched[0], matched[1], "same native menu route and semantic contract on both board identities")
            counts["cross_board_equal_trace_pairs_per_build"] += 1
        for windows, linux in panels.values():
            counts["pe_original_instructions"] += windows.instructions
            counts["elf_original_instructions"] += linux.instructions
            seen["pe"].update(windows.seen)
            seen["elf"].update(linux.seen)
    for abi in seen:
        counts[abi + "_distinct_original_instruction_starts"] = len(seen[abi])
    counts["menu_runs_per_build"] = len(routes)
    counts["total_original_refreshes"] = counts["pe_returned_refreshes"] + counts["elf_returned_refreshes"]
    counts["native_menu_or_refresh_scenarios"] = counts["total_original_refreshes"] + 2 * len(routes)
    counts["original_retranslate_bodies"] = len(source["initial_retranslate"])
    counts["all_native_scenarios"] = counts["native_menu_or_refresh_scenarios"] + counts["original_retranslate_bodies"]
    counts["public_decoder_calls"] = 0
    return {"schema": 1, "round": "R7", "platform": "TRX50", "shared_platform": "WRX90E", "track": "D", "panel": "tr5_mb2",
            "baseline": "ef0846966ca380b03d87546c1da618b506dde429", "sources": {"pe_sha256": COMMON["PE_SHA"], "elf_sha256": COMMON["ELF_SHA"], **source},
            "baseline_gap": "R3 covered the Linux readout list and delayed Enable. R6 covered the Windows clock prefix and an isolated checkbox/gate tail. This run observes every Windows QLabel recipient, decimal argument and relative call site after actual constructor or method-0 acquisition and compares every callback to the full original ELF on matching inputs.",
            "contract": ["The native named-board menus on both builds send either product to one tr5_mb2 constructor. Keep the original product as capture identity. Lowercase tr5_mb and unsupported-vendor branches have separate behavior.",
                         "After the acquisition implemented in WRX90E C, format each of the 14 cached Windows members as signed int in base 10 and call the QLabel in sources.rows order. First and later calls always issue all fourteen setters, including unchanged values. The four offset readouts initially say TMC and are replaced at positions 9 through 12.",
                         "After the last load-line label, request bank 2, register 0x5d once. Its low-byte mask 0x08 selects the checked state of checkBox. Until the captured read and checkbox setter return, the 14 newly supplied labels can coexist with the earlier checkbox state. The Windows first-refresh gate clears after setChecked returns.",
                         "On subsequent empty or partly populated Windows edits, old numeric texts and a newly toggled Enable can be published together. The ELF recomputes its labels from its current inputs and supplies 2400 directly for TMC, while the PE loads TMC from +0x164. Clocks/edit acquisition remain specific to the build."],
            "publication_order": list(LABELS) + ["read EC[2,0x5d]", "checkBox"],
            "legacy_quirk": ["tr5_named_offset_readouts_initially_say_tmc"],
            "quirk_evidence": "The four left captions name the separate offsets in the layout inventory. Both original retranslateUi bodies send the default source string TMC to label_40, label_42, label_47 and label_48. All four still contain TMC at the held first-refresh label_35 callback. The normal return replaces each with its own numeric value. The observation concerns widget contents before the constructor returns.",
            "overlap": "Credit the four startup placeholder texts once across the inventory and the two original replays. WRX90E C owns tr5_windows_refresh_samples_only_nonempty_edits_after_first. The already known Linux late Enable read is independently confirmed on Windows.",
            "method": "The pinned PE and ELF execute in Unicorn. Qt APIs, both probes, clock/sensor replies and two temporary controller services use bounded local callbacks. Menu selection and selected constructor/refresh are separately replayed. The ABI observers record the native return address for each actual QLabel call, Enable read and checkbox call. A single oracle independently checks fixed text, recipient order and all preceding synthetic widget states for both products. Held callbacks resume on the same CPU and stack.",
            "input_profile": {"selectors": "five [voltage word, offset word, mode] observations", "smb": "device 0x22 commands 1,2", "loadline": "fixed helper replies in order 0x88,0xa0,0xac,0xb0", "clocks": "fixed helper replies external1/external0/internal1", "enable": "returned byte of EC bank 2 register 0x5d"},
            "captures": captures, "menu_routes": routes, "counts": dict(sorted(counts.items())), "examples": examples,
            "example_key": "Each ordered labels array corresponds to sources.rows. The last member in a held or initial view is the previous checkBox state. Null marks the synthetic widget before its first refresh publication.",
            "cases": cases, "traces_by_sha256": traces,
            "limits": ["Qt formatting and widget state are simulated. Native conversion signature, requested base, native integer, destination pointer, call sites and order are observed. Startup captures use the default translated source text. A callback snapshot makes no claim that Qt painted the panel during construction.",
                                      "The two named products run the same application code under synthetic identities. Physical rail association, real bus timing, Qt reentrancy, FCH internals, TRX50 board firmware and WRX90E firmware effects were not measured.",
                                      "The two startup retranslateUi bodies are independently replayed to seed the initial text. The constructor/refresh and menu counts each cover their own listed entry points. The read helpers supplied fixed data. Public integration is tracked separately."]}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--windows", type=Path, default=ROOT.parent / "octool-windows/Tool.exe")
    parser.add_argument("--linux-zip", type=Path, default=ROOT / "dist/octool-linux.zip")
    parser.add_argument("--elf", type=Path)
    action = parser.add_mutually_exclusive_group(required=True)
    action.add_argument("--output", type=Path)
    action.add_argument("--check", type=Path)
    args = parser.parse_args()
    report = run(args.windows, args.elf or WIN["ElfMember"](args.linux_zip))
    encoded = (json.dumps(report, indent=2, ensure_ascii=False) + "\n").encode()
    if args.output:
        args.output.write_bytes(encoded)
    else:
        equal(digest(args.check.read_bytes().replace(b"\r\n", b"\n")), digest(encoded), "archived original replay")
    print(json.dumps(report["counts"], sort_keys=True))


if __name__ == "__main__":
    main()

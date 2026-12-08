#!/usr/bin/env python3
"""Replay the Windows TR5 MB window's first and later Refresh acquisition and cache handoff."""
import argparse
from collections import Counter
from dataclasses import dataclass
import hashlib
import json
from pathlib import Path
import runpy
import struct
from zipfile import ZipFile

from capstone import Cs, CS_ARCH_X86, CS_MODE_64
from capstone.x86_const import X86_OP_IMM, X86_OP_MEM, X86_REG_R14, X86_REG_RAX, X86_REG_RIP
from unicorn import UC_HOOK_CODE
from unicorn import x86_const as x86


TOOLS = Path(__file__).resolve().parent
ROOT = TOOLS.parents[1]
COMMON = runpy.run_path(str(TOOLS / "replay-board-w790.py"))
Image, Replay, u64 = (COMMON[k] for k in ("Image", "Replay", "u64"))
PANEL, UI, WIDGETS, QDATA, STACK, STOP = (COMMON[k] for k in ("PANEL", "UI", "WIDGETS", "QDATA", "STACK", "STOP"))
PE, META, CTOR, REFRESH = 0x140000000, 0xd9dcc0, 0xce5520, 0xce67a0
SHARED, CLEAR, CLEARED = 0xce70ca, 0xce746d, 0xce7474
SPANS = {"constructor": (CTOR, 0xce56c6), "method_0_dispatch": (META, 0xd9dd07),
         "refresh": (REFRESH, 0xce74a8)}
TMC = "label_35"


@dataclass(frozen=True)
class Field:
    edit: str
    ui: int
    label: str
    member: int
    kind: str
    target: int
    initial: int


# Native acquisition order. The shared publishing routine uses another order.
FIELDS = (
    Field("lineEdit",    0x0f8, "label_8",  0x148, "voltage",   0, 0),
    Field("lineEdit_20", 0x138, "label_40", 0x180, "offset",    0, 0),
    Field("lineEdit_2",  0x100, "label_9",  0x150, "voltage",   1, 0),
    Field("lineEdit_21", 0x140, "label_42", 0x188, "offset",    1, 0),
    Field("lineEdit_5",  0x118, "label_12", 0x14c, "voltage",   2, 0),
    Field("lineEdit_23", 0x150, "label_48", 0x184, "offset",    2, 0),
    Field("lineEdit_3",  0x108, "label_10", 0x154, "voltage",   3, 1100),
    Field("lineEdit_22", 0x148, "label_47", 0x18c, "offset",    3, 0),
    Field("lineEdit_7",  0x120, "label_14", 0x15c, "mc",        4, 1100),
    Field("lineEdit_12", 0x128, "label_25", 0x160, "smb",       1, 1000),
    Field("lineEdit_4",  0x110, "label_11", 0x158, "smb",       2, 1800),
    Field("lineEdit_8",  0x1c0, "label_20", 0x168, "loadline",  0, 1),
    Field("lineEdit_13", 0x1c8, "label_27", 0x16c, "loadline",  1, 1),
)
EDITS = [f.edit for f in FIELDS]
UI_NAMES = {**{f.ui: f.edit for f in FIELDS}, 0x130: "lineEdit_17", 0xe0: "d1_5", 0x160: "d1_6"}
MEMBERS = {**{f.member: f.label for f in FIELDS}, 0x164: TMC}
INITIAL = {**{f.label: f.initial for f in FIELDS}, TMC: 2400}
# Each named input consists of complete normal, read-only replies from the
# four rail/offset selectors and the separate MC selector, followed by SMB,
# load-line, clock and checkbox readings. Device byte triples are V, offset, mode.
CAPTURES = {
    "opening": {"selectors": [(160, 3, 0), (154, 2, 0), (169, 4, 1), (176, 5, 0), (278, 0, 1)],
                "smb": [3, 0x82], "loadline": [2, 4, 3, 5], "clocks": [100.5, 100, 101], "enable": 0x10},
    "later": {"selectors": [(173, 6, 1), (162, 8, 2), (180, 2, 3), (169, 7, 1), (286, 0, 0)],
              "smb": [0x84, 3], "loadline": [4, 6, 5, 7], "clocks": [101.5, 102, 103], "enable": 0x18},
    "alternate": {"selectors": [(0, 8, 0), (148, 4, 1), (166, 6, 0), (193, 3, 2), (290, 0, 3)],
                  "smb": [2, 0x81], "loadline": [3, 5, 2, 4], "clocks": [98.5, 99, 100], "enable": 0x08},
}
LL_ADDRESS = (0x88, 0xa0, 0xac, 0xb0)
CLOCK_EDITS = ("d1_5", "d1_6")


def equal(actual, expected, label):
    if actual != expected:
        raise ValueError(f"{label}: {actual!r} != {expected!r}")


def digest(data):
    return hashlib.sha256(data).hexdigest()


class ElfMember:
    def __init__(self, path):
        self.path = path

    def read_bytes(self):
        with ZipFile(self.path) as archive:
            return archive.read("octool-linux/octool")


def expected_plan(capture, edits, gate, d2, alt):
    """Each event occurs at a callback entry. Apply its cache change after return."""
    plan = []

    def add(event, label=None, value=None):
        plan.append((event, label, value))

    if gate:
        for name in (("external1", "external0") if d2 else ("internal1",)):
            add("clock/" + name)
    for field in FIELDS:
        if field.kind == "smb" and field.target == 1:
            add("mode/0/40/0")
        if field.kind == "loadline" and field.target == 0:
            add("controller/new/0")
            add("controller/new/1")
        if not gate and not edits.get(field.edit, ""):
            continue
        key = field.edit + "/"
        if field.kind in ("voltage", "offset", "mc"):
            voltage, offset, mode = capture["selectors"][field.target]
            add(key + f"select/{field.target}")
            is_offset = field.kind == "offset"
            raw = offset if is_offset else voltage
            high = 9 if is_offset else 7
            add(key + f"ec/{high}", field.label, raw & 0xff00)
            if field.kind == "mc":
                candidate = raw * 125 // 32
            else:
                candidate = 5 * raw + (245 if not is_offset and raw else 0)
            add(key + f"ec/{high + 1}", field.label, candidate)
            if not is_offset:
                selected = (1100 if field.kind == "mc" else 0) if mode in (2, 3) else candidate
                add(key + "ec/5", field.label, selected)
        elif field.kind == "smb":
            raw = capture["smb"][field.target - 1]
            step, base = (5, 1000) if field.target == 1 else (10, 1800)
            signed = -(raw & 127) if raw & 128 else raw & 127
            add(key + f"smb/34/{field.target}", field.label, base + signed * step)
        else:
            slot = field.target + 2 * alt
            add(key + f"loadline/{LL_ADDRESS[slot]}", field.label, capture["loadline"][slot])
    add("shared/enter")
    add("checkbox/read")
    add("checkbox/set")
    add("controller/drop/1")
    add("controller/drop/0")
    return plan


def source(pe, elf):
    cap = Cs(CS_ARCH_X86, CS_MODE_64)
    cap.detail = True

    def instructions(start, end, image=pe, base=PE):
        return list(cap.disasm(image.read(base + start, end - start), start))

    def imported(ins, slot):
        return ins.mnemonic == "call" and any(
            op.type == X86_OP_MEM and op.mem.base == X86_REG_RIP and
            ins.address + ins.size + op.mem.disp == slot for op in ins.operands)

    def span(image, base, start, end):
        return {"rva": hex(start), "length": end - start, "sha256": digest(image.read(base + start, end - start))}

    body = instructions(REFRESH, 0xce74a8)
    equal(body[-1].address, 0xce74a7, "end of the original ordinary Refresh")
    calls = [(i, ins) for i, ins in enumerate(body) if imported(ins, 0xf89a98)]
    names = [UI_NAMES[body[i - 1].operands[1].mem.disp] for i, _ in calls]
    equal(names, EDITS, "every text query in native Refresh")
    gates = [ins for ins in body if any(op.type == X86_OP_MEM and op.mem.disp == 0x145 for op in ins.operands)]
    equal([ins.mnemonic for ins in gates], ["cmp"] * 14 + ["mov"], "all first-refresh byte accesses")
    equal([(ins.address, ins.mnemonic) for ins in gates[-1:]], [(CLEAR, "mov")], "sole gate store")
    equal([ins.address for ins in body if imported(ins, 0xf89690)], [0xce7467], "final checkbox setter")
    equal(len([ins for ins in body if imported(ins, 0xf8a178)]), 14, "shared label count")
    equal([(ins.address, ins.op_str) for ins in body if any(
        op.type == X86_OP_MEM and op.mem.disp == 0x164 for op in ins.operands)],
          [(0xce7294, "edx, dword ptr [rdi + 0x164]")], "TMC member only loaded in Refresh")
    equal(struct.unpack("<d", pe.read(PE + 0xfc9758, 8))[0], 125 / 32, "MC scale")
    form = instructions(0xce7e00, 0xce7e00 + 8815)
    bindings = {}
    for i, ins in enumerate(form):
        if not imported(ins, 0xf87978):
            continue
        previous = form[max(0, i - 14):i]
        literals = [x for x in previous if x.mnemonic == "lea" and x.op_str.startswith("rdx, [rip")]
        stores = [x for x in previous if x.mnemonic == "mov" and x.operands[0].type == X86_OP_MEM
                  and x.operands[0].mem.base == X86_REG_R14 and x.op_str.endswith(", rdi")]
        if not literals or not stores:
            continue
        offset = stores[-1].operands[0].mem.disp
        if offset not in UI_NAMES:
            continue
        lea = literals[-1]
        literal = lea.address + lea.size + lea.operands[1].mem.disp
        name = pe.read(PE + literal, len(UI_NAMES[offset]) + 1)
        equal(name, UI_NAMES[offset].encode() + bytes(1), "setupUi native name")
        bindings[offset] = {"store_rva": hex(stores[-1].address), "literal_rva": hex(literal),
                            "set_object_name_rva": hex(ins.address)}
    equal(set(bindings), set(UI_NAMES), "all named clock and edit controls")
    linux = instructions(0x9cd670, 0x9ce259, elf, 0)
    linux_calls = Counter(ins.operands[0].imm for ins in linux if ins.mnemonic == "call" and
                          ins.operands[0].type == X86_OP_IMM)
    equal(linux_calls[0xddc6d0], 0, "Linux Refresh has no direct QLineEdit::text call")
    equal((linux_calls[0x4b2950], linux_calls[0x4b2920], linux_calls[0x3a4180], linux_calls[0x3ad020]),
          (6, 24, 2, 2), "ELF independent selector, byte and load-line access sites")
    equal(linux[-1].address + linux[-1].size, 0x9ce259, "complete ELF symbol window")
    equal(next(ins.op_str for ins in linux if ins.address == 0x9cdd7f), "esi, 0x960", "ELF TMC immediate")
    text_calls = []
    for (i, ins), field, gate in zip(calls, FIELDS, gates[1:-1]):
        mov = body[i-1]
        equal(mov.operands[1].mem.base, X86_REG_RAX, "edit from active form")
        text_calls.append({"edit": field.edit, "ui_offset": hex(field.ui), **bindings[field.ui],
                           "text_call_rva": hex(ins.address), "first_refresh_test_rva": hex(gate.address),
                           "cache_member": hex(field.member), "label": field.label, "reader": field.kind,
                           "target": field.target, "constructor_default": field.initial})
    return {"windows_sha256": COMMON["PE_SHA"], "linux_elf_sha256": COMMON["ELF_SHA"],
            "windows_spans": {key: span(pe, PE, *bounds) for key, bounds in SPANS.items()},
            "linux_refresh": {**span(elf, 0, 0x9cd670, 0x9ce259), "direct_edit_text_queries": 0,
                              "direct_selector_or_mode_calls": 6, "direct_ec_read_sites": 24,
                              "direct_smb_byte_read_sites": 2, "direct_loadline_read_sites": 2,
                              "tmc_immediate_at": "0x9cdd7f"},
            "windows_edit_gates": text_calls, "gate_member": "0x145", "gate_store_rva": hex(CLEAR),
            "unconditional_mode_rva": "0xce6eef", "publication_entry_rva": hex(SHARED),
            "mc_factor": span(pe, PE, 0xfc9758, 0xfc9760),
            "unqueried_tmc_edit": {"edit": "lineEdit_17", "ui_offset": "0x130", **bindings[0x130],
                                  "constructor_cache": "0x164", "constructor_value": 2400,
                                  "label_source_load": "0xce7294"}}


class Panel:
    def __init__(self, pe, d2, alternate):
        self.m, self.d2, self.alternate = Replay(), d2, alternate
        self.cpu = self.m.cpu
        self.instructions, self.seen = 0, set()
        self.clock_edits = dict.fromkeys(CLOCK_EDITS, "")
        self.search = {}
        for start, end in SPANS.values():
            self.m.put(PE + start, pe.read(PE + start, end - start))
            self.cpu.hook_add(UC_HOOK_CODE, self.count, begin=PE + start, end=PE + end - 1)
        self.m.put(PE + 0xfc9758, pe.read(PE + 0xfc9758, 8))
        direct = {0x1cb910: "fch_ctor", 0xe51c2c: "allocate", 0xce7e00: "setup", 0x28edd0: "probe",
                  0x28f390: "stepsize", 0x28f060: "external1", 0x28ee70: "external0", 0x1e2db0: "internal1",
                  0x4d75e0: "ec_write", 0x4d2d70: "ec_read", 0x28db10: "smb_read",
                  0x3f4d40: "vrm_ctor", 0x438df0: "loadline", 0x3f9120: "vrm_dtor"}
        imports = {0xf8a238: "qwidget", 0xf879e0: "ascii", 0xf8a228: "title", 0xf89990: "hide",
                   0xf87a10: "destroy", 0xf875f0: "double", 0xf87718: "integer",
                   0xf89a98: "text", 0xf89a90: "set_edit", 0xf8a178: "set_label", 0xf89690: "set_checked"}
        for rva, name in direct.items():
            self.search[PE + rva] = name
        for i, (iat, name) in enumerate(imports.items()):
            addr = 0x60200000 + i * 16
            self.m.put(PE + iat, u64(addr))
            self.search[addr] = name
        for addr in self.search:
            self.m.hook(addr, self.callback)
        for rva in (REFRESH, SHARED, CLEAR, CLEARED):
            self.cpu.hook_add(UC_HOOK_CODE, self.mark, begin=PE + rva, end=PE + rva)

    def count(self, _uc, pc, _size, _user):
        self.instructions += 1
        self.seen.add(pc - PE)

    def reg(self, name):
        return self.cpu.reg_read(getattr(x86, "UC_X86_REG_" + name))

    def set(self, name, value):
        self.cpu.reg_write(getattr(x86, "UC_X86_REG_" + name), value)

    def word(self, pointer, size):
        return int.from_bytes(self.cpu.mem_read(pointer, size), "little")

    def cache(self):
        return {name: self.word(PANEL + member, 4) for member, name in MEMBERS.items()}

    def gate(self):
        return self.word(PANEL + 0x145, 1)

    def mark(self, _uc, pc, _size, _user):
        rva = pc - PE
        if rva == REFRESH:
            equal(self.word(PANEL + 0x144, 1), int(not self.d2), "constructor clock provider")
            equal(self.word(PANEL + 0x30, 1), self.alternate, "constructor load-line provider")
            self.initial_cache = self.cache()
            self.initial_gate = self.gate()
        elif rva == SHARED:
            self.boundary("shared/enter")
            self.shared_cache = self.cache()
        elif rva == CLEAR:
            self.gate_before_store = self.gate()
        else:
            self.gate_after_store = self.gate()

    def boundary(self, name):
        # The simulated callback is paused at entry before it changes any state.
        # It is resumed on the same stack and with the same registers in this call.
        if name == self.wait_for:
            self.wait_for = None
            self.observation = {"before_callback": name, "returned_events": len(self.events),
                                "gate": self.gate(), "cache": self.cache(), "clock_edits": dict(self.clock_edits),
                                "completed_labels": self.labels, "checkbox_setter_returned": self.checked}
            self.cpu.emu_stop()
            return False
        self.events.append(name)
        return True

    def callback(self, _uc, pc, _size, _user):
        name = self.search[pc]
        a, b = self.reg("RCX"), self.reg("RDX")
        if name == "allocate":
            equal(a, 0x200, "allocation for the fixed form")
            self.set("RAX", UI)
        elif name == "setup":
            equal((a, b), (UI, PANEL), "setupUi arguments")
            for offset in range(0, 0x200, 8):
                self.m.put(UI + offset, u64(WIDGETS + offset))
        elif name == "ascii":
            equal((a, self.reg("EDX")), (PE + 0x1084ed4, 6), "window title source")
            self.set("RAX", QDATA)
        elif name == "probe":
            device = self.reg("CL")
            self.set("EAX", {0xd2: self.d2, 0x6c: self.alternate}[device])
        elif name == "hide":
            equal(self.reg("DL"), 1, "constructor hidden flag")
            self.hidden.append(a - WIDGETS)
        elif name in ("external1", "external0", "internal1"):
            if self.boundary("clock/" + name):
                index = ("external1", "external0", "internal1").index(name)
                self.set("XMM0", int.from_bytes(struct.pack("<d", self.capture["clocks"][index]), "little"))
        elif name in ("double", "integer"):
            if name == "double":
                equal((self.reg("R8B"), self.reg("R9D")), (ord("g"), 6), "Qt clock format")
                number = struct.unpack("<d", u64(self.reg("XMM1") & ((1 << 64) - 1)))[0]
                value = format(number, ".6g")
            else:
                equal(self.reg("R8D"), 10, "Qt cache display base")
                value = str(struct.unpack("<i", struct.pack("<I", self.reg("EDX")))[0])
            self.qstrings[a] = value
            self.m.put(a, u64(QDATA))
            self.set("RAX", a)
        elif name == "text":
            edit = UI_NAMES[a - WIDGETS]
            self.active = edit
            self.queries.append(edit)
            units = len(self.edits.get(edit, "").encode("utf-16-le")) // 2
            self.m.put(QDATA + 4, struct.pack("<I", units))
            self.m.put(b, u64(QDATA))
            self.set("RAX", b)
        elif name == "set_edit":
            edit = UI_NAMES[a - WIDGETS]
            self.clock_edits[edit] = self.qstrings[b]
            self.clock_updates.append(edit)
        elif name == "ec_write":
            equal(a, PANEL + 0x138, "EC object")
            reg, bank, data = self.reg("DL"), self.reg("R8B"), self.reg("R9B")
            if (bank, reg, data) == (0, 0x28, 0):
                self.boundary("mode/0/40/0")
            else:
                equal((bank, reg, data in range(5)), (4, 2, True), "fixed read selector")
                if self.boundary(self.active + f"/select/{data}"):
                    self.selected = data
        elif name == "ec_read":
            equal(a, PANEL + 0x138, "EC reader object")
            reg, bank = self.reg("DL"), self.reg("R8B")
            if (bank, reg) == (2, 0x5d):
                if self.boundary("checkbox/read"):
                    self.set("EAX", self.capture["enable"])
            else:
                equal(bank, 4, "rail bank")
                voltage, offset, mode = self.capture["selectors"][self.selected]
                value = {5: mode, 7: voltage >> 8, 8: voltage & 255, 9: offset >> 8, 10: offset & 255}[reg]
                if self.boundary(self.active + f"/ec/{reg}"):
                    self.set("EAX", value)
        elif name == "smb_read":
            device, command = self.reg("CL"), self.reg("DL")
            equal((device, command in (1, 2)), (0x22, True), "bounded board SMB read")
            if self.boundary(self.active + f"/smb/{device}/{command}"):
                self.set("EAX", self.capture["smb"][command - 1])
        elif name == "vrm_ctor":
            if self.boundary("controller/new/" + str(len(self.controllers))):
                self.controllers.append(a)
        elif name == "loadline":
            address = self.word(a + 8, 1)
            equal(a in self.controllers, True, "read from a current temporary controller")
            if self.boundary(self.active + f"/loadline/{address}"):
                self.set("EAX", self.capture["loadline"][LL_ADDRESS.index(address)])
        elif name == "set_label":
            equal(self.shared_cache is not None, True, "shared labels after acquisition")
            equal(b in self.qstrings, True, "label received a formatted cached value")
            self.labels += 1
        elif name == "set_checked":
            equal(a, WIDGETS + 0x158, "final checkbox callback")
            if self.boundary("checkbox/set"):
                self.checked = True
                self.gate_in_checkbox = self.gate()
        elif name == "vrm_dtor":
            index = self.controllers.index(a)
            self.boundary("controller/drop/" + str(index))
        elif name not in ("qwidget", "fch_ctor", "title", "stepsize", "destroy"):
            raise ValueError(name)

    def invoke(self, opening, capture_name, edits, hold=None):
        self.capture, self.edits, self.wait_for = CAPTURES[capture_name], edits, hold
        self.events, self.queries, self.clock_updates, self.hidden, self.controllers = [], [], [], [], []
        self.labels, self.checked, self.observation = 0, False, None
        self.qstrings, self.active, self.selected, self.shared_cache = {}, "", None, None
        self.gate_before_store = self.gate_after_store = self.gate_in_checkbox = None
        before_clocks = dict(self.clock_edits)
        count_before = self.instructions
        self.set("RSP", STACK + 0xec8)
        self.m.put(STACK + 0xec8, u64(STOP))
        self.set("RCX", PANEL)
        self.set("RDX", 0)
        self.set("R8D", 0)
        self.cpu.emu_start(PE + (CTOR if opening else META), STOP, count=10000)
        if hold:
            equal(self.observation is not None, True, "requested ordinary callback reached")
            self.cpu.emu_start(self.reg("RIP"), STOP, count=10000)
        equal(self.reg("RIP"), STOP, "full original call returned")
        equal(self.hidden, [0x188, 0x160] if opening and not self.d2 else [], "constructor visibility")
        equal(self.initial_gate, int(opening), "gate passed between real calls on this instance")
        if opening:
            equal(self.initial_cache, INITIAL, "actual constructor defaults")
        plan = expected_plan(self.capture, edits, self.initial_gate, self.d2, self.alternate)
        equal(self.events, [event for event, _, _ in plan], "normal callback sequence")
        equal(self.queries, EDITS, "all edit text queries including skips")
        sampled = list(dict.fromkeys(event.split("/", 1)[0] for event in self.events if event.startswith("lineEdit")))
        equal(sampled, [f.edit for f in FIELDS if self.initial_gate or edits.get(f.edit)], "sampled edit identities")
        expected = dict(self.initial_cache)
        for event, label, new_value in plan:
            if event == hold:
                equal(self.observation["cache"], expected, "cached intermediates at paused callback")
                expected_gate = 0 if event.startswith("controller/drop") else self.initial_gate
                equal(self.observation["gate"], expected_gate, "paused callback gate")
                checkbox_phase = event.startswith(("checkbox/", "controller/drop"))
                equal(self.observation["completed_labels"], 14 if checkbox_phase else 0, "publication phase")
                equal(self.observation["checkbox_setter_returned"], event.startswith("controller/drop"),
                      "checkbox call completion at pause")
            if label is not None:
                expected[label] = new_value
        equal((self.shared_cache, self.cache()), (expected, expected), "cache supplied to shared presentation")
        equal((self.labels, self.checked, self.gate_in_checkbox, self.gate_before_store, self.gate_after_store),
              (14, True, self.initial_gate, self.initial_gate, 0), "gate through the end of publication")
        clock_names = list(CLOCK_EDITS if self.d2 else CLOCK_EDITS[:1]) if self.initial_gate else []
        equal(self.clock_updates, clock_names, "ordered early clock edits")
        expected_clocks = dict(before_clocks)
        for index, name in enumerate(clock_names):
            expected_clocks[name] = format(self.capture["clocks"][index if self.d2 else 2], ".6g")
        equal(self.clock_edits, expected_clocks, "clock text after original returned")
        if hold:
            if hold == "clock/external0":
                expected_clocks["d1_6"] = before_clocks["d1_6"]
            elif hold.startswith("clock/"):
                expected_clocks = before_clocks
            equal(self.observation["clock_edits"], expected_clocks, "ordered clock publication at pause")
        return {"entry": "constructor" if opening else "method_0", "input_capture": capture_name,
                "edits": edits, "initial_gate": self.initial_gate, "gate_before_checkbox_return": self.gate_in_checkbox,
                "gate_on_return": self.gate(), "sampled_edits": sampled,
                "initial_cache": self.initial_cache, "cache_at_shared_publication": self.shared_cache,
                "early_clock_setters": self.clock_updates, "clock_edits_on_return": dict(self.clock_edits),
                "returned_callbacks": len(self.events), "event_sha256": digest("\n".join(self.events).encode()),
                "original_instructions": self.instructions - count_before, "pause_before_return": self.observation}


def run(windows, linux):
    pe, elf = Image(windows, COMMON["PE_SHA"]), Image(linux, COMMON["ELF_SHA"])
    evidence = source(pe, elf)
    groups, counts, seen, examples = [], Counter(), set(), []

    def series(name, d2, alternate, steps):
        machine = Panel(pe, d2, alternate)
        rows = []
        for i, (capture, edits, pause) in enumerate(steps):
            row = machine.invoke(i == 0, capture, edits, pause)
            if rows:
                equal(row["initial_cache"], rows[-1]["cache_at_shared_publication"], "same-instance cache persistence")
            rows.append(row)
            if name == "open-and-refresh-d2-1-6c-0" and i in (0, 1, len(steps) - 2):
                examples.append({"entry": row["entry"], "edits": edits, "returned_events": list(machine.events)})
            counts["metacall_slot_0" if i else "constructors_including_first_refresh"] += 1
            counts["returned_refreshes"] += 1
            counts["resumed_callback_observations"] += int(pause is not None)
            counts["edit_length_queries"] += len(machine.queries)
            counts["selected_field_acquisitions"] += len(row["sampled_edits"])
            counts["original_instructions"] += row["original_instructions"]
        seen.update(machine.seen)
        groups.append({"name": name, "d2_present": d2, "probe_6c_present": alternate, "calls": rows})

    for d2 in (False, True):
        for alternate in (False, True):
            steps = [("opening", {}, None), ("later", {}, None), ("alternate", {"lineEdit_17": "2400"}, None)]
            for i, field in enumerate(FIELDS):
                # A space, zero and a non-ASCII character are nonempty QStrings.
                # The panel never parses these strings as numbers during Refresh.
                steps.append((("later", "alternate")[i % 2], {field.edit: (" ", "0", "１２", "1010")[i % 4]}, None))
            steps.extend([("opening", dict.fromkeys(EDITS, "1"), None),
                          ("later", {"lineEdit_20": "10", "lineEdit_2": "1005", "lineEdit_8": "4"}, None),
                          ("alternate", {}, None)])
            series(f"open-and-refresh-d2-{int(d2)}-6c-{int(alternate)}", d2, alternate, steps)
    # Observe one outstanding callback and then resume the same CPU invocation.
    # These are ordinary fixture delays, independent of real device error behavior.
    pauses = ["clock/external1", "clock/external0", "lineEdit/ec/8", "lineEdit/ec/5", "lineEdit_20/ec/10",
              "lineEdit_7/ec/8", "lineEdit_7/ec/5", "mode/0/40/0", "lineEdit_12/smb/34/1",
              "controller/new/0", "lineEdit_13/loadline/176", "checkbox/read", "checkbox/set", "controller/drop/1"]
    for event in pauses:
        series("opening-pause-" + event, True, True, [("opening", {}, event), ("later", {}, None)])
    series("internal-clock-and-later-partial-mc", False, False,
           [("opening", {}, "clock/internal1"), ("later", {"lineEdit_7": "1100"}, "lineEdit_7/ec/8"),
            ("alternate", {"lineEdit_7": "1100"}, "lineEdit_7/ec/5")])
    counts["distinct_native_instruction_starts"] = len(seen)
    counts["independent_panel_instances"] = len(groups)
    counts["static_edit_gate_identities"] = len(evidence["windows_edit_gates"])
    counts["public_capture_scenarios"] = 0
    return {"schema": 1, "round": "R7", "platform": "WRX90E", "panel": "tr5_mb2", "track": "C",
            "baseline": "ef0846966ca380b03d87546c1da618b506dde429", "evidence": evidence,
            "legacy_quirk": ["tr5_windows_refresh_samples_only_nonempty_edits_after_first"],
            "baseline_gap": "R6 ran the Windows method 0 clock prefix through 0xce68ad, its first subsequent EC selection and an independent tail. This run connects the constructor, all intervening reads and the sole late gate clear before returning from the same call.",
            "scope": "Original Windows constructor or Qt method 0 through a complete ordinary Refresh. The 13 per-edit reads and cached members belong to this track. Shared QLabel/checkbox presentation at 0xce70ca belongs to TRX50 D; only its actual completion and the gate are observed here.",
            "method": "Unicorn executes pinned application code. Qt strings, widgets, clock replies, read-only EC/SMB captures and two temporary load-line controllers are simulated. The only EC write callbacks accepted are fixed read selectors and the fixed mode operation. No original exe is launched or driver opened. Native instruction totals exclude synthetic callbacks and count repeat visits. Three representative example logs are from the counted invocations.",
            "results": ["A newly constructed panel sets first-refresh to one and samples all 13 fields. Each later explicit refresh re-reads only the fields whose current edit contains at least one UTF-16 code unit. Field contents are not parsed. The 14 labels still receive all cached values.",
                        "Voltage and offset select a rail independently on Windows. A pending low byte leaves its high portion in the panel member. A pending mode read leaves the scaled candidate there until the mode completes. The prior displayed labels survive until the shared publication starts.",
                        "The mode callback EC[0,0x28]=0 and both temporary controller constructors still run on a later refresh with all 13 edits empty. The load-line probes choose 0x88/0xa0 or 0xac/0xb0 on the ordinary named-board path.",
                        "The TMC edit lineEdit_17 is never queried by this complete refresh body. It publishes the constructor-initialized member 0x164. The ELF uses immediate 2400 for this label. The Windows first-refresh flag is still set inside setChecked, clears on its return, then the two controller destructors run."],
            "capture_format": {"selectors": "index 0..4, triples [voltage word, offset word, mode]",
                               "smb": "0x22 command 1,2", "loadline": "helper replies at 0x88,0xa0,0xac,0xb0",
                               "clocks": "external CLK1, external CLK0, internal CLK1 as fixed helper returns",
                               "enable": "EC bank 2, register 0x5d"},
            "captures": CAPTURES, "counts": dict(sorted(counts.items())), "example_callback_orders": examples,
            "series": groups,
            "limits": ["The read services return fixed named data; helper internals, FCH callback provenance and physical readings are outside the replay.",
                       "A paused callback resumes with the same fixed response. Its intermediate cache is observed in emulated RAM and is not a claim about UI reentrancy or concurrent hardware.",
                       "The shared label identity/order and widget publication are owned by the separate TRX50 D original replay. The ELF comparison here is static."]}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--windows", type=Path, default=ROOT.parent / "octool-windows/Tool.exe")
    parser.add_argument("--linux-zip", type=Path, default=ROOT / "dist/octool-linux.zip")
    parser.add_argument("--elf", type=Path)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    options = parser.parse_args()
    report = run(options.windows, options.elf or ElfMember(options.linux_zip))
    data = (json.dumps(report, ensure_ascii=False, indent=2) + "\n").encode()
    if options.output:
        options.output.write_bytes(data)
    else:
        equal(digest(options.check.read_bytes().replace(b"\r\n", b"\n")), digest(data), "archived evidence")
    print(json.dumps(report["counts"], sort_keys=True))


if __name__ == "__main__":
    main()

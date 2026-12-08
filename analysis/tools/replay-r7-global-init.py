#!/usr/bin/env python3
"""Replay original OCTool main-window setup, common action filtering and startup diagnostics."""
import argparse
from collections import Counter
import hashlib
import json
from pathlib import Path
import runpy
import struct
from zipfile import ZipFile

import pefile
from capstone import Cs, CS_ARCH_X86, CS_MODE_64
from capstone.x86 import X86_OP_IMM, X86_OP_MEM, X86_REG_RIP
from unicorn import Uc, UC_ARCH_X86, UC_HOOK_CODE, UC_MODE_64
from unicorn import x86_const as reg


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
SOURCES = runpy.run_path(str(HERE / "check-r4-evidence.py"))
STACK, HEAP, WINDOW, TLS, STOP = 0x40208008, 0x40300000, 0x40400000, 0x40500000, 0x40600000
MASK = (1 << 64) - 1

# All guest addresses are module-relative, including the Windows image. Only the listed
# original code spans may execute. Qt and dependency calls are ordinary in-memory callbacks.
SPANS = {
    "elf": {
        "setupUi": (0x8e09e0, 0x8e416b), "retranslateUi": (0x8de4c0, 0x8e09d3),
        "constructor_title": (0x8e4212, 0x8e4267), "common_actions": (0x8e43a7, 0x8e4895),
        "vendor_flag": (0x8e4390, 0x8e43a7), "other_vendor": (0x8e4ee0, 0x8e4eef),
        "application": (0x217ca0, 0x217d93),
        "initial_action_flags": (0xd051f9, 0xd05233),
        "isEnabled": (0xd05b10, 0xd05b23), "isVisible": (0xd05b30, 0xd05b46),
        "hide_action": (0xd06dd0, 0xd06e7d),
        "remove_from_widget": (0xd37d70, 0xd37e1c), "remove_widget_membership": (0xd262d0, 0xd26390),
        "remove_action_membership": (0xd08100, 0xd081c2),
    },
    "windows": {
        "setupUi": (0xbe78d0, 0xbea5b6), "retranslateUi": (0xbe5c40, 0xbe753f),
        "constructor_title": (0xbd9694, 0xbd96d1), "common_actions": (0xbd975d, 0xbd9c0a),
        "vendor_flag": (0xbd9745, 0xbd975d), "application": (0xbd8975, 0xbd8a97),
        "application_return": (0xbd8adb, 0xbd8add), "diagnostic": (0x69c4a, 0x69cf6),
        "sdk_search": (0x69b82, 0x69bf6), "sdk_call": (0x69c30, 0x69c4a),
        "sdk_init_method": (0x25ba10, 0x25ba2a), "printf": (0x62cb0, 0x62d02),
        "stdio_options": (0x62ca0, 0x62ca8),
    }
}
ELF_CALLS = {
    0x152d570: "get-name", 0x142ee50: "from-utf8", 0x1532bc0: "set-name", 0x4e6070: "drop-string",
    0xd38d60: "resize", 0x10d41d0: "make-font", 0x10d4aa0: "font-size", 0xd33330: "widget-font",
    0x14c6b0: "allocate", 0xd05570: "new-action", 0xd06880: "action-font", 0xd44660: "new-widget",
    0xdea380: "set-central", 0xe11f40: "new-menubar", 0xd396b0: "geometry", 0xe00ba0: "new-menu",
    0xdea1c0: "set-menubar", 0xe49400: "new-toolbar", 0xdea3f0: "add-toolbar", 0xe2e370: "new-statusbar",
    0xdea310: "set-statusbar", 0xe00850: "menu-action", 0xd38040: "add-action", 0x1533c10: "connect",
    0x10d4130: "drop-font", 0x150f900: "translate", 0xd33800: "window-title", 0xd06940: "action-text",
    0xe00860: "menu-title", 0x142ec90: "from-ascii", 0xd37d70: "remove-action", 0xd06dd0: "hide",
    0x150ed50: "setuid-attribute", 0xd10fc0: "application", 0xd0a6d0: "application-font",
    0x10d49b0: "font-family", 0xd0e660: "publish-font", 0x8e4170: "main-window", 0xd3fdc0: "show",
    0xd0ae00: "event-loop", 0x8e51a0: "drop-window", 0xd095b0: "drop-application",
    0x4b9e10: "amd-predicate",
    0x104ead0: "make-removed-event", 0x150f400: "send-removed-event", 0x104b340: "drop-event",
}
PE_CALLS = {
    0xf87980: "get-name", 0xf87a10: "drop-string", 0xf879e8: "from-utf8", 0xf87978: "set-name",
    0xf8a210: "resize", 0xe51c2c: "allocate", 0xf885d0: "new-action", 0xf8a238: "new-widget",
    0xf8a4e8: "set-central", 0xf8a4e0: "new-menubar", 0xf87910: "rect", 0xf8a208: "geometry",
    0xf88ff0: "new-menu", 0xf88900: "set-menubar", 0xf88938: "new-toolbar", 0xf88930: "add-toolbar",
    0xf8a4c0: "new-statusbar", 0xf89038: "set-statusbar", 0xf88618: "menu-action", 0xf88588: "add-action",
    0xf87a40: "connect", 0xf87918: "translate", 0xf8a228: "window-title", 0xf885e0: "action-text",
    0xf88620: "menu-title", 0xf879e0: "from-ascii", 0xf88918: "remove-action", 0xf88920: "hide",
    0x698a0: "dependency-return", 0x4d8d40: "amd-predicate",
}
PE_APP_CALLS = {
    0xbd8994: "monitor-query", 0xbd89c2: "attribute", 0xbd89cf: "attribute", 0xbd89e7: "application",
    0xbd89ee: "screen", 0xbd89f7: "logical-dpi", 0xbd8a0d: "application-font",
    0xbd8a19: "get-point-size", 0xbd8a2b: "adjust-font", 0xbd8a38: "publish-font",
    0xbd8a4a: "register-type", 0xbd8a58: "main-window", 0xbd8a65: "show", 0xbd8a6b: "event-loop",
    0xbd8a7a: "drop-window", 0xbd8a85: "drop-font", 0xbd8a90: "drop-application",
}
PE_SDK_CALLS = {
    0x69b9b: "format-sdk-path", 0x69bd3: "format-sdk-path",
    0x69ba8: "lookup-sdk", 0x69be0: "lookup-sdk", 0x62cd4: "stdio-stream", 0x62cf5: "format-stream",
}
ANCHORS = {
    "elf": {
        0x217d1b: "QFont::setFamily", 0x217d30: "QFont::setPointSize", 0x217d44: "MainWindow constructor",
        0x217d4c: "QWidget::show", 0x217d51: "QApplication::exec", 0x8e0a3f: "MainWindow default object name",
        0x8e2d4f: "QMetaObject::connectSlotsByName", 0x8e421d: "Ui_MainWindow::setupUi",
        0x8e4241: "QWidget::setWindowTitle", 0x8e4397: "AMD predicate false path",
        0x8e4eea: "non-AMD join", 0x8e43b9: "QWidget::removeAction", 0x8e43cb: "QAction::setVisible",
        0xd05228: "QActionPrivate default flags", 0xd06e39: "QAction visible flag", 0xd06e69: "QAction enabled flag",
        0xd05b18: "QAction::isEnabled", 0xd05b38: "QAction::isVisible",
        0xd37dba: "QList<QWidget*>::removeAll", 0xd37dcb: "QList<QAction*>::removeAll",
        0xd37dd2: "QEvent::ActionRemoved requires a removed entry",
    },
    "windows": {
        0xbd899b: "monitor query failed", 0xbd89b1: "DPI threshold", 0xbd89c2: "setAttribute@QCoreApplication",
        0xbd89e7: "QApplication constructor", 0xbd8a2b: "setPointSizeF@QFont", 0xbd8a58: "MainWindow constructor",
        0xbd8a65: "show@QWidget", 0xbd8a6b: "exec@QApplication", 0xbd9694: "startup dependency",
        0xbd96a0: "setupUi", 0xbd96c0: "setWindowTitle@QWidget", 0xbea5af: "connectSlotsByName@QMetaObject",
        0xbd974c: "AMD predicate true path", 0xbd976f: "removeAction@QWidget", 0xbd9782: "setVisible@QAction",
        0x69ba8: "LoadLibraryW", 0x69be0: "LoadLibraryW", 0x69bf0: "both SDK files missing",
        0x25ba20: "missing SDK initialization method", 0x69c83: "Invalid DLL diagnostic literal",
        0x69cb5: "driver error diagnostic literal", 0x62cd4: "__acrt_iob_func", 0x62cf5: "__stdio_common_vfprintf",
    },
}


def check(condition, message):
    if not condition:
        raise AssertionError(message)


def digest(data):
    return hashlib.sha256(data).hexdigest()


def packed(value):
    return struct.pack("<Q", value & MASK)


def double_bits(value):
    return struct.unpack("<Q", struct.pack("<d", value))[0]


def as_double(bits):
    return struct.unpack("<d", packed(bits))[0]


class Program:
    def __init__(self, image):
        self.image = image
        self.windows = image.name == "windows"
        self.spans = SPANS[image.name]
        self.instructions, self.callbacks, self.literals = {}, {}, {}
        decoder = Cs(CS_ARCH_X86, CS_MODE_64)
        decoder.detail = True
        self.evidence = {}
        for label, (start, end) in self.spans.items():
            raw = image.read(start, end - start)
            self.evidence[label] = {"rva": hex(start), "size": len(raw), "sha256": digest(raw)}
            for ins in decoder.disasm(raw, start):
                pc = ins.address
                self.instructions[pc] = label
                operand = ins.operands[0] if ins.operands else None
                if ins.mnemonic not in ("jmp", "call") or operand is None:
                    continue
                if operand.type == X86_OP_IMM:
                    target = operand.imm
                elif operand.type == X86_OP_MEM and operand.mem.base == X86_REG_RIP:
                    target = pc + ins.size + operand.mem.disp
                else:
                    continue
                call = ((PE_APP_CALLS.get(pc) or PE_SDK_CALLS.get(pc) or PE_CALLS.get(target))
                        if self.windows else ELF_CALLS.get(target))
                if call:
                    self.callbacks[pc] = (call, ins.mnemonic == "jmp", ins.size)

    def literal(self, addr):
        if addr not in self.literals:
            raw = self.image.read(addr, 128).split(b"\0", 1)[0]
            self.literals[addr] = raw.decode("utf-8")
        return self.literals[addr]

    def wide_literal(self, addr):
        data = self.image.read(addr, 256)
        end = next(i for i in range(0, len(data), 2) if data[i:i + 2] == b"\0\0")
        return data[:end].decode("utf-16-le")

    def rip_target(self, pc):
        decoder = Cs(CS_ARCH_X86, CS_MODE_64)
        decoder.detail = True
        ins = next(decoder.disasm(self.image.read(pc, 15), pc, count=1))
        mem = next(op.mem for op in ins.operands if op.type == X86_OP_MEM and op.mem.base == X86_REG_RIP)
        return pc + ins.size + mem.disp

    def anchors(self):
        decoder = Cs(CS_ARCH_X86, CS_MODE_64)
        decoder.detail = True
        imports = {}
        if self.windows:
            pe = pefile.PE(data=self.image.data, fast_load=True)
            pe.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_IMPORT"]])
            imports = {entry.address - self.image.base: entry.name.decode("ascii")
                       for library in pe.DIRECTORY_ENTRY_IMPORT for entry in library.imports if entry.name}
            pe.close()
        rows = []
        for pc, description in sorted(ANCHORS[self.image.name].items()):
            ins = next(decoder.disasm(self.image.read(pc, 15), pc, count=1))
            row = {"rva": hex(pc), "bytes": ins.bytes.hex(), "instruction": f"{ins.mnemonic} {ins.op_str}".strip(),
                   "meaning": description}
            for op in ins.operands:
                if op.type == X86_OP_IMM and (ins.mnemonic == "call" or ins.mnemonic.startswith("j")):
                    row["target_rva"] = hex(op.imm)
                elif op.type == X86_OP_MEM and op.mem.base == X86_REG_RIP:
                    ref = pc + ins.size + op.mem.disp
                    row["referenced_rva"] = hex(ref)
                    if self.windows and ref in imports:
                        name = imports[ref]
                        check(description in name or (description == "QApplication constructor" and
                                                      name.startswith("??0QApplication")), "PE import " + name)
                        row["import"] = name
            rows.append(row)
        return rows


class Run:
    def __init__(self, program, initial_name=""):
        self.p = program
        self.windows = program.windows
        self.cpu = Uc(UC_ARCH_X86, UC_MODE_64)
        self.pages = set()
        for start, end in program.spans.values():
            self.put(start, program.image.read(start, end - start))
        for addr, n in ((STACK - 0x8008, 0x10000), (HEAP, 0x30000), (WINDOW, 4096), (TLS, 4096), (STOP, 1)):
            self.put(addr, bytes(n))
        self.setreg("FS_BASE", TLS)
        self.setreg("RSP", STACK)
        self.writeq(STACK, STOP)
        self.next_addr = HEAP
        self.names = {WINDOW: initial_name}
        self.kinds, self.texts, self.members, self.strings = {}, {}, {}, {}
        self.font_points, self.object_points, self.sdk_paths = {}, {}, {}
        self.filters, self.events, self.stdout = [], [], []
        self.counts, self.callback_counts = Counter(), Counter()
        self.cpu.hook_add(UC_HOOK_CODE, self.step)

    def put(self, addr, data):
        for page in range(addr & ~4095, (addr + len(data) + 4095) & ~4095, 4096):
            if page not in self.pages:
                self.cpu.mem_map(page, 4096)
                self.pages.add(page)
        self.cpu.mem_write(addr, data)

    def get(self, name):
        return self.cpu.reg_read(getattr(reg, "UC_X86_REG_" + name))

    def setreg(self, name, value):
        self.cpu.reg_write(getattr(reg, "UC_X86_REG_" + name), value & MASK)

    def readq(self, address):
        return int.from_bytes(self.cpu.mem_read(address, 8), "little")

    def writeq(self, address, value):
        self.cpu.mem_write(address, packed(value))

    def alloc(self, n=16):
        addr = self.next_addr
        self.next_addr += (n + 31) & ~15
        check(self.next_addr < HEAP + 0x30000, "mock heap exhausted")
        return addr

    def set_string(self, result, value):
        ptr = self.alloc(32)
        self.strings[ptr] = value
        self.cpu.mem_write(ptr, struct.pack("<iI", -1, len(value.encode("utf-16-le")) // 2))
        if result:
            self.writeq(result, ptr)
        return result or ptr

    def args(self):
        order = ("RCX", "RDX", "R8", "R9") if self.windows else ("RDI", "RSI", "RDX", "RCX")
        return [self.get(r) for r in order]

    def step(self, _uc, pc, _size, _context):
        check(pc in self.p.instructions, f"outside selected source instructions at {pc:#x}")
        callback = self.p.callbacks.get(pc)
        if callback is None:
            self.counts[self.p.instructions[pc]] += 1
            return
        name, tail, size = callback
        self.callback_counts[name] += 1
        value = self.external(name, pc)
        self.setreg("RAX", value or 0)
        if tail:
            sp = self.get("RSP")
            self.setreg("RIP", self.readq(sp))
            self.setreg("RSP", sp + 8)
        else:
            self.setreg("RIP", pc + size)

    def external(self, name, pc):
        a, b, c, d = self.args()
        if name == "allocate":
            return self.alloc(a)
        if name.startswith("new-"):
            self.kinds[a] = name[4:]
        elif name == "get-name":
            out, obj = (b, a) if self.windows else (a, b)
            return self.set_string(out, self.names[obj])
        elif name in ("from-utf8", "translate"):
            value = self.p.literal(b if name == "from-utf8" else c)
            if name == "translate":
                check(self.p.literal(b) == "MainWindow" and d == 0, "translation context")
            return self.set_string(a, value)
        elif name == "from-ascii":
            text = self.p.literal(a)
            check(len(text.encode()) == b, "explicit ASCII length")
            return self.set_string(0, text)
        elif name == "set-name":
            self.names[a] = self.strings[self.readq(b)]
        elif name in ("window-title", "action-text", "menu-title"):
            self.texts[a] = self.strings[self.readq(b)]
            if name == "window-title":
                self.events.append([name, self.texts[a]])
        elif name == "menu-action":
            # The synthetic QAction returned by QMenu::menuAction belongs to this exact QMenu.
            item = self.alloc()
            self.names[item] = self.names[a] + ".menuAction"
            return item
        elif name == "add-action":
            self.members.setdefault(a, []).append(b)
        elif name == "rect":
            return a
        elif name == "resize":
            dims = [b, c] if self.windows else list(struct.unpack("<ii", self.cpu.mem_read(b, 8)))
            self.events.append([name, *dims])
        elif name == "font-size" and self.p.instructions[pc] == "setupUi":
            self.font_points[a] = b
        elif name in ("widget-font", "action-font"):
            self.object_points[a] = self.font_points[b]
        elif name == "remove-action":
            check(a in self.names and b in self.names, "identified removeAction receiver and action")
            objects = self.members.get(a, [])
            was_member = b in objects
            self.filters.append([hex(pc), name, self.names[a], self.names[b], was_member])
            if was_member:
                objects.remove(b)
        elif name == "hide":
            check(b == 0, "setVisible argument")
            self.filters.append([hex(pc), name, self.names[a]])
        elif name == "make-removed-event":
            check((b, c, d) == (0x73, self.qt_action, 0), "ActionRemoved event type and target")
            self.qt_event = a
        elif name == "send-removed-event":
            check((a, b) == (self.qt_receiver, self.qt_event), "ActionRemoved event receiver")
            self.events.append(["send-event", "ActionRemoved"])
            return 1
        elif name == "connect":
            check(a == WINDOW, "autoconnect receiver")
            self.events.append([name, self.names[a]])
        elif name == "dependency-return":
            self.events.append([name, self.service_result])
            return self.service_result
        elif name == "amd-predicate":
            return self.amd
        elif name == "format-sdk-path":
            self.sdk_paths[a] = self.p.wide_literal(d)
            check(self.p.wide_literal(b) == "%s\\%s", "SDK path format")
        elif name == "lookup-sdk":
            self.events.append(["lookup", self.sdk_paths[a]])
            return next(self.file_results)
        elif name == "stdio-stream":
            check(a == 1, "stdout stream index")
            return WINDOW + 0x300
        elif name == "format-stream":
            check(b == WINDOW + 0x300 and d == 0, "stdio stream/locale arguments")
            fmt = self.p.literal(c)
            arg_list = self.readq(self.get("RSP") + 0x20)
            args = [self.readq(arg_list + offset) & 0xffffffff for offset in (0, 8)]
            if "%d" in fmt:
                check(args[0] == args[1], "printf hex and signed decimal must report same bits")
                args[1] = struct.unpack("<i", struct.pack("<I", args[1]))[0]
            self.stdout.append(fmt % tuple(args[:fmt.count("%")]))
        elif self.p.instructions[pc] == "application":
            return self.app_callback(name, a, b, c, d)
        return 0

    def app_callback(self, name, a, b, c, d):
        if name == "monitor-query":
            if self.monitor_status >= 0:
                self.cpu.mem_write(c, struct.pack("<I", self.monitor_dpi))
                self.cpu.mem_write(d, struct.pack("<I", self.monitor_dpi))
            return self.monitor_status
        if name == "attribute":
            self.events.append([name, a, b & 255])
        elif name == "application":
            self.events.append([name, hex(d)])
        elif name == "setuid-attribute":
            self.events.append([name, a])
        elif name == "application-font":
            self.events.append([name])
        elif name in ("screen", "logical-dpi", "get-point-size"):
            self.events.append([name])
            if name == "screen":
                return WINDOW + 0x400
            self.setreg("XMM0", double_bits(self.logical_dpi if name == "logical-dpi" else self.font_size))
        elif name == "adjust-font":
            self.events.append([name, as_double(self.get("XMM1"))])
        elif name == "font-family":
            self.events.append([name, self.strings[self.readq(b)]])
        elif name == "font-size":
            self.events.append([name, b])
        elif name == "register-type":
            self.events.append([name, self.p.literal(a)])
        elif name == "main-window":
            check(b == 0, "main window parent")
            self.main_window = a
            self.events.append([name])
        elif name in ("show", "drop-window"):
            check(a == self.main_window, "show/drop window identity")
            self.events.append([name])
        elif name in ("publish-font", "event-loop", "drop-font", "drop-application"):
            self.events.append([name])
        return self.loop_result if name == "event-loop" else 0

    def execute(self, label, stop=None):
        start, end = self.p.spans[label]
        end = end if stop is None else stop
        self.cpu.emu_start(start, end, count=20000)
        check(self.get("RIP") == end, f"{label} stopped outside expected boundary")


def window_run(program, initial_name, service_result, amd):
    run = Run(program, initial_name)
    run.service_result = service_result
    run.amd = amd
    ui = run.alloc(0x340)
    run.writeq(WINDOW + 0x38, ui)
    run.setreg("RBP", STACK + 0x400)
    run.setreg("RDI" if run.windows else "RBX", WINDOW)
    run.setreg("RSI", 0)
    run.execute("constructor_title")
    check(run.events[-3:] == [["window-title", "MainWindow"], ["connect", initial_name or "MainWindow"],
                              ["window-title", "Work Tool"]], "translation/connection/title ordering")
    check(["resize", 400, 300] in run.events, "window dimensions")
    owner_for = {}
    for owner, members in run.members.items():
        for member in members:
            owner_for.setdefault(member, []).append(run.names[owner])
    actions = {run.names[obj]: {"text": run.texts[obj], "owners": owner_for.get(obj, []),
                                "ui_offset": hex(offset),
                                **({"font_points": run.object_points[obj]} if obj in run.object_points else {})}
               for offset in range(0, 0x320 if run.windows else 0x300, 8)
               for obj in (run.readq(ui + offset),) if run.kinds.get(obj) == "action"}
    menus = {run.names[obj]: {"title": run.texts[obj], "actions": [run.names[item] for item in run.members[obj]]}
             for obj in run.kinds if run.kinds[obj] == "menu"}
    run.setreg("RDI" if run.windows else "R14", WINDOW)
    for pc in ((0xbd974e, 0xbd9756) if run.windows else (0x8e439d, 0x8e4ee0)):
        address = program.rip_target(pc)
        run.put(address, program.image.read(address, 1))
    run.execute("vendor_flag")
    run.execute("common_actions")
    hidden = [f[2] for f in run.filters if f[1] == "hide"]
    removed = [f[3] for f in run.filters if f[1] == "remove-action"]
    check(set(hidden) == set(removed) and len(set(hidden)) == len(hidden), "common action removals/hides")
    check(all(name in actions for name in hidden), "hidden control must have a translated QAction")
    check((len(actions), len(hidden)) == ((91, 29) if run.windows else (87, 32)), "complete QAction and hide counts")
    check(all(f[2] == "centralWidget" and not f[4] for f in run.filters if f[1] == "remove-action"),
          "original removal receiver has no matching addAction")
    check(actions["actionCPU_Report"]["owners"] == ["menuIntel"] and "actionCPU_Report" in hidden,
          "independent parent-menu and explicit hiding of CPU Report")
    hidden_from = {name: actions[name]["owners"] for name in hidden}
    return {"prior_object_name": initial_name, "mock_amd": amd, "dependency_return": service_result if run.windows else None,
            "events": run.events, "actions": dict(sorted(actions.items())), "menus": dict(sorted(menus.items())),
            "window_font_points_explicit": run.object_points.get(WINDOW), "common_filter": run.filters,
            "original_parent_menus_of_hidden": hidden_from,
            "source_steps": dict(sorted(run.counts.items())), "mock_calls": dict(sorted(run.callback_counts.items()))}


def application_run(program, loop_result, status=0, monitor_dpi=96, logical_dpi=96, font_size=12):
    run = Run(program)
    run.loop_result, run.monitor_status = loop_result, status
    run.monitor_dpi, run.logical_dpi, run.font_size = monitor_dpi, logical_dpi, font_size
    run.setreg("RBP", STACK + 0x800)
    if run.windows:
        # The three SSE constants are read directly by the original DPI instructions.
        for pc in (0xbd89a9, 0xbd89b1, 0xbd8a00):
            target = program.rip_target(pc)
            run.put(target, program.image.read(target, 8))
        run.setreg("R12", 1)
    run.execute("application", None if run.windows else STOP)
    if run.windows:
        run.execute("application_return")
        scale = struct.unpack("<d", program.image.read(program.rip_target(0xbd89a9), 8))[0]
        cutoff = struct.unpack("<d", program.image.read(program.rip_target(0xbd89b1), 8))[0]
        check(scale == 96 and ["adjust-font", font_size / (logical_dpi / scale)] in run.events, "logical DPI font")
        expected = [["attribute", 20, 1], ["attribute", 13, 1]] if status >= 0 and monitor_dpi / scale > cutoff else []
        check([row for row in run.events if row[0] == "attribute"] == expected, "pre-QApplication DPI attributes")
    else:
        check(run.events[:6] == [["setuid-attribute", 1], ["application", "0x50f02"], ["application-font"],
                                ["font-family", "Ubuntu"], ["font-size", 9], ["publish-font"]], "Linux initial app and font")
    check(run.get("EAX") == loop_result & 0xffffffff,
          "event-loop return forwarded by application")
    check(run.events[-5:] == [["show"], ["event-loop"], ["drop-window"], ["drop-font"], ["drop-application"]],
          "lifetime and display order")
    return {"event_loop_return": loop_result, "events": run.events,
            **({"dpi_baseline": scale, "attribute_threshold_ratio": cutoff} if run.windows else {}),
            "source_steps":sum(run.counts.values()), "mock_calls":sum(run.callback_counts.values())}


def diagnostic_run(program, status, detail, api_result):
    run = Run(program)
    run.setreg("RBP", STACK + 0x400)
    run.setreg("EAX", api_result)
    run.cpu.mem_write(STACK + 0x400 - 0x48, struct.pack("<I", status))
    run.cpu.mem_write(STACK + 0x40, struct.pack("<I", detail))
    options = program.rip_target(0x62ca0)
    run.put(options, packed(0))
    run.execute("diagnostic")
    check(run.get("EBX") == api_result & 0xffffffff, "SDK method result preserved separately from error class")
    return {"status": status, "detail": detail, "sdk_return": api_result, "stdout": run.stdout,
            "source_steps": sum(run.counts.values()), "mock_calls": sum(run.callback_counts.values())}


def sdk_search(program, responses):
    run = Run(program)
    run.file_results = iter(responses)
    run.setreg("RBP", STACK + 0x400)
    slot = program.rip_target(0x69bae)
    run.put(slot, packed(0))
    end = 0x69bf6 if any(responses) else 0x69d18
    run.execute("sdk_search", end)
    names = [row[1] for row in run.events]
    check(len(names) == len(responses) and len(set(names)) == len(names), "SDK file fallback order")
    check(run.readq(slot) == responses[-1] and not run.stdout, "stored abstract module handle and diagnostic cutoff")
    return {"mock_file_results": list(map(bool, responses)), "paths_relative_to_app": names,
            "next_rva": hex(end), "stdout_before_join": run.stdout, "source_steps": sum(run.counts.values()),
            "mock_calls": sum(run.callback_counts.values())}


def absent_sdk_method(program):
    run = Run(program)
    run.setreg("RBP", STACK + 0x400)
    slot = program.rip_target(0x69c3e)
    run.put(slot, packed(WINDOW))
    # The SDK QObject-independent wrapper has no initialization entry. No external module executes.
    check(run.readq(WINDOW + 0x28) == 0, "empty SDK initialization callback")
    run.put(program.rip_target(0x62ca0), packed(0))
    run.execute("sdk_call", program.spans["diagnostic"][1])
    error = int.from_bytes(run.cpu.mem_read(STACK + 0x400 - 0x48, 4), "little")
    check((error, run.get("EBX"), run.stdout) == (16, 0, ["Invalid DLL\n"]), "absent entry to original stdout wrapper")
    return {"sdk_method_present": False, "returned_error_class": error, "returned_result": run.get("EBX"),
            "stdout": run.stdout, "source_steps": sum(run.counts.values()), "mock_calls": sum(run.callback_counts.values())}


def qt_flags(program):
    run = Run(program)
    action, private = WINDOW, WINDOW + 0x200
    run.writeq(action + 8, private)
    run.setreg("RBX", private)
    run.execute("initial_action_flags")
    run.setreg("RDI", action)
    def getters():
        output = {}
        for key in ("isEnabled", "isVisible"):
            run.setreg("RSP", STACK)
            run.writeq(STACK, STOP)
            run.execute(key, STOP)
            output[key] = bool(run.get("EAX"))
        return output
    before = getters()
    run.setreg("RSP", STACK)
    run.setreg("RSI", 0)
    for pc in (0xd06e07, 0xd06e62):
        ins = program.image.read(pc, 7)
        ptr = pc + 7 + int.from_bytes(ins[3:], "little", signed=True)
        run.put(ptr, packed(WINDOW + 0x600))
    run.execute("hide_action")
    run.setreg("RDI", action)
    after = getters()
    check(before == {"isEnabled": True, "isVisible": True} and after == {"isEnabled": False, "isVisible": False},
          "QAction accessor results around the hide")
    return {"before": before, "after_setVisible_false": after, "source_steps": dict(sorted(run.counts.items())),
            "boundary":"setter stopped after both flag stores, before shortcut and signal notification"}


def qt_remove(program, attached_to_receiver):
    run = Run(program)
    action, receiver, menu = WINDOW, WINDOW + 0x80, WINDOW + 0x100
    run.qt_action, run.qt_receiver = action, receiver
    for obj, off in ((action, 0x400), (receiver, 0x600), (menu, 0x800)):
        run.writeq(obj + 8, WINDOW + off)
    def qlist(obj, off, entries):
        ptr = run.alloc(32)
        run.writeq(run.readq(obj + 8) + off, ptr)
        run.cpu.mem_write(ptr, struct.pack("<4i", 1, 2, 0, len(entries)) + b"".join(map(packed, entries)))
        return ptr
    def members(ptr):
        start, end = struct.unpack("<2i", run.cpu.mem_read(ptr + 8, 8))
        check(0 <= start <= end <= 2, "bounded mock list")
        return [run.readq(ptr + 16 + i * 8) for i in range(start, end)]
    associated = qlist(action, 0x100, [menu, receiver] if attached_to_receiver else [menu])
    receiver_list = qlist(receiver, 0x190, [action] if attached_to_receiver else [])
    menu_list = qlist(menu, 0x190, [action])
    run.setreg("RDI", receiver)
    run.setreg("RSI", action)
    run.execute("remove_from_widget", STOP)
    check((members(associated), members(receiver_list), members(menu_list)) == ([menu], [], [action]),
          "real Qt list removal preserves the original owning menu")
    check(run.events == ([["send-event", "ActionRemoved"]] if attached_to_receiver else []), "Qt removal event")
    return {"action_was_attached_to_receiver": attached_to_receiver, "after": {"associated_widgets": ["menu"],
            "menu_contains_action": True, "central_widget_contains_action": False}, "events": run.events,
            "source_steps": sum(run.counts.values()), "mock_calls": sum(run.callback_counts.values())}


def report(args):
    if args.elf:
        elf = args.elf.read_bytes()
    else:
        with ZipFile(args.linux_zip) as archive:
            elf = archive.read("octool-linux/octool")
    images = {name: SOURCES["Source"](name, data) for name, data in (("elf", elf), ("windows", args.windows.read_bytes()))}
    editions = {}
    for edition, image in images.items():
        prog = Program(image)
        window = window_run(prog, "", 0, False)
        prefix_cases = []
        for name, status, amd in ((("PresetName", 0, True),) if not prog.windows else
                                  (("", 1, True), ("PresetName", 0, True), ("PresetName", 1, False))):
            repeat = window_run(prog, name, status, amd)
            check(all(window[k] == repeat[k] for k in ("actions", "common_filter")), "stable setup and filtering")
            prefix_cases.append({"prior_object_name": name, "service_return":status if prog.windows else None,
                                 "mock_amd": amd,
                                 "events": repeat["events"], "source_steps":sum(repeat["source_steps"].values()),
                                 "mock_calls":sum(repeat["mock_calls"].values())})
        if prog.windows:
            app = []
            for status, phy, logical in ((-1, 192, 96), (0, 95, 96), (0, 96, 96), (0, 97, 96),
                                         (0, 120, 120), (0, 144, 144), (0, 192, 96)):
                sample = application_run(prog, 3, status, phy, logical)
                sample.update(monitor_query_result=status, monitor_dpi=phy, logical_dpi=logical, original_font_points=12)
                app.append(sample)
        else:
            app = [application_run(prog, code) for code in (0, -1, 37)]
        edition_report = {"source_sha256":digest(image.data), "ranges":prog.evidence, "anchors":prog.anchors(), "initial_setup":window,
                          "setup_variants":prefix_cases, "application_runs":app}
        editions[edition] = edition_report
        if not prog.windows:
            edition_report["qaction_getters"] = qt_flags(prog)
            edition_report["qwidget_remove_action"] = [qt_remove(prog, attached) for attached in (False, True)]
        else:
            stimuli = [(0,0,1), (0,0,0), (1,1,0), (1,2,0), (1,7,0), (2,5,0), (2,0xffffffff,0),
                       (4,0,0), (8,5,0), (8,6,0), (16,0,0), (3,0,0)]
            diagnostics = [diagnostic_run(prog, *case) for case in stimuli]
            check([x["stdout"] for x in diagnostics] == [[], [], ["CPUIDSDK_EXT_ERROR_EVAL_1\n"],
                ["CPUIDSDK_EXT_ERROR_EVAL_2\n"], ["Eval version error 0x7\n"], ["Driver error 0x5 5\n"],
                ["Driver error 0xFFFFFFFF -1\n"], ["Virtual machine detected.\n"], ["SDK mutex locked.\n"],
                ["SDK mutex not created.\n"], ["Invalid DLL\n"], ["Error code 0x3 3"]], "SDK diagnostics")
            edition_report["sdk_diagnostics"] = diagnostics
            searches = [sdk_search(prog, pair) for pair in ((0x10,), (0, 0x20), (0, 0))]
            check(searches[0]["paths_relative_to_app"] == searches[2]["paths_relative_to_app"][:1]
                  and searches[1]["paths_relative_to_app"] == searches[2]["paths_relative_to_app"], "SDK fallback names")
            edition_report["sdk_file_lookup"] = searches
            edition_report["missing_sdk_init_method"] = absent_sdk_method(prog)
    counts = {}
    states = []
    for edition, result in editions.items():
        flags = result.get("qaction_getters")
        samples = [result["initial_setup"], *result["setup_variants"], *result["application_runs"],
                   *result.get("sdk_diagnostics", []), *result.get("sdk_file_lookup", []),
                   *result.get("qwidget_remove_action", [])]
        if "missing_sdk_init_method" in result:
            samples.append(result["missing_sdk_init_method"])
        if flags:
            samples.append(flags)
        states.extend(samples)
        action_count = len(result["initial_setup"]["actions"])
        hide_count = sum(e[1] == "hide" for e in result["initial_setup"]["common_filter"])
        counts[edition] = {"original_scenarios": len(samples), "form_setups": 1 + len(result["setup_variants"]),
                           "application_lifetimes": len(result["application_runs"]), "translated_actions": action_count,
                           "common_hidden_actions": hide_count, "static_instruction_anchors": len(result["anchors"])}
    steps = 0
    callbacks = 0
    for s in states:
        steps += sum(s["source_steps"].values()) if isinstance(s["source_steps"], dict) else s["source_steps"]
        calls = s.get("mock_calls", 0)
        callbacks += sum(calls.values()) if isinstance(calls, dict) else calls
    return {"schema":"octool.r7.global-init.v1", "baseline":"ef0846966ca380b03d87546c1da618b506dde429",
            "hardware_accessed": False, "counts_by_edition": counts, "original_scenarios": len(states),
            "source_instruction_steps": steps, "intercepted_calls_or_tail_jumps": callbacks,
            "count_scope":"Each complete form/title/common-filter scenario, application lifespan, SDK lookup, diagnostic "
                          "or nested missing-method scenario, Linux QAction lifecycle or QWidget removal counts once. Source steps exclude "
                          "intercepted callbacks. Static anchors, control counts and cross-edition comparisons are separate.",
            "legacy_quirk": ["startup_remove_action_targets_central_widget",
                             "startup_missing_sdk_files_skip_invalid_dll_diagnostic"],
            "baseline_comparison": {
                "r6": "docs/validation/r6-platform-summary.md and docs/legacy-menu-routing.md cover board dispatch "
                      "and panel construction after a menu selection. This replay covers the form before those actions.",
                "product_at_baseline": "gui/main.cpp creates a tabbed window titled OCTool — Platform controls and "
                                       "hardware information. The archive describes the original startup behavior.",
            },
            "editions": editions,
            "scope":"Two original setupUi and retranslateUi functions run with identity translation and mock Qt objects. "
                    "The action table describes form setup and the common filter before any vendor-specific menu filtering. "
                    "Menu ownership comes from actual addAction arguments. Windows callbacks terminate at Qt DLL imports. "
                    "Linux embedded QAction accessors independently check model flag semantics. The Windows SDK return "
                    "and two diagnostic words are separate synthetic inputs. Diagnostics stop at the original join. "
                    "The Windows constructor returns from an opaque dependency and enters real form setup. A nonreturning "
                    "dependency, a specific missing service on a real machine or a later DMI/CPU branch remains unverified. "
                    "On Windows, the missing SDK files and missing initialization method take distinct original paths. "
                    "SDK printf output was observed at stream 1 with a mock CRT. Visible desktop presentation depends on "
                    "whether stdout is attached."}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", type=Path)
    parser.add_argument("--linux-zip", type=Path, default=ROOT / "dist/octool-linux.zip")
    parser.add_argument("--windows", type=Path, default=ROOT.parent / "octool-windows/Tool.exe")
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    args = parser.parse_args()
    data = (json.dumps(report(args), indent=2, ensure_ascii=False) + "\n").encode()
    if args.check:
        check(data == args.check.read_bytes().replace(b"\r\n", b"\n"), "archived result differs")
    else:
        args.output.write_bytes(data)
    print("Original Qt startup, common menu actions and SDK diagnostic cases verified.")


if __name__ == "__main__":
    main()

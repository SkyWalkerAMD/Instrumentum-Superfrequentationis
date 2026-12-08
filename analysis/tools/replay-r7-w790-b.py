#!/usr/bin/env python3
"""Replay the W790 main-board VCore and FIVRA voltage controls from OCTool 1.5.06."""

import argparse
import hashlib
import json
from pathlib import Path
import runpy
import struct
import zipfile

from unicorn import UC_HOOK_CODE, x86_const as x86


HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
dialog = runpy.run_path(str(HERE / "replay-r6-w790-a.py"))
common = dialog["COMMON"]
OriginalQt = runpy.run_path(str(HERE / "replay-tr5-qt-loadline-input.py"))["OriginalQt"]
check, PE = dialog["check"], dialog["PE_BASE"]
PANEL, UI, WIDGETS, HEAP, STACK, STOP = (dialog[k] for k in ("PANEL", "UI", "WIDGETS", "HEAP", "STACK", "STOP"))
BE, BC = 0xbe, 0xbc
EDITS, VALUES = (0x18, 0x20), (0x50, 0x90)
VALUE_NAMES = ("label_8", "label_9")
OLD = ("previous VCore", "previous FIVRA")
READ_REQUEST = bytes.fromhex("00000020")
NEIGHBOUR_REPLY = bytes.fromhex("beef3120")

# ELF sizes come from .symtab. PE function sizes come from .pdata except the leaf Qt switch.
ELF = {
    "meta": (0xa7c570, 0x5d), "apply": (0xa2d180, 0x8f2), "refresh": (0xa2c390, 0x949),
    "board_ctor": (0xa2cce0, 0x1a1), "address_prefix": (0x3b6da0, 0x13),
    "wr0": (0x3c6290, 0x11e), "wr1": (0x3c63b0, 0x11e),
    "rd0": (0x3c8170, 0x19d), "rd1": (0x3c84b0, 0x1a0),
    "hold": (0x3b71d0, 0x45), "release": (0x3b7220, 0x48),
}
WIN = {
    "meta": (0xda2770, 0x47), "apply": (0xd5b490, 0x4fc), "refresh": (0xd5b990, 0x526),
    "board_ctor": (0xd5acb0, 0x145), "address_prefix": (0x3f4700, 0xe),
    "wr0": (0x44eb00, 0x15e), "wr1": (0x44d650, 0x15e),
    "rd0": (0x43e040, 0x218), "rd1": (0x43ca00, 0x218),
}
ELF_ANCHORS = {
    "meta_refresh_apply": (0xa7c5b8, 13), "attach_be": (0xa2cda0, 9),
    "edit_vcore": (0xa2860b, 16), "edit_fivra": (0xa28685, 16),
    "name_vcore_readback": (0xa28970, 16), "name_fivra_readback": (0xa28e27, 19),
    "caption_vcore": (0xa272e7, 11), "caption_fivra": (0xa274d0, 7),
    "grid_vcore_row0_col1": (0xa289c8, 30), "grid_fivra_row1_col1": (0xa28e85, 36),
    "forward_vcore": (0xa2d200, 15), "forward_fivra": (0xa2d285, 15),
    "be_getter_pair": (0xa2c43f, 17), "vcore_decimal": (0xa2c592, 20), "fivra_decimal": (0xa2c5df, 18),
    "vcore_pack": (0x3c62cf, 22), "vcore_code_byte": (0x3c62ec, 6),
    "fivra_pack": (0x3c63f2, 22), "fivra_code_byte": (0x3c640f, 6),
    "vcore_read_request": (0x3c81d6, 11), "fivra_read_request": (0x3c8519, 11),
    "vcore_scale": (0x3c8286, 28), "fivra_scale": (0x3c85c9, 28),
}
WIN_ANCHORS = {
    "meta_apply_refresh": (0xda27ac, 10), "attach_be": (0xd5ad53, 10),
    "edit_vcore": (0xd5cb65, 15), "edit_fivra": (0xd5cbe4, 15),
    "name_vcore_readback": (0xd5cef3, 15), "name_fivra_readback": (0xd5d348, 18),
    "caption_vcore": (0xd5bf60, 7), "caption_fivra": (0xd5c161, 7),
    "cap_constant": (0xd5b4ca, 5), "cap_vcore": (0xd5b501, 16), "cap_fivra": (0xd5b565, 16),
    "be_getter_pair": (0xd5ba2b, 20), "shared_bc_page1_reader": (0xd5ba4d, 9),
    "vcore_decimal": (0xd5bb4d, 22), "fivra_decimal": (0xd5bb83, 25),
    "vcore_code_byte": (0x44eb7b, 19), "fivra_code_byte": (0x44d6cb, 19),
    "vcore_read_request": (0x43e097, 7), "fivra_read_request": (0x43ca57, 7),
    "vcore_scale": (0x43e1b0, 29), "fivra_scale": (0x43cb70, 29),
}
SCALE = {
    "elf": ((0x3c8286, 0x3c82a2), (0x3c85c9, 0x3c85e5)),
    "pe": ((0x43e1b0, 0x43e1cd), (0x43cb70, 0x43cb8d)),
}


def canonical(value):
    return json.dumps(value, ensure_ascii=True, sort_keys=True, separators=(",", ":")).encode("ascii")


def sha(raw):
    return hashlib.sha256(raw).hexdigest()


def displayed(raw):
    code = int.from_bytes(raw[2:4], "little") & 0xfff
    return 0 if code == 0 else 490 + 10 * code


def source_record(image, rva, size, base):
    address = base + rva
    offset = next(off + address - va for va, length, off in image.segments
                  if va <= address and address + size <= va + length)
    return {"rva": hex(rva), "file_offset": hex(offset), "size": size}


def sources(image, windows):
    spans, anchors, base = (WIN, WIN_ANCHORS, PE) if windows else (ELF, ELF_ANCHORS, 0)
    functions, windows_at, widget_strings = {}, {}, {}
    for name, (rva, size) in spans.items():
        functions[name] = {**source_record(image, rva, size, base), "sha256": sha(image.read(base + rva, size))}
    for name, (rva, size) in anchors.items():
        windows_at[name] = {**source_record(image, rva, size, base), "bytes": image.read(base + rva, size).hex()}
    strings = ((0xd5cb6d, 0xd5cbec, 0xd5cefb, 0xd5d353, 0xd5bf60, 0xd5c161) if windows else
               (0xa28614, 0xa2868e, 0xa28979, 0xa28e33, 0xa272eb, 0xa274d0))
    for name, rva in zip(("lineEdit", "lineEdit_2", *VALUE_NAMES, "VCore_1.8V_In", "FIVRA_1.8V_In"), strings):
        raw = image.read(base + rva, 7)
        target = rva + 7 + struct.unpack_from("<i", raw, 3)[0]
        check((raw[1], raw[2] & 0xc7), (0x8d, 5), "RIP-relative name reference")
        check(image.read(base + target, len(name) + 1), name.encode("ascii") + b"\0", name)
        widget_strings[name] = {"reference_rva": hex(rva), "text_rva": hex(target)}
    return {"sha256": sha(image.data), "image_base": hex(base), "functions": functions,
            "instruction_windows": windows_at, "widget_strings": widget_strings}


class Board(dialog["Dialog"]):
    """Keep original slots and their two selected VRM getter/writer pairs, with memory-only callbacks."""

    def __init__(self, image, windows, qt):
        super().__init__(image, windows, None, qt.convert, lambda _: "clock")
        self.spec = WIN if windows else ELF
        self.object_arg = "rcx" if windows else "rdi"
        self.input_arg = "edx" if windows else "esi"
        self.put64(PANEL + 0x48, UI)
        self.be_obj = PANEL + 0x600
        self.put64(PANEL + 0x30, self.be_obj)
        self.put64(PANEL + 0x38, PANEL + 0x900)
        self.uc.mem_write(PANEL + 0x900 + 4, bytes([BC]))
        rva, size = self.spec["address_prefix"]
        self.putreg("rsp", STACK - 0x108)
        self.putreg(self.object_arg, self.be_obj)
        self.uc.emu_start(self.base + rva, self.base + rva + size, count=16)
        check(self.get("rip"), self.base + rva + size, "constructor address prefix")
        check(bytes(self.uc.mem_read(self.be_obj + 4, 2)), b"\xbe\x33", "original controller address")

        # PE folds the FIVRA and EHV page-1 getters to the same function. Execute that
        # neighbour with an independent 0xbc sentinel on both builds to preserve this routing.
        if windows:
            rests = (0x28db10, 0x43de20, 0x43da90, 0x438410, 0x436cf0, 0x4382f0, 0x436bd0,
                     0x439350, 0x439810, 0x28f060, 0x28ee70)
            stub = dialog["STUB"] + 0x300
            self.put64(PE + 0xf8a178, stub)
            self.bind(stub, "label")
        else:
            rests = (common["EC_READ"], common["FD0"], common["FD1"],
                     *(r for r in common["VRM"] if r not in (ELF["rd0"][0], ELF["rd1"][0], 0x3c8310)))
            self.bind(common["LABEL_TEXT"], "label")
            self.observe(0x3c8310, "rd1")
        for rva in rests:
            self.bind(self.base + rva, "neighbour")
        for name in ("wr0", "wr1", "rd0", "rd1"):
            self.observe(self.spec[name][0], name)
        for key in ("apply", "refresh"):
            self.observe(self.spec[key][0], key)

    def observe(self, rva, name):
        address = self.base + rva
        self.uc.hook_add(UC_HOOK_CODE, self.origin, name, begin=address, end=address)

    def origin(self, uc, _pc, _size, name):
        if name in ("apply", "refresh"):
            self.events.append([name])
            return
        self.device = uc.mem_read(self.get(self.object_arg) + 4, 1)[0]
        check(self.device in (BE, BC), True, "controller object")
        self.expected_page = int(name[-1])
        if name.startswith("wr"):
            check(self.device, BE, "ordinary edit controller")
            self.events.append(["writer_input", self.expected_page, self.get(self.input_arg)])
        elif self.device == BC:
            check(self.expected_page, 1, "adjacent reader")

    def external(self, uc, pc, size, name):
        registers = ("rcx", "rdx", "r8", "r9") if self.win else ("rdi", "rsi", "rdx", "rcx")
        a, b, c, d = (self.get(reg) for reg in registers)
        if name == "neighbour":
            self.putreg("eax", 41)
            self.putreg("xmm0", 0)
        elif name == "gate":
            check((b & 255, c & 255), (0, 4), "gate boundary")
            self.gate = d & 255
            if self.device == BE:
                self.events.append(["gate", self.gate])
        elif name == "select":
            page = c & 255
            check((a & 255, b & 255, self.gate, page), (self.device, 0, 0, self.expected_page), "page select")
            self.page = page
            if self.device == BE:
                self.events.append(["select", page])
        elif name == "send":
            check((a & 255, b & 255, d & 255, self.gate), (self.device, 0xcd, 4, 0), "block send tuple")
            start = self.u64(c)
            check(self.u64(c + 8) - start, 4, "four-byte request")
            block = bytes(uc.mem_read(start, 4))
            if self.device == BE:
                self.events.append(["send", self.page, block.hex()])
            else:
                check(block, READ_REQUEST, "adjacent read selector")
        elif name == "receive":
            check((b & 255, c & 255, d & 255, self.gate), (self.device, 0xcd, 4, 0), "block read tuple")
            block = NEIGHBOUR_REPLY
            if self.device == BE:
                if self.page == self.stop_page:
                    self.events.append(["await_reply", self.page])
                    self.waiting = True
                    uc.emu_stop()
                    return
                block = self.replies[self.page]
                self.events.append(["reply", self.page, block.hex()])
            self.vector(a, block)
            self.putreg("rax", a)
        elif name == "label":
            offset = a - WIDGETS
            text = self.strings[self.u64(b)]
            self.labels[offset] = text
            if offset in VALUES:
                self.events.append(["label", VALUE_NAMES[VALUES.index(offset)], text])
        elif name == "set_edit":
            return  # unrelated two clock edit setters in refresh
        else:
            if name == "to_uint":
                check((b, c & 0xffffffff), (0, 10), "unsigned decimal Qt conversion")
            if name == "integer":
                check(c & 0xffffffff, 10, "QLabel integer radix")
            super().external(uc, pc, size, name)

    def run_input(self, case):
        self.events, self.labels = [], dict(zip(VALUES, OLD))
        self.texts = dict(zip(EDITS, case["edits"]))
        self.replies = [bytes.fromhex(value) for value in case["reply_hex"]]
        check([len(b) for b in self.replies], [4, 4], "two complete offline readbacks")
        # Only near-nominal edits enter original writers in this bounded replay.
        for text in self.texts.values():
            if text:
                check(text.strip().lstrip("+").isdigit() and 1700 <= int(text) <= 1900, True, "ordinary edit")
        self.stop_page = case.get("stop_before_reply", -1)
        self.next, self.strings = HEAP, {}
        self.gate, self.waiting, self.page = 2, False, None
        method = int(case["action"] == "apply")
        self.putreg(self.object_arg, PANEL)
        self.putreg("edx" if self.win else "esi", 0)
        self.putreg("r8d" if self.win else "edx", method)
        self.putreg("rsp", STACK - 0x108)
        self.put64(STACK - 0x108, STOP)
        self.uc.emu_start(self.base + self.spec["meta"][0], STOP, count=16000)
        if not self.waiting:
            check(self.get("rip"), STOP, "Qt slot returned")
            check(self.labels[0x88], str(displayed(NEIGHBOUR_REPLY)), "EHV shared-reader identity")
        return {"state": "awaiting_capture" if self.waiting else "returned", "events": self.events,
                "labels": [self.labels[k] for k in VALUES], "ec_gate": self.gate}


def expected(case):
    events = []
    labels = list(OLD)
    if case["action"] == "apply":
        events.append(["apply"])
        for page, text in enumerate(case["edits"]):
            if text:
                value = int(text)
                encoded = bytes((1, 0, (value - 500) // 10 + 1, 0x20))
                events.extend((["writer_input", page, value], ["gate", 0], ["select", page],
                               ["send", page, encoded.hex()], ["gate", 2]))
        events.append(["notice", "Write", "Applied!"])
    events.append(["refresh"])
    for page, reply in enumerate(case["reply_hex"]):
        events.extend((["gate", 0], ["select", page], ["send", page, READ_REQUEST.hex()]))
        if page == case.get("stop_before_reply", -1):
            events.append(["await_reply", page])
            return {"state": "awaiting_capture", "events": events, "labels": labels, "ec_gate": 0}
        events.extend((["reply", page, reply], ["gate", 2]))
    labels = [str(displayed(bytes.fromhex(reply))) for reply in case["reply_hex"]]
    events.extend(["label", name, value] for name, value in zip(VALUE_NAMES, labels))
    return {"state": "returned", "events": events, "labels": labels, "ec_gate": 2}


def scenarios():
    replies = ["a15b8020", "6e348620"]
    # Isolate text submission from fixed readback. Examine both field orders and edit presence.
    for first, second in (("", ""), ("1800", ""), ("", "1819"), ("1800", "1819"), ("1819", "1800"),
                          ("\t+01799 ", "1801"), ("1781", "1789"), ("1900", "1700")):
        for reverse in (False, True):
            yield {"action": "apply", "edits": [first, second], "reply_hex": replies[::-1] if reverse else replies}
    # High tag and reply header vary independently while the low twelve reply bits are fixed.
    for first, second in ((0, 1), (1, 0), (0x83, 0x82), (0xff, 0x100), (0x83, 0x183),
                          (0x183, 0x83), (0x800, 0xfff)):
        for tag in (0, 5, 15):
            for head in (b"\0\0", b"\xa5\x5a"):
                blocks = [(head + struct.pack("<H", first | tag << 12)).hex(),
                          (head[::-1] + struct.pack("<H", second | (15 - tag) << 12)).hex()]
                yield {"action": "refresh", "edits": ["", ""], "reply_hex": blocks}
    for action in ("apply", "refresh"):
        for page in (0, 1):
            yield {"action": action, "edits": ["1804", "1821"] if action == "apply" else ["", ""],
                   "reply_hex": replies, "stop_before_reply": page}


def scale_domain(image, windows):
    """Run the two actual conversion fragments over every twelve-bit reply, including zero."""
    machine = common["Replay"]()
    cpu = machine.cpu
    kind, base = ("pe", PE) if windows else ("elf", 0)
    buffer = common["QDATA"]
    pointer = x86.UC_X86_REG_RCX if windows else x86.UC_X86_REG_RAX
    result = x86.UC_X86_REG_EBX if windows else x86.UC_X86_REG_R13D
    rows = []
    for page, (start, end) in enumerate(SCALE[kind]):
        machine.put(base + start, image.read(base + start, end - start))
        digest = hashlib.sha256()
        count = 0
        for code in range(4096):
            tag = (code + 5 * page) & 15
            raw = struct.pack("<HH", (code * 17 + page) & 0xffff, code | tag << 12)
            cpu.mem_write(buffer, raw)
            cpu.reg_write(pointer, buffer)
            cpu.reg_write(result, 0x12345678)
            cpu.emu_start(base + start, base + end, count=16)
            check(cpu.reg_read(x86.UC_X86_REG_RIP), base + end, "scaling fragment endpoint")
            value = cpu.reg_read(result)
            check(value, displayed(raw), "original 12-bit scaling")
            digest.update(raw + struct.pack("<I", value))
            count += 1
        rows.append({"page": page, "rva": hex(start), "end_rva_exclusive": hex(end), "cases": count,
                     "input_and_display_sha256": digest.hexdigest()})
    return rows


def handoff_values(image, windows):
    """Observe only the GUI numeric handoff. No writer or transfer is entered for these cases."""
    machine = common["Replay"]()
    cpu = machine.cpu
    out = []
    for page, (start, end) in enumerate(((0xd5b501, 0xd5b50c), (0xd5b565, 0xd5b570)) if windows else
                                        ((0xa2d205, 0xa2d20a), (0xa2d28a, 0xa2d28f))):
        base = PE if windows else 0
        machine.put(base + start, image.read(base + start, end - start))
        cpu.reg_write(x86.UC_X86_REG_RDI, common["PANEL"])
        for value in (1799, 1800, 2799, 2800, 2801):
            if windows:
                # Load ESI from the panel's own mov esi,0xaf0 before its compare.
                at = PE + 0xd5b4ca
                machine.put(at, image.read(at, 5))
                cpu.emu_start(at, at + 5, count=2)
                cpu.reg_write(x86.UC_X86_REG_EBX, value)
            else:
                cpu.reg_write(x86.UC_X86_REG_EAX, value)
            cpu.emu_start(base + start, base + end, count=8)
            check(cpu.reg_read(x86.UC_X86_REG_RIP), base + end, "stop at writer call")
            got = cpu.reg_read(x86.UC_X86_REG_EDX if windows else x86.UC_X86_REG_ESI)
            check(got, min(value, 2800) if windows else value, "caller numeric policy")
            out.append({"page": page, "converted_input": value, "writer_argument": got,
                        "writer_entered": False})
    return out


def investigate(elf_path, pe_path):
    elf = common["Image"](elf_path, common["ELF_SHA"])
    pe = common["Image"](pe_path, common["PE_SHA"])
    qt = OriginalQt(elf_path)
    machines = {"elf": Board(elf, False, qt), "pe": Board(pe, True, qt)}
    cases = []
    for index, case in enumerate(scenarios()):
        observations = {name: machine.run_input(case) for name, machine in machines.items()}
        check(observations["pe"], observations["elf"], ("ABI pair", index))
        check(observations["elf"], expected(case), ("independent expectation", index))
        cases.append({"input": case, "paired_observation": observations["elf"]})
    check(len({canonical(row["input"]) for row in cases}), len(cases), "unique full-slot fixtures")
    scales = {os: scale_domain(image, bool(i)) for i, (os, image) in enumerate((("elf", elf), ("pe", pe)))}
    check([r["input_and_display_sha256"] for r in scales["elf"]],
          [r["input_and_display_sha256"] for r in scales["pe"]], "paired full scaling domain")
    handoffs = {"elf": handoff_values(elf, False), "pe": handoff_values(pe, True)}
    return {
        "schema": "octool.r7.w790.b.v1", "platform": "W790", "track": "B", "baseline": "ef08469",
        "original_version": "1.5.06", "hardware_accessed": False, "parent": "w790_mb",
        "rows": [{"caption": name, "edit": edit, "label": label, "page": i, "board_member_offset": "0x30",
                  "getter": ("vrm152c::rd_vcore", "vrm152c::rd_vcore2")[i],
                  "writer": ("vrm152c::wr_vcore", "vrm152c::wr_vcore2")[i]}
                 for i, (name, edit, label) in enumerate(zip(("VCore_1.8V_In", "FIVRA_1.8V_In"),
                                                           ("lineEdit", "lineEdit_2"), VALUE_NAMES))],
        "sources": {"elf": sources(elf, False), "pe": sources(pe, True)},
        "evidence": "Both original Qt static metacalls route method 0 to refresh and method 1 to the first Apply. "
                    "The selected vrm152c constructors' address prefixes, writers and getters run in Unicorn. "
                    "Only the original address-setting prefix of each constructor is executed. Original writers "
                    "are observed at a memory-only transport boundary; page replies are independently supplied. "
                    "The EHV page-1 reader runs with a separate 0xbc object and reply to check PE code folding. "
                    "Other getters return constants. Qt string objects, setters and the modal are observed at "
                    "the API boundary. Both ABI hooks use the original ELF Qt unsigned decimal parser.",
        "semantics": {"controller_address": BE, "command": 0xcd, "read_selector_hex": READ_REQUEST.hex(),
                      "readback": "word = (byte[2] | byte[3]<<8) & 0xfff. Zero displays 0, otherwise 490 + 10*word.",
                      "ordinary_edit": "For tested near-nominal mV, write [1, 0, (mV-500)//10+1, 0x20]. "
                                       "Readback is independent of the write and follows the Applied! notice.",
                      "code_width": "The numeric writer selects the low eight bits for a nonzero code. The getters "
                                    "consume twelve bits. Captures differing only at bit 8 yield distinct displays.",
                      "capture_end": "Stopping before either reply retains both previous voltage labels. After "
                                     "all getters, the original panel publishes label_8 then label_9.",
                      "caller_ceiling": "PE caps both unsigned values at 2800. ELF forwards both converted values. "
                                        "The cap boundary was observed before entry to either writer."},
        "legacy_quirk": ["w790_mb_numeric_caller_limits_differ_by_os"],
        "limits": ["Electrical response, actual voltage, hardware limits and EC forwarding remain unverified.",
                   "Full-slot cases contain complete four-byte replies or stop before a specified reply. "
                   "A missing capture ends at the memory-only callback."],
        "counts": {"distinct_slot_inputs": len(cases), "original_slot_runs": len(cases) * len(machines),
                   "slot_returns": sum(row["paired_observation"]["state"] == "returned" for row in cases) * 2,
                   "capture_endpoints": sum(row["paired_observation"]["state"] == "awaiting_capture"
                                            for row in cases) * 2,
                   "observed_slot_events": 2 * sum(len(row["paired_observation"]["events"]) for row in cases),
                   "original_constructor_address_prefixes": len(machines),
                   "original_numeric_fragments": sum(row["cases"] for rows in scales.values() for row in rows),
                   "original_caller_handoffs": sum(len(rows) for rows in handoffs.values())},
        "cases": cases, "scaling_fragments": scales, "caller_handoffs": handoffs,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    source = parser.add_mutually_exclusive_group()
    source.add_argument("--elf", type=Path)
    source.add_argument("--linux-zip", type=Path, default=ROOT / "dist/octool-linux.zip")
    parser.add_argument("--windows", type=Path, default=ROOT.parent / "octool-windows/Tool.exe")
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    args = parser.parse_args()
    if args.elf:
        report = investigate(args.elf, args.windows)
    else:
        with zipfile.ZipFile(args.linux_zip) as archive:
            report = investigate(zipfile.Path(archive, "octool-linux/octool"), args.windows)
    data = (json.dumps(report, ensure_ascii=True, indent=2) + "\n").encode("ascii")
    if args.output:
        args.output.write_bytes(data)
    else:
        check(args.check.read_bytes() == data, True, "archived W790 B report")
    print(json.dumps(report["counts"], sort_keys=True))


if __name__ == "__main__":
    main()

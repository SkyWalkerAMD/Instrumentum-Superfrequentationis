#!/usr/bin/env python3
"""Replay the original W890 MC buttons, base-class writers and derived EC refresh."""
import argparse
import copy
import hashlib
import importlib.util
import json
import math
from pathlib import Path
import struct

from capstone import Cs, CS_ARCH_X86, CS_MODE_64
from unicorn.x86_const import (UC_X86_REG_RDI, UC_X86_REG_RIP, UC_X86_REG_RSI,
                               UC_X86_REG_RSP, UC_X86_REG_XMM0)


def sibling(name):
    path = Path(__file__).with_name(name + ".py")
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


mc = sibling("replay-r4-w890-78f")
qtint = sibling("replay-tr5-qt-loadline-input")
w890 = mc.w890
BUTTONS = ((0xa4bb00, 0x456), (0xa4c3a0, 0x456))
WRITERS = (((0x3adc90, 0x8d), (0x3add20, 0x8d), (0x3c73c0, 0x16c),
            (0x3c6eb0, 0x122), (0x3c6c50, 0x122), (0x3c7120, 0x130)),
           ((0x3addb0, 0x90), (0x3ade40, 0x90), (0x3c7250, 0x16c),
            (0x3c6b20, 0x125), (0x3c6d80, 0x125), (0x3c6fe0, 0x133)))
FIELDS = ("vmin", "vmax", "loadline", "iout", "temp", "slew")
SPANS = {**mc.SPANS, "stopec": mc.BIND["stopec"], "startec": mc.BIND["startec"]}
for row in range(2):
    start, length = BUTTONS[row]
    SPANS["button" + str(row)] = (start, start + length)
    for label, (start, length) in zip(FIELDS, WRITERS[row], strict=True):
        SPANS[label + str(row)] = (start, start + length)
VIRTUAL_SLOTS = (0xa0, 0x260)
MODE_REPLIES = (0xf7, 0x98, 0x99)
TRACE_FILE = mc.FIXTURES / "board-w890-vrm-mc-ec-refresh.json"
QUIRKS = ("w890_mc_apply_writes_base_0x80_refreshes_0xac",
          "w890_mc_apply_negative_combo_serializes_ffff",
          "w890_mc_apply_notice_precedes_unconfirmed_refresh")
DEFAULT_EDITS = ("500", "1200", "1.25")
DEFAULT_COMBOS = ((2, 1, 4, 13), (3, 0, 12, 2))


class Numbers(qtint.OriginalQt):
    def decimal(self, text):
        raw = text.encode("utf-16-le")
        if len(raw) >= 480:
            raise ValueError("Replay input exceeds Qt inline character storage")
        self.uc.mem_write(qtint.STRING, struct.pack("<iiQQ", -1, len(raw) // 2, 0, 24) + raw + bytes(2))
        self.uc.mem_write(qtint.STACK, struct.pack("<Q", qtint.STOP))
        for register, value in ((UC_X86_REG_RSP, qtint.STACK), (UC_X86_REG_RDI, qtint.DESCRIPTOR),
                                (UC_X86_REG_RSI, 0)):
            self.uc.reg_write(register, value)
        self.uc.emu_start(0x14318f0, qtint.STOP, count=100000)
        assert self.uc.reg_read(UC_X86_REG_RIP) == qtint.STOP
        return self.uc.reg_read(UC_X86_REG_XMM0) & ((1 << 64) - 1)


class Button(mc.Panel):
    def __init__(self, code, read, formatter, numbers, controller, row, edits, combos, trace, refused):
        super().__init__(code, read, formatter, trace=trace)
        self.numbers = numbers
        self.controller_image = controller
        self.row = row
        self.edits = edits
        self.combos = combos
        self.refused = refused
        self.before_refresh = True
        self.requests = []
        self.device_state = {}
        # Two independent simulated chips; start 0x80 on the opposite page.
        self.write_device_page = 1 - row
        self.notice = None
        self.notice_after = None
        self.writer_order = []
        self.converted = []
        for address, size in ((0x1626168, 8), (0x1622430, 4)):
            self.map(address, size)
            self.uc.mem_write(address, read(address, size))

    def prepare(self, symbol):
        super().prepare("refresh")
        self.uc.mem_write(self.mc, self.controller_image)
        vtable = self.u64(self.mc)
        for slot, method in zip(VIRTUAL_SLOTS, (0x3acd20, 0x3acd70), strict=True):
            self.map(vtable + slot, 8)
            pointer = self.read(vtable + slot, 8)
            assert struct.unpack("<Q", pointer)[0] == method
            self.uc.mem_write(vtable + slot, pointer)

    def hook(self, uc, pc, size, user):
        if pc == 0xa479d0:
            assert self.notice == ["Write", "Applied!"]
            self.before_refresh = False
        for field, (address, _) in zip(FIELDS, WRITERS[self.row], strict=True):
            if pc == address:
                assert self.before_refresh and self.reg("rdi") == self.mc
                self.writer_order.append(field)
        super().hook(uc, pc, size, user)

    def write(self, op, address, command, value):
        accepted = len(self.requests) not in self.refused
        self.requests.append([op, address, command, value, accepted])
        if not accepted or op == "gate":
            return
        assert address == 0x80
        if op == "page":
            self.write_device_page = value
        elif op == "word":
            self.device_state[(self.write_device_page, "word", command)] = value
        elif op == "block" and value[0] == 1:
            self.device_state[(self.write_device_page, "block", value[1])] = value[2] | value[3] << 8

    def external(self, name):
        pc = int(name, 16)
        if not self.before_refresh:
            return super().external(name)
        dest, arg, data, fourth = (self.reg(r) for r in ("rdi", "rsi", "rdx", "rcx"))
        if pc == 0xddc6d0:
            index = mc.OFFSETS[self.row].index(self.widgets[arg])
            text = self.edits[index]
            string = self.string(text)
            self.put32(string + 4, len(text.encode("utf-16-le")) // 2)
            self.put64(dest, string)
            self.ret(dest)
        elif pc == 0x14317a0:
            assert arg == 0 and data == 10
            value = self.numbers.convert(self.strings[self.u64(dest)])
            self.converted.append(("uint32", value))
            self.ret(value)
        elif pc == 0x14318f0:
            assert arg == 0
            bits = self.numbers.decimal(self.strings[self.u64(dest)])
            self.converted.append(("double", bits))
            self.uc.reg_write(UC_X86_REG_XMM0, bits)
            self.ret()
        elif pc == 0xdc75c0:
            field = mc.OFFSETS[self.row].index(self.widgets[dest])
            self.ret(self.combos[self.row][field - 3])
        elif pc == 0x4b2950:
            assert (arg, data) == (0, 4)
            self.write("gate", 4, 0, fourth)
            self.ret()
        elif pc in (0x3a4770, 0x3a4900):
            self.write("page" if pc == 0x3a4770 else "word", dest, arg, data)
            self.ret()
        elif pc == 0x3a4e80:
            assert fourth == 4
            self.write("block", dest, arg, list(self.vector_bytes(data)))
            self.ret()
        elif pc in (0xe96ab0, 0xd2d610):
            self.ret()
        elif pc == 0xe97a60:
            self.notice = [self.strings[self.u64(arg)], self.strings[self.u64(data)]]
            self.notice_after = len(self.requests)
            self.ret(0x400)
        else:
            return super().external(name)


def binary32(value):
    return struct.unpack("<f", struct.pack("<f", value))[0]


def expected_requests(row, values, combos, base_exponent):
    records = []
    def word(code, value):
        if value < 0x80000000:
            signed = value
        else:
            signed = value - 0x100000000
        quotient = binary32(binary32(binary32(signed) / 1000) / 2.0**base_exponent)
        raw = int(quotient) if -0x80000000 <= quotient < 0x80000000 else -0x80000000
        return [["word", 0x80, code, raw & 0xffff]]

    def block(code, raw):
        return [["block", 0x80, 0xcd, [1, code, raw & 255, (raw >> 8) & 255]],
                ["block", 0x80, 0xcd, [0, 0, 0, 0]]]

    io, temp, up, down = combos[row]
    payloads = []
    for code, value in zip((0x2b, 0x24), values[:2], strict=True):
        if value is not None:
            payloads.append(word(code, value))
    ll = values[2]
    if ll is not None:
        integer = int(ll * 256 / 5) if math.isfinite(ll) and -0x80000000 <= ll * 256 / 5 < 0x80000000 else -0x80000000
        payloads.append(block(7, 0x03fe if ll > 19.98 else integer))
    payloads.extend((block(1, min(io, 3)), block(2, min(temp, 1)),
                     block(5, (up & 15) | (down & 15) << 4)))
    for payload in payloads:
        records.extend([["gate", 4, 0, 0], ["page", 0x80, 0, row], *payload, ["gate", 4, 0, 2]])
    return records


def requested_words(requests):
    """Extract the operands issued by the original helpers, including refused writes."""
    words = {}
    for op, _address, command, value, _accepted in requests:
        if op == "word":
            words[{0x2b: "vmin", 0x24: "vmax"}[command]] = value
        elif op == "block" and value[0] == 1:
            field = {7: "loadline", 1: "iout", 2: "temp", 5: "dvid"}[value[1]]
            words[field] = int.from_bytes(value[2:4], "little")
    return words


def investigate(elf):
    if not __debug__:
        raise RuntimeError("Evidence comparisons require Python assertions")
    read = w890.elf_reader(elf)
    code = w890.instruction_fixture(read, SPANS)
    constructor = w890.instruction_fixture(read, mc.BIND)
    numbers = Numbers(elf)
    formatter = w890.qt_module.QtGeneralNumber(elf)
    nominal = json.loads(TRACE_FILE.read_bytes())["inputs"]["ec_trace"]
    cases = []
    states = {}
    def construct(mode):
        replies = {(0x80, 0): mode, (0x6c, 0): MODE_REPLIES[1], (0x6c, 1): MODE_REPLIES[2]}
        machine = mc.Init(constructor, read, replies)
        assert machine.run("bind_target")["outcome"] == "mc-target-bound"
        obj = machine.u64(machine.u64(machine.output + 0x48) + 8)
        data = bytes(machine.uc.mem_read(obj, 0x258))
        assert data[8] == 0x80 and data[0x209:0x20b] == bytes([1, 0xac])
        assert struct.unpack_from("<i", data, 0x1d4)[0] == (mode & 31) - 32
        assert [struct.unpack_from("<i", data, i)[0] for i in (0x238, 0x244)] == nominal["controller_exponents"]
        return data

    def check(label, row, *, edits=DEFAULT_EDITS, values=(500, 1200, 1.25), combos=DEFAULT_COMBOS,
              mode=MODE_REPLIES[0], refused=(), short=None, detail=False):
        if mode not in states:
            states[mode] = construct(mode)
        trace = copy.deepcopy(nominal)
        if short is not None:
            index, length = short
            block = [i for i, op in enumerate(trace["transactions"]) if op["op"] == "read-block"][index]
            trace["transactions"] = trace["transactions"][:block + 1]
            trace["transactions"][-1]["bytes"] = trace["transactions"][-1]["bytes"][:length]
        m = Button(code, read, formatter, numbers, states[mode], row, edits, combos, trace, refused)
        outcome = m.run("button" + str(row), instruction_limit=100000)["outcome"]
        expected = expected_requests(row, values, combos, (mode & 31) - 32)
        assert [entry[:4] for entry in m.requests] == expected, (label, m.requests, expected)
        assert m.writer_order == [name for name, value in zip(FIELDS, (*values, 1, 1, 1), strict=True)
                                  if value is not None]
        converted = iter(m.converted)
        for i, expected_value in enumerate(values):
            if expected_value is None:
                continue
            kind, bits = next(converted)
            if i < 2:
                assert (kind, bits) == ("uint32", expected_value)
            else:
                assert kind == "double"
                actual = struct.unpack("<d", struct.pack("<Q", bits))[0]
                if math.isnan(expected_value):
                    assert math.isnan(actual)
                else:
                    assert struct.pack("<d", actual) == struct.pack("<d", expected_value)
        assert next(converted, None) is None
        assert m.notice_after == len(m.requests) and not m.before_refresh
        assert m.count == len(trace["transactions"])
        assert m.fields and len(m.fields) + len(m.writes) + len(m.ehv_fields) == 28
        if short is None:
            assert outcome == "mc-refreshed" and len(m.mc_writes) == 14
            selectors = [v for rail, field, v in m.mc_writes if field.startswith("DVID")]
            assert selectors == [2, 2, 7, 12], selectors
            assert trace["transactions"][-1]["op"] == "write-ecram" and trace["transactions"][-1]["value"] == 2
        else:
            assert outcome == "vector-range-error" and not m.mc_writes
            assert m.range_error == {"missing_index": 3, "vector_size": short[1]}
            assert trace["transactions"][-1]["op"] == "read-block"
        selected = 1 - row
        effective = {}
        for i, (op, address, command, value) in enumerate(expected):
            if i in refused:
                continue
            if op == "page":
                selected = row
            elif op == "word":
                effective[(selected, op, command)] = value
            elif op == "block" and value[0] == 1:
                effective[(selected, op, value[1])] = value[2] + 256 * value[3]
        assert effective == m.device_state
        entry = {"case": label, "row": row, "outcome": outcome, "edits": list(edits),
                 "selected_indices": list(combos[row]),
                 "base_exponent": struct.unpack_from("<i", states[mode], 0x1d4)[0],
                 "written_words": requested_words(m.requests), "apply_transfers": len(expected),
                 "refresh_transfers": m.count, "mc_refresh_setters": len(m.mc_writes)}
        if refused:
            entry["device_refused_zero_based_apply_transfers"] = list(refused)
        if short is not None:
            entry["short_refresh_block_and_length"] = list(short)
        if label.startswith(f"row{row}-qt-double-"):
            entry["loadline_input"] = edits[2]
            entry["qt_return_binary64_bits"] = f"0x{m.converted[-1][1]:016x}"
            entry["original_cd07_payload"] = next(e[3] for e in m.requests if e[0] == "block" and e[3][:2] == [1, 7])
        if detail:
            entry.update(combo_indices=[list(group) for group in combos], writes=m.requests,
                         effective_device_state=[[page, kind, command, v]
                                                 for (page, kind, command), v in sorted(effective.items())],
                         notice=m.notice, notice_after_write_transfers=m.notice_after,
                         readback=m.mc_writes, range_error=m.range_error)
        cases.append(entry)

    for row in range(2):
        for mask in range(8):
            edits = tuple(v if mask & (1 << j) else "" for j, v in enumerate(DEFAULT_EDITS))
            values = tuple(v if mask & (1 << j) else None for j, v in enumerate((500, 1200, 1.25)))
            check(f"row{row}-edit-mask-{mask}", row, edits=edits, values=values, detail=mask == 7)
        for text, expected in ((("bad", "-1", "bad"), (0, 0, 0)),
                               (("4294967295", "4294967296", "-0.125"), (0xffffffff, 0, -.125)),
                               (("2147483648", "2147483647", "19.98"), (0x80000000, 0x7fffffff, 19.98)),
                               (("1", "999", "20"), (1, 999, 20))):
            check(f"row{row}-input-{text[0]}", row, edits=text, values=expected, detail=True)
        numeric = (("nan", math.nan), ("NaN", math.nan), ("NAN", math.nan), ("+nan", 0), ("-nan", 0),
                   ("NaN(1)", 0), ("infinity", 0), ("INF", math.inf), ("-Infinity", 0),
                   ("-inf", -math.inf), ("+inf", math.inf), ("1e309", math.inf), ("-1e309", -math.inf),
                   ("-1e100", -1e100), ("19.979999999", 19.979999999), ("19.98000001", 19.98000001),
                   ("\u22121.25", -1.25), ("\uff11.\uff15", 0), (" 1.5\u00a0", 1.5), ("1e\u22121", 0.1),
                   (".5", .5), ("1.", 1), ("1e-999", 0), ("-0.0", -0.0), ("1,25", 0), ("0x1p2", 0))
        for index, (text, expected) in enumerate(numeric):
            check(f"row{row}-qt-double-{index}", row, edits=("", "", text), values=(None, None, expected))
        for index, selected in enumerate(((-1, -1, -1, -1), (1, 0, 15, 0), (0, 1, 0, 15),
                                          (3, 1, 4, 11), (7, 5, 0x21, 0x32))):
            variants = list(DEFAULT_COMBOS)
            variants[row] = selected
            check(f"row{row}-independent-indices-{index}", row, combos=variants, detail=index == 0)
        for mode in (0, 16, 31):
            check(f"row{row}-base-mode-{mode}", row, mode=mode)
        expected = expected_requests(row, (500, 1200, 1.25), DEFAULT_COMBOS, -9)
        for index in range(len(expected)):
            check(f"row{row}-single-refusal-{index}", row, refused=(index,), detail=index == 1)
        check(f"row{row}-every-transfer-refused", row, refused=tuple(range(len(expected))))
        for read_index in range(8):
            for size in range(4):
                check(f"row{row}-refresh-block-{read_index}-length-{size}", row, short=(read_index, size),
                      detail=(read_index, size) == (0, 3))
    conversion_spans = {name: (start, start + size) for name, (start, size) in qtint.FUNCTIONS.items()}
    conversion_spans["QString::toDouble"] = (0x14318f0, 0x143193b)
    spans = {name: {"rva": hex(start), "size": end - start,
                    "sha256": hashlib.sha256(read(start, end - start)).hexdigest()}
             for name, (start, end) in {**mc.BIND, **SPANS, **conversion_spans}.items()}
    cs = Cs(CS_ARCH_X86, CS_MODE_64)
    instructions = []
    for pc in (0xa4a607, 0x3b3dda, 0x3b3ddf, 0x3b41a2, 0x3b41ae, 0x3acd04, 0x3d4177,
               0x3adca8, 0x3adcc5, 0x3add02, 0x3addd3, 0x3ade25,
               0xa4bd23, 0xa4bd36, 0xa4bd4f, 0xa4c5c3, 0xa4c5d6, 0xa4c5ef,
               0x3c7017, 0x3c7025, 0x3c7049, 0x3c7059, 0x3c7083, 0x3c70b5,
               0x3c714a, 0x3c7196, 0x3c71c0, 0x3c71f2, 0x3c6b7e, 0x3c6c91,
               0x3c73ff, 0x3c740d, 0x3c7415, 0x3c7500,
               0xa4bdb7, 0xa4be05, 0xa4c657, 0xa4c6a5):
        ins = next(cs.disasm(read(pc, 15), pc, 1))
        instructions.append({"rva": hex(pc), "bytes": ins.bytes.hex(), "instruction": ins.mnemonic + " " + ins.op_str})
    return {"source_elf_sha256": w890.base.SOURCE_SHA, "address_basis": "ELF RVA, lowest PT_LOAD VA zero",
            "scope": "Original MC constructor, two button bodies, 12 writers, both virtual EC gate methods, "
                     "Qt numeric conversions and refresh through the final MC setter. Other three controller "
                     "replies, Qt object access and EC transfer boundaries are synthetic. A refused transfer "
                     "changes simulated device acceptance only. Refresh data at 0xac is independently supplied.",
            "source_trace": {"path": "analysis/fixtures/" + TRACE_FILE.name,
                             "sha256": hashlib.sha256(TRACE_FILE.read_bytes()).hexdigest()},
            "constructor": {"selector": "0x78f", "panel_member": "0x48", "base_address_at_0x08": "0x80",
                            "derived_address_at_0x20a": "0xac", "base_exponent_at": "0x1d4",
                            "refresh_exponents_at": ["0x238", "0x244"], "gate_vtable_slots": ["0xa0", "0x260"]},
            "fields": {"wr_vmin_vmax": "base binary32 exponent on both pages; word 0x2b/0x24",
                       "cd_ids": {"loadline": 7, "iout": 1, "temp": 2, "slew": 5},
                       "slew": "Each button reads its own distinct up and down controls. Low nibble up, high down.",
                       "post_apply": "Write / Applied! precedes full refresh. A short MC block leaves the message "
                                     "issued; no MC setter or final refresh EC restart runs."},
            "legacy_quirk": list(QUIRKS),
            "r6": "Trace the remaining four VRM buttons for base/derived target and exponent aliasing; "
                  "characterize the reported device state when the first earlier controller aborts refresh.",
            "spans": spans, "instructions": instructions, "case_count": len(cases),
            "constructor_replays": len(states), "cases": cases}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", type=Path)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    args = parser.parse_args()
    report = investigate(args.elf)
    if args.check and report != json.loads(args.check.read_bytes()):
        raise SystemExit("Submitted W890 MC apply evidence differs from this replay")
    if args.output:
        args.output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8", newline="\n")
    print(f"{report['case_count']} W890 MC button/refresh executions, {report['constructor_replays']} constructors")


if __name__ == "__main__":
    main()

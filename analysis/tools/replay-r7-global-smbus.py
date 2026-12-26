#!/usr/bin/env python3
"""Replay three named EC-backed SMBus telemetry reads from both original applications."""

import argparse
from collections import Counter
from dataclasses import dataclass
import hashlib
from itertools import groupby
import json
from pathlib import Path
import runpy
import struct
from zipfile import ZipFile

from capstone import Cs, CS_ARCH_X86, CS_MODE_64
from capstone.x86_const import X86_OP_MEM, X86_REG_RIP
from unicorn import UC_HOOK_CODE, x86_const


TOOLS = Path(__file__).resolve().parent
ROOT = TOOLS.parents[1]
EVIDENCE = runpy.run_path(str(TOOLS / "check-r4-evidence.py"))
MACHINE = runpy.run_path(str(TOOLS / "replay-board-w790.py"))
OCP = runpy.run_path(str(TOOLS / "replay-r5-w790-a.py"))
VOLT = runpy.run_path(str(TOOLS / "replay-r7-w890-a.py"))
PCH = runpy.run_path(str(TOOLS / "replay-r7-w890-b.py"))
require = EVIDENCE["require"]
STACK, RESULT, STORAGE, STOP = (MACHINE[k] for k in ("STACK", "PANEL", "UI", "STOP"))


@dataclass(frozen=True)
class Channel:
    name: str
    panel: str
    widget: str
    device: int
    command: int
    width: int
    sample: bytes


CHANNELS = {
    "byte": Channel("PCH_V105", "w890_mb", "label_14", 0x22, 0x01, 1, bytes.fromhex("82")),
    "word": Channel("VCore OCP", "w790_mb", "label_26", 0xbe, 0x46, 2, bytes.fromhex("23 a1")),
    "block": Channel("FIVRA_1.8V_In", "w890_mb", "label_9", 0xa4, 0xcd, 4,
                     bytes.fromhex("91 f1 55 84")),
}
ELF_SYMBOLS = {"byte": "_Z13Rd_ECSMB_Bytehh", "word": "_Z13Rd_ECSMB_Wordhh",
               "block": "_Z14Rd_ECSMB_Blockhhh", "combine": "_ZN5comby9get_16bitEhh"}
SPANS = {
    "elf": {"byte": (0x3a4180, 0xcf), "word": (0x3a4250, 0xfe), "block": (0x3a55f0, 0x177),
            "combine": (0x4b15c0, 0x10)},
    "windows": {"byte": (0x28db10, 0xeb), "word": (0x28df20, 0x123), "block": (0x28d7c0, 0x165),
                "combine": (0x4dd480, 0xc)},
}
BOUNDARIES = {
    "elf": {"setup": 0x4b2950, "read": 0x4b2920, "delay": 0x14c0a0, "grow_vector": 0x28cdd0},
    "windows": {"setup": 0x4d85a0, "read": 0x4d3ef0, "delay": 0x506d20, "grow_vector": 0x6b360},
}
# Normal named caller sites, reader branches, data assembly and widget publication.
ANCHORS = {
    "elf": (0xa3e0b4, 0xa3e6a9, 0xa2c4b0, 0x3b75f8, 0x3b760d, 0xa3e192, 0x3cc1db, 0x3cc25e,
            0x3cc27a, 0xa3e2ac, 0x3a4211, 0x3a4215, 0x3a41f0, 0x3a422a, 0x3a42e1, 0x3a42e5,
            0x3a42c0, 0x3a42fa, 0x3a430b, 0x3a4329, 0x3a56a1, 0x3a56a5, 0x3a5680, 0x3a56d4,
            0x3a570c, 0x3a56fb, 0x3a5727, 0x3a5748),
    "windows": (0xd6669f, 0xd66b59, 0xd5ba99, 0x4393a8, 0x4393c3, 0xd5bcc3, 0xd6677d,
                0x43ccf7, 0x43cdbe, 0x43cdc6, 0x43cdcd, 0xd66871, 0x28dbac, 0x28db65, 0x28dbb0, 0x28dbdc,
                0x28dfba, 0x28df77, 0x28dfc0, 0x28dfea, 0x28dff8, 0x28e01d, 0x28d879, 0x28d827,
                0x28d880, 0x28d8a7, 0x28d8c3, 0x28d8d7, 0x28d8f8, 0x28d8ff, 0x28d904),
}
NAMED_CALLS = {"elf": (0xa3e0b4, 0x3b75f8, 0x3cc1db), "windows": (0xd6669f, 0x4393a8, 0x43ccf7)}


def sha(data):
    return hashlib.sha256(data).hexdigest()


def digest_json(value):
    return sha(json.dumps(value, sort_keys=True, separators=(",", ":")).encode())


def check_identities(image):
    spans = SPANS[image.name]
    data = image.data
    identities = {}
    if image.name == "elf":
        table_start, = struct.unpack_from("<Q", data, 40)
        stride, count = struct.unpack_from("<HH", data, 58)
        sections = [struct.unpack_from("<IIQQQQIIQQ", data, table_start + n * stride) for n in range(count)]
        table, = [s for s in sections if s[1] == 2]
        strings = sections[table[6]][4]
        wanted = {(rva, n): kind for kind, (rva, n) in spans.items()}
        for pos in range(table[4], table[4] + table[5], table[9]):
            name, info, _, _, address, n = struct.unpack_from("<IBBHQQ", data, pos)
            if info & 15 == 2 and (address, n) in wanted:
                first = strings + name
                label = data[first:data.index(b"\0", first)].decode("ascii")
                kind = wanted[address, n]
                require(label == ELF_SYMBOLS[kind], "ELF symbol identity")
                identities[kind] = {"symbol": label, "symbol_table_file_offset": hex(pos)}
        require(set(identities) == set(spans), "ELF symbol and size for all four functions")
    else:
        nt, = struct.unpack_from("<I", data, 60)
        exception_rva, extent = struct.unpack_from("<II", data, nt + 24 + 112 + 3 * 8)
        directory = image.read(exception_rva, extent)
        ranges = {(a, b - a) for a, b, _ in struct.iter_unpack("<III", directory)}
        for key in CHANNELS:
            require(spans[key] in ranges, f"PE exception directory for {key}")
            identities[key] = {"source": "PE exception directory"}
        identities["combine"] = {"source": "direct relative call in word reader"}
    for key, pc in zip(CHANNELS, NAMED_CALLS[image.name], strict=True):
        op = image.read(pc, 5)
        require(op[0] == 0xe8 and pc + 5 + struct.unpack_from("<i", op, 1)[0] == spans[key][0],
                f"{image.name} caller to fixed {key} helper")
    decoder = Cs(CS_ARCH_X86, CS_MODE_64)
    instructions = []
    for pc in sorted(ANCHORS[image.name]):
        op, = decoder.disasm(image.read(pc, 15), pc, count=1)
        instructions.append({"rva": hex(pc), "bytes": op.bytes.hex(), "asm": f"{op.mnemonic} {op.op_str}".rstrip()})
    functions = {key: {"rva": hex(pc), "size": n, "span_sha256": sha(image.read(pc, n)), **identities[key]}
                 for key, (pc, n) in spans.items()}
    return {"sha256": sha(data), "base": hex(image.base), "functions": functions, "instructions": instructions}


class NativeReads:
    """Only the fixed three telemetry readers execute. Every EC callback consumes a finite capture."""
    def __init__(self, image):
        self.image = image
        self.pe = image.name == "windows"
        self.machine = MACHINE["Replay"]()
        self.uc = self.machine.cpu
        self.instructions = Counter()
        self.visited = {kind: set() for kind in SPANS[image.name]}
        self.calls = Counter()
        for kind, (rva, n) in SPANS[image.name].items():
            address = image.base + rva
            self.machine.put(address, image.read(rva, n))
            self.uc.hook_add(UC_HOOK_CODE, self.instruction, kind, begin=address, end=address + n - 1)
        for name, rva in BOUNDARIES[image.name].items():
            self.machine.hook(image.base + rva, lambda _, pc, size, data, name=name: self.external(name))
        if self.pe:
            self.machine.put(image.base + 0x4520ab8, image.read(0x4520ab8, 8))
            self.machine.put(image.base + 0xe52030, b"\xc3")

    def instruction(self, uc, pc, size, kind):
        self.instructions[kind] += 1
        self.visited[kind].add(pc)

    def reg(self, name, value=None):
        target = getattr(x86_const, "UC_X86_REG_" + name)
        if value is None:
            return self.uc.reg_read(target)
        self.uc.reg_write(target, value)

    def stop(self, why):
        self.boundary = why
        self.uc.emu_stop()

    def external(self, name):
        if name == "delay":
            require(self.reg("ECX" if self.pe else "EDI") == 100, "poll delay argument")
            self.delays += 1
            return
        if name == "grow_vector":
            registers = ("RCX", "RDX", "R8") if self.pe else ("RDI", "RSI", "RDX")
            out, old_end, sample = (self.reg(r) for r in registers)
            require(self.kind == "block" and out == RESULT and old_end == 0 and
                    bytes(self.uc.mem_read(out, 24)) == bytes(24), "initial vector growth")
            self.uc.mem_write(STORAGE, bytes(self.uc.mem_read(sample, 1)))
            self.uc.mem_write(out, struct.pack("<3Q", STORAGE, STORAGE + 1, STORAGE + 4))
            return
        register = self.reg("DL" if self.pe else "SIL")
        if not self.pe:
            require(self.reg("DL") == 0, "captured EC bank")
        if name == "setup":
            value = self.reg("R8B" if self.pe else "CL")
            require(register in self.allowed and value == self.allowed[register], "fixed named read setup")
            self.written.append(register)
            return
        require(name == "read", "unexpected callback")
        if register == 1:
            if self.polls == len(self.status):
                self.stop("capture-ended-at-status")
                return
            value = self.status[self.polls]
            self.polls += 1
        else:
            require(register == 4 + self.taken and self.taken < self.channel.width, "ordered data read")
            if self.taken == len(self.data):
                self.stop("capture-ended-at-data")
                return
            value = self.data[self.taken]
            self.taken += 1
        self.reg("EAX", value)

    def run(self, kind, status, data):
        self.kind, self.channel = kind, CHANNELS[kind]
        self.status, self.data = status, data
        require(len(data) <= self.channel.width and len(status) <= 103, "bounded capture")
        self.calls[kind] += 1
        self.written = []
        self.delays = self.polls = self.taken = 0
        self.boundary = "returned"
        self.allowed = {2: self.channel.device, 3: self.channel.command, 0: {"byte": 7, "word": 9, "block": 11}[kind]}
        setup_order = [2, 3, 0]
        if kind == "block":
            self.allowed[0x24] = 4
            setup_order = [2, 3, 0x24, 0]
        if self.pe:
            self.allowed[0xff] = 0
        args = [self.channel.device, self.channel.command]
        if kind == "block":
            args = [RESULT, *args, 4]
        registers = ("RCX", "RDX", "R8", "R9") if self.pe else ("RDI", "RSI", "RDX", "RCX")
        for name, arg in zip(registers, args):
            self.reg(name, arg)
        self.uc.mem_write(RESULT, b"\xa5" * 24)
        self.uc.mem_write(STORAGE, b"\xcc" * 4)
        self.reg("RSP", STACK + 0xfc8)
        self.uc.mem_write(STACK + 0xfc8, struct.pack("<Q", STOP))
        entry = self.image.base + SPANS[self.image.name][kind][0]
        self.uc.emu_start(entry, STOP, count=10000)
        attempts = self.written.count(0)
        expected_setup = ([0xff] if self.pe else []) + setup_order * attempts
        reached_data = self.boundary != "capture-ended-at-status"
        if reached_data and kind == "block":
            expected_setup.append(0x24)
        require(self.written == expected_setup, "launch and repeated length order")
        result = None
        if self.boundary == "returned":
            require(self.reg("RIP") == STOP, "native helper did not return within instruction budget")
            if kind == "block":
                require(self.reg("RAX") == RESULT and struct.unpack("<3Q", self.uc.mem_read(RESULT, 24)) ==
                        (STORAGE, STORAGE + 4, STORAGE + 4), "four-byte vector return")
                result = bytes(self.uc.mem_read(STORAGE, 4)).hex()
            else:
                result = self.reg("AX" if kind == "word" else "AL")
        return {"boundary": self.boundary, "launches": attempts, "status_samples": self.polls, "delays": self.delays,
                "length_setups": self.written.count(0x24), "data_bytes": self.taken, "result": result}


def poll_oracle(status):
    """Independent one-based description of the expected fixed register capture."""
    used = waits = 0
    attempts = 1
    while True:
        for sample in range(1, 53):
            if used == len(status):
                return attempts, used, waits, "status-unobserved"
            ready = status[used] >= 128
            used += 1
            if ready:
                if sample == 51:
                    attempts += 1
                    break
                return attempts, used, waits, "ready"
            if sample == 52:
                return attempts, used, waits, "poll-limit"
            waits += 1


def cases(kind):
    channel = CHANNELS[kind]
    for n in range(256):
        status = [n] if n >= 128 else [n, 0x80 | (n ^ 0x21)]
        data = bytes((n + 71 * i) & 255 for i in range(channel.width))
        yield f"status-{n:02x}", status, data
    for name, status in (
        ("ready-at-50", [0] * 49 + [0xbf]),
        ("ready-at-51-reissued", [0] * 50 + [0xff, 0x81]),
        ("ready-at-52", [1] * 51 + [0xff]),
        ("poll-limit", [0x7f] * 52),
        ("reissued-then-poll-limit", [0] * 50 + [0xbf] + [7] * 52),
        ("missing-first-status", []),
        ("missing-status-after-reissue", [3] * 50 + [0xff]),
        ("missing-last-status", [0] * 51),
    ):
        yield name, status, channel.sample
    for n in range(channel.width):
        yield f"data-prefix-{n}", [0x9f], channel.sample[:n]
    for name, value in (("zeros", bytes(channel.width)), ("all-bits", b"\xff" * channel.width)):
        yield name, [0x80], value


def transport_matrix(native):
    summary = {}
    for kind, channel in CHANNELS.items():
        rows, examples = [], []
        boundaries = Counter()
        for name, status, data in cases(kind):
            attempts, polls, waits, observed = poll_oracle(status)
            row = native.run(kind, status, data)
            if observed == "status-unobserved":
                boundary, taken = "capture-ended-at-status", 0
            else:
                taken = len(data)
                boundary = "returned" if taken == channel.width else "capture-ended-at-data"
            result = None
            if boundary == "returned":
                result = data.hex() if kind == "block" else int.from_bytes(data, "little")
            require((row["launches"], row["status_samples"], row["delays"], row["data_bytes"],
                     row["boundary"], row["result"]) == (attempts, polls, waits, taken, boundary, result),
                    f"{native.image.name} {kind} {name}")
            row = {"case": name, "observed_poll_exit": observed, **row}
            rows.append([name, status, data.hex(), row])
            if not name.startswith("status-"):
                runs = [[value, len(list(samples))] for value, samples in groupby(status)]
                examples.append({"capture_status_runs_value_count": runs, "capture_data_hex": data.hex(), **row})
            boundaries[boundary] += 1
        summary[kind] = {"cases": len(rows), "status_domain_cases": 256, "outcomes": dict(sorted(boundaries.items())),
                         "all_rows_sha256": digest_json(rows), "named_examples": examples}
    return summary


def widgets(image):
    s = PCH["PE" if image.base else "ELF"]
    sites = {"byte": tuple(s[k][0] for k in ("ui", "object_stores", "object_names",
                                               "caption_loads", "caption_strings"))}
    if image.base:
        sites.update(word=(0xc8, 0xd5d75c, 0xd5d767, 0xd5c299, 0xd5c2ab),
                     block=(0x158, 0xd691cb, 0xd691d6, 0xd672d9, 0xd672eb))
    else:
        sites.update(word=(0xc8, 0xa2922a, 0xa29236, 0xa276f5, 0xa27704),
                     block=(0x118, 0xa3abac, 0xa3abb8, 0xa388ac, 0xa388bb))
    decoder = Cs(CS_ARCH_X86, CS_MODE_64)
    decoder.detail = True
    rows = {}
    for kind, (member, store, name_ref, load, caption_ref) in sites.items():
        channel = CHANNELS[kind]
        evidence = {}
        for pc, side, expected in ((store, 0, None), (name_ref, 1, channel.widget), (load, 1, None),
                                   (caption_ref, 1, channel.name)):
            op, = decoder.disasm(image.read(pc, 15), pc, count=1)
            operand = op.operands[side]
            require(operand.type == X86_OP_MEM, "Qt member or literal")
            if expected is None:
                require(op.mnemonic == "mov" and operand.mem.disp == member, "named Qt member offset")
            else:
                require(op.mnemonic == "lea" and operand.mem.base == X86_REG_RIP, "Qt literal reference")
                target = pc + op.size + operand.mem.disp
                require(image.read(target, len(expected) + 1) == expected.encode() + bytes(1), "Qt literal text")
            evidence[hex(pc)] = op.bytes.hex()
        rows[kind] = {"panel": channel.panel, "caption": channel.name, "object_name": channel.widget,
                      "ui_member": hex(member), "instructions": evidence}
    return rows


class AbsoluteImage:
    """The older board replay helpers address PE sections by VA."""
    def __init__(self, image):
        self.image = image
        self.data = image.data

    def read(self, address, size):
        return self.image.read(address - self.image.base, size)


class MockDecimal:
    format = staticmethod(str)


def byte_publications(image):
    """Track the byte inside its original parent, including a later stop before its own setter."""
    is_pe = image.name == "windows"
    board = PCH["BoardRefresh"](image, PCH["PE" if is_pe else "ELF"], MockDecimal())
    rows = []
    prior = ["prior"] * 5
    for name, status, cut in (("ready", [0xbf], None), ("poll-limit", [0x7f] * 52, None),
                              ("after-all-reads-before-selected-setter", [0x80], 15)):
        capture = PCH["sample"](name, [CHANNELS["byte"].sample[0], 0, 1, 2, 3])
        capture["statuses"][0] = status
        if cut is not None:
            capture["cut_before_setter"] = cut
        observed = board.run(capture, prior)
        require(observed["returned"][0] == 0x82 and observed["staged"][0] == 1030 and
                observed["display_in_read_order"][0] == ("prior" if cut is not None else "1030"), name)
        tx = observed["transactions"][0]
        require(tx["polls"] == status, "in-parent fixed byte status history")
        published = CHANNELS["byte"].widget in observed["rail_setters"]
        require(published == (cut is None), "PCH_V105 publication boundary")
        rows.append({"case": name, "observed_poll_exit": poll_oracle(status)[-1], "raw_return": tx["data"],
                     "staged": observed["staged"][0], "target_setter_seen": published,
                     "visible": observed["display_in_read_order"][0], "all_setters_seen": observed["qt_setters"],
                     "byte_helpers_entered": len(observed["transactions"]), "later_getters_returned": observed["getter_returns"]})
    return rows, sum(board.coverage["byte"].values()), sum(board.coverage["panel"].values())


def word_publications(image, native):
    """At the first W790 OCP word callback, supply a fresh run of its original word reader."""
    rows = []
    absolute = AbsoluteImage(image)
    for name, status, raw in (("ready", [0x9f], CHANNELS["word"].sample),
                              ("poll-limit", [0x7f] * 52, CHANNELS["word"].sample),
                              ("upper-nibble-only", [0x80], bytes.fromhex("00 f0"))):
        nested = []

        def vcore_word():
            observation = native.run("word", status, raw)
            require(observation["boundary"] == "returned", "named OCP word in complete refresh")
            nested.append(observation)
            return observation["result"]

        devices = OCP["Devices"]((), (), vcore_reader=vcore_word)
        if image.base:
            values = OCP["windows_panel"](absolute, None, {}, devices, False)
        else:
            values = OCP["ElfPanel"](absolute, None, {}, devices).results(False)
        require(len(nested) == 1 and values == [int.from_bytes(raw, "little") & 0xfff, 0x456, 0x789, 0xabc],
                "named OCP and neighboring labels")
        rows.append({"case": name, "observed_poll_exit": poll_oracle(status)[-1], "raw_return": nested[0]["result"],
                     "target_setter_seen": True, "visible": str(values[0]), "ocp_labels": values})
    return rows


class BlockTranscript(VOLT["Transcript"]):
    """Execute only the second voltage getter's fixed A4 page-one CD read at the verified ABI."""
    def __init__(self, native, status, data, late):
        super().__init__(VOLT["board_trace"](False, [1, 2, 3, 4, 5, 6]), late=late)
        self.native, self.status, self.data = native, status, data
        self.nested = None

    def exchange(self, stop, **request):
        if self.seen != 9:
            return super().exchange(stop, **request)
        require(request == {"op": "read-block", "address": 0xa4, "command": 0xcd, "length": 4},
                "first FIVRA_1.8V_In read ABI in its real parent")
        self.nested = self.native.run("block", self.status, self.data)
        if self.nested["boundary"] != "returned":
            self.stopped = self.nested["boundary"]
            stop()
            return None
        self.events[self.seen]["bytes"] = list(bytes.fromhex(self.nested["result"]))
        return super().exchange(stop, **request)


def block_publications(image, native):
    absolute = AbsoluteImage(image)
    if image.base:
        chunks = VOLT["reader_chunks"](absolute, {**VOLT["VOLTS_WIN"], **VOLT["GATE_WIN"], **VOLT["PROBE_WIN"]})
        objects = VOLT["R6"]["pe_controller_images"](absolute, 0xf7)
    else:
        make_fixture = VOLT["W"].instruction_fixture
        spans = {name: (pc, pc + n) for name, (pc, n) in VOLT["ELF_VOLT"].items()}
        chunks = make_fixture(image.read, spans)
        constructor = make_fixture(image.read, VOLT["A6"]["probe"]["SPANS"])
        objects = VOLT["construct_elf"](constructor, image.read, 0xe1)
    rows = []
    sample = CHANNELS["block"].sample
    for name, status, raw, late in (("ready", [0xe7], sample, False),
                                    ("poll-limit", [0x7f] * 52, sample, False),
                                    ("header-only-change", [0x80], bytes.fromhex("00 ff") + sample[2:], False),
                                    ("zero-upper-code", [0x80], bytes.fromhex("9a fe 00 f0"), False),
                                    ("full-return-before-last-ocp", [0xe7], sample, True),
                                    ("capture-ended-before-last-byte", [0xe7], sample[:3], False)):
        obs = BlockTranscript(native, status, raw, late)
        if image.base:
            owner = VOLT["Win"](chunks, VOLT["windows_ports"](VOLT["BOARD"]), objects, obs, VOLT["BOARD"], True)
            owner.board_probe(0xe1)
            owner.run()
        else:
            owner = VOLT["ELFBoard"](chunks, image.read, objects, True, obs)
            outcome = owner.run("motherboard", instruction_limit=40000)["outcome"]
            require(outcome == ("capture-ended" if obs.stopped else "returned"), "ELF refresh outcome")
        require(obs.nested is not None, "selected CD helper was called")
        completed = obs.nested["boundary"] == "returned"
        field = None
        if completed:
            code = int.from_bytes(raw[2:4], "little") & 0xfff
            field = (code + 49) * 10 if code else 0
            require(obs.returned[1] == field, "published reader conversion")
        else:
            require(obs.returned == [500], "first panel value staged before the target capture ended")
        offset = (VOLT["PE_UI"] if image.base else VOLT["ELF_UI"])[1]
        target = [text for member, text in obs.published if member == offset]
        require(target == ([str(field)] if completed and not late else []), "FIVRA_1.8V_In target setter")
        require(len(obs.published) == (19 if completed and not late else 0), "motherboard setter count")
        rows.append({"case": name, "observed_poll_exit": poll_oracle(status)[-1], "raw_return": obs.nested["result"],
                     "data_bytes": obs.nested["data_bytes"], "target_voltage_getter_return": field,
                     "target_setter_seen": bool(target), "text_passed_to_setter": target[0] if target else None,
                     "voltage_getters_returned": len(obs.returned), "all_setters_seen": len(obs.published),
                     "later_getters_returned": obs.late_calls, "boundary": obs.stopped or "returned"})
    return rows


def investigate(args):
    if args.elf:
        elf = args.elf.read_bytes()
    else:
        with ZipFile(args.linux_zip) as original:
            elf = original.read("octool-linux/octool")
    inputs = {"elf": elf, "windows": args.windows.read_bytes()}
    source, measurements = {}, {}
    matched_matrix = matched_publication = None
    for key, data in inputs.items():
        image = EVIDENCE["Source"](key, data)
        source[key] = check_identities(image)
        source[key]["named_widget_bindings"] = widgets(image)
        native = NativeReads(image)
        matrix = transport_matrix(native)
        matrix_instructions = dict(native.instructions)
        standalone_calls = native.calls.copy()
        byte_rows, panel_byte_steps, panel_steps = byte_publications(image)
        publication = {"byte": byte_rows, "word": word_publications(image, native),
                       "block": block_publications(image, native)}
        if matched_matrix is None:
            matched_matrix, matched_publication = matrix, publication
        else:
            require(matrix == matched_matrix and publication == matched_publication,
                    "ELF/PE return or publication difference")
        nested_calls = native.calls - standalone_calls
        require(standalone_calls == {k: r["cases"] for k, r in matrix.items()} and
                nested_calls == {"word": len(publication["word"]), "block": len(publication["block"])},
                "actual helper and matched case counts")
        measurements[key] = {"standalone_native_helpers": sum(standalone_calls.values()),
                             "native_panel_refreshes": sum(map(len, publication.values())),
                             "word_and_block_calls_nested_in_panel_cases": sum(nested_calls.values()),
                             "byte_calls_in_three_byte_panel_cases": sum(r["byte_helpers_entered"] for r in byte_rows),
                             "standalone_helper_instructions_by_body": matrix_instructions,
                             "standalone_and_nested_helper_instructions_by_body": dict(native.instructions),
                             "byte_case_panel_instructions": panel_steps, "byte_case_nested_byte_instructions": panel_byte_steps,
                             "distinct_original_helper_instruction_addresses": {k: len(v) for k, v in native.visited.items()},
                             "static_instruction_anchors": len(source[key]["instructions"]),
                             "static_function_ranges": len(source[key]["functions"])}
    return {
        "schema": "octool.r7.global-smbus.original.v1", "compared_baseline": "ef0846966ca380b03d87546c1da618b506dde429",
        "track": "shared SMBus and PMBus telemetry", "hardware_accessed": False, "source": source, "counts": measurements,
        "fixed_inputs": {k: {"device_byte": hex(c.device), "command": hex(c.command), "bytes_requested": c.width,
                             "capture_example_hex": c.sample.hex(), "panel": c.panel, "caption": c.name,
                             "object_name": c.widget} for k, c in CHANNELS.items()},
        "matched_transport_cases": matched_matrix, "matched_panel_cases": matched_publication,
        "findings": [
            "All three fixed readers test bit 7 of the status sample. Samples 1–50 can end polling immediately. "
            "A ready result on sample 51 starts a new attempt with a fresh counter. Sample 52 proceeds to the data "
            "path even with bit 7 clear. The report retains the poll outcome separately from the returned data.",
            "Each nonready sample before the limit requests delay 100. The PE selects bank zero once per reader "
            "entry. The ELF vendor calls receive bank zero at every EC register boundary. The mock records the "
            "arguments and performs no sleep.",
            "The scalar byte result comes from data register 4. The original comby getter assembles the word "
            "little-endian from registers 4 and 5. The block reader stages fixed length four both when launching "
            "and before collecting bytes 4 through 7. Its ABI returns the caller-owned vector descriptor.",
            "The W890 FIVRA_1.8V_In getter reads bytes 2 and 3 of the four-byte reply little-endian. On the "
            "selected GNR A4 page-one path it displays zero for a zero 12-bit code and ten times (code + 49) "
            "otherwise. A full transfer and a converted return precede the separate parent QLabel publication.",
            "W790 VCore OCP publishes the low twelve bits of its word. W890 PCH_V105 stages 1050 plus ten times "
            "the signed-magnitude byte. With identical data, complete and poll-limit paths produce the same "
            "three displayed values in the selected fixture. Visibility and hardware freshness are independent.",
        ],
        "methods": {
            "native": "Unicorn executes pinned ELF/PE reader and word-combiner machine code. Only three immutable "
                      "named inputs are accepted. EC register calls and a bounded four-byte vector allocation "
                      "are memory callbacks. The original performs the subsequent in-capacity vector stores.",
            "oracle": "For each named input, 128 high-bit-set one-sample and 128 high-bit-clear two-sample "
                      "histories vary all eight status bits. Boundary examples add explicit delayed, timeout and "
                      "missing capture positions. The independent one-based polling oracle verifies each run. "
                      "The matrix digest covers each ordered case name, full status history, captured data and result.",
            "publication": "W890 byte and W790 word cases re-enter the original motherboard refreshes. The word "
                           "and first W890 FIVRA block callbacks run the particular image's original fixed read "
                           "helper in a second isolated emulator and return its result to the actual caller. "
                           "Remaining getters use the corresponding board replay fixtures. Qt setters record their "
                           "receiver and text using memory-backed Qt boundaries.",
            "count_scope": "One standalone case is one original helper entry, including finite captures that stop. "
                           "Panel refreshes and their nested helper entries are reported separately. The per-body "
                           "instruction counters exclude external callback stubs. The byte-panel counters trace its "
                           "full parent and nested byte body. Other panel instruction totals are unmeasured.",
        },
        "baseline_and_delta": "R5/R6 W790 word and R6 W890 ELF block records establish individual return paths. "
                              "R7 W890 A supplied four-byte vectors at the Windows block ABI. This replay executes "
                              "the Windows block helper, matches its full matrix to the ELF and passes its actual "
                              "return back to the original Windows FIVRA getter and label while preserving ready status.",
        "risk_tier": "Offline fixed telemetry and UI inspection. No original application or driver runs natively.",
        "unresolved": ["Physical EC bank traffic, data freshness, timing units and device acceptance remain unmeasured.",
                       "A finite capture ending at a status or data read records an observation stop. Subsequent "
                       "native execution and exception behavior were unobserved.",
                       "The fixtures cover these three EC-backed named reads. Direct AMD host-controller SMBus "
                       "and other PMBus command families require their own original caller and completion evidence."],
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", type=Path)
    parser.add_argument("--linux-zip", type=Path, default=ROOT / "dist/octool-linux.zip")
    parser.add_argument("--windows", type=Path, default=ROOT.parent / "octool-windows/Tool.exe")
    output = parser.add_mutually_exclusive_group(required=True)
    output.add_argument("--output", type=Path)
    output.add_argument("--check", type=Path)
    args = parser.parse_args()
    require(__debug__, "run with Python assertions enabled for reused board harnesses")
    report = investigate(args)
    encoded = (json.dumps(report, indent=2, ensure_ascii=False) + "\n").encode()
    if args.output:
        args.output.write_bytes(encoded)
    if args.check:
        require(encoded == args.check.read_bytes().replace(b"\r\n", b"\n"), "report differs from archived LF bytes")
    count = sum(row["standalone_native_helpers"] for row in report["counts"].values())
    panels = sum(row["native_panel_refreshes"] for row in report["counts"].values())
    print(f"{count} original standalone reader invocations and {panels} original panel refreshes matched across ELF/PE.")


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Replay W790's vrm1528 refresh and Apply paths with separate memory-backed pages."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import struct

from unicorn import x86_const as x86


legacy = runpy.run_path(str(Path(__file__).with_name("replay-board-w790.py")))
Image, Replay, require, u64 = (legacy[k] for k in ("Image", "Replay", "require", "u64"))
ELF_SHA, PE_SHA = legacy["ELF_SHA"], legacy["PE_SHA"]
READERS = (0x3b84d0, 0x3b8570)
THRESHOLDS = (0xc999, 0xc972, 0xc932, 0xc8f5, 0xc8b7, 0xc87a, 0xc83c)
WORDS = (0xc99a, 0xc973, 0xc933, 0xc8f6, 0xc8b8, 0xc87b, 0xc83d, 0xc800)
PE_ENTRIES = {
    "refresh": 0x140d5b990, "apply": 0x140d5aed0, "faon_read": 0x1404382f0, "ehv_read": 0x140436bd0,
    "faon_write": 0x140443950, "ehv_write": 0x140446fb0, "faon_write_thunk": 0x1404486e0,
}
PE_SECTIONS = ((0x436000, 0x3000), (0x443000, 0x6000), (0xd5a000, 0x2000))
ELF_FUNCTIONS = {
    "meta": (0xa7c570, 0x5d), "refresh": (0xa2c390, 0x949), "apply": (0xa2da80, 0x81a),
    "rd_ll": (READERS[0], 0x98), "rd_ll2": (READERS[1], 0x9b),
    "hold_ec": (0x3b82b0, 0x45), "restore_ec": (0x3b8300, 0x48),
    "wr_ll_thunk": (0x3c4bd0, 9), "set_ll": (0x3c49a0, 0x22e), "wr_ll2": (0x3b8610, 0x66),
}
WRITE_BYTE, READ_WORD, WRITE_WORD = 0x3a4770, 0x3a4250, 0x3a4900
READ_BLOCK, WRITE_BLOCK = 0x3a55f0, 0x3a4e80
QEDIT_TEXT, QTO_UINT, QFROM_ASCII, QMESSAGE_INFO = 0xddc6d0, 0x14317a0, 0x142ec90, 0xe97a60
DATA = 0x60010000


def make_view(pe):
    """Preserve the Windows reader, writer and caller pages at their original VAs."""
    import pefile
    original = pefile.PE(data=pe.data, fast_load=True)
    base = original.OPTIONAL_HEADER.ImageBase
    require(base == 0x140000000 and original.OPTIONAL_HEADER.FileAlignment == 512,
            "unrecognized Tool.exe layout")
    coff = original.DOS_HEADER.e_lfanew + 4
    opt = coff + 20
    table = opt + original.FILE_HEADER.SizeOfOptionalHeader
    view = bytearray(0x400)
    view[:table] = pe.data[:table]
    struct.pack_into("<H", view, coff + 2, len(PE_SECTIONS))
    struct.pack_into("<III", view, opt + 4, sum(n for _, n in PE_SECTIONS), 0, 0)
    struct.pack_into("<II", view, opt + 16, PE_ENTRIES["refresh"] - base, PE_SECTIONS[0][0])
    struct.pack_into("<III", view, opt + 56, sum(PE_SECTIONS[-1]), len(view), 0)
    view[opt + 112:table] = bytes(table - opt - 112)
    for i, (rva, n) in enumerate(PE_SECTIONS):
        struct.pack_into("<8sIIIIIIHHI", view, table + 40 * i, f".s{i}".encode(), n, rva,
                         n, len(view), 0, 0, 0, 0, 0x60000020)
        view.extend(pe.read(base + rva, n))
    verified = pefile.PE(data=bytes(view), fast_load=True)
    for rva, n in PE_SECTIONS:
        require(verified.get_data(rva, n) == pe.read(base + rva, n), "PE view moved or changed source bytes")
    verified.close()
    original.close()
    return bytes(view)


class Panel:
    def __init__(self, image, qt, words, block=bytes(range(20)), persist=True):
        self.machine = Replay()
        self.cpu = self.machine.cpu
        self.image, self.qt = image, qt
        self.words, self.block, self.persist = list(words), bytes(block), persist
        self.events, self.widgets, self.strings, self.edits = [], {}, {}, {}
        self.page = 9  # a successful page selection is required for the first read
        self.fault = None
        self.machine.put(DATA, bytes(4096))
        for addr, size in (*ELF_FUNCTIONS.values(), (0x1625f20, 14), (0x168d7c8, 20), (0x3b7e80, 0x13)):
            self.machine.put(addr, image.read(addr, size))
        obj = legacy["PANEL"] + 0x500
        self.cpu.reg_write(x86.UC_X86_REG_RSP, legacy["STACK"] + 0xfc8)
        self.cpu.reg_write(x86.UC_X86_REG_RDI, obj)
        self.cpu.emu_start(0x3b7e80, 0x3b7e93)
        require(bytes(self.cpu.mem_read(obj + 4, 2)) == b"\xbc\x33", "unrecognized controller constructor")
        self.cpu.mem_write(legacy["PANEL"] + 0x38, u64(obj))
        self.cpu.mem_write(legacy["PANEL"] + 0x48, u64(legacy["UI"]))
        for offset in range(0, 0x248, 8):
            self.cpu.mem_write(legacy["UI"] + offset, u64(legacy["WIDGETS"] + offset))
        # Distinct sentinels expose accidental aliases to the neighbouring 0xbe LL and OCP widgets.
        for i, addr in enumerate((legacy["EC_READ"], *legacy["VRM"])):
            if addr not in READERS:
                self.machine.put(addr, b"\xb8" + struct.pack("<I", 40 + i) + b"\xc3")
        for addr in (legacy["FD0"], legacy["FD1"]):
            self.machine.put(addr, bytes.fromhex("660fefc0c3"))
        for addr in (0xe96ab0, 0xd2d610, 0xe93cd0, 0x14a2a0):
            self.machine.put(addr, b"\xc3")
        for addr in (WRITE_BYTE, READ_WORD, WRITE_WORD, READ_BLOCK, WRITE_BLOCK, 0x4b2950):
            self.machine.hook(addr, self.bus)
        for addr in (QEDIT_TEXT, QTO_UINT, QFROM_ASCII, QMESSAGE_INFO,
                     legacy["QT_INT"], legacy["QT_DOUBLE"], legacy["LABEL_TEXT"], legacy["EDIT_TEXT"]):
            self.machine.hook(addr, self.qt_call)
        self.machine.hook(0x14a360, self.bounds)

    def string_data(self, text):
        if text not in self.strings:
            address = DATA + 0x100 + 0x20 * len(self.strings)
            require(address < DATA + 0x800, "simulated Qt string capacity exceeded")
            self.cpu.mem_write(address, struct.pack("<ii", -1, len(text)))
            self.strings[text] = address
        return self.strings[text]

    def qtext(self, string):
        data = struct.unpack("<Q", self.cpu.mem_read(string, 8))[0]
        return next(key for key, value in self.strings.items() if value == data)

    def qt_call(self, cpu, pc, *_):
        a, b = cpu.reg_read(x86.UC_X86_REG_RDI), cpu.reg_read(x86.UC_X86_REG_RSI)
        if pc == QEDIT_TEXT:
            text = self.edits.get(b - legacy["WIDGETS"], "")
            cpu.mem_write(a, u64(self.string_data(text)))
        elif pc == QTO_UINT:
            require(b == 0 and cpu.reg_read(x86.UC_X86_REG_EDX) == 10, "unexpected Qt input format")
            value = self.qt.convert(self.qtext(a))
            cpu.reg_write(x86.UC_X86_REG_EAX, value)
        elif pc == QFROM_ASCII:
            text = self.image.read(a, b).decode("ascii")
            cpu.reg_write(x86.UC_X86_REG_RAX, self.string_data(text))
        elif pc == QMESSAGE_INFO:
            title, message = self.qtext(b), self.qtext(cpu.reg_read(x86.UC_X86_REG_RDX))
            self.events.append(("information", title, message))
        elif pc in (legacy["QT_INT"], legacy["QT_DOUBLE"]):
            if pc == legacy["QT_INT"]:
                require(cpu.reg_read(x86.UC_X86_REG_EDX) == 10, "unexpected Qt decimal radix")
            text = str(b & 0xffffffff) if pc == legacy["QT_INT"] else "clock"
            cpu.mem_write(a, u64(self.string_data(text)))
        else:
            offset = a - legacy["WIDGETS"]
            self.widgets[offset] = self.qtext(b)

    def bus(self, cpu, pc, *_):
        arg1 = cpu.reg_read(x86.UC_X86_REG_RDI)
        arg2 = cpu.reg_read(x86.UC_X86_REG_RSI)
        arg3 = cpu.reg_read(x86.UC_X86_REG_RDX)
        arg4 = cpu.reg_read(x86.UC_X86_REG_RCX)
        if pc == 0x4b2950:
            require((arg2 & 255, arg3 & 255) == (0, 4), "unexpected EC RAM bank or offset")
            self.events.append(("ec", arg4 & 255))
        elif pc == READ_BLOCK:
            require((arg2 & 255, arg3 & 255, arg4 & 255) == (0xbc, 0xf2, 20), "wrong F2 request")
            storage = DATA + 0x900
            cpu.mem_write(storage, self.block)
            cpu.mem_write(arg1, struct.pack("<QQQ", storage, storage + len(self.block), storage + len(self.block)))
            cpu.reg_write(x86.UC_X86_REG_RAX, arg1)
            self.events.append(("read_f2", self.page, arg4 & 255, len(self.block)))
        else:
            require(arg1 & 255 == 0xbc, "received a different controller address")
            if pc == WRITE_BYTE:
                require(arg2 & 255 == 0, "unexpected page selector")
                self.page = arg3 & 255
                self.events.append(("select", self.page))
            elif pc == WRITE_BLOCK:
                require((arg2 & 255, arg4 & 255) == (0xf2, 20), "wrong F2 write command/count")
                start, stop = struct.unpack("<QQ", cpu.mem_read(arg3, 16))
                payload = bytes(cpu.mem_read(start, stop - start))
                self.events.append(("write_f2", self.page, arg4 & 255, payload.hex()))
                if self.persist:
                    self.block = payload
            else:
                require(arg2 & 255 == 0x28 and self.page in (0, 1), "unexpected word reference")
                if pc == READ_WORD:
                    word = self.words[self.page]
                    cpu.reg_write(x86.UC_X86_REG_EAX, word)
                    self.events.append(("read_word", self.page, word))
                else:
                    word = arg3 & 65535
                    self.events.append(("write_word", self.page, word))
                    if self.persist:
                        self.words[self.page] = word

    def bounds(self, cpu, _pc, *_):
        self.fault = (cpu.reg_read(x86.UC_X86_REG_RSI), cpu.reg_read(x86.UC_X86_REG_RDX))
        self.events.append(("range_error", *self.fault))
        cpu.emu_stop()

    def invoke(self, method):
        self.cpu.reg_write(x86.UC_X86_REG_RSP, legacy["STACK"] + 0xfc8)
        self.cpu.mem_write(legacy["STACK"] + 0xfc8, u64(legacy["STOP"]))
        self.cpu.reg_write(x86.UC_X86_REG_RDI, legacy["PANEL"])
        self.cpu.reg_write(x86.UC_X86_REG_ESI, 0)
        self.cpu.reg_write(x86.UC_X86_REG_EDX, method)
        self.cpu.emu_start(ELF_FUNCTIONS["meta"][0], legacy["STOP"], count=12000)
        require(self.fault or self.cpu.reg_read(x86.UC_X86_REG_RIP) == legacy["STOP"], "Qt action did not return")


def refresh_events(words):
    return [event for page, word in enumerate(words)
            for event in (("ec", 0), ("select", page), ("read_word", page, word), ("ec", 2))]


def reported_levels(panel):
    return [int(panel.widgets[k]) for k in (0x1b8, 0x1c0)]


def read_cases(image, qt):
    cases = []
    for words, expected in (((0xc99a, 0xc83c), (1, 8)), ((0xc83c, 0xc99a), (8, 1)),
                            ((0xc880, 0xc880), (6, 6)), ((0xffff, 0), (1, 8))):
        p = Panel(image, qt, words)
        p.invoke(0)
        levels = reported_levels(p)
        require(p.events == refresh_events(words) and tuple(levels) == expected, "refresh binding mismatch")
        require(all(int(p.widgets[k]) > 8 for k in (0xb8, 0xc0, 0xc8, 0xd0)), "0xbe widgets alias 0xbc")
        cases.append({"words_by_page": [hex(v) for v in words], "label_44_45": levels})
    return cases


def writes(image, qt):
    rows = []
    initial = (0xc880, 0xc99a)
    initial_block = bytes(range(20))
    patched = initial_block[:10] + bytes.fromhex("607060aa") + initial_block[14:]
    forms = [("empty", "", "", True), ("FAON_level_2", "2", "", True),
             ("EHV_level_8", "", "8", True), ("both_in_slot_order", "4", "7", True),
             ("discarded_F2_and_word", "2", "", False), ("discarded_EHV_word", "", "8", False),
             ("invalid_nonempty", "", "bad", True), ("uint_overflow", "", "4294967296", True),
             ("FAON_maximum_uint", "4294967295", "", True)]
    forms += [(f"FAON_level_{n}_table", str(n), "", True) for n in range(1, 9)]
    forms += [(f"EHV_level_{n}_table", "", str(n), True) for n in range(1, 9)]
    for name, faon, ehv, persist in forms:
        p = Panel(image, qt, initial, initial_block, persist=persist)
        p.edits = {0x188: faon, 0x190: ehv}
        p.invoke(2)
        required = []
        final = list(initial)
        for page, edit in enumerate((faon, ehv)):
            if not edit:
                continue
            level = qt.convert(edit)
            word = WORDS[level - 1] if 2 <= level <= 8 else WORDS[0]
            required += [("ec", 0), ("select", page)]
            if page == 0:
                required += [("read_f2", 0, 20, 20), ("write_f2", 0, 20, patched.hex())]
            required += [("select", 0), ("write_word", 0, word), ("ec", 2)]
            if persist:
                final[0] = word
        required += [("information", "Write", "Applied!"), *refresh_events(final)]
        expected_levels = [1 + sum(word <= t for t in THRESHOLDS) for word in final]
        require(p.events == required and reported_levels(p) == expected_levels, f"Apply mismatch: {name}")
        require(p.block == (patched if faon and persist else initial_block), f"unexpected F2 bytes: {name}")
        rows.append({"case": name, "lineEdit_20_21": [faon, ehv], "mock_persists_writes": persist,
                     "requested_word_pages_and_values": [[v[1], hex(v[2])] for v in required if v[0] == "write_word"],
                     "readback_words_by_page": [hex(v) for v in final], "label_44_45": reported_levels(p)})
    return rows


def block_boundaries(image, qt):
    rows = []
    for size in (10, 11, 12, 13, 14, 19, 20, 21):
        p = Panel(image, qt, (0xc880, 0xc99a), bytes(range(size)))
        p.edits = {0x188: "4"}
        p.invoke(2)
        if size < 14:
            require(p.fault == (size, size) and p.events[-1] == ("range_error", size, size)
                    and all(event[0] not in ("write_f2", "write_word", "information", "read_word") for event in p.events),
                    "truncated block reached an unsupported completion path")
        else:
            f2 = next(event for event in p.events if event[0] == "write_f2")
            require(f2[2] == 20 and len(bytes.fromhex(f2[3])) == size and reported_levels(p) == [4, 1],
                    "unexpected F2 vector/count handling")
        rows.append({"injected_vector_length": size, "first_failing_index": p.fault[0] if p.fault else None,
                     "word_write_and_information": p.fault is None})
    return rows


def block_transport(image):
    """Observe count, actual data bytes and polling below the vector interface."""
    m = Replay()
    for addr, size in ((READ_BLOCK, 0x177), (WRITE_BLOCK, 0x1d1)):
        m.put(addr, image.read(addr, size))
    m.put(DATA, bytes(4096))
    registers, reads, delays = [], [], []
    ready = True

    def ram(cpu, pc, *_):
        reg = cpu.reg_read(x86.UC_X86_REG_SIL)
        require(cpu.reg_read(x86.UC_X86_REG_DL) == 0, "unexpected block transport EC bank")
        if pc == 0x4b2950:
            registers.append((reg, cpu.reg_read(x86.UC_X86_REG_CL)))
        else:
            reads.append(reg)
            value = (0x80 if ready else 0) if reg == 1 else reg + 40
            cpu.reg_write(x86.UC_X86_REG_EAX, value)

    def first_allocation(cpu, *_):
        addr = cpu.reg_read(x86.UC_X86_REG_RDI)
        pointer = cpu.reg_read(x86.UC_X86_REG_RDX)
        cpu.mem_write(DATA + 0x100, bytes(cpu.mem_read(pointer, 1)))
        cpu.mem_write(addr, struct.pack("<QQQ", DATA + 0x100, DATA + 0x101, DATA + 0x140))

    m.hook(0x4b2950, ram)
    m.hook(0x4b2920, ram)
    m.hook(0x28cdd0, first_allocation)
    m.hook(0x14c0a0, lambda cpu, *_: delays.append(cpu.reg_read(x86.UC_X86_REG_EDI)))
    rows = []
    for ready in (True, False):
        registers.clear()
        reads.clear()
        delays.clear()
        for reg, value in ((x86.UC_X86_REG_RDI, DATA), (x86.UC_X86_REG_RSI, 0xbc),
                           (x86.UC_X86_REG_RDX, 0xf2), (x86.UC_X86_REG_RCX, 20)):
            m.cpu.reg_write(reg, value)
        m.run(READ_BLOCK)
        start, stop = struct.unpack("<QQ", m.cpu.mem_read(DATA, 16))
        polls = 1 if ready else 52
        require(registers == [(2, 0xbc), (3, 0xf2), (0x24, 20), (0, 11), (0x24, 20)] and
                reads == [1] * polls + list(range(4, 24)) and len(delays) == polls - 1 and
                bytes(m.cpu.mem_read(start, stop - start)) == bytes(range(44, 64)),
                "F2 original data collection differs")
        rows.append({"direction": "read", "ready": ready, "status_polls": polls, "actual_vector_bytes": stop - start})
    ready = True
    for length in (14, 19, 20, 21):
        registers.clear()
        reads.clear()
        values = bytes(range(length))
        m.cpu.mem_write(DATA + 0x100, values)
        m.cpu.mem_write(DATA, struct.pack("<QQQ", DATA + 0x100, DATA + 0x100 + length, DATA + 0x140))
        for reg, value in ((x86.UC_X86_REG_RDI, 0xbc), (x86.UC_X86_REG_RSI, 0xf2),
                           (x86.UC_X86_REG_RDX, DATA), (x86.UC_X86_REG_RCX, 20)):
            m.cpu.reg_write(reg, value)
        m.run(WRITE_BLOCK)
        require(registers == [(2, 0xbc), (3, 0xf2), (0x24, 20), *enumerate(values, 4), (0, 10)] and
                reads == [1], "F2 vector length differed from the bytes issued")
        rows.append({"direction": "write", "injected_vector_bytes": length, "declared_ec_count": 20,
                     "actual_data_bytes_issued": length})
    return rows


def captions(image):
    m = Replay()
    m.put(0xa27220, image.read(0xa27220, 0x1165))
    for offset in range(0, 0x248, 8):
        m.cpu.mem_write(legacy["UI"] + offset, u64(legacy["WIDGETS"] + offset))
    variables, assigned = {}, {}

    def translate(cpu, _pc, *_):
        destination = cpu.reg_read(x86.UC_X86_REG_RDI)
        text = image.read(cpu.reg_read(x86.UC_X86_REG_RDX), 192).split(b"\0")[0].decode("utf-8")
        variables[destination] = text
        cpu.mem_write(destination, u64(legacy["QDATA"]))

    def set_text(cpu, _pc, *_):
        offset = cpu.reg_read(x86.UC_X86_REG_RDI) - legacy["WIDGETS"]
        assigned[offset] = variables[cpu.reg_read(x86.UC_X86_REG_RSI)]

    m.hook(0x150f900, translate)
    for pc in (0xdbb0c0, 0xdd6610):
        m.hook(pc, set_text)
    m.put(0xd33800, b"\xc3")
    m.cpu.reg_write(x86.UC_X86_REG_RDI, legacy["UI"])
    m.cpu.reg_write(x86.UC_X86_REG_RSI, legacy["PANEL"])
    m.run(0xa27220)
    named = ((0x108, "Apply"), (0x1b8, "FAON LL"), (0x1c0, "EHV LL"),
             (0xb8, "VCore LL"), (0xc0, "FIVRA LL"), (0xc8, "VCore OCP"), (0xd0, "FIVRA OCP"))
    for offset, text in named:
        require(assigned.get(offset) == text, "retranslateUi disagrees with the paired control")
    for pc, text in ((0xa2a2c2, "label_44"), (0xa2a34d, "label_45"), (0xa29f89, "lineEdit_20"),
                     (0xa2a012, "lineEdit_21"), (0xa29685, "pushButton_2")):
        op = image.read(pc, 7)
        require(op[:3] == bytes.fromhex("488d35"), "unexpected setupUi name instruction")
        address = pc + 7 + struct.unpack_from("<i", op, 3)[0]
        require(image.read(address, len(text) + 1) == text.encode() + b"\0", "Qt object name differs")
    return {hex(offset): text for offset, text in named}


def exhaustive(image, windows):
    ranges = ((0x14043834d, 0x1404383c3), (0x140436c2d, 0x140436ca3)) if windows else (
        (0x3b8504, 0x3b8555), (0x3b85a7, 0x3b85f8))
    result_reg = x86.UC_X86_REG_EBX if windows else x86.UC_X86_REG_R12D
    machine = Replay()
    rows = []
    for start, stop in ranges:
        code = image.read(start, stop - start)
        machine.put(start, code)
        outputs = bytearray()
        for word in range(65536):
            machine.cpu.reg_write(x86.UC_X86_REG_EAX, word)
            machine.cpu.reg_write(result_reg, 0xcc if windows else 1)
            machine.cpu.emu_start(start, stop, count=48)
            require(machine.cpu.reg_read(x86.UC_X86_REG_RIP) == stop, "unclassified raw word")
            result = machine.cpu.reg_read(result_reg)
            require(result == 1 + sum(word <= t for t in THRESHOLDS), "raw word displayed another level")
            outputs.append(result)
        rows.append({"start": hex(start), "end_exclusive": hex(stop),
                     "instruction_bytes_sha256": hashlib.sha256(code).hexdigest(),
                     "inputs": len(outputs), "output_sha256": hashlib.sha256(outputs).hexdigest()})
    return rows


def rea_summary(directory, view, pe):
    def data(name):
        source = json.loads((directory / (name + ".json")).read_text(encoding="utf-8"))
        require(not source.get("isError"), f"REA reported an error at {name}")
        return source["structuredContent"]

    view_sha = hashlib.sha256(view).hexdigest()
    require(data("bound")["result"]["sha256"] == view_sha and data("open")["result"]["sha256"] == view_sha,
            "REA examined a different PE view")
    procedures, paths = {}, {}
    for name, entry in PE_ENTRIES.items():
        evidence = data("instructions-" + name)
        normalized = evidence["normalized_result"]
        proc = normalized["procedure"]
        require(int(proc["address"], 16) == entry, "incorrect REA function")
        extent = proc["body"]["ranges"]
        raw = b"".join(pe.read(int(r["start"], 16), int(r["end"], 16) + 1 - int(r["start"], 16)) for r in extent)
        procedures[name] = {"address": hex(entry), "extent": extent, "sha256": hashlib.sha256(raw).hexdigest(),
                            "instructions": len(normalized["instructions"]), "evidence_id": evidence["evidence_id"]}
    for name in ("refresh-faon", "refresh-ehv", "apply-faon-thunk", "apply-ehv"):
        evidence = data("path-" + name)
        result = evidence["normalized_result"]
        require(result["goal_status"] == "reached", "REA did not reach the requested direct callee")
        paths[name] = {"path": result["traversal_path"], "evidence_id": evidence["evidence_id"]}
    thunk = data("instructions-faon_write_thunk")["normalized_result"]["instructions"]
    require(thunk[0] == "0x1404486e0: JMP 0x140443950", "FAON tail jump was not observed")
    return {"server": json.loads((directory / "initialize.json").read_text())["serverInfo"],
            "provider": data("apply-dossier")["provider"], "view_sha256": view_sha, "view_bytes": len(view),
            "pages": [{"rva": hex(rva), "bytes": size, "sha256": hashlib.sha256(pe.read(0x140000000 + rva, size)).hexdigest()}
                      for rva, size in PE_SECTIONS],
            "procedures": procedures, "trace_call_path": paths, "tail_jump": thunk[0],
            "apply_dossier_evidence": data("apply-dossier")["evidence_id"]}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", type=Path, required=True)
    parser.add_argument("--windows", type=Path)
    parser.add_argument("--rea-view", type=Path, help="write a temporary static PE with the original VAs")
    parser.add_argument("--rea-reports", type=Path)
    parser.add_argument("--check", type=Path, help="compare every replayed section with the recorded report")
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    if (args.rea_reports or args.rea_view) and not args.windows:
        parser.error("REA requires the original Windows sample")
    image = Image(args.elf, ELF_SHA)
    qt = runpy.run_path(str(Path(__file__).with_name("replay-tr5-qt-loadline-input.py")))["OriginalQt"](args.elf)
    require(struct.unpack("<7H", image.read(0x1625f20, 14)) == WORDS[1:], "original write table changed")
    functions = {name: {"address": hex(addr), "size": n, "sha256": hashlib.sha256(image.read(addr, n)).hexdigest()}
                 for name, (addr, n) in ELF_FUNCTIONS.items()}
    supporting = {"W790_menu_slot": (0x8f0120, 0x29f), "W790_panel_constructor": (0xa2cce0, 0x1a1),
                  "vrm1528_constructor": (0x3b7e80, 0x402), "setupUi": (0xa28390, 0x3ef9),
                  "retranslateUi": (0xa27220, 0x1165), "Qt_toUInt": (QTO_UINT, 0x6d),
                  "read_block": (READ_BLOCK, 0x177), "write_block": (WRITE_BLOCK, 0x1d1),
                  "metacall_jump_table": (0x168d7c8, 20), "word_lookup_table": (0x1625f20, 14)}
    report = {
        "source": "OCPak_1506/octool-linux/octool", "sha256": ELF_SHA,
        "entry": "MainWindow::on_actionW790_MB_triggered 0x8f0120 takes the W790 branch on non-AMD with GLOBAL_IS_GNR_SP clear. The W790 constructor 0xa2cce0 installs vrm1528 at panel+0x38, then calls refresh at 0xa2cdde.",
        "source_functions": functions, "retranslated_widgets": captions(image),
        "supporting_source_objects": {
            name: {"address": hex(addr), "size": n, "sha256": hashlib.sha256(image.read(addr, n)).hexdigest()}
            for name, (addr, n) in supporting.items()},
        "routes": [
            {"caption": "FAON LL", "display": "label_44", "ui_offset": "0x1b8", "read_call": "0xa2c496",
             "stack_offset": "0x20", "int_source": "0xa2c829", "setText": "0xa2c847",
             "page": 0, "input": "lineEdit_20", "input_offset": "0x188", "writer_call": "0xa2dd57"},
            {"caption": "EHV LL", "display": "label_45", "ui_offset": "0x1c0", "read_call": "0xa2c4a3",
             "stack_offset": "0x24", "int_source": "0xa2c873", "setText": "0xa2c891",
             "page": 1, "input": "lineEdit_21", "input_offset": "0x190", "writer_call": "0xa2dde4"},
        ],
        "read": "The constructor stores 0x33bc at 0x3b7e8f. Both readers use its low byte, bracket page select and word command 0x28 with EC RAM(bank 4, offset 0) values 0 and 2, then send a base-10 integer to QLabel.",
        "thresholds_strict_greater_descending": [hex(v) for v in THRESHOLDS],
        "exhaustive_elf": exhaustive(image, False), "refresh_cases": read_cases(image, qt),
        "apply": "Qt method 2 reaches on_pushButton_2_clicked. Each nonempty edit is converted by the original QString::toUInt(nullptr,10). FAON selects page 0 and modifies its 20-byte F2 block at offsets 10..13 to 60 70 60 aa. EHV selects page 1. Both writers then select page 0 and write 0x28. Information Write/Applied! precedes the page 0 and page 1 refresh, even with empty input or discarded simulated writes.",
        "word_table": [hex(v) for v in WORDS], "input_outside_2_to_8": hex(WORDS[0]),
        "apply_inputs": writes(image, qt), "injected_f2_vectors": block_boundaries(image, qt),
        "native_f2_transport": block_transport(image),
        "scope": "Original instructions are executed in Unicorn. The EC state and write persistence are simulated. The complete block reader constructs 20 bytes. Other vector lengths exercise only the injected helper boundary. These levels have no assigned physical unit.",
        "next": "FAON OCP and EHV OCP readers at 0x3b86c0 and 0x3b8710 use word 0x46 on pages 0 and 1. Their displayed values and complete Apply operation still require separate replay.",
    }
    if args.windows:
        pe = Image(args.windows, PE_SHA)
        report["windows"] = {"module": "Tool.exe", "sha256": PE_SHA, "exhaustive": exhaustive(pe, True)}
        outputs = [row["output_sha256"] for row in report["exhaustive_elf"] + report["windows"]["exhaustive"]]
        require(len(set(outputs)) == 1, "Windows and Linux page classifiers disagree")
        if args.rea_view or args.rea_reports:
            view = make_view(pe)
            if args.rea_view:
                args.rea_view.write_bytes(view)
            if args.rea_reports:
                report["rea"] = rea_summary(args.rea_reports, view, pe)
    if args.check:
        expected = json.loads(args.check.read_bytes())
        for optional in ("windows", "rea"):
            if optional not in report:
                expected.pop(optional, None)
        require(report == expected, "W790 replay differs from " + str(args.check))
    value = json.dumps(report, indent=2) + "\n"
    if args.output:
        args.output.write_text(value, encoding="utf-8", newline="\n")
    else:
        print(value, end="")


if __name__ == "__main__":
    main()

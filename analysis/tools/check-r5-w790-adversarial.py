#!/usr/bin/env python3
"""Run the eight-edit W790 slot against two separately paged simulated controllers."""
import argparse
from copy import deepcopy
import hashlib
import json
from pathlib import Path
import runpy
import struct
import subprocess
from tempfile import TemporaryDirectory


TOOLS = Path(__file__).resolve().parent
BE, BC = 0xbe, 0xbc
EDITS = (0x128, 0x130, 0x138, 0x140, 0x188, 0x190, 0x198, 0x1a0)
LABELS = (0xb8, 0xc0, 0xc8, 0xd0, 0x1b8, 0x1c0, 0x1c8, 0x1d0)
EDIT_NUMBERS = (12, 13, 14, 15, 20, 21, 22, 23)
LABEL_NUMBERS = (24, 25, 26, 27, 44, 45, 46, 47)
READ_LABELS = (24, 25, 44, 45, 26, 27, 46, 47)
READ_ORDER = ((BE, 0x28), (BE, 0x28), (BC, 0x28), (BC, 0x28),
              (BE, 0x46), (BE, 0x46), (BC, 0x46), (BC, 0x46))
PE_BASE = 0x140000000
ELF_METHODS = [(0x3b6da0, 0x13), (0x3b71d0, 0x45), (0x3b7220, 0x48),
               (0x3b73f0, 0x98), (0x3b7490, 0x98), (0x3c4400, 0x230),
               (0x3c4630, 9), (0x3c4640, 0x230), (0x1625db8, 30), (0x1626140, 8)]
PE_METHODS = [(0x443950, 0x200), (0x4444b0, 0x200), (0x4470e0, 0x200),
              (0x446fb0, 0x140), (0x4486e0, 0x20), (0x438410, 0x112),
              (0x436cf0, 0x112), (0x4382f0, 0x112), (0x436bd0, 0x112)]
PRIOR = [f"old-{value}" for value in LABEL_NUMBERS]


def canonical(value):
    return json.dumps(value, separators=(",", ":"), ensure_ascii=True, sort_keys=True).encode()


def require(condition, message):
    if not condition:
        raise AssertionError(message)


class EndCapture(Exception):
    """Stop at an observed original bounds call or when a simulated reply is missing."""


def device(address):
    return {
        "address": address, "initial_page": 1,
        "loadline_words": [0xc86b, 0xc850] if address == BE else [0xc99a, 0xc83c],
        "ocp_words": [0x1234, 0xf456] if address == BE else [0xc789, 0xdabc],
        "f2_by_page": [[(address + page * 61 + i) & 255 for i in range(20)] for page in (0, 1)],
        "select_accepts": [True] * 10, "write_accepts": [True] * (6 if address == BE else 5),
    }


def normal():
    return {"edits": ["4", "6", "127", "490", "7", "2", "701", "802"],
            "be": device(BE), "bc": device(BC), "refresh_words_returned": 8}


class Bus:
    def __init__(self, input_case, windows, image):
        self.case = input_case
        self.windows = windows
        self.image = image
        self.device = {BE: deepcopy(input_case["be"]), BC: deepcopy(input_case["bc"])}
        self.pages = {addr: dev["initial_page"] for addr, dev in self.device.items()}
        self.texts = dict(zip(EDITS, input_case["edits"]))
        self.display = dict(zip(LABELS, PRIOR))
        self.edit = 0
        self.select_counts = [0] * 8
        self.read_count = 0
        self.port_observation = None
        self.last_bc_word = None
        self.trace = []
        self.notice = False
        self.status = "returned"

    def stop(self, status, event):
        self.status = status
        self.trace.append(event)
        raise EndCapture()

    def editing(self, offset):
        self.edit = EDITS.index(offset)
        return self.texts[offset]

    def message(self, title, body):
        require((title, body) == ("Write", "Applied!") and not self.notice, "unexpected modal")
        self.notice = True
        self.trace.append(["notice"])

    def publish(self, offset, text):
        if offset in LABELS:
            require(self.read_count == 8 and self.notice, "published an eight-rail label before completing reads")
            self.display[offset] = text
            self.trace.append(["label", LABEL_NUMBERS[LABELS.index(offset)], text])

    def select(self, address, command, page):
        require(address in self.device and command == 0 and page in (0, 1), "unexpected selector")
        if self.notice:
            addr, _ = READ_ORDER[self.read_count]
            require(addr == address, "unexpected interleaved controller")
            slot = 6 + sum(s[0] == address for s in READ_ORDER[:self.read_count])
        else:
            require(address == (BE if self.edit < 4 else BC), "wrong controller for current edit")
            ix = self.edit % 4
            slot = (0, 2, 4, 5)[ix] + self.select_counts[self.edit]
            self.select_counts[self.edit] += 1
        ok = self.device[address]["select_accepts"][slot]
        if ok:
            self.pages[address] = page
        self.trace.append(["select", address, slot, page, ok, self.pages[address]])

    def read_block(self, address, cmd, count):
        require(cmd == 0xf2 and count == 20, "unexpected block read")
        page = self.pages[address]
        block = self.device[address]["f2_by_page"][page]
        self.trace.append(["read_f2", address, page, len(block)])
        return bytes(block)

    def bounds(self, index, length):
        kind, address, page, observed = self.trace[-1]
        require(kind == "read_f2" and observed == length and index == max(10, length), "original F2 bounds operands")
        self.stop("range", ["range", address, page, index, length])

    def write(self, address, command, value):
        idx = self.edit % 4
        if address == BE:
            slot = (0, 2, 4, 5)[idx] + int(idx < 2 and command != 0xf2)
        else:
            slot = (0, 2, 3, 4)[idx] + int(idx == 0 and command != 0xf2)
        accept = self.device[address]["write_accepts"][slot]
        page = self.pages[address]
        name = {0xf2: "f2_by_page", 0x28: "loadline_words", 0x46: "ocp_words"}[command]
        self.trace.append(["write", address, command, page, accept, value])
        if accept:
            self.device[address][name][page] = value

    def read_word(self, address, command):
        ix = self.read_count
        require(self.notice and (address, command) == READ_ORDER[ix], "refresh word order changed")
        page = self.pages[address]
        word = self.device[address]["loadline_words" if command == 0x28 else "ocp_words"][page]
        if ix == self.case["refresh_words_returned"]:
            if ix == 7:
                # Run the last 0xbc helper until its high-byte port read has no observation.
                # At the public word boundary this has exactly the same eight retained labels.
                port = A["word_at_ports"](self.image, self.windows, [0x80], None, 0,
                                          address=address, backing_word=word)
                require(address == BC and command == 0x46 and port["word"] is None and
                        port["payload_banks_and_registers"] == [[0, 4], [0, 5]], "last 0xbc EC word prefix")
                self.last_bc_word = {"address": address, "page": page, "command": command,
                                     "low_byte_supplied": word & 255, "missing_high_bank": 0, "native_ec": port}
            self.stop("waiting", ["waiting", ix, address, command, page])
        if ix == 4 and "read_ports" in self.case["be"]:
            require(address == BE and page == 0 and word == 0x1234, "wrong port observation backing bytes")
            obs = self.case["be"]["read_ports"][0]
            require(obs["alternate_bank"] == 7 and obs["alternate_word"] == 0xab78, "wrong alternate bank bytes")
            self.port_observation = A["word_at_ports"](self.image, self.windows, obs["status_reads"],
                                                       obs["switch_after"], obs.get("missing_high_bank"))
            word = self.port_observation["word"]
            if word is None:
                self.stop("waiting", ["waiting", ix, address, command, page])
        self.read_count += 1
        self.trace.append(["read", ix, address, command, page, word])
        return word

    def result(self):
        states = [[a, self.pages[a], self.device[a]["loadline_words"], self.device[a]["ocp_words"],
                   self.device[a]["f2_by_page"]] for a in (BE, BC)]
        result = {"status": self.status, "notice": self.notice, "labels": [self.display[k] for k in LABELS],
                  "devices": states, "trace": self.trace}
        if self.port_observation is not None:
            result["be_word_port_trace"] = self.port_observation
        return result


def block_read(cpu, target, block):
    storage = ll["DATA"] + 0x900
    if block:
        cpu.mem_write(storage, block)
    end = storage + len(block)
    cpu.mem_write(target, struct.pack("<QQQ", storage, end, end))
    cpu.reg_write(x86.UC_X86_REG_RAX, target)


def block_write(cpu, address):
    begin, end = struct.unpack("<QQ", cpu.mem_read(address, 16))
    return list(cpu.mem_read(begin, end - begin))


class ElfBusHooks:
    """Extend the original ELF panel harness with the two physical device addresses."""

    def __init__(self, image, qt, state):
        super().__init__(image, qt)
        self.state = state
        leaves = (A["ELF_SPANS"]["vrm152c::" + name] for name in ("rd_ocp1", "rd_ocp2", "wr_ocp1", "wr_ocp2"))
        for address, length in [*ELF_METHODS, *leaves]:
            self.machine.put(address, image.read(address, length))
        obj = base["PANEL"] + 0x600
        self.cpu.mem_write(base["PANEL"] + 0x30, u64(obj))
        self.cpu.reg_write(x86.UC_X86_REG_RDI, obj)
        self.machine.run(0x3b6da0, 0x3b6db3)
        require(self.cpu.mem_read(obj + 4, 1) == bytes([BE]), "wrong VCore controller")
        self.edits = state.texts

    def bus(self, cpu, pc, *_):
        a, b, c, d = (cpu.reg_read(r) for r in (x86.UC_X86_REG_RDI, x86.UC_X86_REG_RSI,
                                                x86.UC_X86_REG_RDX, x86.UC_X86_REG_RCX))
        if pc == 0x4b2950:
            require((b & 255, c & 255) == (0, 4), "unexpected EC gate")
            self.state.trace.append(["gate", d & 255])
        elif pc == ll["WRITE_BYTE"]:
            self.state.select(a & 255, b & 255, c & 255)
        elif pc == ll["READ_BLOCK"]:
            block_read(cpu, a, self.state.read_block(b & 255, c & 255, d & 255))
        elif pc == ll["WRITE_BLOCK"]:
            require((b & 255, d & 255) == (0xf2, 20), "unexpected ELF block transfer")
            self.state.write(a & 255, 0xf2, block_write(cpu, c))
        elif pc == ll["WRITE_WORD"]:
            self.state.write(a & 255, b & 255, c & 65535)
        elif pc == ll["READ_WORD"]:
            cpu.reg_write(x86.UC_X86_REG_EAX, self.state.read_word(a & 255, b & 255))
        else:
            raise AssertionError(hex(pc))

    def qt_call(self, cpu, pc, *args):
        super().qt_call(cpu, pc, *args)
        if pc == ll["QEDIT_TEXT"]:
            self.state.editing(cpu.reg_read(x86.UC_X86_REG_RSI) - base["WIDGETS"])
        elif pc == ll["QMESSAGE_INFO"]:
            self.state.message(*self.events[-1][1:])
        elif pc == base["LABEL_TEXT"]:
            key = cpu.reg_read(x86.UC_X86_REG_RDI) - base["WIDGETS"]
            self.state.publish(key, self.widgets[key])

    def bounds(self, cpu, pc, *_):
        self.state.bounds(cpu.reg_read(x86.UC_X86_REG_RSI), cpu.reg_read(x86.UC_X86_REG_RDX))


def windows_run(image, qt, state):
    machine = A["Replay"]()
    cpu = machine.cpu
    for at, size in [*A["r4"]["PE"].values(), A["PE_SPANS"]["apply"], A["PE_SPANS"]["refresh"],
                     *[(PE_BASE + rva, length) for rva, length in PE_METHODS],
                     (0x140ff2d40, 8), (0x144520ab8, 8)]:
        machine.put(at, image.read(at, size))
    machine.put(ll["DATA"], bytes(4096))
    for addr in (0x14028db10, 0x14043e040, 0x14043ca00, 0x14043de20, 0x14043da90,
                 0x14028f060, 0x14028ee70):
        machine.put(addr, bytes.fromhex("31c0660fefc0c3"))
    for addr in (0x140e52030, 0x140e51c68):
        machine.put(addr, b"\xc3")
    for address, offset, store in ((BE, 0x30, 0x600), (BC, 0x38, 0x500)):
        obj = base["PANEL"] + store
        cpu.mem_write(base["PANEL"] + offset, u64(obj))
        cpu.mem_write(obj + 4, bytes([address]))
    cpu.mem_write(base["PANEL"] + 0x48, u64(base["UI"]))
    for offset in range(0, 0x248, 8):
        cpu.mem_write(base["UI"] + offset, u64(base["WIDGETS"] + offset))

    def bus(uc, pc, *_):
        a, b, c, d = (uc.reg_read(r) for r in (x86.UC_X86_REG_RCX, x86.UC_X86_REG_RDX,
                                               x86.UC_X86_REG_R8, x86.UC_X86_REG_R9))
        rva = pc - PE_BASE
        if rva == 0x4d75e0:
            require((b & 255, c & 255) == (0, 4), "unexpected PE gate")
            state.trace.append(["gate", d & 255])
        elif rva == 0x28e4f0:
            state.select(a & 255, b & 255, c & 255)
        elif rva == 0x28d7c0:
            block_read(uc, a, state.read_block(b & 255, c & 255, d & 255))
        elif rva == 0x28e1d0:
            require((b & 255, d & 255) == (0xf2, 20), "unexpected PE block transfer")
            state.write(a & 255, 0xf2, block_write(uc, c))
        elif rva == 0x28e9d0:
            state.write(a & 255, b & 255, c & 65535)
        else:
            uc.reg_write(x86.UC_X86_REG_EAX, state.read_word(a & 255, b & 255))

    for rva in (0x4d75e0, 0x28e4f0, 0x28d7c0, 0x28e1d0, 0x28e9d0, 0x28df20):
        machine.hook(PE_BASE + rva, bus)
    # MSVC sends all four failed comparisons to the same vector range exception.
    # Observe the last executed cmp rax,N and its actual length before the throw.
    from unicorn import UC_HOOK_CODE
    last_bound = []
    def compare_bound(uc, pc, size, index):
        last_bound[:] = [index, uc.reg_read(x86.UC_X86_REG_RAX)]
    for group in ((0x4439cd, 0x4439e6, 0x4439ff, 0x443a18),
                  (0x44452d, 0x444546, 0x44455f, 0x444578),
                  (0x44715d, 0x447176, 0x44718f, 0x4471a8)):
        for index, rva in enumerate(group, 10):
            at = PE_BASE + rva
            require(image.read(at, 4) == bytes((0x48, 0x83, 0xf8, index)), "MSVC vector bounds opcode")
            cpu.hook_add(UC_HOOK_CODE, compare_bound, index, at, at)
    machine.hook(PE_BASE + 0x5bc00, lambda *_: state.bounds(*last_bound))
    strings, reverse = {}, {}

    def string(text):
        if text not in strings:
            at = base["QDATA"] + 32 * len(strings)
            strings[text], reverse[at] = at, text
            cpu.mem_write(at, struct.pack("<ii", -1, len(text.encode("utf-16-le")) // 2))
        return strings[text]

    def qt_text(at):
        return reverse[struct.unpack("<Q", cpu.mem_read(at, 8))[0]]

    def boundary(uc, name):
        a, b, c = (uc.reg_read(r) for r in (x86.UC_X86_REG_RCX, x86.UC_X86_REG_RDX, x86.UC_X86_REG_R8))
        if name == "text":
            uc.mem_write(b, u64(string(state.editing(a - base["WIDGETS"]))))
            uc.reg_write(x86.UC_X86_REG_RAX, b)
        elif name == "uint":
            require((b, c & 0xffffffff) == (0, 10), "unexpected QString conversion")
            uc.reg_write(x86.UC_X86_REG_EAX, qt.convert(qt_text(a)))
        elif name == "ascii":
            uc.reg_write(x86.UC_X86_REG_RAX, string(image.read(a, b).decode("ascii")))
        elif name == "info":
            state.message(qt_text(b), qt_text(c))
        elif name in ("integer", "double"):
            uc.mem_write(a, u64(string(str(b & 0xffffffff) if name == "integer" else "clock")))
            uc.reg_write(x86.UC_X86_REG_RAX, a)
        elif name == "set_label":
            state.publish(a - base["WIDGETS"], qt_text(b))
        elif name == "size_ctor":
            uc.reg_write(x86.UC_X86_REG_RAX, a)

    imports = {0xf89a98: "text", 0xf87a10: "destroy", 0xf876f8: "uint", 0xf89948: "message_ctor",
               0xf876f0: "size_ctor", 0xf89998: "set_size", 0xf879e0: "ascii", 0xf89938: "info",
               0xf89940: "message_dtor", 0xf875f0: "double", 0xf87718: "integer",
               0xf89a90: "set_edit", 0xf8a178: "set_label"}
    for i, (rva, name) in enumerate(imports.items()):
        at = base["TLS"] + 0x100 + i * 16
        machine.put(PE_BASE + rva, u64(at))
        machine.hook(at, lambda uc, *_, name=name: boundary(uc, name))
    cpu.reg_write(x86.UC_X86_REG_RCX, base["PANEL"])
    machine.run(PE_BASE + 0xd5aed0)


def cases():
    yield "nominal", normal()
    for key in ("be", "bc"):
        for i in range(10):
            cap = normal()
            cap[key]["select_accepts"][i] = False
            yield f"{key}-refused-select-{i}", cap
        for i in range(len(device(BE if key == "be" else BC)["write_accepts"])):
            cap = normal()
            cap[key]["write_accepts"][i] = False
            yield f"{key}-refused-data-{i}", cap
        for page in (0, 1):
            for length in (0, 10, 11, 12, 13, 14):
                cap = normal()
                cap[key]["f2_by_page"][page] = cap[key]["f2_by_page"][page][:length]
                if key == "bc" and page == 1:
                    cap[key]["select_accepts"][0] = False
                yield f"{key}-page-{page}-length-{length}", cap
    for i in range(9):
        cap = normal()
        cap["refresh_words_returned"] = i
        yield f"return-prefix-{i}", cap
    for i in range(8):
        cap = normal()
        cap["edits"][i] = ""
        yield f"skip-edit-{i}", cap
    for level in range(1, 9):
        cap = normal()
        cap["edits"][:2] = [str(level)] * 2
        yield f"be-loadline-level-{level}", cap
    cap = normal()
    cap["be"]["select_accepts"][8] = False
    yield "be-ocp-refused-after-both-loadline-readers", cap
    cap = normal()
    cap["bc"]["f2_by_page"][0] = cap["bc"]["f2_by_page"][0][:13]
    cap["be"]["write_accepts"][5] = False
    yield "be-last-write-rejected-then-bc-short", cap
    cap = normal()
    cap["edits"] = [""] * 8
    yield "all-empty", cap
    for edits in (["", "bad", "-1", "4294967295", "", "8", "-1", "3072"],
                  ["9", "4294967296", "3071", "3072", "1", "12.5", "\t+21\r", ""]):
        cap = normal()
        cap["edits"] = edits
        yield "mixed-numeric-" + ("a" if not edits[0] else "b"), cap
    for switch in ("low", "ready"):
        for missing in (None, 0, 7):
            for poll in (1, 50):
                cap = normal()
                cap["edits"][2] = ""
                obs = {"switch_after": switch, "alternate_bank": 7, "alternate_word": 0xab78,
                       "status_reads": [0] * (poll-1) + [128]}
                if missing is not None:
                    obs["missing_high_bank"] = missing
                cap["be"]["read_ports"] = [obs, None]
                tag = "returned" if missing is None else str(missing)
                yield f"be-ocp-bank-{switch}-missing-{tag}-poll-{poll}", cap


def run_case(elf, pe, qt, cap, elf_panel, last_bc):
    results = []
    for windows in (False, True):
        state = Bus(cap, windows, pe if windows else elf)
        try:
            if windows:
                windows_run(pe, qt, state)
            else:
                elf_panel(elf, qt, state).invoke(2)
        except EndCapture:
            pass
        result = state.result()
        if result["status"] != "returned":
            require(result["labels"] == PRIOR, "partial slot published an old-label replacement")
        if state.last_bc_word:
            require(result["notice"] and result["labels"] == PRIOR, "last missing high byte published labels")
            last_bc["windows" if windows else "elf"] = state.last_bc_word
        results.append(result)
    if "read_ports" not in cap["be"]:
        require(results[0] == results[1], "ELF/PE slot transaction or label divergence")
    else:
        obs = cap["be"]["read_ports"][0]
        for which, result in enumerate(results):
            high_bank = 7 if which else 0
            low_bank = 7 if which and obs["switch_after"] == "ready" else 0
            port = result["be_word_port_trace"]
            require(port["payload_banks_and_registers"] == [[low_bank, 4], [high_bank, 5]], "word read banks")
            if high_bank == obs.get("missing_high_bank"):
                require(result["status"] == "waiting" and port["word"] is None, "missing high byte returned")
            else:
                word = (0xab00 if high_bank else 0x1200) | (0x78 if low_bank else 0x34)
                require(port["word"] == word and result["labels"][2] == str(word & 0xfff), "banked result")
    return results


def public_capture(case, windows):
    inputs = {"source_build": ("windows" if windows else "linux") + "-1506",
              "device_be": case["be"], "device_bc": case["bc"], "refresh_words_returned": case["refresh_words_returned"],
              "edits": {f"lineEdit_{n}": value for n, value in zip(EDIT_NUMBERS, case["edits"])},
              "prior_labels": {f"label_{n}": value for n, value in zip(LABEL_NUMBERS, PRIOR)}}
    return {"schema": 1, "board": "w790", "pci_vendor": 32902, "gnr_sp": False, "action": "vrm-second-apply",
            "inputs": inputs}


def expected_fields(case, native):
    """Project actual ordered transfers and Qt calls onto the capture decoder's public fields."""
    names = ("VCore LL", "FIVRA LL", "VCore OCP", "FIVRA OCP", "FAON LL", "EHV LL", "FAON OCP", "EHV OCP")
    blocks = {BE: deepcopy(case["be"]["f2_by_page"]), BC: deepcopy(case["bc"]["f2_by_page"])}
    fields, readbacks, selects = [], {}, []
    current = None
    for kind, *event in native["trace"]:
        if kind == "select":
            address, slot, requested, accepted, _ = event
            if slot not in (1, 3):
                selects.clear()
            selects.append(f"select[{requested}{'' if accepted else ' rejected'}] ")
            if slot < 6:
                current = (0 if address == BE else 4) + (0, 0, 1, 1, 2, 3)[slot]
        elif kind == "read_f2":
            address, page, length = event
            block = bytes(blocks[address][page])
            require(len(block) == length, "F2 length disagrees with the observed transfer")
            raw = selects[-1] + f"{address:#x}/page{page}[0xf2] count=20 bytes={length} data={block.hex()}"
            fields.append((f"lineEdit_{EDIT_NUMBERS[current]}", names[current] + " F2 read", raw, "Read in simulation"))
        elif kind == "write":
            address, command, page, accepted, value = event
            origin = "".join(selects) + f"{address:#x}/page{page}[{command:#x}]"
            label = names[current]
            if command == 0xf2:
                if accepted:
                    blocks[address][page] = value
                raw = origin + f" count=20 bytes={len(value)} data={bytes(value).hex()}"
                label += " F2"
            else:
                raw = origin + f"={value:#06x}"
            fields.append((f"lineEdit_{EDIT_NUMBERS[current]}", label + " write", raw,
                           ("Accepted" if accepted else "Rejected") + " by simulation"))
        elif kind == "notice":
            fields.append(("pushButton_2", "Write", "", "Applied!"))
        elif kind == "range":
            address, page, index, length = event
            raw = selects[-1] + f"{address:#x}/page{page}[0xf2] count=20 bytes={length}"
            fields.append(("f2_range_error", names[current] + " F2 range error", raw, f"Index {index}"))
        elif kind in ("read", "waiting"):
            slot, address, command, page = event[:4]
            raw = selects[-1] + f"{address:#x}/page{page}[{command:#x}]"
            label = READ_LABELS[slot]
            name = names[LABEL_NUMBERS.index(label)]
            port = native.get("be_word_port_trace") if slot == 4 else None
            if port:
                source = selects[-1] + f"0xbe/page{page} command=0x46 submissions={port['submissions']} "
                source += f"polls={port['polls']} bank_selects={port['selected_bank_writes']}"
                source += "".join(f" EC[bank {bank},{register}]" for bank, register in port["payload_banks_and_registers"])
                display = "High byte unavailable" if port["word"] is None else str(port["word"])
                fields.append(("vcore_ocp_read", "VCore OCP EC word", source, display))
            if kind == "read":
                readbacks[label] = raw + f"={event[4]:#06x}"
            else:
                for done, source in readbacks.items():
                    fields.append(("refresh_read", names[LABEL_NUMBERS.index(done)] + " read", source,
                                   "Returned before capture ended"))
                fields.append(("refresh_wait", name + " read", raw, "Awaiting return word"))
        elif kind == "label":
            label, display = event
            fields.append((f"label_{label}", names[LABEL_NUMBERS.index(label)], readbacks[label], display))
    if native["status"] != "returned":
        for label, name, display in zip(LABEL_NUMBERS, names, native["labels"]):
            fields.append((f"label_{label}", name, "Prior display retained", display))
    for address, active, loadline, ocp, f2 in native["devices"]:
        for page in (0, 1):
            raw = f"0x28={loadline[page]:#06x} 0x46={ocp[page]:#06x} 0xf2={bytes(f2[page]).hex()}"
            fields.append((f"simulated_{address:02x}_page_{page}", f"Simulated {address:#x} page {page}",
                           raw, "Selected" if page == active else "Stored"))
    return fields


def public_fields(capture, probe, cli, scratch):
    payload = canonical(capture)
    if probe:
        proc = subprocess.run([str(probe)], input=payload, stdout=subprocess.PIPE, check=True)
        lines = proc.stdout.decode().splitlines()
        require(lines and lines[0] == "0\tw790_mb", f"unexpected core result: {lines[:1]}")
        rows = [line.split("\t") for line in lines[1:]]
        require(all(len(row) == 5 and row[4] == "1" for row in rows), "unexpected probe fields or visibility")
        return [tuple(row[:4]) for row in rows]
    with TemporaryDirectory(dir=scratch) as temp:
        path = Path(temp) / "capture.json"
        path.write_bytes(payload)
        proc = subprocess.run([str(cli), "board-panel-decode", "--file", str(path)], stdout=subprocess.PIPE, check=True)
    result = json.loads(proc.stdout)
    data = result["data"]
    require(result["ok"] and result["error"] == 0 and data["board"] == "w790" and data["panel"] == "w790_mb" and
            data["action"] == "vrm-second-apply" and data["offline"] and not data["hardware_accessed"],
            "unexpected Linux CLI result")
    require(all(f["visible"] for f in data["fields"]), "unexpected CLI field visibility")
    return [tuple(field[key] for key in ("control", "label", "raw", "display")) for field in data["fields"]]


def verify_public(rows, args):
    combined = hashlib.sha256()
    field_count = 0
    for row in rows:
        for windows in (False, True):
            native = row.get("windows_result", row["result"]) if windows else row["result"]
            expected = expected_fields(row["input"], native)
            cap = public_capture(row["input"], windows)
            if args.probe or args.cli:
                actual = public_fields(cap, args.probe, args.cli, args.scratch)
                if actual != expected:
                    where = row["case"] + " " + cap["inputs"]["source_build"]
                    for i, (observed, wanted) in enumerate(zip(actual, expected)):
                        require(observed == wanted, f"{where} field {i}: got {observed}, expected {wanted}")
                    raise AssertionError(f"{where}: {len(actual)} public fields, {len(expected)} expected")
            combined.update(canonical([row["case"], cap["inputs"]["source_build"], expected]) + b"\n")
            field_count += len(expected)
    return {"action": "vrm-second-apply", "expected_captures": 2 * len(rows),
            "expected_ordered_fields": field_count, "expected_fields_sha256": combined.hexdigest()}


def instruction_evidence(elf, pe):
    items = {}
    for name, image, addr, operands, calls in (
            ("elf", elf, 0,
             [(0xa2da80, "f30f1efa41564155", "w790_mb eight-edit Apply slot entry"),
              (0xa2c390, "f30f1efa4157be01", "w790_mb refresh slot entry"),
              (0x3c466f, "ba01000000", "FIVRA first page selector = 1"),
              (0x3c470a, "c6400a8c", "FIVRA F2 vector[10] = 0x8c"),
              (0x3c4784, "31d2", "FIVRA word page selector = 0"),
              (0x3c4795, "be28000000", "FIVRA word command = 0x28"),
              (0x3b740d, "31d2", "VCore load-line read selects page 0"),
              (0x3b74ad, "31d2", "FIVRA load-line read also selects page 0")],
             [(0xa2db11, 0x3c4630), (0xa2db9e, 0x3c4640), (0xa2dc34, 0x3b7670), (0xa2dcca, 0x3b76e0),
              (0xa2dd57, 0x3c4bd0), (0xa2dde4, 0x3b8610), (0xa2de7a, 0x3b8760), (0xa2df10, 0x3b87d0),
              (0xa2dfec, 0xa2c390), (0xa2c47c, 0x3b73f0), (0xa2c489, 0x3b7490), (0xa2c496, 0x3b84d0),
              (0xa2c4a3, 0x3b8570), (0xa2c4b0, 0x3b75d0), (0xa2c4bd, 0x3b7620), (0xa2c4ca, 0x3b86c0),
              (0xa2c4d7, 0x3b8710), (0x3c4676, 0x3a4770), (0x3c468c, 0x3a55f0), (0x3c4761, 0x3a4e80),
              (0x3c4788, 0x3a4770), (0x3c479a, 0x3a4900), (0x3b7411, 0x3a4770), (0x3b74b1, 0x3a4770)]),
            ("windows", pe, PE_BASE,
             [(0xd5aed0, "48895c241848897c", "w790_mb eight-edit Apply slot entry"),
              (0xd5b990, "48894c2408555356", "w790_mb refresh slot entry"),
              (0x447130, "41b001", "FIVRA first page selector = 1"),
              (0x447167, "c6410a8c", "FIVRA F2 vector[10] = 0x8c"),
              (0x447219, "4533c0", "FIVRA word page selector = 0"),
              (0x44722b, "b228", "FIVRA word command = 0x28"),
              (0x438458, "4533c0", "VCore load-line read selects page 0"),
              (0x436d38, "4533c0", "FIVRA load-line read also selects page 0")],
             [(0xd5af3c, 0x4486f0), (0xd5afa3, 0x4470e0), (0xd5b012, 0x448f30), (0xd5b081, 0x4494c0),
              (0xd5b0e8, 0x4486e0), (0xd5b14f, 0x446fb0), (0xd5b1be, 0x448f30), (0xd5b22d, 0x4494c0),
              (0xd5b2cd, 0xd5b990), (0xd5ba69, 0x438410), (0xd5ba75, 0x436cf0), (0xd5ba81, 0x4382f0),
              (0xd5ba8d, 0x436bd0), (0xd5ba99, 0x439350), (0xd5baa5, 0x439810), (0xd5bab1, 0x439350),
              (0xd5babd, 0x439810), (0x447139, 0x28e4f0), (0x44714c, 0x28d7c0), (0x4471c3, 0x28e1d0),
              (0x447222, 0x28e4f0), (0x447231, 0x28e9d0), (0x43845d, 0x28e4f0), (0x436d3d, 0x28e4f0)])):
        items[name] = A["instruction_windows"](image, addr, [(addr + rva, data, why) for rva, data, why in operands])
        items[name].extend(B["call_record"](image, addr + site, addr + target, addr) for site, target in calls)
    return items


def replay_originals(args):
    global A, B, base, ll, u64, x86
    from unicorn import x86_const as x86
    A = runpy.run_path(str(TOOLS / "replay-r5-w790-a.py"))
    B = runpy.run_path(str(TOOLS / "replay-r5-w790-b.py"))
    base, ll, u64 = A["common"], A["panel"], A["common"]["u64"]
    class ElfPanel(ElfBusHooks, B["ocp"]["OcpPanel"]):
        pass

    elf = A["Image"](args.elf, base["ELF_SHA"])
    pe = A["Image"](args.windows, base["PE_SHA"])
    qt = A["OriginalQt"](args.elf)
    rows, last_bc = [], {}
    for name, cap in cases():
        linux, windows = run_case(elf, pe, qt, cap, ElfPanel, last_bc)
        row = {"case": name, "input": cap, "result": linux}
        if windows != linux:
            row["windows_result"] = windows
        rows.append(row)
    require(len(last_bc) == 2, "both original last 0xbc high bytes must reach their capture boundary")
    return rows, instruction_evidence(elf, pe), last_bc


def check_qt_uint(elf_path, qt_path):
    """Compare both original QString::toUInt(nullptr, 10) implementations on identical UTF-16 input."""
    import ctypes
    import os

    require(os.name == "nt" and struct.calcsize("P") == 8, "--qt-core requires 64-bit Windows")
    original = runpy.run_path(str(TOOLS / "replay-board-w790.py"))
    qt_path = qt_path.resolve()
    require(hashlib.sha256(qt_path.read_bytes()).hexdigest() == original["QT_SHA"], "wrong original Qt5Core.dll")
    original_qt = runpy.run_path(str(TOOLS / "replay-tr5-qt-loadline-input.py"))["OriginalQt"](elf_path)
    validation = TOOLS.parents[1] / "docs" / "validation"

    def archive(name):
        return json.loads((validation / name).read_bytes())

    panel = [text for _, case in cases() for text in case["edits"]]
    texts = set(panel)
    # Include the archived numeric inputs for both controllers and the previous rail/Qt checks.
    for group in (archive("r5-w790-a-rea.json")["panel_cases"], archive("r4-w790-a-rea.json")["panel"]["apply"],
                  archive("r4-w790-b-rea.json")["panel_cases"], archive("r4-w790-adversarial.json")["rail_edits"]):
        texts.update(text for case in group for text in case["edits"])
    texts.update(runpy.run_path(str(TOOLS / "replay-r5-w790-b.py"))["NUMBERS"])
    scalar_tests = archive("six-trx50-qt-input.json")
    texts.update(row["text"] for row in scalar_tests["cases"])
    numeric_count = len(texts)
    scalar_edges = {chr(c) + "7" + chr(c) for c in range(0x10000) if not 0xd800 <= c <= 0xdfff}
    require(len(scalar_edges) == scalar_tests["bmp_scalar_pairs_checked"], "unexpected BMP scalar coverage")
    texts.update(scalar_edges)

    with os.add_dll_directory(str(qt_path.parent)):
        dll = ctypes.WinDLL(str(qt_path))
        convert = getattr(dll, "?toUInt@QString@@QEBAIPEA_NH@Z")
        pointer = ctypes.c_void_p
        convert.argtypes = (ctypes.POINTER(pointer), ctypes.POINTER(ctypes.c_bool), ctypes.c_int)
        convert.restype = ctypes.c_uint32
        export_rva = ctypes.cast(convert, pointer).value - dll._handle
        differences = []
        for text in sorted(texts):
            raw = text.encode("utf-16-le")
            backing = ctypes.create_string_buffer(struct.pack("<iiQq", -1, len(raw) // 2, 0, 24) + raw + bytes(2))
            obj = pointer(ctypes.addressof(backing))
            windows = convert(ctypes.byref(obj), None, 10)
            elf = original_qt.convert(text)
            if elf != windows:
                differences.append((ascii(text), elf, windows))
    print(f"QString::toUInt(nullptr, 10): ELF 0x14317a0 and Qt5Core.dll export RVA {export_rva:#x}; "
          f"{len(panel)} eight-edit entries ({len(set(panel))} distinct), {numeric_count} distinct panel/boundary inputs, "
          f"{len(scalar_edges)} BMP edge pairs, {len(texts)} distinct inputs, {len(differences)} differences")
    require(not differences, f"ELF and Windows unsigned returns differ; first cases (text, ELF, Windows): {differences[:16]}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for arg in ("--elf", "--windows", "--output", "--check", "--cases", "--cases-in", "--scratch"):
        parser.add_argument(arg, type=Path)
    paths = parser.add_mutually_exclusive_group()
    paths.add_argument("--probe", type=Path, help="built analysis/tools/board-boundary-probe.cpp")
    paths.add_argument("--cli", type=Path, help="built octool-cli")
    parser.add_argument("--qt-core", type=Path, help="only check original Windows QString::toUInt against --elf")
    args = parser.parse_args()
    if args.qt_core:
        if not args.elf or any((args.windows, args.output, args.check, args.cases, args.cases_in, args.probe, args.cli)):
            parser.error("--qt-core runs the separate conversion check and takes only --elf")
        check_qt_uint(args.elf, args.qt_core)
        return
    if args.cli and not args.scratch:
        parser.error("--cli requires --scratch for the transient capture files")
    if args.cases_in:
        if not args.check or not (args.probe or args.cli):
            parser.error("--cases-in requires --check and --probe or --cli")
        raw = args.cases_in.read_bytes()
        archived = json.loads(args.check.read_bytes())
        require(hashlib.sha256(raw).hexdigest() == archived["ordered_pairs_sha256"], "native case digest differs")
        rows = [json.loads(line) for line in raw.splitlines()]
        require(verify_public(rows, args) == archived["public_capture_oracle"], "public field projection differs")
        print(2 * len(rows), "public captures matched the archived original instruction witnesses")
        return
    if not args.elf or not args.windows:
        parser.error("original replay requires --elf and --windows")
    rows, anchors, last_bc = replay_originals(args)
    encoded = b"".join(canonical(row) + b"\n" for row in rows)
    if args.cases:
        args.cases.write_bytes(encoded)
    witnesses = {}
    for row in rows:
        if row["case"] in ("nominal", "be-page-1-length-13", "bc-page-0-length-13",
                           "return-prefix-7", "be-ocp-refused-after-both-loadline-readers",
                           "be-last-write-rejected-then-bc-short"):
            witnesses[row["case"]] = row["result"]
        if row["case"] == "be-ocp-bank-low-missing-7-poll-1":
            witnesses[row["case"]] = {"linux": row["result"], "windows": row["windows_result"]}
    report = {"platform": "W790", "hardware_accessed": False,
              "elf_sha256": base["ELF_SHA"], "windows_sha256": base["PE_SHA"],
              "scope": "Both original eight-edit slots and their VRM helpers run with memory-backed EC transfers. "
                       "The original ELF QString decimal conversion supplies the Qt boundary in both builds. "
                       "F2 vectors are injected at their return boundary. Unrelated voltage and clock reads are simulated.",
              "slot_rvas": {"elf_apply": "0xa2da80", "elf_refresh": "0xa2c390",
                            "pe_apply": "0xd5aed0", "pe_refresh": "0xd5b990"},
              "instruction_anchors": anchors,
              "original_cases_per_build": len(rows), "original_cases_total": len(rows) * 2,
              "public_capture_oracle": verify_public(rows, args),
              "embedded_original_port_path_executions": 2 * sum("read_ports" in r["input"]["be"] for r in rows) + len(last_bc),
              "return_prefix_7_native_high_byte": {
                  "case": "return-prefix-7",
                  "scope": "The public capture ends inside the eighth word read. In the native replay EC register 4 "
                           "returns its byte and register 5 has no observation. The slot previously showed Applied! "
                           "and all eight prior strings survive.",
                  **last_bc},
              "legacy_quirk": ["w790_pe_ocp_read_reuses_ec_bank", "w790_faon_f2_and_word_can_land_on_different_pages",
                               "mixed_ehv_loadline_page", "w790_fivra_loadline_word_writes_page_zero", "applied_after_discard"],
              "r6": "Trace the 0xbe controller object, FIVRA F2/0x28 write routing and post-write reads in w790_vrm_module.",
              "ordered_pairs_sha256": hashlib.sha256(encoded).hexdigest(),
              "witnesses": witnesses}
    data = (json.dumps(report, indent=2) + "\n").encode()
    if args.check:
        require(args.check.read_bytes() == data, "W790 eight-edit adversarial evidence differs")
    if args.output:
        args.output.write_bytes(data)
    print(len(rows), "eight-edit scenarios replayed on each original")
    if args.probe or args.cli:
        print(2 * len(rows), "public captures matched in full field order")


if __name__ == "__main__":
    main()

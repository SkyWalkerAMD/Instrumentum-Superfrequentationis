#!/usr/bin/env python3
"""Replay W890 motherboard OCP Apply/refresh and the separate VRM dialog on a simulated EC."""
import argparse
import copy
import hashlib
import json
from pathlib import Path
import runpy
import struct

from capstone import Cs, CS_ARCH_X86, CS_MODE_64
from unicorn.x86_const import UC_X86_REG_XMM0, UC_X86_REG_XMM1


HERE = Path(__file__).resolve().parent
previous = runpy.run_path(str(HERE / "check-r4-w890-adversarial.py"))
w890 = previous["w890"]
mb = previous["mb"]
mc = previous["mc"]
ec = mc["ec"]
OriginalQt = runpy.run_path(str(HERE / "replay-tr5-qt-loadline-input.py"))["OriginalQt"]
FIXTURES = HERE.parent / "fixtures"
SPANS = {
    "w890_mb::refresh": (0xa3e080, 2565),
    "w890_mb::on_pushButton_2_clicked": (0xa3f9d0, 2042),
    "VRM_PARENT::rd_ocp1": (0x3bff40, 665), "VRM_PARENT::rd_ocp2": (0x3c0230, 281),
    "VRM_PARENT::wr_ocp1": (0x3c0830, 816), "VRM_PARENT::wr_ocp2": (0x3c0be0, 393),
    "vrm192c::rd_ocp1": (0x3ad180, 78), "vrm192c::wr_ocp1": (0x3ad890, 88),
    "vrm1929::rd_ocp1": (0x3af1b0, 212), "vrm1929::rd_ocp2": (0x3aecb0, 204),
    "vrm1929::wr_ocp1": (0x3aefd0, 232), "vrm1929::wr_ocp2": (0x3af0c0, 240),
    "vrm192c::stopec": (0x3acd20, 69), "vrm192c::startec": (0x3acd70, 72),
    "Rd_ECSMB_Word": (0x3a4250, 254), "comby::get_16bit": (0x4b15c0, 16),
    "VRM_PARENT::rd_vcore2": (0x3cc420, 350), "vrm1929::rd_vcore2": (0x3cc0e0, 826),
}
LABELS = ("label_26", "label_27", "label_46", "label_47")
EDITS = ("lineEdit_14", "lineEdit_15", "lineEdit_22", "lineEdit_23")
LABEL_OFFSETS = (0x28, 0x30, 0x1c8, 0x1d0)
EDIT_OFFSETS = (0x278, 0x280, 0x1f8, 0x200)
LABEL_NAMES = (0xa39aec, 0xa39b68, 0xa3b8f5, 0xa3b980)
EDIT_NAMES = (0xa3c50a, 0xa3c593, 0xa3bc2e, 0xa3bcb7)
VMIN = {
    "pushButton_4": (0xa4b240, 0xa4b302, 0x120, 1, 0),
    "pushButton_3": (0xa4b6a0, 0xa4b762, 0x1d8, 2, 0),
    "pushButton_2": (0xa4bf60, 0xa4c01c, 0x028, 1, 1),
}


def fixture(read, spans):
    return w890.instruction_fixture(read, {n: (a, a + size) for n, (a, size) in spans.items()})


def panel_addresses(read, status):
    spans = dict(mb["SPANS"], dialog_targets=previous["DIALOG"])
    code = w890.instruction_fixture(read, spans)
    panel = previous["BothConstructors"](code, read, status)
    assert panel.run("motherboard_construct_targets")["outcome"] == "motherboard-refresh-entry"
    board, ids = panel.addresses(), panel.identities()
    board_base = [panel.uc.mem_read(obj + 8, 1)[0] for obj in ids]
    panel.outcome, panel.probing = None, False
    assert panel.run("dialog_targets")["outcome"] == "dialog-refresh-entry"
    assert set(ids).isdisjoint(panel.identities())
    dialog_images = [bytes(panel.uc.mem_read(obj, 0x258)) for obj in panel.identities()[1:3]]
    assert board_base == [0xa0, 0x80, 0x80, 0x80]
    return board, panel.addresses(), dialog_images


class Board(w890.base.Machine):
    """Unmodified panel, OCP and word-reader instructions; peripheral and Qt objects live in Unicorn."""

    def __init__(self, code, read, qt, addresses, words, *, edits=(), reject_select=(),
                 reject_write=(), missing=None, busy=None, absent_b0=False):
        super().__init__(code, {})
        self.read, self.qt, self.addresses = read, qt, addresses
        self.edits = dict(zip(EDIT_OFFSETS, edits))
        self.reject_select, self.reject_write = set(reject_select), set(reject_write)
        self.missing, self.busy, self.absent_b0 = missing, busy, absent_b0
        a0, a1, a2, _ = addresses
        self.memory = {(a0, 0): words[0], (a1, 1): words[1], (a1, 0): words[2], (a2, 0): words[3]}
        self.selected_pages = dict.fromkeys(addresses, 0)
        self.labels = {name: "prior-" + name for name in LABELS}
        self.widgets, self.strings = {}, {}
        self.events, self.accesses, self.qt_calls, self.message = [], [], [], []
        self.select_index, self.write_index, self.read_index = 0, 0, 0
        self.word = None
        self.gate = 2

    def prepare(self, symbol):
        ui = self.alloc(0x290)
        self.put64(self.output + 0x50, ui)
        for off in range(0, 0x290, 8):
            widget = self.alloc(8)
            self.put64(ui + off, widget)
            self.widgets[widget] = off
        for index, address in enumerate(self.addresses):
            parent, ctl, table = self.alloc(16), self.alloc(0x258), self.alloc(0x268)
            self.put64(self.output + 0x30 + 8 * index, parent)
            self.put32(parent + 4, 0x781 if index == 0 else 0x789)
            self.put64(parent + 8, ctl)
            self.put64(ctl, table)
            self.put64(table + 0xa0, 0x3acd20)
            self.put64(table + 0x260, 0x3acd70)
            if index == 0:
                self.uc.mem_write(ctl + 8, bytes([address]))
            else:
                self.uc.mem_write(ctl + 0x209, bytes([1, address]))
        # Zero in this simulated global selects the ordinary Vcore2 index layout.
        self.map(0x1c7c641, 1)

    def string(self, text):
        p = self.alloc(8)
        self.uc.mem_write(p, struct.pack("<ii", -1, len(text.encode("utf-16-le")) // 2))
        self.strings[p] = text
        return p

    def hook(self, uc, pc, size, data):
        if pc == 0x3cc420 and not self.absent_b0:
            self.ret(61)  # Named, unrelated voltage callback before the OCP sequence.
            return
        if pc == 0x3a4250:
            address, cmd = self.reg("rdi"), self.reg("rsi")
            assert cmd == 0x46 and self.gate == 0
            page = self.selected_pages[address]
            self.word = dict(index=self.read_index, address=address, page=page,
                             launches=0, polls=0, delays=0, read_bytes=[])
            self.read_index += 1
            self.accesses.append(self.word)
            self.events.append(["read-word", address, cmd, page])
        super().hook(uc, pc, size, data)

    def external(self, name):
        pc = int(name, 16)
        a, b, c, d = (self.reg(r) for r in ("rdi", "rsi", "rdx", "rcx"))
        if pc == 0x4b2950:
            if (b, c) == (0, 4):
                assert d in (0, 2)
                self.events.append(["gate", d])
                self.gate = d
                self.word = None
            else:
                assert self.word and c == 0
                expected = {2: self.word["address"], 3: 0x46, 0: 9}
                assert d == expected[b]
                if b == 0:
                    self.word["launches"] += 1
        elif pc == 0x4b2920:
            w = self.word
            assert w and c == 0
            if b == 1:
                w["polls"] += 1
                total_busy = self.busy[1] if self.busy and w["index"] == self.busy[0] else 0
                self.ret(0 if w["polls"] <= total_busy else 0x80)
                return
            assert b in (4, 5)
            if self.missing == (w["index"], b):
                self.stop("capture-ended-before-EC-data-" + str(b))
                return
            w["read_bytes"].append(b)
            word = self.memory[w["address"], w["page"]]
            self.ret((word >> (8 * (b - 4))) & 255)
            return
        elif pc == 0x14c0a0:
            assert self.word and a == 100
            self.word["delays"] += 1
        elif pc == 0x3a4770:
            assert self.gate == 0 and b == 0 and c in (0, 1)
            accepted = self.select_index not in self.reject_select
            self.select_index += 1
            if accepted:
                self.selected_pages[a] = c
            self.events.append(["select-page", a, c, accepted, self.selected_pages[a]])
        elif pc == 0x3a4900:
            assert self.gate == 0 and b == 0x46 and c <= 0xffff
            accepted = self.write_index not in self.reject_write
            self.write_index += 1
            if accepted:
                self.memory[a, self.selected_pages[a]] = c
            self.events.append(["write-word", a, b, self.selected_pages[a], c, accepted])
        elif pc == 0x14c6b0:
            self.ret(self.alloc(a))
            return
        elif pc == 0x3a4e80:
            assert self.absent_b0 and (a, b, d) == (0xb0, 0xcd, 4)
            payload = bytes(self.uc.mem_read(self.u64(c), self.u64(c + 8) - self.u64(c)))
            self.events.append(["write-block", a, b, list(payload)])
        elif pc == 0x3a55f0:
            assert self.absent_b0 and (b, c, d) == (0xb0, 0xcd, 4)
            self.events.append(["read-block", b, c, d])
            self.stop("capture-ended-before-B0-voltage-block")
            return
        elif pc in (0x3a4180, 0x3ce3a0, 0x432770, 0x3cc950):
            self.ret(60)
            return
        elif pc == 0xddc6d0:
            self.put64(a, self.string(self.edits.get(self.widgets[b], "")))
        elif pc == 0x14317a0:
            assert b == 0 and c == 10
            self.ret(self.qt.convert(self.strings[self.u64(a)]))
            return
        elif pc == 0x1431cd0:
            assert c == 10
            self.put64(a, self.string(str(w890.signed32(b))))
        elif pc == 0xdd6610:
            offset, value = self.widgets[a], self.strings[self.u64(b)]
            self.qt_calls.append(offset)
            if offset in LABEL_OFFSETS:
                self.labels[LABELS[LABEL_OFFSETS.index(offset)]] = value
        elif pc == 0x142ec90:
            self.ret(self.string(self.read(a, b).decode("ascii")))
            return
        elif pc == 0xe97a60:
            self.message = [self.strings[self.u64(b)], self.strings[self.u64(c)]]
            self.events.append(["information", *self.message])
        elif pc not in (0xe96ab0, 0xd2d610, 0xe93cd0):
            raise ValueError(f"Unsupported boundary {pc:#x} from {self.u64(self.reg('rsp')):#x}")
        self.ret()


class Vmin(Board):
    """Reuse the bytes of the actual independent-window controller made after the board probe."""

    def __init__(self, code, read, qt, addresses, image, name, text, reject_page, reject_word):
        super().__init__(code, read, qt, addresses, (0, 0, 0, 0), reject_select=(0,) if reject_page else ())
        _, self.end, offset, self.index, self.page = VMIN[name]
        self.edits = {offset: text}
        self.image, self.reject_word = image, reject_word
        self.selected_pages[0x80] = 1 - self.page
        self.stored = {}

    def prepare(self, symbol):
        super().prepare(symbol)
        parent = self.u64(self.output + 0x30 + 8 * self.index)
        controller = self.u64(parent + 8)
        self.uc.mem_write(controller, self.image)
        vtable = self.u64(controller)
        for slot, target in ((0xa0, 0x3acd20), (0x260, 0x3acd70)):
            self.map(vtable + slot, 8)
            original = self.read(vtable + slot, 8)
            assert struct.unpack("<Q", original)[0] == target
            self.uc.mem_write(vtable + slot, original)
        for address, size in ((0x15cd108, 8), (0x1622430, 4)):
            self.map(address, size)
            self.uc.mem_write(address, self.read(address, size))
        self.map(self.end, 1)

    def hook(self, uc, pc, size, user):
        if pc in (self.end - 4, self.end):
            self.stop("next-dialog-control")
        else:
            super().hook(uc, pc, size, user)

    def external(self, name):
        pc = int(name, 16)
        if pc == 0x14ccf0:  # pow@plt for VOUT_MODE
            def value(reg):
                return struct.unpack("<d", struct.pack("<Q", self.uc.reg_read(reg) & ((1 << 64) - 1)))[0]
            base, exponent = value(UC_X86_REG_XMM0), value(UC_X86_REG_XMM1)
            assert (base, exponent) == (2, -8)
            self.uc.reg_write(UC_X86_REG_XMM0, struct.unpack("<Q", struct.pack("<d", base ** exponent))[0])
            self.ret()
        elif pc == 0x3a4900:
            address, cmd, word = (self.reg(r) for r in ("rdi", "rsi", "rdx"))
            assert cmd == 0x2b and self.gate == 0
            page = self.selected_pages[address]
            self.events.append(["write-word", address, cmd, page, word, not self.reject_word])
            if not self.reject_word:
                self.stored[address, page] = word
            self.ret()
        else:
            super().external(name)


def ui_bindings(read):
    result = []
    for label, edit, lo, eo, ln, en in zip(LABELS, EDITS, LABEL_OFFSETS, EDIT_OFFSETS,
                                           LABEL_NAMES, EDIT_NAMES, strict=True):
        for expected, pc, off in ((label, ln, lo), (edit, en, eo)):
            if off < 128:
                assert read(pc - 9, 4) == b"\x4c\x89\x7b" + bytes([off])
            else:
                assert read(pc - 12, 7) == b"\x4c\x89\xbb" + struct.pack("<I", off)
            op = read(pc, 7)
            assert op[:3] == bytes.fromhex("488d35")
            ptr = pc + 7 + struct.unpack_from("<i", op, 3)[0]
            assert read(ptr, len(expected) + 1) == expected.encode("ascii") + b"\0"
        result.append(dict(label=label, edit=edit, label_offset=hex(lo), edit_offset=hex(eo),
                           label_name_rva=hex(ln), edit_name_rva=hex(en)))
    return result


def dialog_vmin_bindings(read):
    result = []
    for button, group, edit, title_pc, name_pc in (
            ("pushButton_4", "FAON_1.0v_In", "lineEdit_10", 0xa40631, 0xa42952),
            ("pushButton_3", "EHV_1.8v_In", "lineEdit_7", 0xa404d9, 0xa432cb),
            ("pushButton_2", "FIVRA_1.8V_In", "lineEdit_4", 0xa405db, 0xa41c02)):
        start, _, off, _, page = VMIN[button]
        store = b"\x4c\x89\x7d" + bytes([off]) if off < 128 else b"\x4c\x89\xbd" + struct.pack("<I", off)
        assert read(name_pc - 5 - len(store), len(store)) == store
        for pc, text in ((title_pc, group), (name_pc, edit)):
            op = read(pc, 7)
            assert op[1] == 0x8d and op[2] & 0xc7 == 5
            ptr = pc + 7 + struct.unpack_from("<i", op, 3)[0]
            assert read(ptr, len(text) + 1) == text.encode("ascii") + b"\0"
        result.append(dict(button=button, slot_rva=hex(start), group=group, edit=edit, edit_offset=hex(off),
                           title_rva=hex(title_pc), edit_name_rva=hex(name_pc), page=page))
    return result


class TraceMismatch(Exception):
    pass


class ScopedDialogReader:
    def transaction(self, **request):
        expected = self.trace["transactions"][self.count]
        if any(expected.get(k) != v for k, v in request.items()):
            raise TraceMismatch(request)
        self.count += 1
        return expected


class DialogDual(ScopedDialogReader, ec.DualReader):
    pass


class DialogEhv(ScopedDialogReader, mc["ehv"].Panel):
    def __init__(self, images, read, qt, trace):
        super().__init__(images, read, qt, None, {"page_exponents": [trace["controller_exponent"], -1]})
        self.trace, self.count = trace, 0

    def external(self, name):
        if self.bus is self.ehv_bus and int(name, 16) in mc["EC_BOUNDARIES"]:
            ec.DualReader.external(self, name)
        else:
            super().external(name)


def dialog_cases(elf, read):
    qt = w890.qt_module.QtGeneralNumber(elf)
    rows = []
    dialog_sites = ((0xa47a04, 0x3d2200), (0xa47bc0, 0x3d55a0),
                    (0xa47f76, 0x3d2200), (0xa481ab, 0x3d55a0))
    for site, target in dialog_sites:
        op = read(site, 5)
        assert op[0] == 0xe8 and site + 5 + struct.unpack("<i", op[1:])[0] == target
    for dual, file, default, alternate in (
            (True, "board-w890-vrm-dual-ec-refresh.json", 0xa4, 0xb0),
            (False, "board-w890-ehv-ec-refresh.json", 0xa8, 0xb4)):
        raw = (FIXTURES / file).read_bytes()
        base = json.loads(raw)["inputs"]["ec_trace"]
        code = w890.instruction_fixture(read, {"dual_reader": (ec.START, ec.END)} if dual else mc["ehv"].SPANS)
        for mode in ("valid", "truncated-block", "motherboard-reroute"):
            trace = copy.deepcopy(base)
            if mode == "truncated-block":
                first = next(op for op in trace["transactions"] if op["op"] == "read-block")
                first["bytes"] = first["bytes"][:3]
            if mode == "motherboard-reroute":
                for op in trace["transactions"]:
                    if "address" in op:
                        op["address"] = alternate
            machine = DialogDual(code, read, trace) if dual else DialogEhv(code, read, qt, trace)
            mismatch = None
            try:
                outcome = machine.run("dual_reader" if dual else "refresh", instruction_limit=65536)["outcome"]
            except TraceMismatch as ex:
                mismatch = ex.args[0]
                outcome = "capture-address-mismatch"
            consumed = trace["transactions"][:machine.count]
            if mode == "motherboard-reroute":
                assert machine.count == 1 and mismatch == {"op": "write-byte", "address": default,
                                                             "command": 0, "value": 0}
            elif mode == "truncated-block":
                assert outcome == "vector-range-error" and machine.range_error["missing_index"] == 3
                assert consumed[-1]["op"] == "read-block" and len(consumed) < len(trace["transactions"])
            else:
                assert outcome == ("returned" if dual else "ehv-refreshed") and consumed == base["transactions"]
                assert sorted({op["command"] for op in consumed if "command" in op}) == [0, 0x24, 0x2b, 0xcd]
            rows.append(dict(file=file, fixture_sha256=hashlib.sha256(raw).hexdigest(), case=mode, outcome=outcome,
                             original_request=mismatch, consumed=machine.count,
                             target=hex(default), captured_target=hex(alternate if mismatch else default)))
    return rows


def investigate(elf):
    if not __debug__:
        raise RuntimeError("Python assertions must be enabled for verification")
    read = w890.elf_reader(elf)
    code, qt = fixture(read, SPANS), OriginalQt(elf)
    routes = {status: panel_addresses(read, status) for status in (0, 0x80, 1, 0x81)}
    for status, (board, dialog, images) in routes.items():
        assert board == ([160, 176, 180, 172] if (status & 31) == 0 else [160, 164, 168, 172])
        assert dialog == [160, 164, 168, 172]
        assert [[i[8], i[0x20a]] for i in images] == [[0x80, 0xa4], [0x80, 0xa8]]
    dialog = dialog_cases(elf, read)
    vmin_spans = {n: (a, end - a) for n, (a, end, *_) in VMIN.items()}
    vmin_spans.update({"vrm192c::wr_vmin": (0x3adc90, 0x8d), "vrm192c::wr_vmin2": (0x3addb0, 0x90),
                       "vrm192c::stopec": SPANS["vrm192c::stopec"], "vrm192c::startec": SPANS["vrm192c::startec"]})
    vmin_code = fixture(read, vmin_spans)
    vmin_rows = []
    for status in (0, 1):
        _, targets, images = routes[status]
        for name, (_, _, _, index, page) in VMIN.items():
            for user_input, count, reject_page, reject_word in (
                    ("", None, False, False), ("1000", 256, False, False), ("901", 230, False, False),
                    ("bad", 0, False, False), ("2000", 512, True, False), ("125", 32, False, True)):
                m = Vmin(vmin_code, read, qt, targets, images[index - 1], name, user_input,
                         reject_page, reject_word)
                assert m.run(name)["outcome"] == "next-dialog-control"
                used = 1 - page if reject_page else page
                expected = [] if count is None else [
                    ["gate", 0], ["select-page", 0x80, page, not reject_page, used],
                    ["write-word", 0x80, 0x2b, used, count, not reject_word], ["gate", 2]]
                assert m.events == expected
                assert m.stored == ({} if count is None or reject_word else {(0x80, used): count})
                vmin_rows.append(dict(b4_probe_status=status, button=name, vmin_edit=user_input,
                                      derived_refresh_target=targets[index], base_writer_target=images[index - 1][8],
                                      events=m.events))
    rows, examples = [], {}
    initial = (0xf123, 0xf234, 0xf345, 0xf456)

    def case(name, status=0, words=initial, *, expect=None, edits=None, witness=False, **args):
        board = routes[status][0]
        m = Board(code, read, qt, board, words, edits=() if edits is None else edits, **args)
        outcome = m.run("w890_mb::refresh" if edits is None else "w890_mb::on_pushButton_2_clicked",
                        instruction_limit=65536)["outcome"]
        labels = list(m.labels.values())
        if expect is None:
            assert labels == ["prior-" + n for n in LABELS] and not m.qt_calls and m.gate == 0
            if args.get("absent_b0"):
                assert outcome == "capture-ended-before-B0-voltage-block" and not m.accesses
                assert m.events[-2:] == [["write-block", 0xb0, 0xcd, [0, 0, 0, 32]],
                                         ["read-block", 0xb0, 0xcd, 4]]
            else:
                index, reg = args["missing"]
                assert outcome == "capture-ended-before-EC-data-" + str(reg)
                assert len(m.accesses) == index + 1 and m.accesses[-1]["read_bytes"] == ([] if reg == 4 else [4])
        else:
            assert outcome == "returned" and m.gate == 2 and labels == list(map(str, expect)), name
            assert len(m.qt_calls) == 19 and [o for o in m.qt_calls if o in LABEL_OFFSETS] == list(LABEL_OFFSETS)
            assert [w["address"] for w in m.accesses] == [board[0], board[1], board[1], board[2]]
            assert all(w["read_bytes"] == [4, 5] for w in m.accesses)
        assert m.message == ([] if edits is None else ["Write", "Applied!"])
        if edits is not None:
            assert [e[0] for e in m.events if e[0] in ("write-word", "information", "read-word")] == (
                ["write-word"] * sum(text != "" for text in edits) + ["information"] + ["read-word"] * len(m.accesses))
        record = dict(case=name, b4_probe_status=status, outcome=outcome, labels=labels,
                      qt_label_writes=len(m.qt_calls), open_ec_gate=m.gate == 0)
        record["input"] = {"initial_ocp_words": list(words), **args}
        if edits is not None:
            record.update(edits=list(edits), writes=[e[1:] for e in m.events if e[0] == "write-word"],
                          information=m.message)
        if witness:
            examples[name] = dict(initial_words=list(words), captures=m.events, EC_word_reads=m.accesses)
        rows.append(record)
        return m

    for status in routes:
        case("same-words-different-window-" + hex(status), status, expect=(291, 62004, 837, 1110), witness=True)
    for word in (0x0000, 0x0001, 0x0bff, 0x0c00, 0x0fff, 0x1000, 0x8000, 0xf123, 0xffff):
        case("identical-four-words-" + hex(word), words=(word,) * 4,
             expect=(word & 4095, word, word & 4095, word & 4095))
    case("B4-responds-no-B0-voltage-block", absent_b0=True, witness=True)
    for status in (0, 1):
        for i in range(4):
            for reg in (4, 5):
                case(f"cut-{status}-{i}-ec{reg}", status, missing=(i, reg), witness=(status, i, reg) == (0, 1, 5))
    for busy, attempts, polls, delays in ((0, 1, 1, 0), (49, 1, 50, 49), (50, 2, 52, 50),
                                         (51, 1, 52, 51), (52, 1, 52, 51)):
        m = case("B0-ocp-status-busy-" + str(busy), busy=(1, busy), expect=(291, 62004, 837, 1110), witness=True)
        word = m.accesses[1]
        assert (word["launches"], word["polls"], word["delays"]) == (attempts, polls, delays)
    case("read-reject-first-B0-page-select", reject_select=(1,), expect=(291, 0xf345, 837, 1110), witness=True)
    case("read-reject-second-B0-page-select", reject_select=(2,), expect=(291, 62004, 0x234, 1110))
    for status in (0, 1):
        for mask in range(16):
            rejected = [i for i in range(4) if mask & (1 << i)]
            inputs = ("8193", "8194", "8195", "8196")
            expected = [initial[i] if i in rejected else int(inputs[i]) for i in range(4)]
            expected = [v if i == 1 else v & 4095 for i, v in enumerate(expected)]
            case(f"write-acceptance-{status}-{mask:02x}", status, edits=inputs, reject_write=rejected,
                 expect=expected, witness=(status == 0 and mask in (0, 6, 15)))
    case("invalid-uint-and-low16", edits=("-1", "65537", "4294967295", "4294967296"),
         expect=(0, 1, 4095, 0), witness=True)
    case("only-second-edit", edits=("", " \t+061731 ", "", ""), expect=(291, 61731, 837, 1110))
    case("all-edits-empty", edits=("",) * 4, expect=(291, 62004, 837, 1110))
    case("word-written-to-retained-B0-page", edits=("", "9028", "", ""), reject_select=(0,),
         expect=(291, 62004, 0x344, 1110), witness=True)
    case("writes-acknowledged-then-refresh-cut", edits=("1", "2", "3", "4"), missing=(1, 4), witness=True)
    decoder = Cs(CS_ARCH_X86, CS_MODE_64)
    refs = (0xa3ebbd, 0xa3ebc6, 0xa3ebdd, 0xa3e192, 0x3cc164, 0x3cc1c0, 0x3cc1db,
            0xa3e203, 0xa3e210, 0xa3e21d, 0xa3e22a, 0xa3e24f, 0xa3e25c,
            0xa3e4a6, 0xa3e4ed, 0xa3e5cb, 0xa3e615, 0x3ad1c6, 0x3af203, 0x3af214, 0x3af220,
            0x3aed06, 0x3aed17, 0x3aed23, 0x3aed4b, 0x3a42c0, 0x3a42e5, 0x3a42fa, 0x3a430b,
            0xa3fb71, 0xa3fb7b, 0xa3fc08, 0xa3fdaf, 0xa3fe3c, 0x3af03e, 0x3af042, 0x3af045,
            0x3af131, 0x3af135, 0x3af138, 0xa3fec8, 0xa3ff14, 0xa47a04, 0xa47bc0, 0xa47f76,
            0xa481ab, 0xa4a61e, 0xa4b2f9, 0xa4b759, 0xa4c013, 0x3adca8, 0x3adcea, 0x3add02,
            0x3addc8, 0x3ade0d, 0x3ade25)
    instructions = []
    for pc in refs:
        i = next(decoder.disasm(read(pc, 15), pc, count=1))
        instructions.append(dict(rva=hex(pc), bytes=i.bytes.hex(), instruction=f"{i.mnemonic} {i.op_str}"))
    spans = {fn["symbol"]: fn for fn in code["functions"] + vmin_code["functions"]}
    functions = [dict(name=fn["symbol"], rva=hex(fn["address"]), size=fn["size"], sha256=fn["code_sha256"])
                 for fn in spans.values()]
    return dict(schema=1, platform="W890", track="B", source_elf_sha256=w890.base.SOURCE_SHA,
                module="Original OCTool 1.5.06 Linux ELF x86-64, image base zero", hardware_accessed=False,
                functions=functions, instructions=instructions, bindings=ui_bindings(read),
                independent_vmin_bindings=dialog_vmin_bindings(read),
                legacy_quirk=[dict(id="w890_vrm1929_ocp2_retains_high_nibble", rva="0x3aed4b",
                    compared_rva="0x3af220", witness="identical-four-words-0xf123",
                    observation="Page 1 returns the complete EC word. Both page-0 readers mask off bit 15:12."),
                    dict(id="w890_dialog_vmin_uses_base_address_80", rva="0x3adca8", page1_rva="0x3addc8",
                         observation="Independent FAON, FIVRA and EHV VMin slots call inherited vrm192c writers "
                         "that use base member +8 (0x80). Their independent gamer refresh reads +0x20a (A4/A8).",
                         related="w890_mc_apply_writes_base_0x80_refreshes_0xac")],
                constructor_pairs=[dict(b4_status=s, motherboard=m, independent_vrm=d,
                                        board_base_members=[160, 128, 128, 128],
                                        dialog_base_derived_members=[[i[8], i[0x20a]] for i in images])
                                   for s, (m, d, images) in routes.items()],
                motherboard_cases=rows, transaction_witnesses=examples, independent_dialog_cases=dialog,
                independent_vmin_cases=vmin_rows,
                original_instruction_case_count=len(rows) + len(dialog) + len(vmin_rows) + 2 * len(routes),
                count_basis=dict(motherboard=len(rows), independent_dialog=len(dialog),
                                 independent_vmin=len(vmin_rows), separate_constructors=2 * len(routes)),
                scope=["Original panel functions, complete parent dispatch, controller OCP routines and read-word "
                       "polling run on synthetic memory. Non-OCP voltage/load-line callbacks return sentinels "
                       "except the first missing B0 voltage block, which executes the original rd_vcore2.",
                       "EC page selection and word writes use an explicit accept/discard mock. Word reads execute "
                       "the original EC RAM work-register loop; missing low/high data is a capture boundary. "
                       "Physical bank 4, index 0 is logged as gate; other commands use work registers in bank 0.",
                       "Apply executes original QString::toUInt and both board functions. QLabel formatting, "
                       "message display and Qt object storage are simulated. Each independent dialog case runs "
                       "the A4 dual reader or the A8 refresh/reader with its original symbols and mock EC input.",
                       "Each independent-window VMin button runs from the original slot entry to the next control "
                       "with the controller bytes produced by the original constructor, original QString::toUInt "
                       "and a pow mock restricted to 2**-8. The lower board OCP mock and these VMin runs use "
                       "separate simulated devices."],
                r6="Follow w890_mb rd_vcore2 past the first page-1 0xcd block: compare its short vector "
                   "and alternate VOUT_MODE branch against the later independent OCP reads.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", type=Path)
    output = parser.add_mutually_exclusive_group()
    output.add_argument("--output", type=Path)
    output.add_argument("--check", type=Path)
    args = parser.parse_args()
    report = investigate(args.elf)
    data = (json.dumps(report, indent=2, ensure_ascii=False) + "\n").encode()
    if args.check and args.check.read_bytes() != data:
        raise SystemExit("W890 R5 motherboard/dialog evidence differs")
    if args.output:
        args.output.write_bytes(data)
    if args.output or args.check:
        print(report["original_instruction_case_count"], "W890 original instruction cases verified")
    else:
        print(data.decode(), end="")


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Replay the four 0xbc edits together in OCTool 1506's W790 second Apply slot."""

import argparse
from dataclasses import asdict, dataclass
import hashlib
import json
from pathlib import Path
import runpy
import struct

from unicorn import x86_const as x86


HERE = Path(__file__).resolve().parent
ocp = runpy.run_path(str(HERE / "replay-r4-w790-faon-ehv-ocp.py"))
ll, base = ocp["ll"], ocp["base"]
OriginalQt = runpy.run_path(str(HERE / "replay-tr5-qt-loadline-input.py"))["OriginalQt"]
require = ocp["require"]

# Call sites, in slot order. The inner LL word selectors are separate bus writes.
SELECTS = (0x3c49d3, 0x3c4ae8, 0x3b8633, 0x3b8654, 0x3b87a0, 0x3b8813,
           0x3b84f1, 0x3b8594, 0x3b86da, 0x3b872d)
REQUESTED = (0, 0, 1, 0, 0, 1, 0, 1, 0, 1)
WRITES = (0x3c4ac1, 0x3c4afa, 0x3b8665, 0x3b87b1, 0x3b8824)
READS = (0x3b84ff, 0x3b85a2, 0x3b86e8, 0x3b873b)
INPUTS = (0x188, 0x190, 0x198, 0x1a0)
LABELS = (0x1b8, 0x1c0, 0x1c8, 0x1d0)
PUBLISH_CALLS = (0xa2c847, 0xa2c891, 0xa2c8db, 0xa2c925)
PRIOR = (2, 5, 81, 82)
DEFAULT = ("4", "7", "701", "802")
NUMBERS = {"4": 4, "5": 5, "7": 7, "701": 701, "802": 802, " ": 0, "bad": 0, "-1": 0,
           "1": 1, "2": 2, "8": 8, "9": 9, "3070": 3070, "3071": 3071, "3072": 3072,
           "4294967295": 4294967295, "4294967296": 0, "\t+0004\r": 4, "12.5": 0}
PATCH = bytes.fromhex("60 70 60 aa")


@dataclass(frozen=True)
class Case:
    edits: tuple = DEFAULT
    initial_page: int = 0
    rejected_selects: int = 0
    rejected_writes: int = 0
    f2_lengths: tuple = (20, 20)
    stop_before_read: int = -1


def blocks(case):
    return [bytes((0x40 * page + n) & 255 for n in range(length))
            for page, length in enumerate(case.f2_lengths)]


class EndOfObservation(Exception):
    """A capture ends before the return word. This is separate from a native range error."""


class CombinedPanel(ocp["OcpPanel"]):
    def execute(self, case):
        self.case = case
        self.page = case.initial_page
        self.words = list(ocp["LL_WORDS"])
        self.ocp = list(ocp["INITIAL"])
        self.blocks = blocks(case)
        self.edits = dict(zip(INPUTS, case.edits))
        self.widgets = {offset: str(value) for offset, value in zip(LABELS, PRIOR)}
        self.events.clear()
        self.trace = []
        self.strings.clear()
        self.fault = None
        try:
            self.invoke(2)
        except EndOfObservation:
            require(self.trace[-1][0] == "waiting", "unexpected observation boundary")
        return self.trace, self.page, self.words, self.ocp, self.blocks, [int(self.widgets[k]) for k in LABELS]

    def bus(self, cpu, pc, *_):
        ret, = struct.unpack("<Q", cpu.mem_read(cpu.reg_read(x86.UC_X86_REG_RSP), 8))
        caller = ret - 5
        if pc == ocp["SELECT"]:
            slot = SELECTS.index(caller)
            request = cpu.reg_read(x86.UC_X86_REG_DL)
            require(cpu.reg_read(x86.UC_X86_REG_DIL) == 0xbc and cpu.reg_read(x86.UC_X86_REG_SIL) == 0
                    and request == REQUESTED[slot], "unexpected controller, selector or page")
            accepted = not bool(self.case.rejected_selects & (1 << slot))
            if accepted:
                super().bus(cpu, pc)
            self.trace.append(("select", slot, request, accepted, self.page))
            return
        if pc == ll["READ_BLOCK"]:
            require(caller == 0x3c49e9, "unexpected block reader")
            self.block = self.blocks[self.page]
        if pc in (ll["WRITE_BLOCK"], ocp["WRITE"]):
            slot = WRITES.index(caller)
            self.persist = not bool(self.case.rejected_writes & (1 << slot))
            self.accepts = (self.persist, self.persist)
        if pc == ocp["READ"] and READS.index(caller) == self.case.stop_before_read:
            self.trace.append(("waiting", self.case.stop_before_read, self.page))
            raise EndOfObservation()
        super().bus(cpu, pc)
        event = self.events[-1]
        self.trace.append(event)
        if pc == ll["WRITE_BLOCK"] and self.persist:
            self.blocks[self.page] = self.block

    def qt_call(self, cpu, pc, *args):
        super().qt_call(cpu, pc, *args)
        if pc == ll["QMESSAGE_INFO"]:
            self.trace.append(self.events[-1])
        if pc == base["LABEL_TEXT"]:
            offset = cpu.reg_read(x86.UC_X86_REG_RDI) - base["WIDGETS"]
            if offset in LABELS:
                label = LABELS.index(offset)
                ret, = struct.unpack("<Q", cpu.mem_read(cpu.reg_read(x86.UC_X86_REG_RSP), 8))
                require(ret == PUBLISH_CALLS[label] + 5, "unexpected source for the published label")
                self.trace.append(("publish", label, int(self.widgets[offset])))

    def bounds(self, cpu, pc, *args):
        super().bounds(cpu, pc, *args)
        self.trace.append(self.events[-1])


def expected(case):
    """Independent protocol expectation, including the device page retained after a discarded select."""
    page = case.initial_page
    words = list(ocp["LL_WORDS"])
    ocps = list(ocp["INITIAL"])
    f2 = blocks(case)
    labels = list(PRIOR)
    trace = []

    def select(slot):
        nonlocal page
        accept = not bool(case.rejected_selects & (1 << slot))
        if accept:
            page = REQUESTED[slot]
        trace.append(("select", slot, REQUESTED[slot], accept, page))

    def result():
        return trace, page, words, ocps, f2, labels

    for edit, text in enumerate(case.edits):
        if not text:
            continue
        value = NUMBERS[text]
        trace.append(("ec", 0))
        if edit < 2:
            select(2 * edit)
            if edit == 0:
                size = len(f2[page])
                trace.append(("read_f2", page, 20, size))
                if size < 14:
                    trace.append(("range_error", max(10, size), size))
                    return result()
                patched = f2[page][:10] + PATCH + f2[page][14:]
                trace.append(("write_f2", page, 20, patched.hex()))
                if not case.rejected_writes & 1:
                    f2[page] = patched
            select(2 * edit + 1)
            word = ll["WORDS"][value - 1] if 2 <= value <= 8 else ll["WORDS"][0]
            trace.append(("write_word", page, word))
            if not case.rejected_writes & (2 << edit):
                words[page] = word
        else:
            select(edit + 2)
            raw = min(value, 3071)
            trace.append(("write_ocp", page, raw))
            if not case.rejected_writes & (2 << edit):
                ocps[page] = raw
        trace.append(("ec", 2))
    trace.append(("information", "Write", "Applied!"))
    pending = []
    for slot in range(4):
        trace.append(("ec", 0))
        select(6 + slot)
        if slot == case.stop_before_read:
            trace.append(("waiting", slot, page))
            return result()
        if slot < 2:
            trace.append(("read_word", page, words[page]))
            pending.append(1 + sum(words[page] <= threshold for threshold in ll["THRESHOLDS"]))
        else:
            trace.append(("read_ocp", page, ocps[page]))
            pending.append(ocps[page] & 0xfff)
        trace.append(("ec", 2))
    labels[:] = pending
    trace.extend(("publish", i, value) for i, value in enumerate(labels))
    return result()


def call_record(image, site, target, base_address=0):
    ins = image.read(site, 5)
    require(ins[0] == 0xe8 and site + 5 + struct.unpack_from("<i", ins, 1)[0] == target,
            f"unexpected native call at {site:#x}")
    return {"rva": hex(site - base_address), "bytes": ins.hex(), "target_rva": hex(target - base_address)}


def f2_evidence(elf):
    # Both signed-level branches visit the same four vector indices and write the same bytes.
    records = []
    for site, encoded, operation in (
            (0x3c49fa, "83fb047f61", "cmp ebx,4; jg second block-patch branch"),
            (0x3c4a09, "c6400a60", "first branch: vector[10] = 0x60"),
            (0x3c4a1f, "c6400b70", "first branch: vector[11] = 0x70"),
            (0x3c4a35, "c6400c60", "first branch: vector[12] = 0x60"),
            (0x3c4a6a, "c6400a60", "second branch: vector[10] = 0x60"),
            (0x3c4a80, "c6400b70", "second branch: vector[11] = 0x70"),
            (0x3c4a96, "c6400c60", "second branch: vector[12] = 0x60"),
            (0x3c4aac, "c6400daa", "joined branch: vector[13] = 0xaa")):
        code = bytes.fromhex(encoded)
        require(elf.read(site, len(code)) == code, "F2 vector patch instruction changed")
        records.append({"rva": hex(site), "bytes": encoded, "operation": operation})
    return records


def cases():
    for page in (0, 1):
        for mask in range(1 << len(SELECTS)):
            name = {0: "all_accept", 1: "faon_f2_on_previous_page", 8: "ehv_word_on_requested_page",
                    0x3ff: "all_selects_discarded"}.get(mask) if page else None
            yield "page_selects", name, Case(initial_page=page, rejected_selects=mask)
    for mask in range(1 << len(WRITES)):
        for selects in (0, 9):
            name = "no_words_or_block_retained" if mask == 31 and selects == 0 else None
            yield "independent_writes", name, Case(initial_page=1, rejected_selects=selects, rejected_writes=mask)
    for mask in range(16):
        edits = tuple(text if mask & 1 << i else "" for i, text in enumerate(DEFAULT))
        name = "no_edits" if not mask else "skip_faon_without_f2" if mask == 14 else None
        yield "empty_edits", name, Case(edits=edits, f2_lengths=(0, 20))
    for level in ("4", "5"):
        for page in (0, 1):
            for size in range(22):
                lengths = (20, size) if page else (size, 20)
                name = f"f2_{size}_on_page_{page}" if level == "4" and (size, page) in ((13, 1), (14, 0), (21, 1)) else None
                yield "f2_boundaries", name, Case(edits=(level, *DEFAULT[1:]), initial_page=1,
                                                  rejected_selects=page, f2_lengths=lengths)
    for edits in ((" ", "bad", "-1", "12.5"), ("1", "9", "3071", "3072"),
                  ("4294967295", "4294967296", "4294967295", "4294967296"),
                  ("\t+0004\r", "8", "3070", "3071"), ("2", "1", "", "8")):
        yield "qt_numeric_boundaries", None, Case(edits=edits)
    for read in range(4):
        for selects in (0, 0x3ff):
            name = "notice_before_last_return" if read == 3 and not selects else None
            yield "refresh_capture_boundaries", name, Case(initial_page=1, rejected_selects=selects,
                                                           stop_before_read=read)


def canonical(value):
    return json.dumps(value, sort_keys=True, ensure_ascii=True, separators=(",", ":")).encode("ascii")


def replay(elf, pe, qt):
    panel = CombinedPanel(elf, qt)
    counts, digests, witnesses = {}, {}, {}
    for group, name, case in cases():
        observed = panel.execute(case)
        require(observed == expected(case), f"{group}: {case} gave {observed}")
        trace, page, words, ocps, f2, labels = observed
        record = {"input": asdict(case), "trace": trace, "final_page": page, "loadline_words": words,
                  "ocp_words": ocps, "device_f2_hex": [block.hex() for block in f2], "label_44_to_47": labels}
        digest = digests.setdefault(group, hashlib.sha256())
        digest.update(canonical(record) + b"\n")
        counts[group] = counts.get(group, 0) + 1
        if name:
            witnesses[name] = record
    apply_calls = ((0xa2dd57, 0x3c4bd0), (0xa2dde4, 0x3b8610), (0xa2de7a, 0x3b8760),
                   (0xa2df10, 0x3b87d0), (0xa2dfa0, ll["QMESSAGE_INFO"]), (0xa2dfec, 0xa2c390))
    refresh_calls = ((0xa2c496, 0x3b84d0), (0xa2c4a3, 0x3b8570), (0xa2c4ca, 0x3b86c0), (0xa2c4d7, 0x3b8710))
    pe_calls = ((0xd5b0e8, 0x4486e0), (0xd5b14f, 0x446fb0), (0xd5b1be, 0x448f30), (0xd5b22d, 0x4494c0),
                (0xd5b2cd, 0xd5b990), (0xd5ba81, 0x4382f0), (0xd5ba8d, 0x436bd0),
                (0xd5bab1, 0x439350), (0xd5babd, 0x439810))
    return {
        "platform": "W790", "track": "B", "hardware_accessed": False,
        "command": "python -B analysis/tools/replay-r5-w790-b.py --elf ORIGINAL_ELF --windows Tool.exe "
                   "--check docs/validation/r5-w790-b-rea.json",
        "scope": "Execute the pinned ELF Qt metacall, Apply, QString::toUInt, controller helpers and refresh. "
                 "The other four edits on the 0xbe object are empty. The bus and Qt widget storage are simulated. "
                 "F2 length is injected at the vector interface, whose native EC reader normally returns 20 bytes. "
                 "A stopped refresh is an observation before return, not a native short-word exception. "
                 "Only the ELF is dynamically executed; Windows records verify direct call-site correspondence.",
        "elf": {"module": "OCPak_1506/octool-linux/octool", "image_base": "0x0", "sha256": base["ELF_SHA"],
                "functions": ocp["describe"](elf, {**ll["ELF_FUNCTIONS"], **ocp["ELF"]}),
                "apply_calls": [call_record(elf, a, t) for a, t in apply_calls],
                "refresh_reads": [call_record(elf, a, t) for a, t in refresh_calls],
                "label_set_text": [call_record(elf, a, base["LABEL_TEXT"]) for a in PUBLISH_CALLS],
                "selector_calls_in_bit_order": [call_record(elf, a, ocp["SELECT"]) for a in SELECTS],
                "data_write_calls_in_bit_order": [call_record(elf, a, ll["WRITE_BLOCK"] if i == 0 else ocp["WRITE"])
                                                   for i, a in enumerate(WRITES)],
                "f2_read": call_record(elf, 0x3c49e9, ll["READ_BLOCK"]),
                "f2_patch_instructions": f2_evidence(elf)},
        "windows": {"module": "OCPak_1506/Tool.exe", "image_base": hex(ocp["PE_BASE"]), "sha256": base["PE_SHA"],
                    "calls": [call_record(pe, a + ocp["PE_BASE"], t + ocp["PE_BASE"], ocp["PE_BASE"]) for a, t in pe_calls]},
        "input_widget_order": ["lineEdit_20", "lineEdit_21", "lineEdit_22", "lineEdit_23"],
        "label_order": ["label_44", "label_45", "label_46", "label_47"],
        "counts": counts, "original_instruction_cases": sum(counts.values()),
        "ordered_trace_sha256": {group: digest.hexdigest() for group, digest in digests.items()},
        "legacy_quirk": {
            "w790_faon_f2_and_word_can_land_on_different_pages": "When the first FAON page select is discarded "
                    "with page 1 active, the FAON F2 read/patch/write changes page 1. The second select can still "
                    "move the following 0x28 word write to page 0. A short F2 on the retained page aborts even "
                    "if the requested page has a complete block. The EC restore call has not run at the throw.",
            "mixed_ehv_loadline_page": "The EHV 0x28 helper requests page 1 then 0. If its second select is "
                    "discarded with page 1 active, its word reaches page 1 instead.",
            "applied_after_discard": "After all requested helpers return, even five discarded data transfers "
                    "do not prevent the Applied! notice. Refresh reads and publishes the effective device state."
        },
        "witnesses": witnesses,
        "r6": "Follow the remaining four 0xbe edits in front of the 0xbc quartet on the same second Apply. "
              "Test partial commits across the two controllers when the later 0xbc F2 range check throws."
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", type=Path, required=True)
    parser.add_argument("--windows", type=Path, required=True)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--check", type=Path)
    args = parser.parse_args()
    report = replay(ocp["Image"](args.elf, base["ELF_SHA"]), ocp["Image"](args.windows, base["PE_SHA"]), OriginalQt(args.elf))
    value = json.dumps(report, indent=2) + "\n"
    if args.check:
        require(args.check.read_bytes() == value.encode("utf-8"), "archived R5 W790 B replay differs")
    if args.output:
        args.output.write_bytes(value.encode("utf-8"))
    elif not args.check:
        print(value, end="")


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Verify WRX90E 1405 dual-page startup, indirect dispatch and bounded slot-5 service."""

import argparse
from collections import Counter
import hashlib
import json
from pathlib import Path
import runpy
import struct
from zipfile import ZipFile


HERE = Path(__file__).resolve().parent
R6 = runpy.run_path(str(HERE / "replay-r6-wrx90-a.py"))
R4 = R6["R4"]
require = R4["require"]
SOURCE = runpy.run_path(str(HERE / "check-r4-evidence.py"))["Source"]
DEFAULT_ZIP = HERE.parents[1] / "dist/octool-linux.zip"
DEFAULT_PE = HERE.parents[2] / "octool-windows/Tool.exe"
DEFAULT_CAP = (HERE.parents[2] / "BIOS-Parametrorum-Praedefinitorum" / "bios_raw"
               / "asus-pro-ws-wrx90e-sage-se" / "Pro-WS-WRX90E-SAGE-SE-ASUS-1405.CAP")
PORT0 = tuple(4 + 16 * i for i in range(8))
PORT1 = tuple(0x104 + 16 * i for i in range(5))
ENTRIES = (0xb3fe, 0xb7a0, 0xd01d)
TRAMPOLINES = {0x2100: 1, 0x2126: 4, 0x214b: 5, 0x2170: 6, 0x2195: 7}


def digest(data):
    return hashlib.sha256(data).hexdigest()


def receipt(rows):
    return digest(json.dumps(rows, separators=(",", ":"), sort_keys=True).encode("utf-8"))


def values(cpu, addresses):
    return [cpu.xram[address] for address in addresses]


class Replay(R6["MbecReplay"]):
    def __init__(self, image):
        super().__init__(image)
        self.instructions = 0

    def step(self):
        self.instructions += 1
        super().step()


def records(image, start, count):
    result = [tuple(image[p:p + 3]) for p in range(start, start + count * 3, 3)]
    require(image[start + 3 * count] == 0xff and len({row[0] for row in result}) == count
            and all(offset != 255 and and_mask == or_mask for offset, and_mask, or_mask in result),
            "terminated distinct full-byte replacement records")
    return result


def run_table(cpu, base, table, stop):
    prior = cpu.xram[base:base + 256]
    begin = len(cpu.access)
    cpu.execute(stop)
    actual = [(address, mode, byte) for _, address, mode, byte in cpu.access[begin:]
              if base <= address < base + 256]
    expected = []
    for offset, and_mask, or_mask in table:
        expected.extend([(base + offset, "read", prior[offset]),
                         (base + offset, "write", (prior[offset] & and_mask) | or_mask)])
    require(actual == expected, "original table read/write order or mask value")
    return len(actual) // 2


def startup_case(image, mode, page0, page1):
    """Observe startup from the checked-image entry, stopping before later board services."""
    require(len(page0) == 8 and len(page1) == 5, "fixed selector group shapes")
    cpu = Replay(image)
    cpu.xram[0x1801] = mode
    for address in range(0x200):
        cpu.xram[address] = (address * 23 + 0x5a) & 255
    for address, byte in zip(PORT0 + PORT1, list(page0) + list(page1)):
        cpu.xram[address] = byte
    cpu.put(0x1052, 0x171)
    R6["set_timer"](cpu, 0xa0, 0xce, 0xc4, 0x50, 0x4567)
    cpu.begin(0x2030)
    group = mode & 0x7f
    writes = [0, 0]
    if group == 0:
        cpu.execute(0x9a21)
        require(values(cpu, PORT0) == list(page0) and values(cpu, PORT1) == list(page1),
                "selected bytes changed before the tables")
        writes[0] = run_table(cpu, 0, records(image, 0xe16b, 100), 0x9a24)
        writes[1] = run_table(cpu, 0x100, records(image, 0xe298, 56), 0x9a27)
        stop = 0x9a42  # A661 has returned. The next call starts at this address.
        cpu.execute(stop)
        expected0 = [0x20, 0, 0, page0[3], 0, 0, 0xdf, 0]
        expected1 = [1, page1[1], 1, 0, 1]
    else:
        # 9ABD is the call to serial logging after the mode-one timer setup.
        stop = 0x9abd if group == 1 else 0x9ac0
        cpu.execute(stop)
        expected0, expected1 = list(page0), list(page1)
    require(values(cpu, PORT0) == expected0 and values(cpu, PORT1) == expected1,
            "fixed selector group after startup")
    require({0xd760, 0xd739, 0xc326, 0x99e9, 0xdcb4} <= cpu.visited
            and all((entry in cpu.visited) == (group == 0) for entry in (0xe034, 0xe042, 0xa661))
            and (0xd154 in cpu.visited) == (group <= 1) and cpu.visited.isdisjoint(ENTRIES),
            "normal startup edges")
    timer = R6["timer_state"](cpu)
    require(timer["counter"] == (0xf63b if group < 2 else 0x4567) and
            cpu.word(0x1052) == (0x150 if group == 0 else 0x171), "normal timer and channel endpoints")
    return dict(mode=mode, stop=hex(stop), before=[list(page0), list(page1)],
                after=[expected0, expected1], table_register_writes=writes,
                active=cpu.word(0x1052), timer=timer, instructions=cpu.instructions)


def selector_case(image, prior, fallback):
    cpu = Replay(image)
    for address in PORT0 + PORT1:
        cpu.xram[address] = prior
    if fallback:
        cpu.run(0x0340, 0x0d4f)
        require(cpu.direct[7] == 0x25 and cpu.direct[5] == 1, "boot table passed selector 25 and set-bit value")
        cpu.execute(0x03ed)
        address, pc, value = 0x0004, 0x0d84, prior | 0x20
    else:
        # Isolated ordinary register-group calculation. A normal caller passing selector 25 is unproved.
        cpu.direct[7] = 0x25
        cpu.run(0x9d79, 0x9daa)
        address, pc, value = 0x0104, 0x9da9, prior & 0xdf
    actual = [(site, addr, byte) for site, addr, kind, byte in cpu.access
              if kind == "write" and addr in PORT0 + PORT1]
    require(actual == [(pc, address, value)] and cpu.xram[address] == value
            and all(cpu.xram[p] == prior for p in PORT0 + PORT1 if p != address),
            "original selector byte/bit and unchanged neighbors")
    return dict(prior=prior, selector=0x25, written_address=hex(address), write_pc=hex(pc),
                written_value=value, instructions=cpu.instructions)


def far_routes(image):
    rows = []
    for site in range(0x2229, 0x2652, 5):
        code = image[site:site + 5]
        require(code[0] == 0x90 and code[3] == 0x21, "MOV DPTR and AJMP veneer")
        target = int.from_bytes(code[1:3], "big")
        trampoline = ((site + 5) & 0xf800) | ((code[3] & 0xe0) << 3) | code[4]
        cpu = Replay(image)
        cpu.run(site, target)
        bank = cpu.xram[0x0a03]
        require(0x4000 <= target < 0x8000 and bank == TRAMPOLINES[trampoline]
                and trampoline in cpu.visited and cpu.visited.isdisjoint(ENTRIES), "far trampoline target")
        rows.append(dict(site=hex(site), target=hex(target), bank=bank, instructions=cpu.instructions))
    return rows


def event_route(image, number):
    cpu = Replay(image)
    byte_address = 0xf900 + number // 8
    cpu.xram[byte_address] = 1 << (number % 8)
    cpu.direct[0xa8] = 0x82
    cpu.run(0xb0b8, 0x3000)
    cpu.step()  # JMP @A+DPTR from the selected three-byte CODE descriptor
    desc = 0xe441 + 3 * number
    require(image[desc] == 255 and cpu.pc == int.from_bytes(image[desc + 1:desc + 3], "big")
            and cpu.xram[byte_address] == 0 and cpu.direct[0xa8] == 0x82 and cpu.pc not in ENTRIES,
            "original event descriptor, cleared bit and restored interrupt enable")
    return dict(event=number, target=hex(cpu.pc), instructions=cpu.instructions)


def state_route(image, state):
    cpu = Replay(image)
    cpu.xram[0xfe38] = state
    arm = 0x84d9 + (state - 1) * 3 if 1 <= state <= 17 else None
    cpu.run(0x84be, arm if arm is not None else 0x8680)
    if arm is not None:
        cpu.step()
        require(image[arm] == 2 and cpu.pc == int.from_bytes(image[arm + 1:arm + 3], "big"),
                "original state jump-table target")
    require(cpu.pc not in ENTRIES, "standalone helper cannot be attributed to this first hop")
    return dict(state=state, target=hex(cpu.pc), instructions=cpu.instructions)


def service_case(image, phase, active, target, peer, explicit=None):
    """An optional explicit helper precedes an independently delivered original Timer0 interrupt."""
    cpu = Replay(image)
    cpu.put(0x1052, active)
    cpu.put(0xf76e, 0x144)
    cpu.put(0xf7ae, 0x120)
    cpu.put(0xf78e, 0x1ff)
    cpu.put(0xfded, target)
    cpu.xram[0xfdf3] = 0x20 | (0x10 if peer else 0)
    cpu.xram[0xf4d0] = 0x91
    cpu.put(0x1042, 0x140)
    cpu.put(0xfdeb, 0x150)
    mirror = 0x144
    if explicit is not None:
        entry, delta = explicit
        cpu.direct[7] = 5
        cpu.direct[4], cpu.direct[5] = divmod(delta, 256)
        cpu.run(entry)
        bound, direction = (0x120, -1) if entry == 0xb3fe else (0x1ff, 1)
        if (bound - active) * direction > 0:
            active += direction * min(abs(bound - active), delta)
            mirror = active
        require(cpu.word(0x1052) == active and cpu.word(0xf76e) == mirror and
                cpu.word(0xfded) == target and cpu.xram[0xfdf3] == (0x30 if peer else 0x20),
                "bounded direct helper preserves previous work")
        cpu.visited.clear()
        cpu.access.clear()
    cpu.xram[0xfe84] = phase
    cpu.run(0x800b)
    cpu.run(0xb0b8, 0xdf3f)
    after = active + max(-8, min(8, target - active))
    mask = (0x10 if peer else 0) | (0x20 if after != target else 0)
    # At 20DA the bit has already been cleared for a completed channel.
    writes = [(address, value) for pc, address, action, value in cpu.access
              if action == "write" and pc in (0x20da, 0xa5f9, 0x20e5)
              and address in (0x1052, 0x1053, 0xfdf3)]
    expected = ([(0xfdf3, mask)] if after == target else []) + [(0x1052, after >> 8), (0x1053, after & 255)]
    require(writes == expected and cpu.word(0x1052) == after and cpu.word(0xf76e) == mirror and
            cpu.word(0xfded) == target and cpu.xram[0xfdf3] == mask and
            cpu.xram[0xf4d0] == (0x91 if mask else 0x81) and cpu.word(0x1042) == (0x148 if peer else 0x140),
            "original bounded service, neighboring channel and completion-write order")
    require({0x800b, 0xdae6, 0xb0b8, 0xd96c, 0x3000, 0x8016, 0xb2ea, 0xdf39, 0x226a, 0x2033}
            <= cpu.visited and cpu.visited.isdisjoint(ENTRIES), "normal IRQ service entries")
    return dict(phase=phase, explicit=([hex(explicit[0]), explicit[1]] if explicit else None),
                active_before_service=active, queued=target, peer_pending=peer, active_after=after,
                mirror=mirror, pending_after=mask, writes=writes, instructions=cpu.instructions)


def sibling_case(image, site, value):
    cpu = Replay(image)  # bank 1
    cpu.put(0x1516, 0x100)
    cpu.put(0xf75a, 0x100)
    cpu.put(0xf746, 0x1ff)
    cpu.put(0x1052, 0x155)
    cpu.put(0xf732, 0x102)
    cpu.put(0xfe6b, value)
    cpu.run(site, 0x48ae if site == 0x48a4 else 0x49c4)
    observed = cpu.word(0x1516)
    expected = 0x1e0 if site == 0x48a4 else value
    require({0x5db3, 0x6709, 0x674a} <= cpu.visited and cpu.visited.isdisjoint(ENTRIES)
            and observed == expected and cpu.word(0xf732) == expected and cpu.word(0x1052) == 0x155,
            "bank-1 literal slot five uses separate 1500 channel family")
    return dict(site=hex(site), bank=1, written_word=observed, tmc_word=cpu.word(0x1052),
                instructions=cpu.instructions)


def application_words(module, start, stop, literal, first, second, callee, pinned_bytes):
    """Run only the UI's SSE conversion and byte packing. Stop at both writer calls."""
    from unicorn import UC_ARCH_X86, UC_MODE_64, Uc
    from unicorn import x86_const as x86

    fragment = module.read(start, stop - start)
    constant = module.read(literal, 8)
    require(fragment == bytes.fromhex(pinned_bytes) and constant == struct.pack("<d", 6.25),
            "fixed application scalar arithmetic and bank/register arguments")
    require(start + 8 + int.from_bytes(fragment[4:8], "little", signed=True) == literal,
            "RIP-relative divisor")
    for site in (first, second):
        call = module.read(site, 5)
        require(call[0] == 0xe8 and site + 5 + int.from_bytes(call[1:], "little", signed=True) == callee,
                "both calls address the original EC writer")
    machine = Uc(UC_ARCH_X86, UC_MODE_64)
    base = module.base
    for address, data in ((start, fragment), (literal, constant)):
        machine.mem_map((base + address) & ~0xfff, 0x1000)
        machine.mem_write(base + address, data)
    if module.name == "elf":
        xmm, bank, reg, payload = (x86.UC_X86_REG_XMM0, x86.UC_X86_REG_EDX,
                                   x86.UC_X86_REG_ESI, x86.UC_X86_REG_ECX)
    else:
        xmm, bank, reg, payload = (x86.UC_X86_REG_XMM6, x86.UC_X86_REG_R8,
                                   x86.UC_X86_REG_RDX, x86.UC_X86_REG_R9)
    results = []
    for edit in range(1800, 3200):
        machine.reg_write(xmm, int.from_bytes(struct.pack("<d", edit), "little"))
        writes = []
        for begin, end in ((start, first), (first + 5, second)):
            machine.emu_start(base + begin, base + end, count=24)
            require(machine.reg_read(x86.UC_X86_REG_RIP) == base + end, "original writer ABI boundary")
            writes.append(tuple(machine.reg_read(r) & 255 for r in (bank, reg, payload)))
        raw = edit * 4 // 25
        require(writes == [(3, 0x6e, raw >> 8), (3, 0x6f, raw & 255)], "original panel byte order")
        results.append(writes[0][2] * 256 + writes[1][2])
    return results, dict(sha256=digest(module.data), image_base=hex(base), rva=hex(start),
                         bytes=fragment.hex(), divisor=dict(rva=hex(literal), bytes=constant.hex()),
                         call_rvas=[hex(first), hex(second)], callee_rva=hex(callee))


def complete_chain(image, edit, emitted_word, phase):
    cpu = Replay(image)
    cpu.put(0x1052, 0x171)
    cpu.run(0x2030, 0x9a42)
    require(cpu.word(0x1052) == cpu.word(0xf76e) == 0x150, "startup initialized channel")
    cpu.transaction(0xff, 3)
    high, low = divmod(emitted_word, 256)
    cpu.transaction(0x6e, high)
    cpu.transaction(0x6f, low)
    mirror = cpu.transaction(0x6e) * 256 + cpu.transaction(0x6f)
    cpu.xram[0xfe84] = phase
    cpu.run(0x800b)
    cpu.run(0xb0b8, 0xdf3f)
    after = 0x150 + max(-8, min(8, emitted_word - 0x150))
    require(mirror == emitted_word and cpu.word(0x1052) == after and
            cpu.word(0xf76e) == emitted_word and bool(cpu.xram[0xfdf3] & 0x20) == (after != emitted_word)
            and {0x99e9, 0xe042, 0xa661, 0x80fe, 0x89dd, 0xa722, 0x3000, 0x2033} <= cpu.visited
            and cpu.visited.isdisjoint(ENTRIES), "two host writes, independent mirror read and first normal service")
    return dict(edit=edit, emitted_pair=[high, low], readback=mirror, phase=phase, active_after_one_service=after,
                pending_after=bool(cpu.xram[0xfdf3] & 0x20), instructions=cpu.instructions)


def host_evidence(image, linux_zip, windows):
    with ZipFile(linux_zip) as archive:
        elf = SOURCE("elf", archive.read("octool-linux/octool"))
    pe = SOURCE("windows", windows.read_bytes())
    linux_words, linux_record = application_words(
        elf, 0x9ceb5c, 0x9ceb99, 0x15cd120, 0x9ceb7f, 0x9ceb94, 0x4b2950,
        "f20f5e05bce5bf00f20f2cd8ba030000004c8dade8000000be6e0000004c89ef0fb6cfe8cc3daeff"
        "0fb6cbba030000004c89efbe6f000000e8b73daeff")
    pe_words, pe_record = application_words(
        pe, 0xce6241, 0xce6274, 0xf912b0, 0xce625e, 0xce626f, 0x4d75e0,
        "f20f5e3567b02a00f20f2cde440fb7cb6641c1e90841b003b26e488bcee87d137fff"
        "440fb6cb41b003b26f488bcee86c137fff")
    require(linux_words == pe_words, "independent original application editions")
    chains = [complete_chain(image, edit, linux_words[edit-1800], phase)
              for edit in (1800, 1801, 1875, 2049, 2050, 2099, 2100, 2106, 2107, 2149, 2150, 2157, 2400, 3199)
              for phase in (1, 3)]
    return dict(linux=linux_record, windows=pe_record, paired_edit_integers=len(linux_words),
                original_conversion_cases=2 * len(linux_words), execution_segments=4 * len(linux_words),
                distinct_raw_words=len(set(linux_words)),
                extent=[1800, 3199], paired_raw_be16_sha256=digest(b"".join(w.to_bytes(2, "big") for w in linux_words)),
                method="Unicorn executes each edition's original DIVSD, CVTTSD2SI and argument packing up "
                       "to each of the two writer calls. The next slice starts after the first callback. "
                       "The numerical edit has already been parsed. No native application/backend is invoked. "
                       "The 6.25 literal describes panel encoding only."), chains


def occurrences(image, pattern):
    start = 0
    result = []
    while (offset := image.find(pattern, start)) != -1:
        result.append(offset)
        start = offset + 1
    return result


def relative_candidates(image, target):
    # Relative offsets are signed bytes, based on the PC after the complete instruction.
    two = {0x40, 0x50, 0x60, 0x70, 0x80, *range(0xd8, 0xe0)}
    three = {0x10, 0x20, 0x30, 0xd5, *range(0xb4, 0xc0)}
    result = []
    for site in range(target - 131, target + 129):
        opcode = image[site]
        if opcode not in two and opcode not in three:
            continue
        size = 2 if opcode in two else 3
        after = site + size
        if after + int.from_bytes(image[after - 1:after], "big", signed=True) == target:
            result.append(hex(site))
    return result


def literal_audit(image):
    hits = {}
    relative = {}
    split = {}
    for address in ENTRIES:
        hits[hex(address)] = {order: [hex(p) for p in occurrences(image, address.to_bytes(2, order))]
                              for order in ("big", "little")}
        relative[hex(address)] = relative_candidates(image, address)
        hi, lo = divmod(address, 256)
        patterns = [bytes(pair) for pair in ((0x7a, hi, 0x79, lo), (0x79, lo, 0x7a, hi),
                    (0x75, 0x83, hi, 0x75, 0x82, lo), (0x75, 0x82, lo, 0x75, 0x83, hi))]
        split[hex(address)] = {pattern.hex(): [hex(p) for p in occurrences(image, pattern)] for pattern in patterns}
    require(hits["0xb3fe"]["big"] == ["0x1c3d0", "0x1c4ea", "0x1c5d8", "0x1e377"] and
            hits["0xb3fe"]["little"] == ["0x918a", "0x106b8", "0x107e6"] and
            all(not hits[k][order] for k in ("0xb7a0", "0xd01d") for order in ("big", "little")),
            "unmodified whole-image pointer byte census")
    require(all(image[int(p, 16)-2:int(p, 16)+2] == bytes.fromhex("124ab3fe")
                for p in hits["0xb3fe"]["big"]), "LCALL 4AB3 / MOV R6,A operand-boundary matches")
    require(image[0x9189:0x918d] == bytes.fromhex("41feb300") and
            all(image[p-1:p+3] == bytes.fromhex("90feb3e0") for p in (0x106b8, 0x107e6)),
            "little-endian lookalikes")
    require(relative == {"0xb3fe": ["0xb38d"], "0xb7a0": [], "0xd01d": []}
            and image[0xb389:0xb39c] == b"=id, undefine vrmId"
            and image[0x163a8:0x163b1] == bytes.fromhex("7bff7ab3798912d867"),
            "relative branch candidate lies inside the string passed to logging in bank 5")
    require(all(not offsets for by_pattern in split.values() for offsets in by_pattern.values()),
            "unexpected split-immediate Keil R2:R1 or DPH:DPL candidate")
    slot_loads = occurrences(image, bytes.fromhex("7f05"))
    require(slot_loads == [0x48a9, 0x49bf, 0xd1a2, 0x10767, 0x19657, 0x1dcb3]
            and all(image[p + 2] == 0x12 for p in slot_loads), "literal R7=5 calls")
    return dict(contiguous_pointer_bytes=hits, relative_branch_byte_candidates=relative,
                relative_result="The sole candidate is ASCII 20 75 6E at B38D within the NUL-terminated "
                                "string at B389. Bank 5 passes FF:B389 to its diagnostic logger at file 163A8.",
                adjacent_split_register_immediates=split,
                b3fe_be="All four overlap the end of LCALL 4AB3 and MOV R6,A in bank 7.",
                b3fe_le="MBEC 106B8 and 107E6 are the XDATA operand of MOV DPTR,#FEB3 followed by MOVX. "
                         "918A occurs inside a 41 FE B3 00 record. No transfer from that record was observed.",
                immediate_r7_5=[dict(file_offset=hex(p), next_lcall=hex(int.from_bytes(image[p+3:p+5], "big")))
                                for p in slot_loads],
                direct_exact_entry=[R6["transfers"](image, entry) for entry in ENTRIES],
                limits="This inventory does not exhaust split/computed pointers, external producers, "
                       "interior entries, paths beyond the audited first hops or unobserved state.")


ANCHORS = (
    (0x2030, "02d760", "checked-image entry"), (0xd760, "02d739", "common reset trampoline"),
    (0xd739, "02c326", "runtime startup"), (0xc335, "1299e9", "enter startup"),
    (0x99f7, "901801e0547f", "mask startup mode"),
    (0x9a21, "12e03412e042", "two consecutive table calls"),
    (0xe034, "7a00790012dd017ae1796b02add8", "XDATA base 0000, CODE E16B"),
    (0xe042, "7a01790012dd017ae2799802add8", "XDATA base 0100, CODE E298"),
    (0xdd01, "7b0190fb63122f937bff22", "store XDATA pointer, select CODE input"),
    (0xae27, "e05fff", "AND with table byte"), (0xae3b, "122b2c4fff", "read OR byte and combine"),
    (0xae5a, "ef122b9e", "write destination byte"),
    (0xe2a4, "040101", "XDATA 0104"), (0xe2ce, "240101", "XDATA 0124"),
    (0xe2f8, "340000", "XDATA 0134"), (0xe322, "440101", "XDATA 0144"),
    (0xe340, "ff", "second table terminator"), (0x9a39, "12d15412226012a661", "start Timer0 and initialize channels"),
    (0x0a31, "0025", "fallback slot-five CODE selector"),
    (0x039f, "740193ff7d01120d4f", "read selector from CODE, set one bit"),
    (0x0d80, "d082d083f022", "write the first-page selector byte"),
    (0x9d85, "ff131313541f129652", "second-page selector group calculation"),
    (0x9652, "2400f582e43401f58322", "offset group into page 0100"),
    (0x9da1, "d8fcf45ed082d083f0", "clear selected second-page bit"),
    (0x225b, "905db32100", "bank-1 far veneer to sibling channel handler"),
    (0x48a9, "7f05125db3", "slot 5 to bank-1 handler"), (0x49bf, "7f05125db3", "second sibling call"),
    (0x6709, "25e025e0fd2402f582e43415f583e05401", "XDATA 1502 plus four times channel, nine-bit word"),
    (0x1dcb3, "7f0512a722", "bank 7 index 24 to TMC slot 5"),
    (0xe444, "ff8016", "event one callback"), (0x2ffb, "8a838982e473", "indirect jump via DPTR"),
    (0x84d9, "028603", "state one first hop"),
    (0xb300, "12df39", "phase one calls service wrapper"),
    (0xb30d, "12df39", "phase three calls service wrapper"),
    (0xdf39, "12226a122033", "bank-1 sibling call then common slot service"),
    (0x20d7, "90fdf3f0", "completed slot clears pending mask"),
    (0x20db, "ecffe912a5eb12a612edf0", "write next active word, high byte first"),
    (0xb3fe, "90fea412a651", "explicit decrement entry"),
    (0xb7a0, "90fe9f12a651", "explicit increment entry"),
    (0xd01d, "ad07ac06a988ab89aaa8", "explicit Timer0 borrowing entry"),
    (0xd047, "308dfd", "only raw JNB TF0 prefix in this image"),
    (0xb389, "3d69642c20756e646566696e652076726d496400", "relative-looking bytes in text"),
    (0x163a8, "7bff7ab3798912d867", "bank 5 sends the B389 CODE string to the logger"),
)


def build(cap, linux_zip=DEFAULT_ZIP, windows=DEFAULT_PE):
    image = R4["firmware"](cap)[0]
    anchors = []
    for offset, body, meaning in ANCHORS:
        size = len(bytes.fromhex(body))
        require(image[offset:offset+size].hex() == body, f"anchor {offset:#x} ({meaning})")
        anchors.append(dict(rva=hex(offset), bytes=body, instruction_or_data=meaning))
    starts = []
    modes = [(mode, (mode * 17 + 0x3b) & 255, 31) for mode in range(256)]
    modes += [(mode, seed, stride) for mode in (0, 128)
              for seed, stride in ((0, 0), (255, 0), (32, 0), (223, 0), (0x55, 19), (0xaa, 37))]
    for mode, seed, stride in modes:
        inputs = [(seed + stride * n) & 255 for n in range(13)]
        starts.append(startup_case(image, mode, inputs[:8], inputs[8:]))
    seeds = [0, 1, 0x1f, 0x20, 0x55, 0xaa, 0xdf, 0xff]
    fallback = [selector_case(image, prior, True) for prior in seeds]
    page1_helper = [selector_case(image, prior, False) for prior in seeds]
    far = far_routes(image)
    events = [event_route(image, n) for n in range(32)]
    states = [state_route(image, n) for n in range(256)]
    # All active/target words in this study are inside the fixed board's ordinary raw range.
    normal = [service_case(image, phase, a, t, peer) for phase in (1, 3) for peer in (False, True)
              for a, t in ((0x151, 0x120), (0x151, 0x148), (0x150, 0x148), (0x14f, 0x148),
                           (0x148, 0x148), (0x148, 0x14f), (0x148, 0x150), (0x148, 0x151),
                           (0x148, 0x1ff))]
    explicit = [service_case(image, 1, a, t, False, (entry, delta)) for entry in ENTRIES[:2]
                for a, t in ((0x120, 0x130), (0x150, 0x150), (0x1ff, 0x1ef)) for delta in (0, 1, 8, 0x20)]
    siblings = [sibling_case(image, site, 0x17b) for site in (0x48a4, 0x49ba)]
    borrows = [R6["borrow"](image, count, tcon, 0xce, 0x82, 0x50, 0xf63b, observed)
               for count in (1, 0x100, 2501) for tcon in (0x10, 0x30) for observed in (None, 0, 3)]
    raw_timer = {pattern: [hex(p) for p in occurrences(image, bytes.fromhex(pattern))]
                 for pattern in ("308d", "208d", "108d", "438602", "758a", "758c")}
    require(raw_timer["308d"] == ["0xd047"] and raw_timer["208d"] == raw_timer["108d"] == []
            and raw_timer["438602"] == ["0x215", "0xd02c", "0xd156", "0xdcb4"], "timer opcode census")
    host, chains = host_evidence(image, linux_zip, windows)
    groups = dict(startup=starts, fallback_selector=fallback, explicit_page1_selector=page1_helper,
                  far_first_hop=far, event_first_hop=events, state_first_hop=states,
                  normal_irq_service=normal, explicit_adjust_then_normal_irq=explicit,
                  sibling_handler=siblings, explicit_timer=borrows, host_to_firmware=chains)
    return dict(
        platform="WRX90E", track="A", round="R7", baseline="ef08469", replay_script="analysis/tools/replay-r7-wrx90-a.py",
        source=dict(capsule_sha256=R4["CAP_SHA"], mbec_sha256=R4["MBEC_SHA"], common_code_sha256=R4["COMMON_SHA"],
                    identity="MBEC-X690-0139", address_basis="rva is the zero-based MBEC file offset. With the "
                    "pinned 0A05=2 descriptor, bank n maps file n*4000 .. n*4000+3fff to CODE 4000..7fff. "
                    "Common CODE, XDATA and SFR are separate spaces.", instruction_anchors=anchors,
                    spans=[dict(rva=hex(start), length=end-start, sha256=digest(image[start:end]))
                           for start, end in ((0x2229, 0x2652), (0x84d9, 0x850c), (0xe441, 0xe4a1),
                                              (0xe16b, 0xe298), (0xe298, 0xe341))]),
        original_scenarios=sum(map(len, groups.values())), counts={k: len(v) for k, v in groups.items()},
        host_application=host,
        receipts={k: receipt(v) for k, v in groups.items()},
        replay=dict(startup_samples=[starts[i] for i in (0, 1, 2, 128, 129, 255, 256, 257)],
                    fallback_selector=fallback, explicit_page1_selector=page1_helper,
                    far_first_hop_by_bank=dict(sorted(Counter(item["bank"] for item in far).items())),
                    event_first_hop=events, state_table=states[1:18], remaining_state_values_to_default=239,
                    normal_service_samples=normal[:9], explicit_adjust_then_irq_samples=[explicit[i] for i in (0, 4, 6, 18)],
                    sibling_handler=siblings, explicit_timer_samples=[borrows[i] for i in (0, 1, 4)],
                    host_to_firmware=chains),
        startup=dict(page0_addresses=[hex(p) for p in PORT0], page1_addresses=[hex(p) for p in PORT1],
                     records_per_page=[100, 56], first_table_stop="0x9a24", second_table_stop="0x9a27",
                     normal_prefix_stop="0x9a42", mode_one_stop_before_log="0x9abd", other_modes_stop="0x9ac0",
                     formula="(prior byte AND record[1]) OR record[2]. All 156 rows have equal masks, "
                     "so each listed byte is replaced. 0034 and 0114 have no rows. The regular mode-zero "
                     "path preserves both bytes through 9A42. No sibling callback was stubbed in these prefixes.",
                     selector="0340 reads slot 5 selector 25 from 0A31 and passes it to 0D4F, which sets "
                     "0004.bit5 in the fallback path. Separately, the explicit 9D79 prefix locates "
                     "0104.bit5 for the same selector. The dual-table startup writes fixed register groups "
                     "directly. Neither the alternate-function number nor a normal slot-5 caller of 9D79 is known."),
        caller_audit=literal_audit(image), timer_byte_census=raw_timer,
        provenance=dict(normal_adjustment="An independently delivered Timer0 interrupt latches event one. The "
                        "ordinary scanner resolves FF:8016. Phases 1 and 3 call DF39, which calls the bank-1 "
                        "sibling via 226A then common 2033. The latter moves toward the queued target by up to "
                        "eight raw counts, with no call to B3FE, B7A0 or D01D in the examined execution.",
                        explicit_only="B3FE/B7A0 and D01D execute correctly when entered explicitly. The "
                        "verified veneers, event table, state table and literal census do not identify a "
                        "normal incoming call to these entries. Their global reachability is unresolved.",
                        timing="Mode-one Timer0 with the internal timer input reloads F63B at setup and "
                        "at the delivered ISR. The 16-bit distance to overflow is 2501 increments. "
                        "The frequency, divider, ISR latency and interval between serviced events are unmeasured.",
                        input_model="Offline original instructions. RAM/SFR contents, delivered interrupt and "
                        "TF0/residual counter in polling tests are synthetic. Each case counts one complete "
                        "listed scenario. Tables/byte anchors and assertions are excluded from those counts."),
        legacy_quirk=["wrx90e_gpio_startup_replaces_listed_group_bytes",
                      "wrx90e_tmc_service_clears_pending_before_active_pair"],
        limits=dict(second_page_function_numbers=None, silicon_package_pin=None, board_net=None, pwm_dac_identity=None,
                    raw_to_volts_or_clock=None, oscillator_hz=None, sfr86_bit1_clock_divider=None,
                    elapsed_timer_irq_or_service_time=None, hardware_measured=False,
                    requirements="Matching MBEC register/pin-mux documentation and package-to-schematic mapping, "
                    "oscillator/divider or trace evidence, and an independent physical transfer calibration."))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cap", type=Path, default=DEFAULT_CAP)
    parser.add_argument("--linux-zip", type=Path, default=DEFAULT_ZIP)
    parser.add_argument("--windows", type=Path, default=DEFAULT_PE)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    args = parser.parse_args()
    result = build(args.cap, args.linux_zip, args.windows)
    data = (json.dumps(result, indent=2, ensure_ascii=False) + "\n").encode("utf-8")
    if args.output:
        args.output.write_bytes(data)
    if args.check:
        require(args.check.read_bytes() == data, "R7 WRX90E A archive differs")
    print(f"{result['original_scenarios']} original firmware scenarios, {len(ANCHORS)} MBEC source windows, "
          f"{len(result['source']['spans'])} MBEC spans, {result['host_application']['paired_edit_integers']} "
          "paired original ELF/PE edit values")


if __name__ == "__main__":
    main()

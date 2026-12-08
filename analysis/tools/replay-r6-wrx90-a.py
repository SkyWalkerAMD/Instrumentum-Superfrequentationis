#!/usr/bin/env python3
"""Execute the WRX90E 1405 MBEC banked slot-5 caller, pin table and Timer0 users."""

import argparse
import hashlib
import json
import runpy
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]
R5 = runpy.run_path(str(Path(__file__).with_name("replay-r5-wrx90-a.py")))
R4 = R5["R4"]
require = R4["require"]
SLOT = 5
INDEX = 0x24
PORTS = tuple(range(0x04, 0x75, 0x10))
ACTIVE = 0x1052
REQUEST = 0xf76e
LOWER = 0xf7ae
UPPER = 0xf78e
QUEUE = 0xfded
CACHE = 0xf84a
MASK = 0xfdf3
FLAGS = 0xf4d0


class BankWindow:
    """8051 CODE accesses include instruction fetches and MOVC table reads."""

    def __init__(self, image, cpu):
        self.image = image
        self.cpu = cpu

    def __getitem__(self, pc):
        if 0x4000 <= pc < 0x8000:
            bank = self.cpu.xram[0x0a03]
            require(bank < 8, "unmapped test CODE bank")
            return self.image[bank * 0x4000 + pc - 0x4000]
        return self.image[pc]


class MbecReplay(R5["ChannelReplay"]):
    """Execute unmodified code, including the bank-switch trampoline and far return."""

    def __init__(self, image):
        super().__init__(image)
        self.code = BankWindow(image, self)
        self.xram[0x0a03] = 1
        self.xram[0x0a05] = 2
        self.skipped = set()
        self.table_return = None
        self.sites = []

    def begin(self, entry):
        self.pc = entry
        self.direct[0x81] = 0x40
        self.carry = 0
        self.push(0xff)
        self.push(0xff)

    def execute(self, stop=0xffff):
        for _ in range(60000):
            if self.pc == stop:
                return
            self.visited.add(self.pc)
            self.step()
        raise ValueError(f"instruction budget exhausted at {self.pc:#06x}")

    def run(self, entry, stop=0xffff):
        self.begin(entry)
        self.execute(stop)

    def step(self):
        pc = self.pc
        if pc in (0x2033, 0x2195, 0x2571, 0x3455, 0x5c20, 0x6686, 0x8603,
                  0x99e9, 0xa661, 0xa722, 0xd154, 0xdcb4, 0xe034, 0x24e5, 0x4ee1):
            self.sites.append((pc, self.xram[0x0a03]))
        if pc in self.skipped or (pc == 0x24e5 and self.table_return is not None):
            if pc == 0x24e5:
                self.direct[7] = self.table_return
            self.pc = self.pop() * 256 + self.pop()
            return
        op = self.code[pc]
        if op & 0x1f in (0x01, 0x11):  # AJMP / ACALL retain the high bits of the next PC.
            self.pc += 1
            low = self.byte()
            target = (self.pc & 0xf800) | ((op & 0xe0) << 3) | low
            if op & 0x10:
                self.push(self.pc)
                self.push(self.pc >> 8)
            self.pc = target
        elif op == 0x15:
            self.pc += 1
            address = self.byte()
            self.direct[address] = (self.direct[address] - 1) & 0xff
        elif op in (0xc5, 0xd5):
            self.pc += 1
            address = self.byte()
            if op == 0xc5:
                self.a, self.direct[address] = self.direct[address], self.a
            else:
                self.direct[address] = (self.direct[address] - 1) & 0xff
                self.branch(self.direct[address] != 0)
        else:
            super().step()


def timer_state(cpu):
    return dict(tcon=cpu.direct[0x88], tmod=cpu.direct[0x89], ie=cpu.direct[0xa8],
                sfr86=cpu.direct[0x86], counter=cpu.direct[0x8c] * 256 + cpu.direct[0x8a])


def set_timer(cpu, tcon, tmod, ie, sfr86, counter):
    cpu.direct[0x88], cpu.direct[0x89], cpu.direct[0xa8], cpu.direct[0x86] = tcon, tmod, ie, sfr86
    cpu.direct[0x8c], cpu.direct[0x8a] = divmod(counter, 256)


def borrow(image, counts, tcon, tmod, ie, sfr86, counter, overflow_counter):
    cpu = MbecReplay(image)
    set_timer(cpu, tcon, tmod, ie, sfr86, counter)
    before = timer_state(cpu)
    cpu.direct[6], cpu.direct[7] = divmod(counts, 256)
    cpu.run(0xd01d, 0xd047)
    waiting = timer_state(cpu)
    require(waiting == dict(tcon=(tcon & 0xcf) | 0x10, tmod=(tmod & 0xf0) | 1,
                            ie=ie & 0xfd, sfr86=sfr86 | 2, counter=(-counts) & 0xffff),
            "temporary Timer0 and two's-complement preload")
    cpu.step()
    require(cpu.pc == 0xd047 and timer_state(cpu) == waiting, "TF0-clear wait returns to itself")
    if overflow_counter is not None:
        cpu.direct[0x8c], cpu.direct[0x8a] = divmod(overflow_counter, 256)
        cpu.set_bit(0x8d, True)
        cpu.execute()
        require(timer_state(cpu) == dict(before, sfr86=sfr86 | 2, counter=overflow_counter),
                "legacy_quirk wrx90e_tmc_timer_borrow_leaves_counter")
    return dict(counts=counts, before=before, supplied_counter_at_tf0=overflow_counter, wait=waiting,
                returned=overflow_counter is not None, after=timer_state(cpu))


def gpio_result(before):
    return [0x20, 0, 0, before[3], 0, 0, 0xdf, 0]


def gpio(image, before, fallback):
    cpu = MbecReplay(image)
    for address, value in zip(PORTS, before):
        cpu.xram[address] = value
    if fallback:
        cpu.run(0x0340, 0x03ed)
    else:
        cpu.run(0xe034)
    writes = [[addr, value] for _, addr, mode, value in cpu.access if mode == "write" and addr in PORTS]
    expected = [before[0] | 0x20, *before[1:]] if fallback else gpio_result(before)
    require([cpu.xram[addr] for addr in PORTS] == expected, "selector 0x25 register planes")
    expected_order = [4] if fallback else [4, 0x44, 0x24, 0x54, 0x14, 0x64, 0x74]
    require([row[0] for row in writes] == expected_order, "selector plane write order")
    return dict(route="fallback" if fallback else "runtime", before=before, after=expected, writes=writes)


# Observe startup at 0x9ac0, where the three route arms converge. The target
# calls below lie outside the timer, pin-table and channel-initialization study.
STARTUP_STUBS = {0xe0ad, 0xd37b, 0xd420, 0xd344, 0xd98c, 0xe042, 0xdc41, 0xdc6f, 0xdc2a,
                 0xdc58, 0xdbe5, 0xda26, 0x2260, 0xc198, 0xdd22, 0xd16e, 0xaf00, 0xcb78,
                 0x262a, 0x2486, 0xe14d, 0xe0ca, 0xac9e, 0x24d6, 0x24ea, 0x23c3, 0xb71f,
                 0x226f, 0x259e, 0x2639, 0x2616, 0x22a6, 0x2530, 0xcb30, 0x25ad, 0x25df, 0xd867}


def startup(image, mode, tcon, tmod, ie, sfr86, counter):
    cpu = MbecReplay(image)
    cpu.skipped = STARTUP_STUBS
    cpu.xram[0x1801] = mode
    cpu.put(ACTIVE, 0x171)
    set_timer(cpu, tcon, tmod, ie, sfr86, counter)
    before = timer_state(cpu)
    cpu.run(0x99e9, 0x9ac0)
    group = mode & 0x7f
    expected = dict(tcon=(tcon & 0xcf) | 0x10, tmod=(tmod & 0xf0) | 1, ie=ie | 0x82,
                    sfr86=sfr86 | 2, counter=0xf63b) if group < 2 else dict(before, sfr86=sfr86 | 2, ie=ie & 0x7f)
    relevant = [pc for pc, _ in cpu.sites if pc in (0xdcb4, 0xe034, 0xd154, 0xa661)]
    expected_path = [0xdcb4, 0xe034, 0xd154, 0xa661] if group == 0 else (
        [0xdcb4, 0xd154] if group == 1 else [0xdcb4])
    require(relevant == expected_path and timer_state(cpu) == expected, "startup call/restore boundaries")
    require(cpu.xram[0x1801] == (0 if group == 1 else mode) and
            cpu.word(ACTIVE) == (0x150 if group == 0 else 0x171), "restricted startup state")
    return dict(mode=mode, before=before, after=timer_state(cpu), mode_after=cpu.xram[0x1801],
                calls=[hex(pc) for pc in relevant], active_after=cpu.word(ACTIVE))


def channel_state(cpu, cache_address):
    return dict(request=cpu.word(REQUEST), active=cpu.word(ACTIVE), queued=cpu.word(QUEUE),
                pending_mask=cpu.xram[MASK], service_flags=cpu.xram[FLAGS], cache=cpu.word(cache_address))


def seed_channel(cpu, address, lower, upper, active, cache):
    for location, value in ((LOWER, lower), (UPPER, upper), (ACTIVE, active), (QUEUE, 0x1b4),
                            (REQUEST, 0xa55a), (address, cache)):
        cpu.put(location, value)
    cpu.xram[MASK] = 0x42
    cpu.xram[FLAGS] = 0x81


def channel_witness(index, data, lower, upper, before, result, prewritten=False):
    expected = dict(before)
    if index == INDEX and lower <= data <= upper and data != before["active"]:
        expected.update(request=data, queued=data, pending_mask=before["pending_mask"] | 0x20,
                        service_flags=before["service_flags"] | 0x10)
    if prewritten or result == 1:
        expected["cache"] = data
    return expected


def dispatch(image, index, raw, lower, upper, active, callback):
    cpu = MbecReplay(image)
    address = 0xf802 + ((2 * index) & 0xff)
    seed_channel(cpu, address, lower, upper, active, 0xcafe)
    cpu.table_return = callback
    # A real, index-independent gate in the other device's original handler.
    # With no injected generic return this returns R7=0 before touching that device.
    cpu.xram[0xf4d1] = 0x40
    cpu.skipped.add(0xd867)  # unrelated debug output at the generic rejection boundary
    before = channel_state(cpu, address)
    cpu.direct[7] = index
    cpu.direct[4], cpu.direct[5] = divmod(raw, 256)
    cpu.run(0x2594)
    result = 1 if index == INDEX else (callback or 0) if index < INDEX else 0
    expected = channel_witness(index, raw, lower, upper, before, result)
    after = channel_state(cpu, address)
    require(after == expected and cpu.direct[7] == result and cpu.xram[0x0a03] == 1,
            "indexed return and bounded slot-5 state")
    require((0xa722 in cpu.visited) == (index == INDEX) and (0x24e5 in cpu.visited) == (index < INDEX),
            "indexed dispatch destinations")
    if index < INDEX and callback is None:
        require((0x4ee1, 6) in cpu.sites, "generic callback ran from the other bank")
    return dict(index=index, raw=raw, lower=lower, upper=upper, injected_generic_return=callback,
                original_return=result, before=before, after=after)


def host(image, index, offsets, initial, lower, upper, active):
    cpu = MbecReplay(image)
    seed_channel(cpu, 0xf802 + ((2 * index) & 0xff), lower, upper, active, initial)
    cpu.xram[0xf801] = index
    cpu.xram[0xf4d1] = 0x40
    cpu.xram[0xfb67] = 0xa6
    cpu.skipped.add(0xd867)
    cpu.transaction(0xff, 2)
    require(cpu.xram[0xf4ff] == 2, "original page selector")
    steps = []
    selected = index
    for offset, byte in offsets:
        address = 0xf802 + ((2 * selected) & 0xff)
        before = channel_state(cpu, address)
        old_status = cpu.xram[0xfb67]
        cpu.sites.clear()
        cpu.visited.clear()
        cpu.transaction(offset, byte)
        require({0x80fe, 0xc5ef, 0x31c9, 0x2195, 0xe115} <= cpu.visited, "page-2 host-to-bank path")
        if offset == 0x50:
            require(0x69b3 in cpu.visited, "original selector guard")
            selected = byte if byte <= INDEX else selected
            expected = before
            status = old_status
        elif offset == 0x53:
            expected = dict(before, cache=(byte << 8) | (before["cache"] & 0xff))
            status = 1
        else:
            require(offset == 0x54, "unexpected host offset")
            raw = (before["cache"] & 0xff00) | byte
            status = int(selected == INDEX)
            expected = channel_witness(selected, raw, lower, upper, before, status, prewritten=True)
        if offset != 0x50:
            require((0x3455, 1) in cpu.sites and (0x2571, 1) in cpu.sites and
                    (0x6686, 7) in cpu.sites, "bank-7 host staging")
        require(channel_state(cpu, address) == expected and cpu.xram[0xfb67] == status and
                cpu.xram[0xf801] == selected and cpu.xram[0x0a03] == 1 and
                ((0x5c20, 7) in cpu.sites) == (offset == 0x54), "two-stage write and reported status")
        steps.append(dict(offset=offset, value=byte, selected_after=selected, observed_cache_address=hex(address),
                          handler_status=status, after=expected))
    cache = cpu.word(0xf802 + ((2 * selected) & 0xff))
    cpu.visited.clear()
    visible_index = cpu.transaction(0x50)
    visible_cache = cpu.transaction(0x53) << 8 | cpu.transaction(0x54)
    require({0x2558, 0x6a1a, 0x2576, 0x6a08} <= cpu.visited, "page-2 original readback entries")
    cpu.transaction(0xff, 3)
    visible_request = cpu.transaction(0x6e) << 8 | cpu.transaction(0x6f)
    require(visible_index == selected and visible_cache == cache and visible_request == cpu.word(REQUEST),
            "two distinct original EC readbacks")
    return dict(index=index, initial_cache=initial, lower=lower, upper=upper, initial_active=active,
                steps=steps, readback=dict(page2_index=visible_index, page2_cache=visible_cache,
                                          page3_request=visible_request))


def scheduled(image, gate, bits, adjacent, raw):
    """Enter event state 1. Other target devices in this fixture take their original disabled path."""
    cpu = MbecReplay(image)
    seed_channel(cpu, CACHE, 288, 511, 336, 0xcafe)
    cpu.xram[0xfe38] = 1
    cpu.xram[0xf4d1] = 0x40
    cpu.xram[0xf4d2] = gate
    cpu.xram[0xf8a5] = bits
    cpu.xram[0xf8a2] = adjacent
    cpu.put(0xf8ee, raw)
    cpu.skipped.add(0xd867)
    before = channel_state(cpu, CACHE)
    cpu.run(0x84be, 0x8614)
    scan = bool(gate & 0x80)
    selected = scan and bool(bits & 0x10)
    require((0x8603 in cpu.visited) and (0x5b65 in cpu.visited) == scan and
            (0xa722 in cpu.visited) == selected, "regular scheduler to indexed setter")
    require(cpu.xram[0xf4d2] == gate & 0x7f and cpu.xram[0xf8a5] == (bits & 0xe0 if scan else bits)
            and cpu.xram[0xf8a2] == adjacent, "scheduler bounds and event/dirty bit order")
    expected = channel_witness(INDEX, raw, 288, 511, before, 1) if selected else before
    require(channel_state(cpu, CACHE) == expected, "scheduled input / immediate state")
    watch = {0xf8a5, 0xf8ee, 0xf8ef, QUEUE, QUEUE + 1, MASK, FLAGS, REQUEST, REQUEST + 1,
             CACHE, CACHE + 1, 0xf4d2}
    events = [[hex(pc), rw, hex(addr), value] for pc, addr, rw, value in cpu.access
              if addr in watch and (rw == "write" or addr in (0xf8ee, 0xf8ef))]
    if selected:
        start = next(i for i, event in enumerate(events) if event[1:3] == ["read", "0xf8ee"])
        require(events[start - 1][1:3] == ["write", "0xf8a5"] and events[-1][1:3] == ["write", "0xf4d2"],
                "slot mask cleared before source read and global event cleared after storage")
    return dict(event_before=gate, dirty_before=bits, adjacent_before=adjacent, source=raw,
                selected_slot5=selected, after=expected, dirty_after=cpu.xram[0xf8a5],
                event_after=cpu.xram[0xf4d2], adjacent_after=cpu.xram[0xf8a2], events=events)


# Every point names the physical MBEC offset. Banked offsets are additionally
# recorded with the 16-bit CODE address actually presented to the processor.
WINDOWS = (
    (0xc335, 3, "main runtime entry calls 99e9"),
    (0x99ef, 14, "clear EA, common SFR setup and independent 1801 mode discriminator"),
    (0x99fb, 14, "masked values zero, one and other split paths"),
    (0x9a21, 6, "mode zero calls both register-table groups"),
    (0x9a39, 9, "full mode sets Timer0 and initializes channels"),
    (0x9aa2, 14, "full mode enables EA; short mode clears 1801 and sets up Timer0"),
    (0xdcb4, 15, "set SFR86 bit 1 on common runtime entry"),
    (0xd154, 26, "Timer0's TMOD low nibble, TR0/TF0, ET0 and fixed 16-bit reload"),
    (0xe034, 14, "runtime register table E16B and XDATA zero base"),
    (0xdd01, 11, "set generic XDATA and CODE pointer tags"),
    (0xadf5, 15, "table offset terminator and old register byte"),
    (0xae1b, 17, "fetch AND mask and combine it with sampled byte"),
    (0xae39, 9, "fetch OR mask and preserve result"),
    (0xae5a, 17, "write XDATA and advance table cursor by three"),
    (0xe177, 3, "slot-5 selector bank byte 04, masks 20/20"),
    (0xe1a1, 3, "selector plane 44, masks 00/00"),
    (0xe1c8, 3, "selector plane 24, masks 00/00"),
    (0xe1f2, 3, "selector plane 54, masks 00/00"),
    (0xe21c, 3, "selector plane 14, masks 00/00"),
    (0xe246, 3, "selector plane 64, masks DF/DF"),
    (0xe270, 3, "selector plane 74, masks 00/00"),
    (0xe297, 1, "runtime GPIO table terminator after 100 triples"),
    (0x039f, 9, "boot fallback selects slot CODE table and calls single-bit setter"),
    (0x0a31, 2, "fallback slot-5 selector 0025"),
    (0x0d80, 6, "single-bit setter writes the read/modify/write byte"),
    (0xd01d, 10, "explicit polling helper saves timer control, mode and interrupts"),
    (0xd027, 17, "stop TR0, clear TF0, set SFR86.1, disable ET0 and choose mode 1"),
    (0xd038, 12, "16-bit negative supplied count to TH0/TL0"),
    (0xd044, 9, "restart TR0 and wait indefinitely at JNB TF0"),
    (0xd04d, 13, "restore control, mode and IRQ enables; do not restore count or SFR86"),
    (0xc5ec, 6, "original EC host page 2 forwards the requested register and byte"),
    (0x31c9, 12, "page 2 register switch"),
    (0x326f, 15, "case table for selector 50, high 53 and low 54"),
    (0x3440, 8, "host selector forwards value to far function"),
    (0x3455, 13, "separate high/low phases through 2571"),
    (0x2553, 5, "far selector thunk"),
    (0x2571, 5, "far staging thunk"),
    (0x2195, 37, "save original bank and select XDATA[0A05]+5 for 4000..7fff"),
    (0xe115, 7, "far return restores original 0A03 bank"),
    (0x1e9b3, 11, "selector accepts 0..24 and retains old index above 24"),
    (0x1e686, 15, "high byte writes staging before any slot dispatch"),
    (0x1e696, 19, "low byte staging uses byte-width doubled index"),
    (0x1e6aa, 21, "read staged high/low, call indexed handler then store returned status"),
    (0x1ea08, 9, "page-2 cache read uses F802+2*index plus byte lane"),
    (0x1ea1a, 6, "read original selected index from F801"),
    (0x1dc32, 16, "original index split: ordinary 00..23 and special 24"),
    (0x1dc60, 14, "ordinary index delegates to a separate table-selected device"),
    (0x1dca4, 26, "index 24 supplies R7=5 and R3=1, and always marks result 1"),
    (0x1dcbe, 27, "save input to cache only for exact handler result 1"),
    (0x1dced, 12, "caller-indexed big-endian cache offset"),
    (0xa776, 11, "equal active exits; mode one selects queued write"),
    (0xa790, 5, "write requested target"),
    (0xa7a5, 13, "set pending and service bits before copying request mirror"),
    (0xa7c8, 19, "copy accepted request into slot mirror"),
    (0x84be, 27, "FE38 state number selects the service jump table"),
    (0x84d9, 3, "state one enters 8603"),
    (0x8603, 17, "start banked scanner only for F4D2.bit7; clear it after completion"),
    (0x2580, 5, "far thunk for 37-index mask scan"),
    (0x1db65, 17, "stop after index 24"),
    (0x1db81, 17, "lookup mask word and predicate"),
    (0x1dbc8, 26, "clear input bit, fetch pair from F8A6+2*i and call 5C20"),
    (0x1dd6c, 8, "base for first scheduler's big-endian bit masks"),
    (0x18ee1, 28, "adjacent ordinary device returns zero when the diagnostic gate is set"),
)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def transfers(image, dest):
    """Scan the entire pinned file, retaining raw candidates rather than assuming code reachability."""
    absolute = []
    short = []
    for offset in range(len(image) - 2):
        pc = offset if offset < 0x10000 else 0x4000 + offset % 0x4000
        op = image[offset]
        if op in (0x02, 0x12) and int.from_bytes(image[offset + 1:offset + 3], "big") == dest:
            absolute.append(hex(offset))
        if op & 0x1f in (0x01, 0x11):
            target = ((pc + 2) & 0xf800) | ((op & 0xe0) << 3) | image[offset + 1]
            if target == dest:
                short.append(hex(offset))
    require(not absolute and not short, "unexpected exact direct entry reference")
    return dict(entry=hex(dest), exact_lcall_ljmp_candidates=absolute, exact_acall_ajmp_candidates=short)


def literal_candidates(image):
    """Separate the four apparent B3FE pointers from a literal pair spanning two instructions."""
    offsets = []
    for offset in range(len(image) - 1):
        if image[offset:offset + 2] == bytes.fromhex("b3fe"):
            require(image[offset - 2:offset + 2] == bytes.fromhex("124ab3fe"), "unexpected B3FE literal")
            offsets.append(hex(offset))
    require(len(offsets) == 4 and bytes.fromhex("b7a0") not in image, "unexpected adjustment-entry literal")
    return dict(b3fe_big_endian_offsets=offsets, matched_window="12 4a b3 fe",
                interpretation="Each byte match spans the encoded target of LCALL 4ab3 and MOV R6,A. "
                               "No big-endian b7a0 pair occurs in this image.")


def check_mutations(image):
    # These five changed copies exist only in memory and are outside the original-case count.
    cases = (
        (0x1e9b6, 0x25, 0x24, host, (0x23, [(0x50, 0x24)], 0x0150, 288, 511, 336),
         "two-stage write and reported status"),
        (0x1dcb4, 5, 4, dispatch, (0x24, 335, 288, 511, 336, None), "indexed return and bounded slot-5 state"),
        (0xe179, 0x20, 0, gpio, ([0] * 8, False), "selector 0x25 register planes"),
        (0xd02e, 2, 0, borrow, (1, 0, 0, 0, 0, 0xffff, None), "temporary Timer0 and two's-complement preload"),
        (0x1dce1, 0xa6, 0xa4, scheduled, (0x80, 0x10, 0, 335), "scheduled input / immediate state"),
    )
    outcomes = []
    for offset, original, replacement, replay, inputs, expected_error in cases:
        require(image[offset] == original, "mutation locator")
        modified = bytearray(image)
        modified[offset] = replacement
        try:
            replay(modified, *inputs)
        except ValueError as exc:
            require(str(exc) == expected_error, "mutation failed at an unrelated boundary")
        else:
            raise ValueError(f"undetected mutation at {offset:#x}")
        outcomes.append(dict(file_offset=hex(offset), original=original, replacement=replacement,
                             detected_by=expected_error))
    return outcomes


def build(capsule):
    image, _, _, _ = R4["firmware"](capsule)
    anchors = []
    for offset, size, label in WINDOWS:
        pc = offset if offset < 0x10000 else 0x4000 + offset % 0x4000
        anchors.append(dict(rva=hex(offset), code_address=hex(pc), bytes=image[offset:offset + size].hex(),
                            instruction_or_data=label))
    records = [image[i:i + 3] for i in range(0xe16b, 0xe297, 3)]
    require(len(records) == 100 and image[0xe297] == 0xff and all(row[0] != 0xff for row in records)
            and 0x34 not in [row[0] for row in records], "GPIO table bounds")
    startup_rows = [startup(image, mode, mode ^ 0xa6, mode ^ 0x3c, mode ^ 0xf0, mode ^ 0x96,
                            0x100 + mode) for mode in range(256)]
    gpio_rows = [gpio(image, [(seed + lane * delta) & 0xff for lane in range(8)], fallback)
                 for seed, delta in ((0, 0), (255, 0), (0x55, 0), (0xaa, 0), (0xdf, 0),
                                     (0x20, 0), (0, 1), (27, 29), (253, 127), (172, 16))
                 for fallback in (False, True)]
    timer_rows = [borrow(image, n, *before, observed)
                  for n in (0, 1, 2, 0xff, 0x100, 0x101, 2500, 2501, 0x8000, 0xffff)
                  for before in ((0, 0, 0, 0, 0), (0xff, 0xff, 0xff, 0xff, 0xf63b),
                                 (0x92, 0xc6, 0x6b, 0x7d, 0x1234))
                  for observed in (None, 0, 0x19)]
    dispatch_rows = [dispatch(image, i, 0x14f, 288, 511, 336, None) for i in range(256)]
    dispatch_rows.extend(dispatch(image, INDEX, raw, low, high, active, None)
                         for low, high, active in ((288, 511, 336), (0, 65535, 0),
                                                  (511, 288, 335), (336, 336, 336))
                         for raw in (0, 287, 288, 335, 336, 337, 511, 512, 65535)
                         if (raw, low, high, active) != (0x14f, 288, 511, 336))
    dispatch_rows.extend(dispatch(image, 0x23, 0x14f, 288, 511, 336, callback)
                         for callback in (0, 1, 2, 0xff))
    host_rows = [host(image, 0x24, seq, 0x0150, 288, 511, 336) for seq in (
        [(0x50, 0x24)], [(0x53, 0x02)], [(0x54, 0x50)], [(0x54, 0x51)],
        [(0x50, 0x25), (0x53, 1), (0x54, 0x51)],
        [(0x50, 0xff), (0x54, 0), (0x53, 0xff), (0x54, 0xfa)],
        [(0x50, 0x23), (0x53, 2), (0x54, 0), (0x50, 0x24), (0x54, 0x4f)],
        [(0x53, 1), (0x53, 2), (0x54, 0), (0x53, 1), (0x54, 0xff)])]
    host_rows.extend(host(image, index, [(0x53, 1), (0x54, 0x51)], 0x0150, 288, 511, 336)
                     for index in (0x23, 0x25, 0xa4))
    sched_rows = [scheduled(image, gate, bits, adjacent, raw)
                  for gate, bits, adjacent in ((0, 0x10, 0), (0x61, 0x10, 0x10), (0xe1, 0x10, 0),
                                               (0xff, 0x30, 0x10), (0x80, 0, 0x10), (0x80, 0x0f, 0),
                                               (0x80, 0x13, 0), (0xff, 0x80, 0x10))
                  for raw in (287, 335, 336, 511, 512)]
    evidence = dict(startup=startup_rows, gpio=gpio_rows, timer_borrow=timer_rows,
                    indexed_request=dispatch_rows, host_writes=host_rows, scheduled_index24=sched_rows)
    return dict(
        platform="WRX90E", round="R6", track="A", replay_script="analysis/tools/replay-r6-wrx90-a.py",
        source=dict(capsule_sha256=R4["CAP_SHA"], mbec_sha256=R4["MBEC_SHA"], common_code_sha256=R4["COMMON_SHA"],
                    address_basis="rva is the unmodified MBEC file offset; bank 7 maps file 1c000..1ffff to "
                                  "CODE 4000..7fff, bank 6 maps 18000..1bfff into that same window. XDATA and SFR "
                                  "are separate. The synthetic bank descriptor 0A05=2 selects bank 7 through original "
                                  "2195; E115 restores the previous bank.", instruction_anchors=anchors,
                    spans=[dict(rva="0xe16b", length=301, sha256=sha(image[0xe16b:0xe298])),
                           dict(rva="0x1c000", length=0x4000, sha256=sha(image[0x1c000:0x20000]))]),
        counts={name: len(items) for name, items in evidence.items()}, original_scenarios=sum(map(len, evidence.values())),
        startup_stub_entries=[hex(pc) for pc in sorted(STARTUP_STUBS)],
        scope=dict(backend="original 8051 instructions, with simulated XDATA/SFR and external TF0 observation",
                   normal_slot5="Page 2 EC command 81: selector 50 <25, bytes 53/54, bank7 index 24 then common A722 "
                                "queued mode. Independent FE38=1/F4D2.7 scheduler uses mask F8A5.4/source F8EE. "
                                "Both paths run the same original setter. The bounded B3FE/B7A0 adjustment bodies have "
                                "no demonstrated incoming slot-5 route. An exact-entry opcode scan alone cannot "
                                "exclude indirect calls, split immediates or computed jumps.",
                   selector="A raw selector 25 maps to bank byte 4 bit 5 in the fallback single-bit operation. "
                            "Normal runtime also configures its register planes through a 100-record table. "
                            "Rows contain byte address, AND mask and OR mask. XDATA 34 is absent. No mux alternate "
                            "function number, package pin, schematic net or timer-to-output transfer is established.",
                   timer="0xd154 clears TMOD.GATE0 and C/T0 and selects the internal timer input and 16-bit mode. "
                         "Reload f63b gives 2501 counter increments from load to overflow. SFR86.bit1 is set by "
                         "startup and polling. The chip-specific clock tree, oscillator rate, divider encoding, "
                         "ISR/reload latency and pending-event delivery times remain unknown.",
                   borrowed_timer="D01D is an explicitly executed routine, without a demonstrated normal incoming call. "
                                  "The synthetic TF0 observation may supply the residual count at overflow. A zero "
                                  "16-bit preload takes 65536 increments until overflow if running continuously.",
                   startup="99e9 to first convergence 9ac0; mode is the byte presented at 99f7. Original DCB4, "
                           "E034, D154 and A661 execute; enumerated sibling callbacks return untouched at their ABI.",
                   indexed="The known page-2 selector rejects values above 24 without changing F801. Initial 25/a4 "
                           "are counterfactual raw-state tests. Index a4 has the same staging offsets as 24 because "
                           "the doubling is eight-bit, but fails the later index test. Other device callbacks use "
                           "original gate F4D1.6 or a separately tagged injected table return. Debug logging is stubbed.",
                   physical_pin=None, pwm_or_dac=None, raw_to_physical_units=None, actual_timer_input_hz=None,
                   elapsed_service_time=None, hardware_measured=False),
        exact_direct_entry_scan=[transfers(image, pc) for pc in (0xb3fe, 0xb7a0, 0xd01d)],
        bounded_adjustment_literal_candidates=literal_candidates(image),
        legacy_quirk=["wrx90e_tmc_index24_cached_without_acceptance", "wrx90e_tmc_timer_borrow_leaves_counter"],
        verifier_mutations=check_mutations(image),
        replay=evidence,
        r7="Identify MBEC peripheral documentation or board mapping for 0x1000 and GPIO plane 0, and the meaning "
           "of SFR86.1. Resolve indirect callers of the two bounded adjustments and the Timer0 borrowing body.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cap", type=Path, required=True, help="original Pro WS WRX90E-SAGE SE 1405 capsule")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    args = parser.parse_args()
    result = build(args.cap)
    output = (json.dumps(result, indent=2) + "\n").encode("utf-8")
    if args.output:
        args.output.write_bytes(output)
    if args.check:
        require(args.check.read_bytes() == output, "WRX90E R6 banked firmware replay differs")
    print(f"{result['original_scenarios']} original MBEC scenarios across {len(result['replay'])} groups")


if __name__ == "__main__":
    main()

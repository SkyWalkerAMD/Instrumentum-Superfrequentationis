#!/usr/bin/env python3
"""Replay the WRX90E 1405 timer dispatch and channel-5 output window offline."""

import argparse
import hashlib
import json
import re
import runpy
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]
R4 = runpy.run_path(str(Path(__file__).with_name("replay-r4-wrx90-tmc-firmware.py")))
require = R4["require"]
SLOT = 5
ACTIVE = 0x1052
REQUEST = 0xf76e
PENDING = 0xfdf3
TARGET = 0xfded
EVENT = 0xf900
PHASE = 0xfe84


class ChannelReplay(R4["Mcs51"]):
    # Callees outside the timer/channel study return at their ABI boundary.
    # Keep the complete dispatcher, indirect vector, phase logic, and 2033 intact.
    CALLBACKS = {0x226a, 0xb597, 0x22ab, 0xca9f, 0x2247, 0xe05d, 0xdfeb,
                 0xdea0, 0xdf9d, 0xdfad, 0xdb4e, 0xdb34, 0xe153, 0xe159, 0xca0a}

    def __init__(self, code):
        super().__init__(code)
        self.entries = []
        self.access = []
        self.summarize_callbacks = False

    @staticmethod
    def bit_location(address):
        return (0x20 + (address >> 3) if address < 0x80 else address & 0xf8,
                1 << (address & 7))

    def bit(self, address):
        byte, mask = self.bit_location(address)
        return bool(self.direct[byte] & mask)

    def set_bit(self, address, value):
        byte, mask = self.bit_location(address)
        self.direct[byte] = (self.direct[byte] | mask if value else self.direct[byte] & ~mask)

    def step(self):
        pc = self.pc
        if self.summarize_callbacks and pc in self.CALLBACKS:
            self.pc = self.pop() * 256 + self.pop()
            return
        op = self.code[pc]
        if pc in (0x800b, 0xdae6, 0x8016, 0xb2ea, 0xdf39, 0x2033,
                  0xb3fe, 0xb7a0, 0xa661, 0x0d4f):
            self.entries.append(pc)
        if op in (0xe0, 0xf0):
            self.access.append((pc, self.dptr, "read" if op == 0xe0 else "write",
                                self.xram[self.dptr] if op == 0xe0 else self.a))
        if op in (0x20, 0x30):
            self.pc += 1
            value = self.bit(self.byte())
            self.branch(value if op == 0x20 else not value)
        elif op in (0xa2, 0x92, 0xc2, 0xd2):
            self.pc += 1
            address = self.byte()
            if op == 0xa2:
                self.carry = int(self.bit(address))
            else:
                self.set_bit(address, self.carry if op == 0x92 else op == 0xd2)
        elif op in (0x43, 0x53):
            self.pc += 1
            address = self.byte()
            value = self.byte()
            if op == 0x43:
                self.direct[address] |= value
            else:
                self.direct[address] &= value
        elif op == 0xc0:
            self.pc += 1
            self.push(self.direct[self.byte()])
        elif 0xc8 <= op <= 0xcf:
            self.pc += 1
            reg = op & 7
            self.a, self.direct[reg] = self.direct[reg], self.a
        elif op == 0x32:
            # RETI returns to the synthetic interrupted context; interrupt priority
            # and real elapsed time are outside this instruction replay.
            self.pc = self.pop() * 256 + self.pop()
        else:
            super().step()


def timer_setup(code):
    cpu = ChannelReplay(code)
    cpu.direct[0x86] = 0x80
    cpu.direct[0x89] = 0xac
    cpu.direct[0x88] = 0xf0
    cpu.run(0xd154)
    require((cpu.direct[0x86], cpu.direct[0x89], cpu.direct[0x88],
             cpu.direct[0xa8], cpu.direct[0x8c], cpu.direct[0x8a])
            == (0x82, 0xa1, 0xd0, 2, 0xf6, 0x3b), "Timer0 mode, reload and enables")
    return dict(entry="0xd154", tmod_before=0xac, tmod_after=0xa1,
                reload=0xf63b, increments_to_16bit_overflow=0x10000 - 0xf63b,
                tr0=True, et0=True, tf0=False,
                sfr86_before=0x80, sfr86_after=0x82)


def scheduler_case(code, phase, initial_latch, actions, mask=0x20, service_flags=0x10):
    cpu = ChannelReplay(code)
    cpu.summarize_callbacks = True
    cpu.xram[PHASE] = phase
    cpu.xram[EVENT] = initial_latch
    cpu.xram[PENDING] = mask
    cpu.xram[0xf4d0] = service_flags
    cpu.put(ACTIVE, 0x0150)
    cpu.put(TARGET, 0x0175)
    expected_phase, expected_latch, expected_active = phase, initial_latch, 0x150
    held_mask = mask
    trace = []
    for action in actions:
        cpu.entries.clear()
        cpu.access.clear()
        if action == "irq":
            cpu.a, cpu.dptr = 0xab, 0xcd01
            cpu.run(0x800b)
            expected_latch |= 2
            require((cpu.a, cpu.dptr, cpu.direct[0x8c], cpu.direct[0x8a])
                    == (0xab, 0xcd01, 0xf6, 0x3b), "timer IRQ save/restore and reload")
            require(cpu.entries == [0x800b, 0xdae6], "timer vector")
        else:
            cpu.direct[0xa8] = 0x82
            # Isolate focus event when requested; a scan includes every flag in F900..F903.
            if action == "item":
                cpu.xram[0xfb60] = 1
                cpu.run(0xb0bd, 0xb128)
                after_latch = expected_latch & ~2
            else:
                require(action == "scan", "unknown synthetic action")
                cpu.run(0xb0b8)
                after_latch = 0
            if expected_latch & 2:
                require(cpu.entries[:2] == [0x8016, 0xb2ea], "indirect event vector")
                require(cpu.entries.count(0x2033) == int(expected_phase in (1, 3)), "phase dispatch")
                if expected_phase in (1, 3) and held_mask & 0x20:
                    expected_active = min(0x175, expected_active + 8)
                    if expected_active == 0x175:
                        held_mask &= ~0x20
                expected_phase = (expected_phase + 1) & 3
            else:
                require(0x8016 not in cpu.entries, "spurious timer event")
            expected_latch = after_latch
            require(cpu.direct[0xa8] == 0x82, "EA not restored")
        require((cpu.xram[PHASE], cpu.xram[EVENT], cpu.word(ACTIVE), cpu.xram[PENDING])
                == (expected_phase, expected_latch, expected_active, held_mask),
                "slot-5 event, phase, active or mask")
        trace.append(dict(action=action, phase=expected_phase, event_latch=expected_latch,
                          service_calls=cpu.entries.count(0x2033), active=expected_active))
    return dict(initial_phase=phase, initial_latch=initial_latch, mask=mask,
                service_flags=service_flags, trace=trace)


def direct_case(code, direction, active, lower, upper, delta, slot=SLOT):
    cpu = ChannelReplay(code)
    active_addr = 0x1002 + 16 * slot
    request_addr = 0xf764 + 2 * slot
    cpu.put(active_addr, active)
    cpu.put(request_addr, 0x55aa)
    cpu.put(0xf7a4 + 2 * slot, lower)
    cpu.put(0xf784 + 2 * slot, upper)
    cpu.xram[PENDING] = 0x20
    cpu.put(TARGET, 0x323)
    cpu.direct[7] = slot
    cpu.direct[4], cpu.direct[5] = divmod(delta, 256)
    cpu.run(0xb3fe if direction == "decrease" else 0xb7a0)
    written = active > lower if direction == "decrease" else active < upper
    result = (max(lower, active - delta) if direction == "decrease"
              else min(upper, active + delta)) if written else active
    observed = [addr for _, addr, rw, _ in cpu.access if rw == "write" and
                addr in (request_addr, request_addr + 1, active_addr, active_addr + 1)]
    expected_order = [request_addr, request_addr + 1, active_addr, active_addr + 1] if written else []
    require(observed == expected_order, f"{direction} field write ordering: {observed}")
    require((cpu.word(active_addr), cpu.word(request_addr), cpu.xram[PENDING], cpu.word(TARGET))
            == (result, result if written else 0x55aa, 0x20, 0x323), "bounded adjust and pending target")
    reads = [(pc, addr) for pc, addr, rw, _ in cpu.access if rw == "read" and
             addr in (active_addr, active_addr + 1)]
    require(reads[:2] == [(0xa5bc, active_addr), (0xa5c8, active_addr + 1)], "read original channel bytes")
    return dict(entry="0xb3fe" if direction == "decrease" else "0xb7a0", direction=direction,
                slot=slot, active_before=active, delta=delta, lower=lower, upper=upper,
                active_after=result, request_after=cpu.word(request_addr),
                writes=[hex(addr) for addr in observed], queue_preserved=True)


def output_init(code, initial_control, initial_active):
    cpu = ChannelReplay(code)
    cpu.put(ACTIVE, initial_active)
    cpu.put(REQUEST, 0x1234)
    cpu.put(TARGET, 0x0155)
    cpu.xram[PENDING] = 0x20
    cpu.xram[0xf4d0] = 0x91
    cpu.xram[0x1050] = initial_control
    cpu.run(0xa661)
    # legacy_quirk wrx90e_tmc_init_equal_active_retains_request
    request = 0x1234 if initial_active == 0x0150 else 0x0150
    require((cpu.word(0xf7ae), cpu.word(0xf78e), cpu.word(REQUEST), cpu.word(ACTIVE))
            == (0x120, 0x1ff, request, 0x150), "defaults")
    require((cpu.word(TARGET), cpu.xram[PENDING], cpu.xram[0xf4d0])
            == (0x0155, 0x20, 0x91), "initialization preserved pending channel")
    require(cpu.xram[0x1050:0x1056] ==
            bytes((initial_control | 1, 5, 1, 0x50, 1, 0xff)), "configured channel bytes")
    writes = [a for _, a, rw, _ in cpu.access if rw == "write" and
              a in (REQUEST, REQUEST + 1, ACTIVE, ACTIVE + 1)]
    require(writes == ([] if request == 0x1234 else [ACTIVE, ACTIVE + 1, REQUEST, REQUEST + 1]),
            "runtime initialization output/mirror write order")
    return dict(entry="0xa661", control_before=initial_control, active_before=initial_active,
                channel_bytes=cpu.xram[0x1050:0x1056].hex(), request_before=0x1234,
                request=cpu.word(REQUEST), word_writes=[hex(a) for a in writes], queue_preserved=True,
                lower=cpu.word(0xf7ae), upper=cpu.word(0xf78e))


def boot_channel(code, initial_port, initial_control):
    cpu = ChannelReplay(code)
    cpu.xram[4] = initial_port
    cpu.xram[0x1050] = initial_control
    cpu.put(REQUEST, 0xfedc)
    cpu.put(TARGET, 0x4567)
    cpu.xram[PENDING] = 0x20
    cpu.xram[0xf4d0] = 0x10
    cpu.run(0x0340, 0x03ed)
    active_writes = [(pc, addr, v) for pc, addr, rw, v in cpu.access
                     if rw == "write" and 0x1000 <= addr < 0x1080]
    expected = [(0x38b, 0x1052, 1), (0x38e, 0x1053, 0x50),
                (0x3bb, 0x1054, 1), (0x3c8, 0x1055, 0xff),
                (0x3d5, 0x1051, 5), (0x3e3, 0x1050, initial_control | 1)]
    require(active_writes == expected, "boot table enables channel 5 alone")
    require((0xd84, 4, "write", initial_port | 0x20) in cpu.access, "pin-map byte and bit")
    require(not any(addr in (REQUEST, REQUEST + 1, TARGET, TARGET + 1, PENDING, 0xf4d0)
                    for _, addr, _, _ in cpu.access), "boot channel touched request/queue")
    return dict(entry="0x0340", stop="0x03ed", channel_mask=code[0xa47], selector=code[0xa32],
                pin_bank_byte="0x0004", pin_bank_before=initial_port,
                pin_bank_after=cpu.xram[4], control_before=initial_control,
                channel_bytes=cpu.xram[0x1050:0x1056].hex())


def host_to_channel(code, request, phase, ticks, scans):
    """Join the firmware's existing event-81 input to a delivered timer event."""
    cpu = ChannelReplay(code)
    cpu.summarize_callbacks = True
    cpu.xram[PHASE] = phase
    cpu.xram[4] = 0x48
    cpu.run(0xd154)
    cpu.run(0xa661)
    cpu.transaction(0xff, 3)
    cpu.transaction(0x6e, request >> 8)
    cpu.transaction(0x6f, request & 0xff)
    accepted = 0x120 <= request <= 0x1ff
    readback = (cpu.transaction(0x6e) << 8) | cpu.transaction(0x6f)
    require(readback == (request if accepted else 0x150), "firmware host readback")
    cpu.entries.clear()
    before = cpu.word(ACTIVE)
    expected = before
    for _ in range(ticks):
        cpu.run(0x800b)
    for _ in range(scans):
        cpu.run(0xb0b8)
    possible = ticks > 0 and scans > 0 and phase in (1, 3)
    if accepted and possible:
        expected += max(-8, min(8, request - before))
    require(cpu.word(ACTIVE) == expected and cpu.entries.count(0x2033) == int(possible),
            "end-to-end output")
    require(cpu.xram[4] == 0x48 and cpu.xram[0x1050:0x1052] == bytes((1, 5)) and
            cpu.word(0x1054) == 0x01ff, "channel configuration preserved during service")
    return dict(request=request, phase_before=phase, interrupts=ticks, scans=scans,
                readback=readback, service_calls=cpu.entries.count(0x2033), active_before=before,
                active_after=expected, channel_bytes=cpu.xram[0x1050:0x1056].hex(),
                request_after=cpu.word(REQUEST), pending_mask_after=cpu.xram[PENDING])


def boot_route(code, xor_matches, sum_matches):
    # Start immediately after the banked checksum loop, with its two computed
    # accumulator bytes supplied independently. No bank remapping is simulated.
    cpu = ChannelReplay(code)
    cpu.direct[1] = code[0x2022] ^ (0 if xor_matches else 1)
    cpu.direct[0] = (-sum(code[0x2020:0x2030]) + (0 if sum_matches else 1)) & 0xff
    stop = 0x2030 if xor_matches and sum_matches else 0x0200
    cpu.run(0x0198, stop)
    require((0x01b6 in cpu.visited) == (stop == 0x2030), "reset code route")
    if stop == 0x2030:
        cpu.run(0x2030, 0xc326)
    return dict(entry="0x0198", seeded_checksum_xor_matches=xor_matches,
                seeded_checksum_sum_matches=sum_matches, target=hex(stop),
                control_sfr85=cpu.direct[0x85])


# The first 64 KiB are used with fixed 8051 CODE addresses, as in the R4 study.
# All slices below are deliberately narrow so the original firmware stays external.
WINDOWS = (
    (0x0198, 9, "post-checksum XOR comparison"),
    (0x01ae, 14, "sum branch: enter runtime via 2030 or boot fallback via 0200"),
    (0x02e3, 4, "boot fallback loop advances to the 0340 channel block"),
    (0x0340, 13, "boot slot counter and eight channels"),
    (0x0363, 10, "boot enable mask from CODE:0a47"),
    (0x037b, 20, "boot channel high and low writes at 0x1002 + 16*slot"),
    (0x039f, 9, "select slot's secondary byte as the bit-selector argument"),
    (0x03b9, 13, "program channel register offsets +4 and +5"),
    (0x03d3, 17, "write channel +1 and set +0 bit 0"),
    (0x0bee, 12, "split selector into byte index and bit index"),
    (0x0c1d, 11, "selector bank begins at XDATA zero"),
    (0x0d4f, 15, "selector bounds, read-modify-write branch"),
    (0x0d67, 7, "form bit and combine with sampled byte"),
    (0x0d80, 6, "write resulting selector byte"),
    (0x0a31, 2, "CODE data: slot-5 selector 0x0025"),
    (0x0a41, 2, "CODE data: boot slot-5 word 0x0150"),
    (0x0a47, 1, "CODE data: boot mask 0x20"),
    (0x9a39, 9, "timer initialization at d154 and runtime channel setup at a661"),
    (0xd154, 26, "16-bit Timer0 setup, reload f63b, interrupt enable and start"),
    (0x800b, 3, "application vector jumps to ISR"),
    (0xdae6, 26, "save registers, reload TL0/TH0, OR event bit, restore and RETI"),
    (0xc375, 19, "main event scanner call and loop back"),
    (0xb0b8, 13, "scan 32 event flags, starting at index zero"),
    (0xb0e2, 11, "skip unset bit; save EA and disable interrupts"),
    (0xb106, 10, "XOR serviced bit and restore EA"),
    (0xb110, 24, "CODE base e441, offset group*24 + bit*3, consume descriptor"),
    (0xd96c, 11, "load event address high and low from descriptor then jump indirect"),
    (0x2ffb, 6, "indirect function dispatch through DPTR"),
    (0xe444, 3, "CODE data: event bit 1 descriptor ff 80 16"),
    (0x8016, 3, "timer event handler trampoline"),
    (0xb2ea, 19, "FE84 exact-value phase discriminator"),
    (0xb300, 16, "phase 1 and phase 3 make the shared service call"),
    (0xb369, 11, "post-dispatch increment of phase followed by AND 3"),
    (0xdf39, 18, "service wrapper; second call is 0x2033"),
    (0x2033, 9, "pending mask is tested, independent of F4D0 bit 4"),
    (0xa5ae, 35, "read big-endian channel-code word at offsets 2/3, stride 16"),
    (0xa5eb, 16, "compute 0x1002+slot*16 and write active high byte"),
    (0xa612, 11, "compute active low-byte address"),
    (0x20db, 11, "service writes active high, then active low"),
    (0xb3fe, 12, "subtract helper copies slot and delta then reads active"),
    (0xb423, 7, "do nothing if active <= lower"),
    (0xb43c, 9, "compare unsigned delta with distance to lower bound"),
    (0xb473, 20, "decrease synchronizes mirror then writes channel word"),
    (0xb7a0, 12, "add helper copies slot and delta then reads active"),
    (0xb7bf, 10, "do nothing if active >= upper"),
    (0xb7d9, 9, "compare delta with available room"),
    (0xb80c, 20, "increase synchronizes mirror then writes channel word"),
    (0xa661, 11, "runtime initialization starts with slot mask 0x20"),
    (0xa67b, 12, "upper bound table begins at CODE e584"),
    (0xa69c, 12, "lower bound table begins at CODE e594"),
    (0xa6b9, 3, "initialize channel from default"),
    (0xd294, 9, "mode zero: apply default immediately"),
    (0xa776, 2, "equal active returns before updating request mirror"),
    (0xa7b2, 32, "different value: active pair written first, then request mirror"),
    (0xa6ce, 29, "runtime channel writes +4=1,+5=ff,+1=5"),
    (0xa6f0, 15, "runtime channel enables bit0 for masked slot"),
    (0xe57e, 2, "CODE data: runtime default for slot 5"),
    (0xe58e, 2, "CODE data: runtime upper limit for slot 5"),
    (0xe59e, 2, "CODE data: runtime lower limit for slot 5"),
)
SLEIGH_POINTS = (0x340, 0x363, 0x37b, 0x38b, 0x38e, 0x3a5, 0xd84, 0x3d5, 0x3e3, 0xd154, 0xd161,
                 0xd164, 0xd169, 0x800b, 0xdaec, 0xdaf6, 0xc375, 0xb0e2, 0xb10b, 0xb122, 0xd96e, 0x3000,
                 0x8016, 0xb300, 0xb30d, 0xb370, 0xdf3c, 0x2037, 0xa5bc, 0xa5c8, 0xa5f9, 0x20e5, 0xb407,
                 0xb428, 0xb443, 0xb485, 0xb7a9, 0xb7c7, 0xb7e0, 0xb81e, 0xa6d0, 0xa6dd, 0xa6ea, 0xa6fd, 0xa776, 0xa7c7)
SLEIGH_RECEIPT = "8cdfa992399952d95a901ab309add27d3857882583849f7c5176babc76910e81"


def prepare_sleigh(code, scratch):
    scratch.mkdir(parents=True, exist_ok=True)
    (scratch / "common.bin").write_bytes(code)
    # Reuse the R4 language/SHA checks and SLEIGH PseudoDisassembler verbatim.
    source = (ROOT / "analysis/tools/ghidra/Wrx90MbecTmc.java").read_text(encoding="utf-8")
    addresses = ", ".join(hex(pc) for pc in SLEIGH_POINTS)
    source, changes = re.subn(r"int\[\] addresses = \{.*?\};", "int[] addresses = {" + addresses + "};",
                              source, flags=re.S)
    require(changes == 1, "Ghidra list template changed")
    (scratch / "Wrx90MbecTmc.java").write_text(source, encoding="utf-8")


def check_sleigh(path):
    entries = re.findall(r"\b(MBEC [0-9a-f]{4} [0-9a-f]+ [^\r\n(]+)",
                         path.read_text(encoding="utf-8"))
    receipt = "".join(line.rstrip() + "\n" for line in entries).encode()
    require([int(line.split()[1], 16) for line in entries] == list(SLEIGH_POINTS) and
            hashlib.sha256(receipt).hexdigest() == SLEIGH_RECEIPT, "independent 8051 decoder receipt")


def collect(code):
    phase_rows = []
    for phase in range(256):
        row = scheduler_case(code, phase, 2, ["item"])["trace"][0]
        phase_rows.append([phase, row["phase"], row["service_calls"]])
    # legacy_quirk wrx90e_tmc_timer0_pending_bit_coalesces: IRQ sets one sticky bit.
    ordered = [
        scheduler_case(code, 0, 0, ["scan", "irq", "irq", "scan", "scan", "irq", "scan"]),
        scheduler_case(code, 1, 0, ["irq", "irq", "item", "item"]),
        scheduler_case(code, 1, 0, ["irq", "scan", "irq", "scan", "irq", "scan"]),
        scheduler_case(code, 3, 0x05, ["irq", "item", "scan"]),
        scheduler_case(code, 3, 0x05, ["irq", "scan"]),
        scheduler_case(code, 0xff, 0, ["irq", "item", "irq", "item"]),
        scheduler_case(code, 1, 2, ["item"], mask=0, service_flags=0x10),
        scheduler_case(code, 1, 2, ["item"], mask=0x20, service_flags=0),
        scheduler_case(code, 0, 0, ["irq", "item"] * 20),
    ]
    adjust = []
    for direction in ("decrease", "increase"):
        for active, low, high, delta in (
                (336, 288, 511, 0), (336, 288, 511, 1), (336, 288, 511, 8),
                (336, 288, 511, 48), (336, 288, 511, 175), (336, 288, 511, 65535),
                (288, 288, 511, 0), (511, 288, 511, 0), (287, 288, 511, 0xffff),
                (512, 288, 511, 0xffff), (336, 336, 336, 1), (336, 350, 320, 8),
                (0xfff6, 1, 0xffff, 0xffff), (1, 0, 0xffff, 0xffff)):
            adjust.append(direct_case(code, direction, active, low, high, delta))
        for slot in (0, 4, 6, 7):
            adjust.append(direct_case(code, direction, 0x1234, 0x100, 0xe000, 0x101, slot))
    boot = [boot_channel(code, port, control) for port, control in ((0, 0), (0x48, 0xa0), (0xff, 0xff))]
    reset = [boot_route(code, xor_matches, sum_matches) for xor_matches, sum_matches in
             ((True, True), (False, True), (True, False))]
    runtime = [output_init(code, control, active) for control, active in
               ((0, 0), (0x48, 0x14f), (0xa0, 0x150), (0xff, 0xffff))]
    combined = [host_to_channel(code, *case) for case in (
        (0x175, 1, 1, 1), (0x120, 3, 2, 2), (0x151, 1, 1, 1), (0x150, 1, 1, 1),
        (0x1ff, 3, 3, 1), (0x200, 1, 1, 1), (0x11f, 1, 1, 1), (0x175, 0, 1, 1),
        (0x175, 1, 0, 1), (0x175, 1, 1, 0))]
    counts = dict(timer_register_setup=1, phase_byte_sweep=len(phase_rows),
                  ordered_event_sequences=len(ordered), immediate_channel_adjustments=len(adjust),
                  reset_code_routes=len(reset), boot_channel_configuration=len(boot),
                  runtime_channel_configuration=len(runtime),
                  host_to_channel_sequences=len(combined))
    digest = hashlib.sha256(bytes(v for row in phase_rows for v in row)).hexdigest()
    return dict(counts=counts, original_scenarios=sum(counts.values()), timer0_setup=timer_setup(code),
                initial_phase_sweep=dict(inputs=256, phases_calling_service=[x[0] for x in phase_rows if x[2]],
                                        next_phase="(original + 1) & 3 after dispatch",
                                        receipt_sha256=digest,
                                        receipt_layout="concatenated old phase, next phase, service-call count as bytes"),
                event_sequences=ordered, direct_adjustments=adjust, reset_code_routes=reset,
                boot_configuration=boot,
                runtime_configuration=runtime, host_to_channel=combined)


def report(args):
    image, _, _, _ = R4["firmware"](args.cap)
    code = image[:65536]
    if args.prepare_sleigh:
        prepare_sleigh(code, args.prepare_sleigh)
    if args.sleigh_log:
        check_sleigh(args.sleigh_log)
    anchors = [dict(rva=hex(addr), bytes=code[addr:addr + length].hex(), instruction_or_data=why)
               for addr, length, why in WINDOWS]
    return dict(platform="WRX90E", track="A", round="R5", original="Pro WS WRX90E-SAGE SE 1405",
                replay_script="analysis/tools/replay-r5-wrx90-a.py",
                source=dict(capsule_sha256=R4["CAP_SHA"], mbec_sha256=R4["MBEC_SHA"],
                            common_code_sha256=R4["COMMON_SHA"], mbec_id="$ecinfo$MBEC-X690-0139",
                            address_basis="8051 common CODE RVA equals MBEC file offset for 0x0000..0xffff; XDATA and SFR addresses use separate spaces.",
                            extraction="reuse digest-locked nested UEFI FFS/LZMA extraction in replay-r4-wrx90-tmc-firmware.py",
                            instruction_anchors=anchors),
                independent_decoder=dict(name="Ghidra 12.2 SLEIGH 8051:BE:16:default",
                                         sites=len(SLEIGH_POINTS), receipt_sha256=SLEIGH_RECEIPT,
                                         reproduction="Supply --prepare-sleigh DIR, import DIR/common.bin at CODE:0 with BinaryLoader, -noanalysis -processor 8051:BE:16:default -scriptPath DIR -postScript Wrx90MbecTmc.java -scriptlog LOG; verify with --sleigh-log LOG."),
                scope=dict(backend="synthetic XDATA/SFR and interrupt delivery; unchanged firmware bytes",
                           timer="Timer0 in 16-bit mode, TH0:TL0=f63b, 2501 timer increments after reload to overflow. ISR sets F900 bit 1. The dispatcher clears the event before calling descriptor FF:8016. FE84 phases 1 and 3 invoke 2033. Relative interval is every other accepted dispatch once phase is normalized.",
                           elapsed_service_time=None, actual_timer_input_hz=None,
                           output="The service writes the high and low bytes of the active word to XDATA[0x1052] and XDATA[0x1053], in that order. Both bounded adjust functions read the same word. In the 01b9 -> 0200 boot fallback, the 0340 block uses selector 0x25 to set XDATA[0004].5. This block writes 1051, 1054, 1055 and sets 1050 bit 0. On the 01b3 -> 2030 runtime startup path, A661 configures the channel without writing XDATA[0004].",
                           runtime_ranges="CODE slot-5 defaults initialize raw active=336, lower=288, upper=511. Host-supplied input and firmware service limits remain distinct.",
                           direct_function_provenance="b3fe and b7a0 are explicitly invoked original function bodies; a normal slot-5 caller for either has not been established.",
                           physical_pin=None, identified_pwm_or_dac=None, raw_to_physical_units=None,
                           unrelated_firmware_callbacks="The scheduler replay returns from enumerated non-channel callbacks at their entries, including the siblings around 2033 in df39; boot block stops at 03ed. item executes only event index 1; scan traverses the entire original 32-entry scanner. IRQ injection represents a delivered interrupt, not wall time.",
                           summarized_callbacks=[hex(pc) for pc in sorted(ChannelReplay.CALLBACKS)],
                           hardware_measured=False),
                legacy_quirk=["wrx90e_tmc_timer0_pending_bit_coalesces",
                              "wrx90e_tmc_init_equal_active_retains_request"],
                r6="Resolve the MBEC peripheral register map, channel-5 selector 0x25 pin mux and schematic net, then pin function/transfer curve; identify timer clock/divider against SFR 0x86 bit 1 and independent timing evidence. Distinguish callable adjustment bodies from actual board-event callers.",
                replay=collect(code))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cap", type=Path, required=True, help="original ASUS WRX90E-SAGE-SE 1405 capsule")
    parser.add_argument("--output", type=Path)
    parser.add_argument("--check", type=Path)
    parser.add_argument("--prepare-sleigh", type=Path, help="emit an external common view and Java verifier in scratch")
    parser.add_argument("--sleigh-log", type=Path, help="check independent decoder log")
    args = parser.parse_args()
    data = (json.dumps(report(args), indent=2) + "\n").encode("utf-8")
    if args.check:
        require(args.check.read_bytes() == data, "R5 WRX90E firmware replay report differs")
    if args.output:
        args.output.write_bytes(data)
    elif not args.check:
        print(data.decode("utf-8"), end="")

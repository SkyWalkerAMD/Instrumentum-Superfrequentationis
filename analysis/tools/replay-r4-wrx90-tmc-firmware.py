#!/usr/bin/env python3
"""Replay the WRX90E 1405 MBEC TMC consumer from the unmodified BIOS capsule."""
import argparse
import hashlib
import json
import lzma
import re
import struct
import uuid
from pathlib import Path

CAP_SHA = '79bc86dfae16f33be8184dd09325d3372c4209e217ae04c30bc1204f0cc9f5db'
MBEC_SHA = '9cfe99cba31b29a42460beaad24e6492b98ac7bc47dfdfcdb62efb35678614f6'
MEC_SHA = 'e4cea57c9e8698226c62e2d5c194965fd83b6ce2f540f228cd6fbb33e3cc8044'
COMMON_SHA = 'd060c7323472e33b0d40c73a565ad00cad046acefa2ad310ff3b55c9714af44f'
SLEIGH_SHA = '538c669c7e7a5a7a2da381b8115926b203c024e126dadd5fac3c6193a7b08601'


def sha(block):
    return hashlib.sha256(block).hexdigest()


def require(condition, message):
    if not condition:
        raise ValueError(message)


def get_ffs(data, address, guid, kind):
    header = data[address:address + 24]
    require(header[:16] == uuid.UUID(guid).bytes_le and header[18] == kind, 'FFS identity')
    ffs_size = int.from_bytes(header[20:23], 'little')
    section = data[address + 24:address + ffs_size]
    require(len(section) == int.from_bytes(section[:3], 'little') and section[3] == 2, 'guided section')
    require(section[4:20] == uuid.UUID('EE4E5898-3914-4259-9D6E-DC7BD79403CF').bytes_le, 'LZMA GUID')
    start, = struct.unpack_from('<H', section, 20)
    return lzma.decompress(section[start:], format=lzma.FORMAT_ALONE)


def firmware(capsule):
    cap = capsule.read_bytes()
    require(sha(cap) == CAP_SHA, 'expected ASUS Pro WS WRX90E-SAGE SE BIOS 1405')
    descriptor = cap.index(b'$ASUSROM$\0\0\0\x02\x02\x0e\x05Pro-WS-WRX90E-SAGE-SE')
    table = cap.index(b'_FD_', descriptor, descriptor + 256)
    require(struct.unpack_from('<III', cap, table + 4) == (0xfe000000, 0, 0x20000)
            and cap[table + 40:table + 48] == b'ECFWROM\0', 'ASUS first flash region')
    mec = cap[0x1000:0x21000]
    require(sha(mec) == MEC_SHA and mec[0x10280:0x10294] == b'PHCM_1701_STORM_PEAK', 'MEC1701 identity')
    outer = get_ffs(cap, 0x10ea0a0, '9E21FD93-9C72-4C15-8C4B-E77F1DB2D792', 0x0b)
    raw = get_ffs(outer, 0x131f688, '38715E0A-ECD3-4776-8AC4-7D93510A7468', 2)
    require(raw[:4] == bytes.fromhex('04000219') and len(raw) == 131076, 'raw MBEC section')
    mbec = raw[4:]
    require(sha(mbec) == MBEC_SHA and sha(mbec[:65536]) == COMMON_SHA, 'MBEC image digests')
    require(mbec[0xe5cc:].startswith(b'$ecinfo$MBEC-X690-0139'), 'MBEC identification')
    return mbec, mec, descriptor, table


class Mcs51:
    """Execute the common-code 8051 instructions visited here. XDATA is simulated RAM."""
    def __init__(self, code):
        self.code = code
        self.direct = bytearray(256)
        self.xram = bytearray(65536)
        self.visited = set()

    @property
    def a(self):
        return self.direct[0xe0]

    @a.setter
    def a(self, value):
        self.direct[0xe0] = value & 0xff

    @property
    def dptr(self):
        return self.direct[0x82] | self.direct[0x83] << 8

    @dptr.setter
    def dptr(self, value):
        self.direct[0x82], self.direct[0x83] = value & 0xff, (value >> 8) & 0xff

    def run(self, entry, stop=0xffff):
        self.pc = entry
        self.direct[0x81] = 0x40
        self.carry = 0
        self.push(0xff)
        self.push(0xff)
        for _ in range(3000):
            if self.pc == stop:
                return
            self.visited.add(self.pc)
            self.step()
        raise ValueError(f'instruction limit at {self.pc:#x}')

    def push(self, value):
        self.direct[0x81] += 1
        self.direct[self.direct[0x81]] = value & 0xff

    def pop(self):
        value = self.direct[self.direct[0x81]]
        self.direct[0x81] -= 1
        return value

    def byte(self):
        value = self.code[self.pc]
        self.pc += 1
        return value

    def branch(self, take):
        offset = self.byte()
        if take:
            self.pc += offset if offset < 128 else offset - 256

    def rhs(self, op):
        mode = op & 15
        if mode == 4:
            return self.byte()
        if mode == 5:
            return self.direct[self.byte()]
        require(mode >= 8, 'unexpected indirect operand')
        return self.direct[op & 7]

    def step(self):
        pc = self.pc
        op = self.byte()
        r = op & 7
        if op in (0x02, 0x12):  # LJMP / LCALL
            address = self.byte() * 256 + self.byte()
            if op == 0x12:
                self.push(self.pc)
                self.push(self.pc >> 8)
            self.pc = address
        elif op == 0x22:
            self.pc = self.pop() * 256 + self.pop()
        elif op == 0xd0:
            destination = self.byte()
            self.direct[destination] = self.pop()
        elif op == 0x73:
            self.pc = (self.dptr + self.a) & 0xffff
        elif op == 0x93:
            self.a = self.code[(self.dptr + self.a) & 0xffff]
        elif op == 0x90:
            self.dptr = self.byte() * 256 + self.byte()
        elif op == 0xe0:
            self.a = self.xram[self.dptr]
        elif op == 0xf0:
            self.xram[self.dptr] = self.a
        elif op == 0xa3:
            self.dptr += 1
        elif op == 0x74:
            self.a = self.byte()
        elif op == 0x75:
            destination = self.byte()
            self.direct[destination] = self.byte()
        elif 0x78 <= op <= 0x7f:
            self.direct[r] = self.byte()
        elif op == 0x85:
            source = self.byte()
            self.direct[self.byte()] = self.direct[source]
        elif 0x88 <= op <= 0x8f:
            self.direct[self.byte()] = self.direct[r]
        elif 0xa8 <= op <= 0xaf:
            self.direct[r] = self.direct[self.byte()]
        elif op == 0xe5:
            self.a = self.direct[self.byte()]
        elif op == 0xf5:
            self.direct[self.byte()] = self.a
        elif 0xe8 <= op <= 0xef:
            self.a = self.direct[r]
        elif 0xf8 <= op <= 0xff:
            self.direct[r] = self.a
        elif op in (0x04, 0x14):
            self.a += 1 if op == 0x04 else -1
        elif 0x08 <= op <= 0x0f:
            self.direct[r] = (self.direct[r] + 1) & 0xff
        elif op in (0xc3, 0xd3):
            self.carry = int(op == 0xd3)
        elif op in (0x13, 0x33):
            old = self.a
            if op == 0x13:
                self.a, self.carry = (self.carry << 7) | (old >> 1), old & 1
            else:
                self.a, self.carry = (old << 1) | self.carry, old >> 7
        elif op == 0xc4:
            self.a = (self.a << 4) | (self.a >> 4)
        elif op == 0xe4:
            self.a = 0
        elif op == 0xf4:
            self.a = ~self.a
        elif op == 0xa4:
            product = self.a * self.direct[0xf0]
            self.a, self.direct[0xf0], self.carry = product & 0xff, product >> 8, 0
        elif 0x24 <= op <= 0x2f or 0x34 <= op <= 0x3f:
            result = self.a + self.rhs(op) + (self.carry if op >= 0x34 else 0)
            self.a, self.carry = result, int(result > 255)
        elif 0x94 <= op <= 0x9f:
            result = self.a - self.rhs(op) - self.carry
            self.a, self.carry = result, int(result < 0)
        elif 0x44 <= op <= 0x4f:
            self.a |= self.rhs(op)
        elif 0x54 <= op <= 0x5f:
            self.a &= self.rhs(op)
        elif 0x64 <= op <= 0x6f:
            self.a ^= self.rhs(op)
        elif op == 0x20:  # JB ACC.0
            require(self.byte() == 0xe0, 'unexpected bit address')
            self.branch(bool(self.a & 1))
        elif op in (0x40, 0x50, 0x60, 0x70, 0x80):
            conditions = {0x40: self.carry, 0x50: not self.carry, 0x60: self.a == 0,
                          0x70: self.a != 0, 0x80: True}
            self.branch(conditions[op])
        elif op in (0xb4, 0xb5) or 0xb8 <= op <= 0xbf:
            value = self.a if op in (0xb4, 0xb5) else self.direct[r]
            other = self.direct[self.byte()] if op == 0xb5 else self.byte()
            self.carry = int(value < other)
            self.branch(value != other)
        elif 0xd8 <= op <= 0xdf:
            self.direct[r] = (self.direct[r] - 1) & 0xff
            self.branch(self.direct[r] != 0)
        else:
            raise ValueError(f'unimplemented instruction {op:#x} at {pc:#x}')

    def put(self, addr, value):
        self.xram[addr:addr + 2] = value.to_bytes(2, 'big')

    def word(self, addr):
        return int.from_bytes(self.xram[addr:addr + 2], 'big')

    def transaction(self, register, data=None):
        # Model a completed host input phase. Run the original 80/81 command
        # table, bank dispatch, byte handlers and callbacks up to their shared exit.
        self.xram[0xf937] = 0x80 if data is None else 0x81
        self.xram[0xf939] = 2 if data is None else 3
        self.xram[0x181d] = 0
        self.xram[0xf946] = register
        self.xram[0x181b] = register if data is None else data
        self.run(0x80fe, 0x824f)
        return self.xram[0x181b]


def replay(code):
    # Request words and bounds are in raw firmware counts. Every setup is synthetic.
    rows = [
        ('whole raw range', 0, 0xffff, 0x01a0, 0x018f, [0x198, 0x190, 0x18f]),
        ('inclusive lower', 0x0180, 0x0190, 0x0190, 0x0180, [0x188, 0x180]),
        ('inclusive upper', 0x0180, 0x0190, 0x0180, 0x0190, [0x188, 0x190]),
        ('below lower', 0x0180, 0x0190, 0x0186, 0x017f, []),
        ('above upper', 0x0180, 0x0190, 0x0186, 0x0191, []),
        ('already active', 0, 0xffff, 0xf001, 0xf001, []),
        ('equal limits', 0xf080, 0xf080, 0xf079, 0xf080, [0xf080]),
        ('upper crossed by one', 0, 0xfffe, 0xfff6, 0xffff, []),
        ('zero without wrap', 0, 0x90, 9, 0, [1, 0]),
        ('ffff without wrap', 0, 0xffff, 0xfff6, 0xffff, [0xfffe, 0xffff]),
        ('inverted limits', 0x0200, 0x0100, 0x0150, 0x0180, []),
    ]
    results = []
    for name, low, high, active, request, steps in rows:
        cpu = Mcs51(code)
        initial, untouched = 0xa55a, 0xcafe
        cpu.put(0xf76e, initial)
        cpu.put(0x1052, active)
        cpu.put(0xf7ae, low)
        cpu.put(0xf78e, high)
        cpu.put(0xfded, untouched)
        cpu.xram[0xf4d0] = 0x41
        cpu.transaction(0xff, 3)
        require(cpu.transaction(0xff) == 3, 'bank selection')
        cpu.transaction(0x6e, request >> 8)
        require(cpu.word(0xf76e) == (request & 0xff00) | (initial & 0xff), 'high-byte staging')
        require(cpu.word(0x1052) == active and cpu.word(0xfded) == untouched and cpu.xram[0xfdf3] == 0,
                'even register scheduled work')
        cpu.transaction(0x6f, request & 0xff)
        readback = cpu.transaction(0x6e) * 256 + cpu.transaction(0x6f)
        require(readback == (request if low <= request <= high else active), 'firmware readback')
        require(cpu.word(0x1052) == active, 'synchronous active value')
        require(cpu.word(0xfded) == (request if steps else untouched), 'pending word')
        require(cpu.xram[0xfdf3] == (0x20 if steps else 0), 'pending mask')
        require(cpu.xram[0xf4d0] == (0x51 if steps else 0x41), 'service bit before')
        trace = []
        for idx, value in enumerate(steps):
            cpu.run(0x2033)
            trace.append(cpu.word(0x1052))
            require(trace[-1] == value, 'service count')
            require(cpu.xram[0xfdf3] == (0x20 if idx + 1 < len(steps) else 0), 'service pending bit')
        cpu.run(0x2033)
        require(cpu.word(0x1052) == (steps[-1] if steps else active) and cpu.xram[0xf4d0] == 0x41,
                'idle service did not preserve the other flag bits')
        results.append(dict(case=name, lower=low, upper=high, active=active, request=request,
                            readback=readback, service_active_words=trace, instruction_sites=len(cpu.visited)))
    return results

def pending_boundaries(code):
    results = []
    for name, writes, old_pair, active, pending, queued, expect_pair, expect_queue, expect_flag in [
        ('high byte alone', [(0x6e, 0x12)], 0x01ab, 0x0234, 0, 0x0022, 0x12ab, 0x0022, 0),
        ('low byte arrives first', [(0x6f, 0x34), (0x6e, 0x12)], 0x01ab, 0x0234, 0, 0x0022,
         0x1234, 0x0134, 0x20),
        ('no delivery', [], 0x01ab, 0x0234, 0, 0x0022, 0x01ab, 0x0022, 0),
        # legacy_quirk: matching the active word leaves an older queued target intact.
        ('equals active while earlier target pending', [(0x6e, 0x02), (0x6f, 0x34)], 0x0177,
         0x0234, 0x20, 0x0177, 0x0234, 0x0177, 0x20),
        ('valid request with another pending channel', [(0x6e, 0x01), (0x6f, 0x34)], 0x01ab,
         0x0234, 1, 0x0022, 0x0134, 0x0134, 0x21),
    ]:
        cpu = Mcs51(code)
        cpu.put(0xf76e, old_pair)
        cpu.put(0x1052, active)
        cpu.put(0xf7ae, 0)
        cpu.put(0xf78e, 0xffff)
        cpu.put(0xfded, queued)
        cpu.xram[0xfdf3] = pending
        cpu.xram[0xf4d0] = 0x11 if pending else 1
        cpu.transaction(0xff, 3)
        for register, value in writes:
            cpu.transaction(register, value)
        observed = (cpu.transaction(0x6e) << 8) | cpu.transaction(0x6f)
        require((observed, cpu.word(0xfded), cpu.xram[0xfdf3]) == (expect_pair, expect_queue, expect_flag),
                'write ordering / preexisting work')
        require(cpu.word(0x1052) == active, 'unserviced queue changed active')
        results.append(dict(case=name, delivered=writes, initial=old_pair, active=active,
                            pending_mask_before=pending, queued_before=queued, readback=observed,
                            queued_after=expect_queue, pending_mask_after=expect_flag))
    idle = Mcs51(code)
    idle.xram[0xf4d0] = 0x11
    idle.run(0x2033)
    require(idle.xram[0xf4d0] == 0x11 and 0x20f7 not in idle.visited, 'entry fast return')
    results.append(dict(case='empty queue with pre-set service flag', calls=1, before=0x11, after=0x11))
    return results


ANCHORS = (
    (0x811a, '814580815581', 'switch entries for commands 0x80 and 0x81'),
    (0x814a, '12bfef', 'LCALL read dispatcher'),
    (0x816a, '12c5a7', 'LCALL write dispatcher'),
    (0xc5b1, 'bfff18', 'CJNE R7,#0xff,normal write'),
    (0xc5b7, '24fb5002', 'bank index 0 through 4 accepted'),
    (0xc5bd, '90f4ffeff0', 'store bank selector'),
    (0xc5f5, '028857', 'LJMP bank-three write handler'),
    (0xc038, '12d8e0', 'LCALL bank-three read handler'),
    (0xd8f6, '74002ff582e434f7', 'form F700 + register for ordinary bank-three reads'),
    (0xd900, 'e0', 'MOVX A,@DPTR'),
    (0x8942, '12934e', 'each write saves its byte through indexed XDATA helper'),
    (0x9356, '2400f582e434f7f583eff0', 'write requested byte to F700 + register'),
    (0x8946, '20e003', 'JB ACC.0: odd register alone advances to word consumer'),
    (0x894c, '249b1293a9', 'subtract 0x65 and shift right one in helper: 0x6f selects slot 5'),
    (0x8951, '7af77984', 'upper limit table base F784'),
    (0x8964, 'd39de5f09c501f', 'unsigned request > upper branches to fallback'),
    (0x896b, '7af779a4', 'lower limit table base F7A4'),
    (0x8983, 'c39de5f09c503f', 'unsigned request >= lower branches to consumer'),
    (0x89c6, '022d0b', 'restore active word into the indexed F764 request table'),
    (0x89dd, '02a722', 'LJMP to target consumer'),
    (0xa776, '6062', 'unchanged active word returns without queue mutation'),
    (0xa790, 'f0a3eff0', 'big-endian queued word at FDE3 + slot*2'),
    (0xa7a5, '90fdf3f0', 'store updated channel mask'),
    (0xa7ad, '4410f0', 'set shared service bit 4'),
    (0x2033, '90fdf3e07003', 'service routine skips all writes when pending mask is empty'),
    (0x2078, '74082dfd', 'step up eight counts when difference >= 8'),
    (0x20a7, '74f82dfd', 'step down eight counts when difference >= 8'),
    (0x20c3, 'b50515', 'compare target and next low byte before clearing mask'),
    (0x20d7, '90fdf3f0', 'store channel-done mask'),
    (0x20e4, 'edf0', 'write next active low byte'),
    (0x20fb, '54eff0', 'clear service bit 4 when no channels remain'),
)


def host_anchors(source):
    data = source.read_bytes()
    require(sha(data) == '44598dc8177050599afcc46f6355504161f942330d7917d1aaa010d864aaff10',
            'expected OCTool 1.5.06 x86-64 ELF')
    phoff, = struct.unpack_from('<Q', data, 32)
    entsize, count = struct.unpack_from('<HH', data, 54)
    loads = [struct.unpack_from('<IIQQQQQQ', data, phoff + i * entsize) for i in range(count)]
    loads = [p for p in loads if p[0] == 1]
    image_base = min(p[3] for p in loads)
    result = []
    for address, raw, description in [
        (0x9ceb5c, 'f20f5e05bce5bf00', 'DIVSD by 6.25 at 0x15cd120'),
        (0x15cd120, struct.pack('<d', 6.25).hex(), 'little-endian binary64 divisor'),
        (0x9ceb64, 'f20f2cd8', 'CVTTSD2SI, truncate before splitting bytes'),
        (0x9ceb7c, '0fb6cfe8cc3daeff', 'high byte, then EC write from 0x9ceb7f'),
        (0x9ceb84, '0fb6cb', 'low byte'),
        (0x9ceb94, 'e8b73daeff', 'second EC write at register 0x6f'),
        (0x9cdd7f, 'be60090000', 'refresh uses decimal literal 2400 for label_35'),
    ]:
        expected = bytes.fromhex(raw)
        p = next(p for p in loads if p[3] <= address and address + len(expected) <= p[3] + p[5])
        offset = p[2] + address - p[3]
        require(data[offset:offset + len(expected)] == expected, 'original host anchor')
        result.append(dict(va=hex(address), rva=hex(address - image_base), file_offset=hex(offset),
                           bytes=raw, instruction_or_data=description))
    return dict(sha256=sha(data), elf_image_base=hex(image_base), anchors=result,
                previous_rea='docs/validation/r3-wrx90-tmc-rea.json')


def report(args):
    mbec, mec, descriptor, region = firmware(args.cap)
    if args.common_view:
        args.common_view.write_bytes(mbec[:65536])
    if args.sleigh_log:
        lines = re.findall(r'\b(MBEC [0-9a-f]{4} [0-9a-f]+ [^\r\n(]+)', args.sleigh_log.read_text())
        canonical = ''.join(line.rstrip() + '\n' for line in lines).encode()
        require(len(lines) == 25 and sha(canonical) == SLEIGH_SHA, 'Ghidra 8051 instruction receipt')
    anchors = []
    for address, raw, observation in ANCHORS:
        expected = bytes.fromhex(raw)
        require(mbec[address:address + len(expected)] == expected, f'8051 anchor {address:#x}')
        anchors.append(dict(rva=hex(address), va=hex(address), bytes=raw, instruction_or_data=observation))
    physical = [(0xacb6, '312c', 'CMP r4,#0x31: plane-selection register'),
                (0xeb6, 'ff223e21', 'default plane 0xff with 62 entries'),
                (0xef4, '0af020f8', 'register plane 0xe5 from the platform initializer')]
    for offset, raw, _ in physical:
        require(mec[offset:offset + len(bytes.fromhex(raw))] == bytes.fromhex(raw), 'MEC counterexample anchor')
    cases = replay(mbec)
    boundaries = pending_boundaries(mbec)
    return dict(
        platform='WRX90E', track='A', original='OCTool 1.5.06 / ASUS Pro WS WRX90E-SAGE SE BIOS 1405',
        method='SHA-locked original common-code instructions executed with a bounded 8051 interpreter. '
               'Host input phase and XDATA are simulated. Timing and device output measurements are unavailable.',
        replay_script='analysis/tools/replay-r4-wrx90-tmc-firmware.py',
        host=host_anchors(args.elf),
        firmware=dict(
            capsule_sha256=CAP_SHA, board='Pro WS WRX90E-SAGE SE', version='1405',
            flash_descriptor_offset=hex(descriptor), first_fd_record_offset=hex(region),
            outer_ffs=dict(guid='9E21FD93-9C72-4C15-8C4B-E77F1DB2D792', capsule_offset='0x10ea0a0'),
            inner_ffs=dict(guid='38715E0A-ECD3-4776-8AC4-7D93510A7468',
                           offset_in_first_lzma_output='0x131f688'),
            raw_section_bytes=len(mbec), sha256=MBEC_SHA, identifier='$ecinfo$MBEC-X690-0139',
            common_code_sha256=COMMON_SHA, address_basis='8051 CODE VA = common-window RVA = MBEC file '
            'offset for the first 65536 bytes; all other code banks are outside the replay.',
            instruction_anchors=anchors),
        separate_firmware=dict(name='PHCM_1701_STORM_PEAK', architecture='ARM Thumb', offset='0x1000',
            bytes=131072, sha256=MEC_SHA, payload_file_offset='0x280', load_address='0xb0000',
            anchors=[dict(region_file_offset=hex(off), va=hex(0xb0000 + off - 0x280),
                         rva=hex(off-0x280), bytes=raw, interpretation=label) for off,raw,label in physical],
            finding='This observed default-plane implementation selects at register 0x31. '
                    'The OCTool selector 0xff and slot 5 consumer were matched to the separate MBEC image.'),
        consumers=dict(request='bank 3 0x6e:0x6f -> XDATA 0xf76e:0xf76f, high byte first',
            trigger='low-byte store, slot (0x6f - 0x65) >> 1 = 5',
            bounds='inclusive unsigned 16-bit lower 0xf7ae:0xf7af / upper 0xf78e:0xf78f',
            out_of_range='request word immediately replaced with current 0x1052:0x1053',
            accepted='different value copied unchanged to 0xfded:0xfdee; FDF3 bit 5 and F4D0 bit 4 set',
            service='0x2033 moves active 0x1052:0x1053 toward queued target by at most 8 raw counts per call',
            scaling='The host divides the parsed edit by 6.25 and truncates. The recovered firmware '
                    'preserves the raw word on the way to slot 5 and operates in raw integer counts.',
            physical_output_unit=None, service_period=None, live_board_verified=False,
            evidence_gap='No calibration from XDATA 0x1052:0x1053 to an identified physical output '
                         'or measured interval between service invocations was established.'),
        rea=dict(common_code_open_sha256=COMMON_SHA, format='raw-binary', architecture='8051',
                 mapping='0x0000..0xffff', provider='Windows REA Ghidra P0',
                 instruction_status='capability_unavailable / target_format_unsupported',
                 local_decoder='analysis/tools/ghidra/Wrx90MbecTmc.java',
                 independent_decoder='Ghidra 12.2 8051:BE:16:default SLEIGH',
                 independent_decoded_sites=25, normalized_sleigh_receipt_sha256=SLEIGH_SHA,
                 reproduction='Generate --common-view in scratch. Import as BinaryLoader at CODE:0 '
                    'with processor 8051:BE:16:default, -noanalysis, -scriptPath analysis/tools/ghidra, '
                    '-postScript Wrx90MbecTmc.java and -scriptlog. Pass that log to --sleigh-log.'),
        legacy_quirk=[
            'The host still supplies label_35 as literal 2400 while the firmware target and active word can differ.',
            'wrx90e_tmc_equal_active_keeps_pending_target: An in-range request equal to the active word '
            'leaves a previously queued different target pending.'],
        simulated_cases=len(cases) + len(boundaries), raw_8051_replays=cases,
        raw_8051_boundary_replays=boundaries)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cap', type=Path, required=True, help='original WRX90E-SAGE-SE BIOS 1405 capsule')
    parser.add_argument('--elf', type=Path, required=True, help='OCTool Linux 1.5.06 ELF')
    parser.add_argument('--output', type=Path)
    parser.add_argument('--common-view', type=Path, help='write the first 64 KiB for offline Ghidra disassembly')
    parser.add_argument('--sleigh-log', type=Path, help='verify the Ghidra script log against the 25-site receipt')
    args = parser.parse_args()
    payload = json.dumps(report(args), indent=2) + '\n'
    if args.output:
        args.output.write_bytes(payload.encode('utf-8'))
    else:
        print(payload, end='')

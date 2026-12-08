#!/usr/bin/env python3
"""Compare the original W890 motherboard voltage readers and the independent rail window."""
import argparse
from collections import Counter, deque
import hashlib
import json
from pathlib import Path
import re
import runpy
import struct

from capstone import Cs, CS_ARCH_X86, CS_MODE_64, CS_OP_MEM
from capstone.x86_const import X86_REG_RIP
from unicorn import UC_HOOK_CODE
from unicorn import x86_const as x86


HERE = Path(__file__).resolve().parent
R6 = runpy.run_path(str(HERE / 'replay-r6-w890-b.py'))
A6 = runpy.run_path(str(HERE / 'replay-r6-w890-a.py'))
W = R6['w890']
PM = R6['pm']
BASE = R6['PE_BASE']
PANEL, UI, WIDGETS, STACK, STOP = (PM[x] for x in ('PANEL', 'UI', 'WIDGETS', 'STACK', 'STOP'))
BOARD = 'motherboard'
RAIL = 'rail-window'
MEMBERS = (0x30, 0x38, 0x40, 0x48)
VOLTAGE_LABELS = ('label_8', 'label_9', 'label_10', 'label_11', 'label_12', 'label_18')
ELF_UI = (0x128, 0x118, 0xb8, 0x140, 0xb0, 0xc8)
PE_UI = (0xd8, 0x158, 0x120, 0xc8, 0x118, 0x100)
GNR_WIN = 0x45280ac
ELF_VOLT = {'motherboard': (0xa3e080, 2565), 'rd_vcore': (0x3ce3a0, 9),
            'rd_voltage': (0x3ce090, 782), 'vrm192c::rd_vcore': (0x3cb5b0, 618),
            'vrm1929::rd_vcore': (0x3cdd50, 823), 'rd_vcore2': (0x3cc420, 350),
            'vrm1929::rd_vcore2': (0x3cc0e0, 826), 'stop': (0x3acd20, 0x45), 'start': (0x3acd70, 0x48)}
VOLTS_WIN = {0xd66680: 0x59d, 0x43da80: 5, 0x43ecb0: 0x592, 0x43c380: 0x3f8,
             0x43e5b0: 0x32d, 0x43e260: 0x344, 0x43cc20: 0x34d}
RAILS_WIN = {0xd6d570: 0xc13, 0x43f250: 0xa5, 0x4411c0: 0xa5,
             0x4407a0: 0xa19, 0x43fd70: 0xa27, 0x441ec0: 0xc36}
# A constructor at the board and the rail window calls the same four concrete controller constructors.
PROBE_WIN = {0xd65a35: 0x21, 0x28edd0: 0x94, 0x4450d0: 5, 0x4437a0: 0x161, 0x4450e0: 7}
GATE_WIN = {0x445000: 0x4f, 0x244350: 0x4f}
ELF_LATE = (0x432770, 0x3cc950, 0x3bff40, 0x3c0230)
PE_LATE = (0x437890, 0x436760, 0x438ea0, 0x439550)


def digest(data):
    return hashlib.sha256(data).hexdigest()


def sha_json(rows):
    return digest(json.dumps(rows, sort_keys=True, separators=(',', ':')).encode())


def u64(value):
    return struct.pack('<Q', value)


def board_trace(alternate, words):
    """Normal voltage polling exchanges, including page selection and restoration of the input gate."""
    first, second = (0xb0, 0xb4) if alternate else (0xa4, 0xa8)
    coordinates = ((0xa0, 0), (first, 1), (first, 0), (second, 0), (0xac, 0), (0xac, 1))
    trace = []
    for i, ((address, page), word) in enumerate(zip(coordinates, words, strict=True)):
        trace.extend(({'op': 'write-ecram', 'bank': 0, 'index': 4, 'value': 0},
                      {'op': 'write-byte', 'address': address, 'command': 0, 'value': page},
                      {'op': 'write-block', 'address': address, 'command': 0xcd, 'length': 4,
                       'bytes': [0, 0, 0, 32]},
                      {'op': 'read-block', 'address': address, 'command': 0xcd, 'length': 4,
                       'bytes': [0x91 + i, 0xf1 - i, word & 255, word >> 8]},
                      {'op': 'write-block', 'address': address, 'command': 0xcd, 'length': 4,
                       'bytes': [0, 0, 0, 0]},
                      {'op': 'write-ecram', 'bank': 0, 'index': 4, 'value': 2}))
    return trace


class Transcript:
    def __init__(self, events, cut=None, late=False):
        self.events = events
        self.cut = cut
        self.late = late
        self.seen = 0
        self.late_calls = 0
        self.block_bytes = []
        self.gate = 2
        self.published = []
        self.returned = []
        self.setter_sites = []
        self.readers_entered = []
        self.stopped = None

    def exchange(self, stop, **request):
        event = self.events[self.seen]
        assert all(event.get(k) == v for k, v in request.items()), (self.seen, event, request)
        if self.cut == self.seen:
            self.stopped = 'before-' + request['op']
            stop()
            return None
        self.seen += 1
        if request['op'] == 'write-ecram':
            self.gate = request['value']
        if request['op'] == 'read-block':
            assert len(event['bytes']) == event['length'] == 4
            self.block_bytes.append(event['bytes'])
        return event

    def other_getter(self, stop):
        if self.late and self.late_calls == 7:
            self.stopped = 'before-final-ocp'
            stop()
            return None
        self.late_calls += 1
        return 100 + self.late_calls


def construct_elf(fixture, read, status):
    ctor = A6['Constructor'](fixture, read, status, (0x99, 0x98))
    assert ctor.run('motherboard_construct_targets', instruction_limit=32000)['outcome'] == 'motherboard-refresh-entry'
    images = {}
    for member in MEMBERS:
        obj = ctor.u64(ctor.u64(ctor.output + member) + 8)
        images[member] = bytes(ctor.uc.mem_read(obj, 0x210 if member == 0x30 else 0x258))
    return images


class ELFBoard(W.Panel):
    def __init__(self, code, read, objects, gnr, observation):
        super().__init__(code, read, None)
        self.observation = observation
        self.input_objects = objects
        self.map(A6['GNR'], 1)
        self.uc.mem_write(A6['GNR'], bytes([gnr]))
        self.map(A6['WORD_FACTOR'], 8)
        self.uc.mem_write(A6['WORD_FACTOR'], read(A6['WORD_FACTOR'], 8))

    def prepare(self, symbol):
        self.put64(self.output + 0x50, self.ui)
        for member, blob in self.input_objects.items():
            parent, chip = self.alloc(16), self.alloc(len(blob))
            self.put64(self.output + member, parent)
            self.put32(parent + 4, 0x781 if member == 0x30 else 0x789)
            self.put64(parent + 8, chip)
            self.uc.mem_write(chip, blob)
            table = self.u64(chip)
            for off, target in ((0xa0, 0x3acd20), (0x260, 0x3acd70)):
                entry = self.read(table + off, 8)
                assert entry == u64(target)
                self.map(table + off, 8)
                self.uc.mem_write(table + off, entry)

    def hook(self, uc, pc, size, userdata):
        if pc in (0xa3e18a, 0xa3e197, 0xa3e1a3, 0xa3e1af, 0xa3e1bb, 0xa3e1c7):
            self.observation.returned.append(self.reg('rax') & 0xffffffff)
        W.base.Machine.hook(self, uc, pc, size, userdata)

    def external(self, name):
        pc = int(name, 16)
        a, b, c, d = (self.reg(k) for k in ('rdi', 'rsi', 'rdx', 'rcx'))
        obs = self.observation
        def exchange(**request):
            return obs.exchange(lambda: self.stop('capture-ended'), **request)
        if pc == 0x4b2950:
            exchange(op='write-ecram', bank=b, index=c, value=d)
        elif pc == 0x3a4770:
            exchange(op='write-byte', address=a, command=b, value=c)
        elif pc == 0x3a4e80:
            exchange(op='write-block', address=a, command=b, length=d, bytes=list(self.vector_bytes(c)))
        elif pc == 0x3a55f0:
            record = exchange(op='read-block', address=b, command=c, length=d)
            if record:
                self.set_vector(a, bytes(record['bytes']))
                self.ret(a)
            return
        elif pc == 0x3a4180:
            self.ret(1)
            return
        elif pc in ELF_LATE:
            value = obs.other_getter(lambda: self.stop('capture-ended'))
            if value is not None:
                self.ret(value)
            return
        elif pc == 0xdd6610:
            obs.published.append((self.widgets[a], self.strings[self.u64(b)]))
        else:
            super().external(name)
            return
        if not obs.stopped:
            self.ret()


class Win:
    """Unicorn has only fixed-image code, small synthetic heap objects, and explicit mock callbacks."""
    def __init__(self, chunks, ports, images, observation, window, gnr=False):
        self.m = PM['Replay']()
        self.cpu = self.m.cpu
        self.obs = observation
        self.window = window
        self.heap = 0x60600000
        self.ports = {}
        self.strings = {}
        self.objects = {}
        self.probing = False
        self.probe_io = []
        self.probe_status = 0
        for address, blob in chunks:
            self.m.put(BASE + address, blob)
        self.m.put(BASE + GNR_WIN, struct.pack('<I', int(gnr)))
        self.m.put(PANEL + 0x50, u64(UI))
        for offset in range(0, 0x4d0, 8):
            self.m.put(UI + offset, u64(WIDGETS + offset))
        for member, blob in images.items():
            parent, chip = self.allocate(16), self.allocate(len(blob))
            self.objects[member] = chip
            self.m.put(PANEL + member, u64(parent))
            self.m.put(parent + 4, struct.pack('<I', 0x781 if member == 0x30 else 0x789))
            self.m.put(parent + 8, u64(chip))
            self.m.put(chip, blob)
        for loc in ports:
            if loc in IAT:
                target = 0x60700000 + IAT.index(loc) * 16
                self.m.put(BASE + loc, u64(target))
            else:
                target = BASE + loc
            self.ports[target] = loc
            self.m.hook(target, self.callback)
        if window == BOARD:
            for site in (0xd66777, 0xd66782, 0xd6678d, 0xd66799, 0xd667a5, 0xd667b1):
                self.cpu.hook_add(UC_HOOK_CODE, self.save_voltage, begin=BASE + site, end=BASE + site)
        else:
            for rva in (0x4407a0, 0x43fd70, 0x441ec0):
                self.cpu.hook_add(UC_HOOK_CODE, self.enter_rail_reader, begin=BASE+rva, end=BASE+rva)

    def save_voltage(self, *_):
        self.obs.returned.append(self.reg('eax'))

    def enter_rail_reader(self, _cpu, address, _size, _user):
        member = MEMBERS[len(self.obs.readers_entered)]
        assert self.reg('rcx') == self.objects[member]
        assert address - BASE == {0x30: 0x4407a0, 0x38: 0x441ec0, 0x40: 0x43fd70, 0x48: 0x441ec0}[member]
        self.obs.readers_entered.append(member)

    def reg(self, name, value=None):
        reg = getattr(x86, 'UC_X86_REG_' + name.upper())
        if value is None:
            return self.cpu.reg_read(reg)
        self.cpu.reg_write(reg, value)

    def allocate(self, length):
        assert 0 < length <= 4096
        ptr = self.heap
        self.heap += (length + 15) & ~15
        assert self.heap < 0x60700000
        self.m.put(ptr, bytes(length))
        return ptr

    def ptr(self, loc):
        return struct.unpack('<Q', self.cpu.mem_read(loc, 8))[0]

    def vector(self, obj):
        first, end = self.ptr(obj), self.ptr(obj + 8)
        assert 0 <= end - first < 256
        return bytes(self.cpu.mem_read(first, end - first)) if first != end else b''

    def put_vector(self, obj, data):
        original = self.allocate(len(data))
        self.m.put(original, data)
        self.m.put(obj, struct.pack('<3Q', original, original + len(data), original + len(data)))
        return original

    def callback(self, cpu, address, _size, _user):
        pc = self.ports[address]
        a, b, c, d = (self.reg(k) for k in ('rcx', 'rdx', 'r8', 'r9'))
        obs = self.obs
        def exchange(**request):
            return obs.exchange(cpu.emu_stop, **request)
        if self.probing and pc in (0x4d75e0, 0x4d85a0, 0x4d3ef0):
            if pc == 0x4d75e0:
                self.probe_io.append(['write', b & 255, c & 255, d & 255])
            elif pc == 0x4d85a0:
                self.probe_io.append(['write', b & 255, 0, c & 255])
            else:
                self.probe_io.append(['read', b & 255, 0])
                self.reg('eax', self.probe_status)
        elif pc == 0x4d75e0:
            exchange(op='write-ecram', bank=b & 255, index=c & 255, value=d & 255)
        elif pc == 0x28e4f0:
            exchange(op='write-byte', address=a & 255, command=b & 255, value=c & 255)
        elif pc == 0x28e1d0:
            exchange(op='write-block', address=a & 255, command=b & 255, length=d & 255, bytes=list(self.vector(c)))
        elif pc == 0x28d7c0:
            row = exchange(op='read-block', address=b & 255, command=c & 255, length=d & 255)
            if row:
                self.put_vector(a, bytes(row['bytes']))
                self.reg('rax', a)
        elif pc == 0x28df20:
            row = exchange(op='read-word', address=a & 255, command=b & 255)
            if row:
                self.reg('eax', row['value'])
        elif pc == 0x28db10:
            self.reg('eax', 1)
        elif pc in PE_LATE:
            result = obs.other_getter(cpu.emu_stop)
            if result is not None:
                self.reg('eax', result)
        elif pc == 0xe51c2c:
            self.reg('rax', self.allocate(a))
        elif pc in (0x485c0, 0x47f50):
            # std::vector<double> and the two inner descriptors. All appends are at end().
            assert b == self.ptr(a + 8)
            before = self.vector(a)
            size = 8 if pc == 0x485c0 else 24
            ptr = self.put_vector(a, before + bytes(cpu.mem_read(c, size)))
            self.reg('rax', ptr + len(before))
        elif pc == 0x4c210:
            # Destruction of the old two-row temporary when its successor is moved into place.
            self.m.put(a, bytes(24))
        elif pc == 0xe52ba0:
            def fp(reg):
                return struct.unpack('<d', u64(self.reg(reg) & ((1 << 64) - 1)))[0]
            assert fp('xmm0') == 2.0
            self.reg('xmm0', struct.unpack('<Q', struct.pack('<d', 2.0 ** fp('xmm1')))[0])
        elif pc in (0xf87718, 0xf875f0):
            if pc == 0xf87718:
                assert c & 0xffffffff == 10
                val = str(W.signed32(b))
            else:
                assert (c & 255, d & 0xffffffff) == (ord('g'), 6)
                val = format(struct.unpack('<d', u64(self.reg('xmm1') & ((1 << 64) - 1)))[0], '.6g')
            self.strings[a] = val
            self.reg('rax', a)
        elif pc in (0xf89838, 0xf89a90, 0xf8a178):
            value = W.signed32(b) if pc == 0xf89838 else self.strings[b]
            obs.published.append((a - WIDGETS, value))
            obs.setter_sites.append(self.ptr(self.reg('rsp')) - BASE - 6)
        elif pc == 0xe52030:
            assert a == self.ptr(BASE + 0x4520ab8)
        elif pc not in (0xe51c68, 0xf87a10):
            raise ValueError(f'unexpected PE callback {pc:#x} from {self.ptr(self.reg("rsp")) - BASE:#x}')

    def board_probe(self, status):
        self.probing, self.probe_status = True, status
        self.reg('rbx', PANEL)
        self.reg('rsp', STACK + 0xe00)
        self.cpu.emu_start(BASE + 0xd65a35, BASE + 0xd65a56, count=2500)
        assert self.reg('rip') == BASE + 0xd65a56
        assert self.probe_io == [['write', 0x28, 0, 0], ['write', 2, 0, 0xb4], ['write', 3, 0, 0],
                                 ['write', 0, 0, 7], ['read', 1, 0]]
        self.probing = False

    def run(self):
        self.reg('rcx', PANEL)
        self.reg('rsp', STACK + 0xfc8)
        self.m.put(self.reg('rsp'), u64(STOP))
        self.reg('fpcw', 0x037f)
        start = 0xd66680 if self.window == BOARD else 0xd6d570
        self.cpu.emu_start(BASE + start, STOP, count=65000)
        assert self.reg('rip') == STOP or self.obs.stopped, hex(self.reg('rip') - BASE)


IAT = (0xf87718, 0xf875f0, 0xf87a10, 0xf89838, 0xf89a90, 0xf8a178)
PE_PORTS = (0xe51c2c, 0xe51c68, 0x4d75e0, 0x28e4f0, 0x28e1d0, 0x28d7c0, 0x28df20, 0xe52030)


def reader_chunks(image, spans):
    """Map the validated functions, both native vtables and their file-backed RIP-relative constants."""
    read = lambda address, n: image.read(BASE + address, n)
    cs = Cs(CS_ARCH_X86, CS_MODE_64)
    cs.detail = True
    chunks = [(va, read(va, 0x338)) for va in (0xfeed68, 0xfef0b0)]
    constants = {}
    for va, size in spans.items():
        code = read(va, size)
        chunks.append((va, code))
        for instruction in cs.disasm(code, va):
            for op in instruction.operands:
                if op.type != CS_OP_MEM or op.mem.base != X86_REG_RIP or instruction.mnemonic in ('lea', 'call', 'jmp'):
                    continue
                target = instruction.address + instruction.size + op.mem.disp
                if 0xf00000 <= target < BASE and target != GNR_WIN:
                    constants[target] = max(constants.get(target, 0), op.size)
    chunks.extend((a, read(a, n)) for a, n in sorted(constants.items()))
    return chunks


class ELFRail(R6['Rail']):
    """Start at refresh and follow all four controller reads and the return after the 42nd setter."""
    def external(self, name):
        if int(name, 16) in (0xdc8db0, 0xddc840):
            self.setter_sites.append(self.u64(self.reg('rsp')) - 5)
        super().external(name)

    def hook(self, uc, pc, size, user):
        if pc == 0xa479d0:
            self.entered_refresh = True
        if pc in (0x3d1a10, 0x3d4070, 0x3d1190):
            index = len(self.reader_calls)
            assert self.reg('rsi') == self.objects_by_member[MEMBERS[index]]
            self.reader_calls.append(MEMBERS[index])
        W.base.Machine.hook(self, uc, pc, size, user)


def rail_return_fixture(read):
    names = ('first_reader', 'dual_reader', 'reader_78e', 'mc_ec_reader', 'stopec', 'startec', 'vcore_reader')
    spans = {name: R6['SPANS'][name] for name in names}
    spans['rail-refresh'] = (0xa479d0, 0xa479d0 + 4635)
    return W.instruction_fixture(read, spans), spans


def full_rail_trace(variant):
    trace = R6['baseline_trace']()
    if variant:
        for index, event in enumerate(trace):
            if event['op'] == 'read-word':
                event['value'] += variant
            if event['op'] == 'read-block':
                event['bytes'][2] ^= 1 + (index + variant) % 3
    return trace


def validate_bindings(elf_read, pe_read):
    # Constructor member store immediately precedes the instruction that loads the Qt object name.
    elf_refs = (0xa3ad02, 0xa3abb8, 0xa3a405, 0xa3aeea, 0xa3a360, 0xa3a551)
    pe_refs = (0xd687b7, 0xd691d6, 0xd68d76, 0xd68670, 0xd68cd2, 0xd68ae8)
    cs = Cs(CS_ARCH_X86, CS_MODE_64)
    cs.detail = True
    result = {}
    for image, read, refs, offsets, distance in (('elf', elf_read, elf_refs, ELF_UI, 12),
                                                ('pe', pe_read, pe_refs, PE_UI, 11)):
        bindings = []
        for name, loc, member in zip(VOLTAGE_LABELS, refs, offsets, strict=True):
            store = next(cs.disasm(read(loc-distance, 15), loc-distance))
            op = next(cs.disasm(read(loc, 15), loc))
            assert store.mnemonic == 'mov' and store.operands[0].type == CS_OP_MEM
            assert store.operands[0].mem.disp == member and op.mnemonic == 'lea'
            assert op.operands[1].mem.base == X86_REG_RIP
            literal = loc + op.size + op.operands[1].mem.disp
            assert read(literal, len(name)+1) == name.encode() + bytes(1)
            bindings.append(dict(object=name, member=hex(member), store_rva=hex(store.address),
                                 name_lea_rva=hex(loc), literal_rva=hex(literal)))
        result[image] = bindings
    return result


def rail_bindings(read, start, size, ui_register, widget_register):
    cs = Cs(CS_ARCH_X86, CS_MODE_64)
    cs.detail = True
    recent = deque(maxlen=5)
    bindings = {}
    for ins in cs.disasm(read(start, size), start):
        ops = ins.operands
        if ins.mnemonic == 'lea' and len(ops) == 2 and ops[1].type == CS_OP_MEM and ops[1].mem.base == X86_REG_RIP:
            literal = ins.address + ins.size + ops[1].mem.disp
            name = read(literal, 24).split(bytes(1), 1)[0]
            if re.fullmatch(rb'(lineEdit|comboBox)(?:_\d+)?', name):
                store = next(d for d in reversed(recent) if d.mnemonic == 'mov'
                             and d.op_str.startswith('qword ptr [' + ui_register + ' + ')
                             and d.op_str.endswith('], ' + widget_register))
                member = store.operands[0].mem.disp
                assert member in R6['WIDGETS'] and member not in bindings
                bindings[member] = (name.decode(), hex(store.address), hex(ins.address))
        recent.append(ins)
    assert bindings.keys() == R6['WIDGETS'].keys()
    return bindings


def expected_voltages(words, gnr):
    # Index order follows panel getter calls. Page zero of A4/B0 differs from its page one.
    factors = (10, 10, 5, 10, 5, 5) if gnr else (5,) * 6
    return [((word & 0xfff) + 49) * slope if word & 0xfff else 0
            for word, slope in zip(words, factors, strict=True)]


def windows_ports(window):
    if window == BOARD:
        return (*PE_PORTS, *PE_LATE, 0x28db10, 0x4d85a0, 0x4d3ef0, 0xf87718, 0xf8a178, 0xf87a10)
    return (*PE_PORTS, 0x485c0, 0x47f50, 0x4c210, 0xe52ba0, *IAT)


def source_evidence(elf, pe, rail_spans):
    original_elf = {**A6['probe']['SPANS'], **R6['BIND'], **rail_spans}
    elf_spans = {**{name: (a, b-a) for name, (a, b) in original_elf.items()}, **ELF_VOLT,
                 'Ui_w890_mb::setupUi': (0xa39770, 0xa3df61-0xa39770),
                 'Ui_w890_vrm_module::setupUi': (0xa41950, 24423)}
    pe_spans = {**R6['PE_CTORS'], **VOLTS_WIN, **RAILS_WIN, **PROBE_WIN, **GATE_WIN,
                0xd659b1: 0x84, 0xd67820: 0x2ff1, 0xd6efd0: 0x5724}
    widgets = (0xd6d60f, 0xd6d6e2, 0xd6d82c, 0xd6d9e8, 0xd6dc0c, 0xd6de5d, 0xd6e025)
    pe_anchors = (0xd65970, 0xd659c8, 0xd659e9, 0xd65a0a, 0xd65a2b, 0xd65a37, 0xd65a46, 0xd65a51,
                  0xd66772, 0xd6677d, 0xd66788, 0xd66794, 0xd667a0, 0xd667ac, 0xd6680c, 0xd66838,
                  0x43ef09, 0x43f12c, 0x43e2b2, 0x43e2c5, 0x43e2c9, 0x43e2d3, 0x43e33a,
                  0x43e401, 0x43e409, 0x43e410, 0x43e416, 0x43e41a, 0x43e422, 0x43e4f1,
                  0x43cc74, 0x43cc76, 0x43e5fb, 0x43e74a, 0x43cdcd,
                  0xd6a87a, 0xd6d5a1, 0xd6d6fb, 0xd6da01, 0xd6dc25,
                  0x43f271, 0x4411e1, *widgets)
    elf_anchors = (0xa3e185, 0xa3e192, 0xa3e19e, 0xa3e1aa, 0xa3e1b6, 0xa3e1c2, 0xa3e22a, 0xa3e25c,
                   0x3ce21b, 0x3ce22a, 0x3ce2c4, 0x3cde48, 0x3ce019, 0x3ce01c, 0x3ce030,
                   0x3cde5d, 0x3cdf5d, 0x3cdf79, 0x3cdf80, 0x3cdf8a, 0x3cdfa7, 0x3cdfd8,
                   0xa47a04, 0xa47bc0, 0xa47f76, 0xa481ab)
    def spans(read, source):
        return [dict(symbol=name, rva=hex(a), size=size, sha256=digest(read(a, size)))
                for name, (a, size) in sorted(source.items(), key=lambda item: item[1][0])]
    def rows(read, pcs):
        return R6['evidence'](read, sorted(set(pcs)))
    vtables = {}
    for table, bindings in ((0xfeed68, {0xf8: 0x43e5b0, 0x330: 0x4407a0}),
                            (0xfef0b0, {0xf8: 0x43e260, 0x100: 0x43cc20, 0x188: 0x4450e0,
                                        0x268: 0x441ec0, 0x330: 0x43fd70})):
        for slot, method in bindings.items():
            assert pe(table + slot, 8) == u64(BASE + method)
        vtables[hex(table)] = {hex(slot): hex(method) for slot, method in bindings.items()}
    return {'elf': {'sha256': PM['ELF_SHA'], 'basis': 'ELF load VA starting at zero',
                    'spans': spans(elf, elf_spans), 'instructions': rows(elf, elf_anchors)},
            'pe': {'sha256': PM['PE_SHA'], 'basis': 'PE RVA from image base 0x140000000',
                   'spans': spans(pe, {hex(a): (a, n) for a, n in pe_spans.items()}),
                   'instructions': rows(pe, pe_anchors), 'validated_vtable_slots': vtables}}


def investigate(elf_path, pe_path):
    if not __debug__:
        raise ValueError('Replay assertions must be enabled')
    read = W.elf_reader(elf_path)
    pe = PM['Image'](pe_path, PM['PE_SHA'])
    read_pe = lambda a, size: pe.read(BASE+a, size)
    board_code = W.instruction_fixture(read, {name: (a, a+s) for name, (a, s) in ELF_VOLT.items()})
    ctor_code = W.instruction_fixture(read, A6['probe']['SPANS'])
    rail_code, rail_spans = rail_return_fixture(read)
    rail_ctor_code = W.instruction_fixture(read, R6['BIND'])
    pe_board_code = reader_chunks(pe, {**VOLTS_WIN, **GATE_WIN, **PROBE_WIN})
    pe_rail_code = reader_chunks(pe, {**RAILS_WIN, **GATE_WIN})
    pe_images = R6['pe_controller_images'](pe, 0xf7)
    elf_rail_images = R6['controller_images'](rail_ctor_code, read, 0xf7)
    elf_board_images = {status: construct_elf(ctor_code, read, status) for status in (0x40, 0xe1)}
    qt = W.qt_module.QtGeneralNumber(elf_path)
    board_rows, rail_rows = [], []
    board_example = None
    rail_publications = {}
    original_setters = []
    elf_names = rail_bindings(read, 0xa41950, 24423, 'rbp', 'r15')
    pe_names = rail_bindings(read_pe, 0xd6efd0, 0x5724, 'rsi', 'rbx')
    def board_case(name, status, gnr, words, cut=None, late=False):
        nonlocal board_example
        trace = board_trace(not (status & 31), words)
        observations = []
        for image in ('elf', 'pe'):
            obs = Transcript(trace, cut, late)
            if image == 'elf':
                machine = ELFBoard(board_code, read, elf_board_images[status], gnr, obs)
                result = machine.run('motherboard', instruction_limit=40000)['outcome']
                assert result == ('capture-ended' if obs.stopped else 'returned')
                offsets = ELF_UI
            else:
                machine = Win(pe_board_code, windows_ports(BOARD), pe_images, obs, BOARD, gnr)
                machine.board_probe(status)
                machine.run()
                offsets = PE_UI
            expected = expected_voltages(words, gnr)
            assert obs.returned == expected[:obs.seen//6]
            assert len(obs.published) == (0 if obs.stopped else 19)
            if obs.published:
                assert obs.published[:6] == list(zip(offsets, map(str, expected)))
            cells = [(VOLTAGE_LABELS[offsets.index(o)], text) for o, text in obs.published if o in offsets]
            observations.append({'transactions': obs.seen, 'returned_mv': obs.returned, 'gate_at_stop': obs.gate,
                                 'later_getters_returned': obs.late_calls, 'setter_calls': len(obs.published),
                                 'voltage_labels': cells, 'outcome': obs.stopped or 'returned'})
        assert observations[0] == observations[1]
        seen = 36 if cut is None else cut
        assert obs.seen == seen and obs.gate == (trace[seen-1]['value'] if seen and trace[seen-1]['op'] == 'write-ecram'
                                                 else 0 if seen % 6 else 2)
        assert obs.late_calls == (7 if late else 0 if cut is not None else 8)
        if board_example is None:
            board_example = dict(scenario=name, transactions=trace, observation=observations[0])
        brief = {k: v for k, v in observations[0].items() if k != 'voltage_labels'}
        board_rows.append(dict(scenario=name, probe_status=status, gnr=gnr, raw_words=words, cut_before=cut, **brief))

    same_raw = [0xf100]*6
    for status in (0x40, 0xe1):
        for gnr in (True, False):
            for word in (0xf100, 0, 0xf000, 1, 0xfff, 0xffff):
                board_case(f'code-{status:02x}-{int(gnr)}-{word:04x}', status, gnr, [word]*6)
            board_case(f'ordered-words-{status:02x}-{int(gnr)}', status, gnr,
                       [0x1001, 0x2110, 0x3011, 0x4177, 0x5000, 0x6f00])
        for cut in range(36):
            board_case(f'prefix-{status:02x}-{cut:02d}', status, True, same_raw, cut=cut)
        board_case(f'final-ocp-{status:02x}', status, True, same_raw, late=True)

    # Use all finite prefixes of a normal 76-event transcript. Every supplied block has exactly four bytes.
    # The second independent capture changes only documented word/data returns and exercises the same Qt setters.
    for variant in (0, 1):
        trace = full_rail_trace(variant)
        nominal = None
        limits = [len(trace), *range(len(trace))] if variant == 0 else [len(trace), 13, 14, 37, 38, 51, 52, 75]
        for limit in limits:
            elf = ELFRail(rail_code, read, None, qt, elf_rail_images, 'vcore', (), (), trace[:limit], {}, ())
            elf.setter_sites = []
            outcome = elf.run('rail-refresh', instruction_limit=50000)['outcome']
            allowed = ('returned', 'capture-ended')
            assert outcome in allowed and (outcome == 'returned') == (limit == len(trace))
            obs = Transcript(trace, limit if limit < len(trace) else None)
            win = Win(pe_rail_code, windows_ports(RAIL), pe_images, obs, RAIL)
            win.run()
            published = [[*R6['WIDGETS'][offset], value] for offset, value in obs.published]
            assert obs.seen == elf.count == limit
            assert published == elf.published, (variant, limit, published, elf.published)
            assert obs.readers_entered == elf.reader_calls
            if not original_setters:
                assert len(published) == 42
                for (offset, value), elf_site, pe_site in zip(obs.published, elf.setter_sites, obs.setter_sites, strict=True):
                    name, elf_store, elf_lea = elf_names[offset]
                    pe_name, pe_store, pe_lea = pe_names[offset]
                    assert name == pe_name
                    elf_op, pe_op = read(elf_site, 5), read_pe(pe_site, 6)
                    assert elf_op[0] == 0xe8 and pe_op[:2] == b'\xff\x15'
                    kind = 'setCurrentIndex' if name.startswith('comboBox') else 'setText'
                    assert elf_site+5+struct.unpack('<i', elf_op[1:])[0] == (0xdc8db0 if kind == 'setCurrentIndex' else 0xddc840)
                    assert pe_site+6+struct.unpack('<i', pe_op[2:])[0] == (0xf89838 if kind == 'setCurrentIndex' else 0xf89a90)
                    rail, field = R6['WIDGETS'][offset]
                    original_setters.append(dict(rail=rail, field_index=field, member=hex(offset), object=name, method=kind,
                                                 elf={'store': elf_store, 'name_lea': elf_lea, 'setter': hex(elf_site)},
                                                 pe={'store': pe_store, 'name_lea': pe_lea, 'setter': hex(pe_site)}))
            assert [entry['elf']['setter'] for entry in original_setters[:len(published)]] == list(map(hex, elf.setter_sites))
            assert [entry['pe']['setter'] for entry in original_setters[:len(published)]] == list(map(hex, obs.setter_sites))
            if nominal is None:
                nominal = published
                assert len(nominal) == 42
                rail_publications[str(variant)] = nominal
            required = sum(group for threshold, group in ((14,7), (38,14), (52,7), (76,14)) if limit >= threshold)
            assert len(published) == required and published == nominal[:required]
            rail_rows.append(dict(variant=variant, observed_events=limit, original_readers_entered=len(elf.reader_calls),
                                  setter_calls=len(published), ordered_setters_sha256=sha_json(published),
                                  outcome='returned' if limit == len(trace) else 'before-' + trace[limit]['op']))
    assert rail_publications['0'] != rail_publications['1']
    first_counts = Counter(x['setter_calls'] for x in rail_rows if x['variant']==0)
    assert dict(first_counts) == {0:14, 7:24, 21:14, 28:24, 42:1}
    sources = source_evidence(read, read_pe, rail_spans)
    original_counts = dict(elf_motherboard_constructor_paths=len(elf_board_images), elf_rail_four_controller_construction=1,
                           pe_shared_four_controller_construction=1, elf_board_refresh=len(board_rows),
                           pe_board_probe_and_refresh=len(board_rows), elf_rail_refresh=len(rail_rows), pe_rail_refresh=len(rail_rows))
    return dict(schema='octool.r7.w890-a.v1', platform='W890', track='A', hardware_accessed=False,
                original_sha256={'elf': PM['ELF_SHA'], 'pe': PM['PE_SHA']}, sources=sources,
                actions=['board-vcore1-refresh', 'vrm-rail-apply (readback publication)'],
                counts=dict(original_replays=sum(original_counts.values()), by_method=original_counts,
                            paired_board_cases=len(board_rows), paired_rail_cases=len(rail_rows),
                            unique_board_label_bindings=6, distinct_rail_setters=len(rail_publications['0']),
                            pe_instruction_anchors=len(sources['pe']['instructions']),
                            elf_instruction_anchors=len(sources['elf']['instructions'])),
                evidence_scope='Real four-object ELF and PE construction, two ELF board probe/constructor paths, actual PE board probe and address setter, '
                               'both complete refresh bodies, all six voltage readers and all four rail-window controller calls. All bus '
                               'interactions use fixed in-memory transcripts. Five leading board EC byte getters and eight later loadline/OCP getters use '
                               'mock returns. The partial runs stop immediately before an expected I/O call, or before the last OCP getter returns. '
                               'Only full four-byte CD responses are supplied. The PE constructor images come from the independent window calling the '
                               'same four parent constructors with the same class IDs, verified at the board call sites. The PE board probe and address overrides run separately '
                               'on those objects before refresh. The PE runtime and Qt import calls are memory callbacks, the ELF uses its normal Qt numeric formatter for the rail window.',
                baseline='R6 traced the ELF page-one reader and ELF 42-setter rail window. Main-track PE rail work ended at refresh entry. '
                         'R7 follows the four adjacent page-zero reader calls in both binaries and the complete PE rail readback, including the final cleanup and return.',
                board=dict(bindings=validate_bindings(read, read_pe), action='board-vcore1-refresh',
                           operand='Upper word of the little-endian four-byte CD reply, masked to twelve bits. A zero code returns zero.',
                           positions=['A0 p0','A4/B0 p1','A4/B0 p0','A8/B4 p0','AC p0','AC p1'],
                           scale_if_gnr=[10,10,5,10,5,5], scale_otherwise=[5,5,5,5,5,5],
                           nonzero_mv='scale * (code + 49)', threshold='All getters return before the first QLabel setter.',
                           first_normal=board_example, matched_cases=board_rows),
                rail=dict(action='vrm-rail-apply readback', read_order=['A0','A4','A8','AC'],
                          fixture_sha256={name:digest((R6['FIXTURES']/name).read_bytes()) for name in R6['TRACE_FILES']},
                          groups=[dict(completed_events=n, cumulative_setters=s, rails=rails) for n,s,rails in
                                  ((14,7,['vcore']), (38,21,['faon','fivra']), (52,28,['ehv']), (76,42,['mc0','mc1']))],
                          observations_by_full_prefix=dict(sorted(first_counts.items())),
                          ordered_setter_sites=original_setters,
                          ordered_setters_by_capture=rail_publications, matched_cases=rail_rows),
                legacy_quirk=['w890_a4_b0_page0_gnr_vcore_half_page1'],
                quirk_example='In both files, at either A4 or B0, GNR and code 0x100 produce 1525 on page zero and 3050 on page one. AC produces 1525 on both pages.',
                risk_tiers={'offline_read_only':'Original code executes in Unicorn. EC protocol requests go only to the fixed mock transcript.',
                            'hardware':'Hardware acceptance, electrical calibration and any polling side effects need physical validation.'},
                unresolved=['QComboBox values are original setter requests. The eventual displayed selection for an out-of-range input, Qt signal timing and physical units on a real board remain unverified.',
                            'An observation stop records a completed prefix. The return value, process state after interruption and native exception recovery are unobserved.'])


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('elf', type=Path)
    parser.add_argument('--pe', type=Path, required=True)
    mode=parser.add_mutually_exclusive_group(required=True)
    mode.add_argument('--output', type=Path)
    mode.add_argument('--check', type=Path)
    args=parser.parse_args()
    report=investigate(args.elf, args.pe)
    result=(json.dumps(report, indent=2)+'\n').encode()
    if args.check:
        assert args.check.read_bytes()==result, 'W890 R7 report differs'
    else:
        args.output.write_bytes(result)
    print(json.dumps(report['counts'], sort_keys=True))


if __name__ == '__main__':
    main()

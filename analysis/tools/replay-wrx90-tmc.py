#!/usr/bin/env python3
"""Replay TR5 TMC writes, its fixed panel label, and the separate RW ECRAM grid."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import struct

from unicorn import UC_HOOK_CODE, UC_HOOK_INSN
from unicorn import x86_const as x86


HERE = Path(__file__).resolve().parent
FIELDS = runpy.run_path(str(HERE / 'replay-tr5-first-apply-fields.py'))
QT = FIELDS['qt']
require = FIELDS['require']
PAIR = (0x6e, 0x6f)
PANEL, UI, EDIT, GRID = (QT['SCRATCH'] + x for x in (0x4000, 0x5000, 0x6000, 0x7000))


def native_hex_cells(elf):
    """Run the original hex digit padding/casing loop for every possible EC byte."""
    uc = QT['OriginalQt'](elf).uc
    raw = elf.read_bytes()
    shoff, = struct.unpack_from('<Q', raw, 40)
    stride, count = struct.unpack_from('<HH', raw, 58)
    sections = [struct.unpack_from('<IIQQQQIIQQ', raw, shoff + n * stride) for n in range(count)]
    relocations = {}
    for _, kind, _, _, offset, length, link, _, _, entry in sections:
        if kind != 4:  # ELF64_RELA
            continue
        symbols = sections[link]
        strings = sections[symbols[6]][4]
        for pos in range(offset, offset + length, entry):
            target, info = struct.unpack_from('<QQ', raw, pos)
            if target == 0x1c6e978:
                name, = struct.unpack_from('<I', raw, symbols[4] + (info >> 32) * symbols[9])
                start = strings + name
                relocations[target] = raw[start:raw.index(0, start)]
    require(relocations.get(0x1c6e978) == b'toupper', 'unexpected formatter import')
    require(uc.mem_read(0x14a4f0, 6) == bytes.fromhex('ff258244b201'), 'toupper PLT')
    require(uc.mem_read(0x370039, 6) == bytes.fromhex('83e0b583c808'), 'stream hex mode')
    require(uc.mem_read(0x164d23d, 3) == b'0x\0', 'grid prefix')
    stack = QT['SCRATCH'] + 0xc0000
    source, dest = PANEL, EDIT

    def toupper(uc, pc, size, unused):
        char = uc.reg_read(x86.UC_X86_REG_EDI)
        require(chr(char) in '0123456789abcdef', 'unexpected byte from hex stream')
        uc.reg_write(x86.UC_X86_REG_EAX, ord(chr(char).upper()))
        sp = uc.reg_read(x86.UC_X86_REG_RSP)
        target, = struct.unpack('<Q', uc.mem_read(sp, 8))
        uc.reg_write(x86.UC_X86_REG_RSP, sp + 8)
        uc.reg_write(x86.UC_X86_REG_RIP, target)

    uc.hook_add(UC_HOOK_CODE, toupper, begin=0x14a4f0, end=0x14a4f0)
    cells = []
    for value in range(256):
        # Only the libstdc++ stream result and libc's C-locale toupper are supplied.
        digits = format(value, 'x').encode()
        uc.mem_write(source, digits + bytes(1))
        uc.mem_write(stack + 0x70, struct.pack('<QQ', source, len(digits)))
        uc.mem_write(dest, struct.pack('<QQ', dest+0x10, 0) + bytes(16))
        uc.reg_write(x86.UC_X86_REG_RSP, stack)
        uc.reg_write(x86.UC_X86_REG_R12, dest)
        uc.reg_write(x86.UC_X86_REG_R15, dest+0x10)
        uc.emu_start(0x37007e, 0x370190, count=600)
        require(uc.reg_read(x86.UC_X86_REG_RIP) == 0x370190, 'formatter did not finish')
        text = bytes(uc.mem_read(dest + 0x10, 2)).decode('ascii')
        require(text == f'{value:02X}' and struct.unpack('<Q', uc.mem_read(dest+8, 8))[0] == 2,
                'hex digit mismatch')
        cells.append('0x' + text)
    return cells


class TmcApply(FIELDS['FirstApply']):
    def __init__(self, source, text, accept, hardware):
        super().__init__(source, {'lineEdit_17': text}, False, FIELDS['DEFAULT_INITIAL'], True)
        self.hardware = hardware
        self.accept_tmc = dict(zip(PAIR, accept, strict=True))
        self.memory = {(3, 0x6e): 0xa5, (3, 0x6f): 0x5a, (2, 0x6e): 0x21, (2, 0x6f): 0x43,
                       (3, 0x6d): 0x08, (3, 0x70): 0xf1}
        self.refresh_reads = []
        self.writes, self.port_writes = [], []

    def external(self, name):
        if name in ('ec_read', 'ec_write'):
            register, bank = self.reg('rsi'), self.reg('rdx')
            if self.in_refresh and name == 'ec_read':
                self.refresh_reads.append([bank, register])
            elif name == 'ec_write' and bank == 3 and register in PAIR:
                value = self.reg('rcx')
                accepted = self.accept_tmc[register]
                self.writes.append([register, value, accepted])
                self.port_writes.append(self.hardware.write_tmc(self.memory, register, value, accepted))
        super().external(name)


class Grid:
    """Execute the bank edit conversion, native scan loops and raw EC helpers on one mock."""
    # These jumps omit native ostream setup/formatting, widget scroll handling and destruction.
    # Native code still chooses the grid widget, iterates both axes and passes each byte to its formatter.
    stream_boundaries = {0x698ccb: 0x699010, 0x69901b: 0x6993f2, 0x699038: 0x6993f2,
                         0x699467: 0x69943b, 0x6995d0: 0x699734, 0x69974f: 0x69981d}

    def __init__(self, elf, hex_cells):
        self.qt = QT['OriginalQt'](elf)
        self.uc = self.qt.uc
        self.hex_cells = hex_cells
        for pc in (*self.stream_boundaries, 0xddc6d0, 0x698c7f, 0x36fdd0, 0xe3da70):
            self.uc.hook_add(UC_HOOK_CODE, self.boundary, begin=pc, end=pc)
        self.uc.hook_add(UC_HOOK_INSN, self.read_port, None, 1, 0, x86.UC_X86_INS_IN)
        self.uc.hook_add(UC_HOOK_INSN, self.write_port, None, 1, 0, x86.UC_X86_INS_OUT)

    def get(self, reg):
        return self.uc.reg_read(reg)

    def set(self, reg, value):
        self.uc.reg_write(reg, value)

    def ret(self):
        sp = self.get(x86.UC_X86_REG_RSP)
        target, = struct.unpack('<Q', self.uc.mem_read(sp, 8))
        self.set(x86.UC_X86_REG_RSP, sp + 8)
        self.set(x86.UC_X86_REG_RIP, target)

    def boundary(self, uc, pc, size, userdata):
        if pc in self.stream_boundaries:
            self.set(x86.UC_X86_REG_RIP, self.stream_boundaries[pc])
        elif pc == 0xddc6d0:
            require(self.get(x86.UC_X86_REG_RSI) == EDIT, 'unexpected bank edit')
            uc.mem_write(self.get(x86.UC_X86_REG_RDI), struct.pack('<Q', QT['STRING']))
            self.ret()
        elif pc == 0x698c7f:
            self.parsed = self.get(x86.UC_X86_REG_EAX)
            ok = self.get(x86.UC_X86_REG_RBP) - 0x3b9
            self.conversion_ok = bool(uc.mem_read(ok, 1)[0])
        elif pc == 0x36fdd0:
            # Capture the argument received by the original formatter. The text stream is a boundary.
            register = self.get(x86.UC_X86_REG_EBX)
            value = self.get(x86.UC_X86_REG_ESI)
            require(self.reads[-1] == [self.active_bank, register, value], 'wrong formatter input')
            self.cells.append(value)
            self.ret()
        elif pc == 0xe3da70:
            require(self.get(x86.UC_X86_REG_RDI) == GRID, 'unexpected destination text widget')
            self.published = True
            uc.emu_stop()

    def write_port(self, uc, port, size, value, userdata):
        pc = self.get(x86.UC_X86_REG_RIP)
        if self.in_tmc_write:
            require(size == 1 and port == (0x66 if pc in (0xa7da76, 0xa7daa4) else 0x62),
                    'unexpected banked EC port')
            self.request_ports.append([port, value])
            if pc == 0xa7dac0:
                require(self.request_ports == [[0x66, 0x81], [0x62, 0xff], [0x62, 3], [0x66, 0x81],
                                               [0x62, self.tmc_register], [0x62, self.tmc_value]],
                        'original TMC transport did not deliver the expected bank/index/data')
                if self.accept_write:
                    self.memory[3, self.tmc_register] = value
            return
        if port == 0x66:
            require(size == 1 and (pc, value) in ((0xa7d91a, 0x80), (0xa7da23, 0x81)), 'EC command')
            self.command, self.index = value, None
        elif self.index is None:
            require(size == 1 and port == 0x62 and pc in (0xa7d928, 0xa7da31), 'EC index')
            self.index = value
        else:
            require((pc, size, port, self.command, self.index) == (0xa7da3f, 1, 0x62, 0x81, 0xff),
                    'only the original bank-selection write is allowed')
            self.selects.append(value)
            self.active_bank = value

    def read_port(self, uc, port, size, userdata):
        pc = self.get(x86.UC_X86_REG_RIP)
        require(size == 1, 'EC input width')
        if pc == 0xa7d8c8 and port == 0x66:
            return 0
        require(self.command == 0x80 and self.index is not None, 'EC read without index')
        if pc == 0xa7d933 and port == 0x66:
            if self.index == self.stall:
                self.stall_polls += 1
                if self.stall_polls == 8:
                    uc.emu_stop()
                return 0
            return 1
        require(pc == 0xa7d948 and port == 0x62, 'unexpected EC port read')
        value = self.memory.get((self.active_bank, self.index), 0)
        self.reads.append([self.active_bank, self.index, value])
        return value

    def write_tmc(self, memory, register, value, accepted):
        self.in_tmc_write, self.memory, self.request_ports = True, memory, []
        self.tmc_register, self.tmc_value, self.accept_write = register, value, accepted
        self.uc.mem_write(QT['STACK'], struct.pack('<Q', QT['STOP']))
        self.set(x86.UC_X86_REG_RSP, QT['STACK'])
        for reg, val in ((x86.UC_X86_REG_RDI, PANEL), (x86.UC_X86_REG_RSI, register),
                         (x86.UC_X86_REG_RDX, 3), (x86.UC_X86_REG_RCX, value)):
            self.set(reg, val)
        self.uc.emu_start(0x4b2950, QT['STOP'], count=500)
        require(self.get(x86.UC_X86_REG_RIP) == QT['STOP'] and len(self.request_ports) == 6,
                'banked write did not return after its data byte')
        return self.request_ports

    def scan(self, memory, text, cache, active, stall=None):
        self.in_tmc_write = False
        self.memory, self.active_bank, self.stall = memory, active, stall
        self.selects, self.cells, self.reads = [], [], []
        self.command = self.index = self.parsed = self.conversion_ok = None
        self.stall_polls, self.published = 0, False
        text_data = text.encode('utf-16-le')
        require(len(text_data) < 480, 'fixture exceeds inline QString capacity')
        self.uc.mem_write(QT['STRING'], struct.pack('<iiQQ', -1, len(text_data)//2, 0, 24) + text_data + bytes(2))
        self.uc.mem_write(PANEL + 0x44, struct.pack('<IQ', cache, UI))
        self.uc.mem_write(UI + 0x10, struct.pack('<Q', GRID))
        self.uc.mem_write(UI + 0x38, struct.pack('<Q', EDIT))
        self.set(x86.UC_X86_REG_RDI, PANEL)
        self.set(x86.UC_X86_REG_RSP, QT['STACK'])
        self.uc.mem_write(QT['STACK'], struct.pack('<Q', QT['STOP']))
        self.uc.emu_start(0x698c20, QT['STOP'], count=300000)
        require(self.published or self.stall_polls == 8, 'grid missed its expected endpoint')
        require([r for _, r, _ in self.reads] == list(range(len(self.cells))), 'grid order')
        require([v for _, _, v in self.reads] == self.cells, 'raw return differs from formatter input')
        require(all(b == self.active_bank for b, _, _ in self.reads), 'grid mixed active banks')
        require(len(self.cells) == (256 if self.published else stall), 'unexpected grid read count')
        return dict(input=text, cached_before=cache, active_before=active, parsed=self.parsed,
                    conversion_ok=self.conversion_ok, bank_select_writes=self.selects,
                    cached_after=struct.unpack('<I', self.uc.mem_read(PANEL+0x44, 4))[0],
                    active_after=self.active_bank, completed_cells=len(self.cells), published=self.published,
                    readiness_polls_at_stall=self.stall_polls, grid_tmc_cells=(
                        [self.hex_cells[self.cells[r]] for r in PAIR] if self.published else []),
                    row6_cols_d_to_f=self.cells[0x6d:0x70], row7_col0=self.cells[0x70:0x71],
                    grid_bytes_sha256=hashlib.sha256(bytes(self.cells)).hexdigest())


def replay(elf):
    hex_cells = native_hex_cells(elf)
    grid = Grid(elf, hex_cells)
    source = FIELDS['load'](elf)
    results = []
    for name, accepted, expected in (
        ('both accepted', (True, True), [0x1c, 0xd4]), ('high rejected', (False, True), [0xa5, 0xd4]),
        ('low rejected', (True, False), [0x1c, 0x5a]), ('both rejected', (False, False), [0xa5, 0x5a]),
    ):
        panel = TmcApply(source, '46125', accepted, grid)
        result = panel.replay()
        require(result['conversions'] == [['uint', '46125', 46125]], 'unexpected original TMC conversion')
        require([[r, v] for r, v, _ in panel.writes] == [[0x6e, 0x1c], [0x6f, 0xd4]], 'TMC writes')
        require(result['notice'] == ['Write', 'Applied!'] and result['all_rail_displays'][7] == 2400,
                'unexpected TR5 post-write notice or label')
        require(all(b != 3 or r not in PAIR for b, r in panel.refresh_reads), 'panel read TMC pair')
        require(panel.refresh_reads[-1] == [2, 0x5d], 'final banked EC read differs')
        observed = grid.scan(panel.memory, '3', 0, 2)
        require(observed['row6_cols_d_to_f'] == [8, *expected] and observed['row7_col0'] == [0xf1],
                'independent raw read or neighboring offsets differ')
        results.append(dict(case=name, before=[0xa5, 0x5a], writes=panel.writes,
                            simulated_port_outputs=panel.port_writes, notice=result['notice'],
                            panel_label_35=2400, panel_banked_reads=len(panel.refresh_reads),
                            last_panel_banked_read=panel.refresh_reads[-1], panel_tmc_reads=[],
                            bank3_memory=[panel.memory[3, r] for r in PAIR], independent_grid=observed))
    memory = {(3, 0x6e): 0x1c, (3, 0x6f): 0xd4, (2, 0x6e): 0x21, (2, 0x6f): 0x43}
    limits = []
    for name, text, cache, active, parsed, ok, writes, pair in (
        ('matching bank and cache', '3', 3, 3, 3, True, [], [0x1c, 0xd4]),
        ('stale cache after another client selects bank 2', '3', 3, 2, 3, True, [], [0x21, 0x43]),
        ('changed 16-bit selector with same low byte', '103', 3, 2, 0x103, True, [3], [0x1c, 0xd4]),
        ('discarded high bits before cache comparison', '10003', 3, 2, 0x10003, True, [], [0x21, 0x43]),
        ('invalid hex resets a nonzero cache', 'xyz', 3, 3, 0, False, [0], [0, 0]),
        ('32-bit overflow clears selection', '100000000', 3, 3, 0, False, [0], [0, 0]),
    ):
        seen = grid.scan(memory, text, cache, active)
        require((seen['parsed'], seen['conversion_ok'], seen['bank_select_writes'], seen['row6_cols_d_to_f'][1:])
                == (parsed, ok, writes, pair), 'wrong independent selection: ' + name)
        limits.append(dict(case=name, **seen))
    for register in (0x6e, 0x70):
        pending = grid.scan(memory, '3', 0, 2, register)
        require(not pending['published'] and pending['completed_cells'] == register, 'incomplete grid publication')
        limits.append(dict(case=f'source never ready at {register:#x}; stop after eight observed polls', **pending))
    return dict(original='OCTool 1.5.06 Linux x86-64', source_elf_sha256=FIELDS['base'].SOURCE_SHA,
                inputs='Run with --elf pointing to the original ELF. No device is opened.',
                first_apply='0x9ce3e0', tr5_refresh='0x9cd670', rw_ecram_refresh='0x698c20',
                scope='Complete original TR5 first Apply and refresh use simulated EC/Qt boundaries. Each TMC write '
                      'also executes the original banked EC wrapper and all six port outputs into simulated storage. The separate grid '
                      'executes original QString base-16 conversion, cache comparison, bank selection, row and column '
                      'iteration, raw EC helpers and grid-widget selection. Stream allocation and Qt output are '
                      'boundaries. Native digit padding and casing control flow is replayed for all 256 formatter '
                      'inputs with libstdc++ input and the imported C-locale toupper call modeled.',
                grid_widget='CPU > RW ECRAM > RW IOPort > Bank Hex (lineEdit_3) > textBrowser',
                formatter_bytes_checked=len(hex_cells),
                panel_read_scope='panel_banked_reads counts calls made by the board refresh to EC::Rd_ECRAM. '
                                 'Other VRM and SMBus telemetry accessors use their own simulated boundaries.',
                tests=len(results) + len(limits), tmc_writes=results, viewer_boundaries=limits)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--elf', required=True, type=Path)
    parser.add_argument('--output', type=Path)
    args = parser.parse_args()
    report = json.dumps(replay(args.elf), indent=2) + '\n'
    if args.output:
        args.output.write_bytes(report.encode())
    else:
        print(report, end='')

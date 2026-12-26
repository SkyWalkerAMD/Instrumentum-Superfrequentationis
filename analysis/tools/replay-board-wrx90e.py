#!/usr/bin/env python3
"""Replay the TR5 MB panel constructor branch, refresh and FD clock readers offline."""
import argparse
import hashlib
import importlib.util
import json
import math
from fractions import Fraction
from pathlib import Path
import struct

from unicorn.x86_const import UC_X86_REG_FPCW, UC_X86_REG_RBP, UC_X86_REG_XMM0

spec = importlib.util.spec_from_file_location('dispatch', Path(__file__).with_name('emulate-legacy-dispatch.py'))
base = importlib.util.module_from_spec(spec)
spec.loader.exec_module(base)
FIXTURE = Path(__file__).resolve().parents[1] / 'fixtures/legacy-wrx90e-panel.json'
FIXTURE_SHA = '4d51f5c50128a7e14c3cab14496ba21a1e22879b79d2e78df0e28a31b6dec3c0'
PRESENCE = 'constructor_presence_and_refresh'
CONSTRUCTOR_EXIT = 0x9ce345
BOUNDARIES = {
    0x3a3cb0: 'probe', 0x3a50a0: 'init_fd1_stepsize', 0xd2b8d0: 'set_hidden',
    0x3a4180: 'smb_read', 0x3a4770: 'smb_write',
    0x4b2920: 'ec_read', 0x4b2950: 'ec_write',
    0x3b3dc0: 'vrm_ctor', 0x3b41d0: 'vrm_dtor', 0x3ad020: 'vrm_read',
    0x1431e90: 'number_double', 0x1431cd0: 'number_int',
    0xddc840: 'edit_text', 0xdd6610: 'label_text', 0xdbc390: 'set_checked',
}


def require(condition, explanation):
    if not condition:
        raise ValueError(explanation)


def verify_elf(path, sections):
    raw = path.read_bytes()
    require(hashlib.sha256(raw).hexdigest() == base.SOURCE_SHA, 'original ELF SHA256 mismatch')
    phoff = struct.unpack_from('<Q', raw, 32)[0]
    step, count = struct.unpack_from('<HH', raw, 54)
    segments = [struct.unpack_from('<II6Q', raw, phoff + index * step) for index in range(count)]
    for item in sections:
        addr, size = int(item['address'], 16), item['size']
        for kind, _, fileoff, va, _, filesz, _, _ in segments:
            if kind == 1 and va <= addr and addr + size <= va + filesz:
                offset = fileoff + addr - va
                require(raw[offset:offset + size] == bytes.fromhex(item['hex']), item['label'])
                break
        else:
            raise ValueError(f"unmapped ELF slice at {addr:#x}")


def load_fixture(elf):
    raw = FIXTURE.read_bytes()
    require(hashlib.sha256(raw).hexdigest() == FIXTURE_SHA, 'panel fixture SHA256 mismatch')
    source = json.loads(raw)
    require(source['source_elf_sha256'] == base.SOURCE_SHA, 'unexpected source ELF')
    sections = source['functions'] + source['data'] + source['anchors']
    for row in sections:
        data = bytes.fromhex(row['hex'])
        require(len(data) == row['size'] and hashlib.sha256(data).hexdigest() == row['sha256'], row['label'])
    anchors = {row['label']: row for row in source['anchors']}
    for index in range(9):
        for side, layout, offset in [('left', 0x78, 0x80 + 8 * index), ('right', 8, 0x10 + 8 * index)]:
            row = anchors[f'{side} layout addWidget row {index + 1}']
            data = bytes.fromhex(row['hex'])
            layout_arg = b'\x48\x8b\x7d' + bytes([layout])
            widget_arg = (b'\x48\x8b\x75' + bytes([offset]) if offset < 0x80 else
                          b'\x48\x8b\xb5' + struct.pack('<I', offset))
            require(data[:-5] == layout_arg + widget_arg + bytes.fromhex('31c931d2'), row['label'])
            destination = int(row['address'], 16) + len(data) + struct.unpack('<i', data[-4:])[0]
            require(data[-5] == 0xe8 and destination == 0xd17e90, 'wrong addWidget target')
    if elf:
        verify_elf(elf, sections)
    functions = [dict(symbol=row['label'], address=int(row['address'], 16), size=row['size'],
                      code_hex=row['hex'], code_sha256=row['sha256'], calls=[]) for row in source['functions']]
    functions[0]['calls'] = [dict(target=address, symbols=[name]) for address, name in BOUNDARIES.items()]
    return dict(functions=functions, literals=[], objects={}), source['data']


class PanelMachine(base.Machine):
    def __init__(self, fixture, constants, case):
        super().__init__(fixture, {})
        for row in constants:
            addr = int(row['address'], 16)
            self.map(addr, row['size'])
            self.uc.mem_write(addr, bytes.fromhex(row['hex']))
        self.case = case
        self.smb_trace = []
        self.ec_trace = []
        self.values = {}
        self.probes = []
        self.hidden = []
        self.stepsize_calls = 0
        self.selector = None
        self.widgets = {}
        self.texts = {}
        self.clock_args = []

    def prepare(self, symbol):
        self.panel_object = self.alloc(0x110)
        self.ui = self.alloc(0x200)
        self.put64(self.panel_object + 0xf0, self.ui)
        for index in range(0, 0x200, 8):
            widget = self.alloc(8)
            self.put64(self.ui + index, widget)
            self.widgets[widget] = index
        self.uc.reg_write(UC_X86_REG_RBP, self.panel_object)
        self.uc.reg_write(UC_X86_REG_FPCW, 0x37f)

    def hook(self, uc, pc, size, unused):
        if pc == CONSTRUCTOR_EXIT:
            self.stop('refresh_returned_to_constructor')
            return
        super().hook(uc, pc, size, unused)

    def external(self, name):
        obj, arg, extra = self.reg('rdi'), self.reg('rsi'), self.reg('rdx')
        result = 0
        if name == 'probe':
            require(obj in (0xd2, 0x6c), 'unexpected probed device')
            self.probes.append(obj)
            result = self.case['d2'] if obj == 0xd2 else self.case['6c']
        elif name == 'init_fd1_stepsize':
            self.stepsize_calls += 1
        elif name == 'set_hidden':
            require(arg == 1, 'unexpected hide flag')
            self.hidden.append(self.widgets[obj])
        elif name == 'smb_write':
            require((obj, arg, extra) == (0xd2, 0xfd, 1), 'unexpected clock operation')
            self.smb_trace.append(['W', obj, arg, extra])
        elif name == 'smb_read':
            if obj == 0xd2:
                divider = self.case['clock_registers']
                registers = (0xe7, 0xe6, 0xe5, 0xe4, 0xf0, 0xe0)
                result = divider[registers.index(arg)]
                self.smb_trace.append(['R', obj, arg, result])
            else:
                require(obj == 0x22 and arg in (1, 2), 'unexpected independent SMB channel')
        elif name == 'ec_write':
            require(obj == self.panel_object + 0xe8, 'wrong EC instance')
            if (arg, extra) == (2, 4):
                self.selector = self.reg('rcx')
            if self.selector == 0:
                self.ec_trace.append(['W', arg, extra, self.reg('rcx')])
        elif name == 'ec_read':
            require(obj == self.panel_object + 0xe8, 'wrong EC instance')
            if self.selector == 0 and extra == 4:
                result = self.case['ec_registers'][(7, 8, 5, 9, 10).index(arg)]
                self.ec_trace.append(['R', arg, extra, result])
        elif name in ('number_double', 'number_int'):
            if name == 'number_double':
                require((arg, extra) == (ord('g'), 6), 'expected Qt general format with precision 6')
                bits = self.uc.reg_read(UC_X86_REG_XMM0) & 0xffffffffffffffff
                value = struct.unpack('<d', struct.pack('<Q', bits))[0]
                self.clock_args.append(value)
                text = format(value, '.6g')
            else:
                require(extra == 10, 'expected decimal integer')
                text = str(arg & 0xffffffff)
            result = self.alloc(8)
            self.put32(result, -1)
            self.put64(obj, result)
            self.texts[result] = text
        elif name in ('edit_text', 'label_text'):
            self.values[self.widgets[obj]] = self.texts[self.u64(arg)]
        elif name not in ('vrm_ctor', 'vrm_dtor', 'vrm_read', 'set_checked'):
            raise ValueError(f'unexpected boundary {name}')
        self.ret(result)


def scenario(name, clocks, ec, expected, *, d2=True, alt=False):
    return dict(case=name, clock_registers=clocks, ec_registers=ec, expected=expected, d2=d2, **{'6c': alt})


def investigate(elf=None):
    fixture, constants = load_fixture(elf)
    cases = [
        scenario('distinct FD1 and FD0', [0x10, 0, 0, 0, 99, 49], [1, 2, 1, 0, 7],
                 ['100', '200', '1535', '35']),
        scenario('fractional divisor and EC mode 2', [8, 0, 0, 0, 2, 4], [1, 2, 2, 0, 7],
                 ['4000', '2222.22', '0', '35'], alt=True),
        scenario('hidden CLK0 refresh and EC mode 3', [0, 0, 0, 0, 100, 50], [1, 2, 3, 0, 7],
                 ['100', '200', '0', '35'], d2=False),
        scenario('zero divisor and zero voltage word', [0, 0, 0, 0, 0, 100], [0, 0, 4, 0, 1],
                 ['inf', '100', '0', '5']),
        scenario('raw all-ones is ordinary data', [255] * 6, [255] * 5,
                 ['36.9004', '36.9004', '327920', '327675']),
        scenario('all fractional byte lanes and nonzero offset high byte', [1, 2, 3, 4, 37, 8], [0, 1, 0, 1, 2],
                 ['269.811', '1240.23', '250', '1290']),
    ]
    observed = []
    for case in cases:
        machine = PanelMachine(fixture, constants, case)
        end = machine.run(PRESENCE)
        require(end['outcome'] == 'refresh_returned_to_constructor', case['case'])
        fields = [machine.values[offset] for offset in (0xe0, 0x160, 0x10, 0x50)]
        require(fields == case['expected'], f"{case['case']}: {fields} != {case['expected']}")
        registers = case['clock_registers']
        fraction = Fraction(int.from_bytes(bytes(registers[:4]), 'big'), 1 << 28)
        divisors = [fraction + integer for integer in registers[4:]]
        expected_doubles = [float(10000 / divisor) if divisor else math.inf for divisor in divisors]
        require(machine.clock_args == expected_doubles, 'native doubles differ from rational clock equation')
        require(machine.probes == [0xd2, 0x6c], 'device probe order')
        require(machine.stepsize_calls == int(case['d2']), 'FD1 stepsize initialization branch')
        hidden = [] if case['d2'] else [0x188, 0x160]
        require(machine.hidden == hidden, 'unexpected hidden controls')
        require(machine.uc.mem_read(machine.panel_object + 0xe9, 1)[0] == int(not case['d2']), 'missing-device flag')
        require(machine.uc.mem_read(machine.panel_object + 0x30, 1)[0] == int(case['6c']), 'alternate VRM flag')
        clock_order = [entry[:3] for entry in machine.smb_trace]
        first = [['W', 0xd2, 0xfd]] + [['R', 0xd2, reg] for reg in (0xe7, 0xe6, 0xe5, 0xe4)]
        require(clock_order == first + [['R', 0xd2, 0xf0]] + first + [['R', 0xd2, 0xe0]], 'FD transfer sequence')
        ec_order = [entry[:3] for entry in machine.ec_trace]
        require(ec_order == [['W', 2, 4]] + [['R', reg, 4] for reg in (7, 8, 5, 9, 10)], 'EC transfer sequence')
        observed.append({
            'case': case['case'], 'clock_bytes_E7_E6_E5_E4_F0_E0': case['clock_registers'],
            'ec_selector_0_bytes_7_8_5_9_10': case['ec_registers'],
            'probe_D2': case['d2'], 'probe_6C': case['6c'], 'hidden_ui_offsets': [hex(v) for v in hidden],
            'FD1_FD0_QString_arguments': [repr(v) if math.isfinite(v) else 'inf' for v in machine.clock_args],
            'd1_5_d1_6_label_8_label_40': fields,
        })
    return {
        'schema': 1, 'source_elf_sha256': base.SOURCE_SHA, 'fixture_sha256': FIXTURE_SHA,
        'module': 'OCPak_1506/octool-linux/octool',
        'functions': {'tr5_mb2::tr5_mb2': '0x9ce260 / branch 0x9ce318..0x9ce344',
                      'tr5_mb2::refresh': '0x9cd670', 'rd_cg_bclk_fd1': '0x3a52b0', 'rd_cg_bclk_fd0': '0x3a51e0',
                      'Ui_tr5_mb2::setupUi': '0x9c9ee0', 'Ui_tr5_mb2::retranslateUi': '0x9c8ee0'},
        'clock_fields': {'FD1': 'CLK1 / d1_5 / ui+0xe0', 'FD0': 'CLK0 / d1_6 / ui+0x160',
                         'fraction_scale_float_at_0x16239c4': '2^-28', 'numerator_float_at_0x1622478': 10000},
        'ec_fields': {'selector': 'Wr_ECRAM(2,4,0) at 0x9cd76b',
                      'label_8': 'ui+0x10, Vcore0. Big-endian 7:8 reads as 0 if raw=0 or mode[5] in {2,3}, else 5*raw+245',
                      'label_40': 'ui+0x50, Core0 Offset, big-endian 9:10, 5*raw, independent of mode[5]'},
        'offset_caption': {
            'retranslateUi': '0x9c957b selects ui+0xc0, 0x9c9590 references Core0 Offset, 0x9c95a2 sets caption',
            'layout': 'Two aligned vertical layouts use y=41..421 at 0x9ca00c and 0x9ca709. The first nine '
                      'addWidget calls in each column are verified in order. The ninth caption at ui+0xc0 joins '
                      'left ui+0x78 at 0x9cac6a. Value label_40 at ui+0x50 joins right ui+0x08 at 0x9ca52a.',
        },
        'scope': 'Original constructor probe branch, two complete clock helpers, and complete normal refresh path. '
                 'EC, SMB, probe, VRM and Qt methods are simulated. Clock doubles and Qt format arguments are '
                 'captured at the native boundary. The stub renders six significant digits. Physical units and '
                 'hardware acceptance remain unverified. DMI matching belongs to the existing menu replay.',
        'cases_passed': len(observed), 'cases': observed,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--elf', type=Path, help='also compare every extracted byte with the pinned original file')
    parser.add_argument('--output', type=Path)
    args = parser.parse_args()
    report = investigate(args.elf)
    if args.output:
        args.output.write_bytes((json.dumps(report, indent=2) + '\n').encode('utf-8'))
    print(f"{report['cases_passed']} original TR5 refresh simulations passed")


if __name__ == '__main__':
    main()

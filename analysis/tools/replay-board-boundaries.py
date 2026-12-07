#!/usr/bin/env python3
"""Cross-replay Intel rail refresh and TR5 target selection against original x86-64 slices.

Run without arguments to use the checked-in original bytes. For a native
comparison, compile analysis/tools/board-boundary-probe.cpp with -std=c++11,
-Igui/core and gui/core/{board_panel,board_w790,board_w890,board_tr5,
board_clock_generator,tr5_loadline}.cpp, then pass --core-probe <executable>.
"""
import argparse
import hashlib
import json
import struct
import subprocess
from pathlib import Path
from runpy import run_path

from capstone import CS_ARCH_X86, CS_MODE_64, Cs
from capstone.x86 import X86_OP_IMM
from unicorn import x86_const


HERE = Path(__file__).resolve()
REPORT = HERE.parents[2] / 'docs/validation/six-board-boundaries.json'
menu = run_path(str(HERE.with_name('emulate-legacy-menu-routing.py')))
base = menu['base']
ELF_SHA = base.SOURCE_SHA
SLICE_SHA = 'e7d4f3739aec6d3abc2f51b205fd40d8b7b5e6a40a312eef886919dbc1a76cef'
VIRTUAL_STUB = base.STOP + 0x100
# Address bounds are half-open. Original hardware and Qt bodies terminate at
# explicit mocks. The refresh prefixes and tails share the very same stack.
SPANS = {
    'w790_refresh': (0xa2c390, 0xa2c43f),
    'w790_display': (0xa2c94d, 0xa2ca08),
    'w890_refresh': (0xa3e080, 0xa3e185),
    'w890_display': (0xa3e63d, 0xa3e78c),
    'w790_caption_082': (0xa27ca1, 0xa27cd0),
    'w790_caption_105': (0xa27d3e, 0xa27d6d),
    'w790_caption_vnn': (0xa27ddb, 0xa27e0a),
    'w890_caption_082': (0xa38629, 0xa38658),
    'w890_literal_105': (0xa38adf, 0xa38ae6),
    'w890_caption_105': (0xa38b22, 0xa38b4a),
    'w890_caption_vnn': (0xa3853d, 0xa38569),
    'w890_caption_33': (0xa38764, 0xa38793),
    'w890_caption_18a': (0xa386ca, 0xa386f6),
    'w890_name_082': (0xa3a68f, 0xa3a6b5),
    'w890_name_105': (0xa3b0ca, 0xa3b0f0),
    'w890_name_vnn': (0xa3a49e, 0xa3a4c4),
    'w890_name_33': (0xa3a91e, 0xa3a944),
    'w890_name_18a': (0xa3a7d3, 0xa3a7f9),
    'tr5_clear': (0x9ce293, 0x9ce297),
    'tr5_probe': (0x9ce32b, 0x9ce33d),
    'is_device_ecsmb': (0x3a3cb0, 0x3a3d41),
    'tr5_second_device': (0x9cd69b, 0x9cd6a3),
    'tr5_targets': (0x9cdb0f, 0x9cdb63),
    'vrm192c_rd_ll_tr5': (0x3ad020, 0x3ad0cb),
}
# These are original RIP-relative literals referenced by the selected blocks.
LITERALS = [0x1668069, 0x1668072, 0x166807b, 0x16680b4, 0x16680bd,
            0x162de51, 0x162dd60, 0x162dbc9, 0x162dce1, 0x162de0f]
DECODER = Cs(CS_ARCH_X86, CS_MODE_64)
DECODER.detail = True


def from_binary(path):
    data = path.read_bytes()
    if hashlib.sha256(data).hexdigest() != ELF_SHA:
        raise ValueError('source ELF SHA-256 mismatch')
    phoff, = struct.unpack_from('<Q', data, 32)
    stride, count = struct.unpack_from('<HH', data, 54)
    segments = [struct.unpack_from('<IIQQQQQQ', data, phoff + n * stride) for n in range(count)]

    def read(address, length):
        for kind, _, offset, va, _, size, _, _ in segments:
            if kind == 1 and va <= address and address + length <= va + size:
                start = offset + address - va
                return data[start:start + length]
        raise ValueError(f'unmapped ELF address {address:#x}')

    return {'code': {name: read(start, end - start).hex() for name, (start, end) in SPANS.items()},
            'literals': {hex(addr): read(addr, 64).split(b'\0', 1)[0].decode('ascii') for addr in LITERALS}}


def export_rea_view(binary, directory):
    # Each run loads a fresh builder namespace. Its exported TR5 entry is kept
    # at the original address, just like the two Intel refresh functions.
    builder = run_path(str(HERE.with_name('rea-tr5-panel-view.py')))
    builder['FUNCTIONS'].clear()
    builder['FUNCTIONS'].update({
        'tr5_mb2_refresh': (0x9cd670, 3049), 'w790_mb_refresh': (0xa2c390, 2377),
        'w890_mb_refresh': (0xa3e080, 2565), 'w890_retranslate': (0xa382f0, 5236),
        'ec_read_byte': (0x3a4180, 207),
    })
    builder['DATA'].clear()
    builder['DATA']['captions'] = (0x1668069, 0x62)
    image, manifest = builder['build'](binary)
    directory.mkdir(parents=True, exist_ok=True)
    (directory / 'cross-view.dll').write_bytes(image)
    (directory / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n', encoding='utf-8')


def digest(value):
    return hashlib.sha256(json.dumps(value, sort_keys=True, separators=(',', ':')).encode()).hexdigest()


def machine_fixture(slices):
    functions = []
    for name, (start, end) in SPANS.items():
        code = bytes.fromhex(slices['code'][name])
        if len(code) != end - start:
            raise ValueError(f'wrong span length for {name}')
        calls = []
        for ins in DECODER.disasm(code, start):
            if ins.mnemonic == 'call' and ins.operands[0].type == X86_OP_IMM:
                target = ins.operands[0].imm
                calls.append({'target': target, 'symbols': [hex(target)]})
        functions.append({'symbol': name, 'address': start, 'code_hex': code.hex(), 'size': len(code),
                          'code_sha256': hashlib.sha256(code).hexdigest(), 'calls': calls})
    literals = [{'address': int(addr, 16), 'text': text} for addr, text in slices['literals'].items()]
    return {'functions': functions, 'literals': literals, 'objects': {}}


class MissingRead(Exception):
    pass


class BoardMachine(base.Machine):
    def __init__(self, fixture):
        super().__init__(fixture, {})
        self.panel, self.ui, self.widgets = self.alloc(0x600), self.alloc(0x600), self.alloc(0x600)
        self.vtable, self.qstring_data = self.alloc(0x300), self.alloc(8)
        self.put64(self.vtable + 0xa0, VIRTUAL_STUB)
        self.put64(self.vtable + 0x260, VIRTUAL_STUB)
        self.uc.mem_write(VIRTUAL_STUB, b'\xc3')
        self.symbols[VIRTUAL_STUB] = [hex(VIRTUAL_STUB)]
        self.put32(self.qstring_data, -1)
        self.put64(self.panel + 0x48, self.ui)
        self.put64(self.panel + 0x50, self.ui)
        for offset in range(0, 0x600, 8):
            self.put64(self.ui + offset, self.widgets + offset)
        self.reg('rsp', base.STACK + 0x8000)
        self.strings, self.reads, self.texts, self.names = {}, [], [], []
        self.bank, self.words, self.ram_writes = {}, {}, []
        self.status = 1

    def register(self, name, value):
        self.uc.reg_write(getattr(x86_const, 'UC_X86_REG_' + name.upper()), value)

    def execute(self, name):
        start, end = SPANS[name]
        self.uc.emu_start(start, end, count=5000)
        if self.reg('rip') != end:
            raise AssertionError(f'{name} did not reach {end:#x}')

    def external(self, symbol):
        pc = int(symbol, 16)
        first, second, third = (self.reg(name) for name in ('rdi', 'rsi', 'rdx'))
        if pc == 0x3a4180:  # Rd_ECSMB_Byte
            self.reads.append([first, second])
            if (first, second) not in self.bank:
                raise MissingRead((first, second))
            self.ret(self.bank[first, second])
            return
        if pc in (0x1431cd0, 0x150f900, 0x142ee50):
            if pc == 0x1431cd0:  # QString::number(int, int)
                if third != 10:
                    raise AssertionError('unexpected numerical base')
                text = str(struct.unpack('<i', struct.pack('<I', second & 0xffffffff))[0])
            elif pc == 0x150f900:  # QCoreApplication::translate, English identity
                text = bytes(self.uc.mem_read(third, 64)).split(b'\0', 1)[0].decode('ascii')
            else:  # QString::fromUtf8_helper
                text = bytes(self.uc.mem_read(second, third)).decode('ascii')
            self.strings[first] = text
            self.put64(first, self.qstring_data)
        elif pc in (0xdd6610, 0x1532bc0):
            destination = self.texts if pc == 0xdd6610 else self.names
            destination.append([first - self.widgets, self.strings[second]])
        elif pc == 0x4b2950:  # EC::Wr_ECRAM
            self.ram_writes.append([second, third, self.reg('rcx')])
        elif pc == 0x4b2920:  # EC::Rd_ECRAM
            if (second, third) != (1, 0):
                raise AssertionError('unexpected probe status register')
            self.ret(self.status)
            return
        elif pc == 0x3b3dc0:  # vrm192c constructor boundary
            self.put64(first, self.vtable)
        elif pc == 0x3a4770:  # Wr_ECSMB_Byte, page zero
            self.reads.append(['select', first, second, third])
        elif pc == 0x3a4250:  # Rd_ECSMB_Word
            self.reads.append(['read', first, second])
            self.ret(self.words[first, second])
            return
        elif pc != VIRTUAL_STUB:
            raise ValueError(f'unexpected external call {pc:#x}')
        self.ret()


def qt_fields(fixture, panel):
    m = BoardMachine(fixture)
    m.reg('rbx', m.ui)
    scratch = m.alloc(16)
    m.register('rbp', scratch)
    offsets = [0x200, 0x218, 0x230] if panel == 'w790' else [0xd8, 0x158, 0xc0, 0xf8, 0xe8]
    suffixes = ['082', '105', 'vnn', '33', '18a'][:len(offsets)]
    for suffix in suffixes:
        if panel == 'w890' and suffix == '105':
            m.execute('w890_literal_105')  # r12 retains the preceding translated literal
        m.execute(f'{panel}_caption_{suffix}')
    if panel == 'w890':
        for suffix, offset in zip(suffixes, offsets):
            m.put64(m.ui + offset, 0)
            m.register('r12', scratch)
            m.register('r15', m.widgets + offset)
            m.execute(f'w890_name_{suffix}')
            if m.u64(m.ui + offset) != m.widgets + offset:
                raise AssertionError('incorrect setupUi member binding')
    if [offset for offset, _ in m.texts] != offsets:
        raise AssertionError('unexpected QLabel receiver')
    return m.texts, dict(m.names)


def route(fixture, board, vendor, dmi, gnr=False):
    m = menu['MenuMachine'](fixture, {'vendor': vendor, 'board': dmi, 'gnr': gnr})
    r = m.run(menu['W790'] if board in ('w790', 'w890') else menu['AMD'])
    if r['outcome'] != 'returned':
        raise AssertionError('original menu did not return')
    return [p['panel'] for p in m.panels], r['searches']


def intel_case(fixture, menus, names, declared, vendor, dmi, gnr, bank):
    panels, searches = route(menus, declared, vendor, dmi, gnr)
    row = {'declared': declared, 'vendor': hex(vendor), 'dmi': dmi, 'gnr_sp': gnr,
           'original_panels': panels, 'dmi_searches': searches}
    if declared + '_mb' not in panels:
        row['result'] = 'route-mismatch'
        return row
    m = BoardMachine(fixture)
    m.bank = bank
    m.reg('rdi', m.panel)
    try:
        m.execute(declared + '_refresh')
    except MissingRead as missing:
        row.update(result='incomplete-capture', missing=list(missing.args[0]), ec_reads=m.reads)
        return row
    m.execute(declared + '_display')
    captions, objects = names[declared]
    if [offset for offset, _ in m.texts] != [offset for offset, _ in captions]:
        raise AssertionError('refresh and retranslateUi target different widgets')
    row.update(result='displayed', ec_reads=m.reads, fields=[
        {'ui': hex(offset), 'label': caption, 'text': text, **({'object': objects[offset]} if objects else {})}
        for (offset, text), (_, caption) in zip(m.texts, captions)])
    return row


def tr_case(fixture, menus, declared, vendor, dmi, status, words):
    panels, searches = route(menus, declared, vendor, dmi)
    # The original reports one shared panel. The capture envelope additionally
    # checks which DMI substring won before it accepts the caller's declaration.
    matched = None
    if panels == ['tr5_mb2']:
        matched = {'WRX90E': 'wrx90e', 'TRX50': 'trx50'}[searches[-1]]
    row = {'declared': declared, 'vendor': hex(vendor), 'dmi': dmi, 'status_0x6c': status,
           'original_panels': panels, 'dmi_searches': searches, 'matched_capture_board': matched}
    if declared != matched:
        row['result'] = 'route-mismatch'
        return row
    m = BoardMachine(fixture)
    m.status = status
    m.words = words
    m.uc.mem_write(m.panel + 0x30, b'\xcd')
    m.register('rbp', m.panel)
    m.execute('tr5_clear')
    m.execute('tr5_probe')
    if m.ram_writes != [[0x28, 0, 0], [2, 0, 0x6c], [3, 0, 0], [0, 0, 7]]:
        raise AssertionError(f'unexpected EC probe {m.ram_writes}')
    m.reg('rbx', m.panel)
    sp = m.reg('rsp')
    m.execute('tr5_second_device')
    m.execute('tr5_targets')
    levels = list(struct.unpack('<2i', m.uc.mem_read(sp + 0x28, 8)))
    row.update(result='read', probe_flag=m.uc.mem_read(m.panel + 0x30, 1)[0],
               requests=m.reads, load_line_levels=levels)
    return row


def verify(slices):
    if digest(slices) != SLICE_SHA:
        raise ValueError('source bytes or literals differ from the certified ELF extraction')
    fixture = machine_fixture(slices)
    menus = menu['load_fixture']()
    names = {name: qt_fields(fixture, name) for name in ('w790', 'w890')}
    bank = {(0x22, 1): 1, (0x22, 2): 0x81, (0x22, 3): 0x80,
            (0x20, 3): 0xff, (0x20, 2): 2, (0x20, 1): 0x83}
    words = {(0x88, 0x28): 0xc81b, (0xa0, 0x28): 0xc81c,
             (0xac, 0x28): 0xc8e0, (0xb0, 0x28): 0xc8e1}
    conflicts = {'w790': 'Pro WS W890E-SAGE SE', 'w890': 'W790 ACE'}
    intel = []
    for board, expected, seq in [
        ('w790', ['830', '1040', '1020'], [(0x22, 1), (0x22, 2), (0x22, 3)]),
        ('w890', ['810', '1060', '-250', '3320', '1770'], [(0x22, 1), (0x22, 2), (0x20, 3), (0x20, 2), (0x20, 1)])]:
        gnr = board == 'w890'
        for vendor in (0x8086, 0xffff, 0x1002, 0x1022):
            row = intel_case(fixture, menus, names, board, vendor, conflicts[board], gnr, bank)
            if row['dmi_searches']:
                raise AssertionError('Intel menu consulted DMI')
            if vendor in (0x1002, 0x1022):
                assert row['result'] == 'route-mismatch'
            else:
                assert [f['text'] for f in row['fields']] == expected
                assert row['ec_reads'] == [list(pair) for pair in seq]
            intel.append(row)
        wrong_route = intel_case(fixture, menus, names, board, 0x8086, board.upper(), not gnr, bank)
        assert wrong_route['result'] == 'route-mismatch'
        intel.append(wrong_route)
        # The other panel's capture shares the first two keys. The third differs.
        other_capture = {key: value for key, value in bank.items() if key != seq[2]}
        sparse = intel_case(fixture, menus, names, board, 0x8086, conflicts[board], gnr, other_capture)
        assert sparse['result'] == 'incomplete-capture' and sparse['missing'] == list(seq[2])
        intel.append(sparse)
    tr = []
    for declared, dmi in [('wrx90e', 'Pro WS WRX90E-SAGE SE'), ('trx50', 'Pro WS TRX50-SAGE WIFI')]:
        for status in (0, 1, 0xa0, 0x81):
            row = tr_case(fixture, menus, declared, 0x1022, dmi, status, words)
            alternate = status in (0, 0xa0)
            addresses = [0xac, 0xb0] if alternate else [0x88, 0xa0]
            assert row['requests'] == [operation for addr in addresses
                                       for operation in (['select', addr, 0, 0], ['read', addr, 0x28])]
            assert row['load_line_levels'] == ([2, 1] if alternate else [8, 7])
            tr.append(row)
        for vendor, text in [(0x8086, dmi), (0x1022, dmi.lower())]:
            row = tr_case(fixture, menus, declared, vendor, text, 0, words)
            assert row['result'] == 'route-mismatch'
            tr.append(row)
    for declared, dmi, accepted in [('wrx90e', 'TRX50 + WRX90E', True),
                                    ('trx50', 'TRX50 + WRX90E', False),
                                    ('wrx90e', 'TRX50', False), ('trx50', 'WRX90E', False)]:
        row = tr_case(fixture, menus, declared, 0x1002, dmi, 1, words)
        assert (row['result'] == 'read') == accepted
        tr.append(row)
    return {'schema': 1, 'module': 'original OCTool Linux x86-64 ELF', 'elf_sha256': ELF_SHA,
            'menu_fixture_sha256': menu['FIXTURE_SHA'], 'slice_sha256': digest(slices),
            'scope': 'Selected original instructions; mocked EC reads/writes, Qt calls, VRM constructors and virtual calls.',
            'limits': ['Input omissions are rejected by the offline reader; 0xff is a real input.',
                       'Intel names do not identify the chipset. The menu consumes a cached GNR flag.',
                       'Both AMD names open tr5_mb2. The capture declaration additionally identifies the winning DMI match.',
                       'No physical voltage unit or hardware effect was verified.'],
            'bank_bytes': [[addr, cmd, value] for (addr, cmd), value in bank.items()],
            'bank_words': [[addr, cmd, value] for (addr, cmd), value in words.items()],
            'cases': len(intel) + len(tr), 'intel': intel, 'tr5': tr,
            'original_spans': {name: [hex(start), hex(end)] for name, (start, end) in SPANS.items()},
            'original_slices': slices}


def verify_core(executable, report):
    """Send captures to the real C++ core and compare fields to original x86 observations."""
    counts = {}

    def check(capture, panel=None):
        proc = subprocess.run([str(executable.resolve())], input=json.dumps(capture),
                              text=True, capture_output=True, check=True)
        header, *rows = proc.stdout.splitlines()
        err, original_panel = header.split('\t')
        if (panel is None) != (int(err) != 0) or (panel is None and rows):
            raise AssertionError(f'non-atomic or incorrect capture result: {capture} -> {proc.stdout}')
        if panel is not None and original_panel != panel:
            raise AssertionError(f'{capture["action"]} panel {original_panel!r}, expected {panel!r}')
        name = capture['action']
        counts[name] = counts.get(name, 0) + 1
        return [line.split('\t') for line in rows]

    bank = {(address, reg): value for address, reg, value in report['bank_bytes']}
    words = {(address, reg): value for address, reg, value in report['bank_words']}
    first = [(0x22, 1), (0x22, 2)]
    sequences = {'w790': first + [(0x22, 3)], 'w890': first + [(0x20, 3), (0x20, 2), (0x20, 1)]}

    def ec_replies(sequence):
        return [{'address': a, 'command': r, 'value': bank[a, r]} for a, r in sequence]

    for row in report['intel']:
        board = row['declared']
        seq = sequences[board]
        if 'missing' in row:
            seq = [key for key in seq if list(key) != row['missing']]
        capture = {'schema': 1, 'board': board, 'pci_vendor': int(row['vendor'], 16), 'dmi_product': row['dmi'],
                   'gnr_sp': row['gnr_sp'], 'action': 'rails-refresh', 'inputs': {'reads': ec_replies(seq)}}
        fields = check(capture, board + '_mb' if row['result'] == 'displayed' else None)
        if fields:
            expected = row['fields']
            assert [f[1] for f in fields] == [f['label'] for f in expected]
            assert [f[3] for f in fields] == [f['text'] for f in expected]
            raw_order = (0, 1, 2) if board == 'w790' else (1, 0, 2, 3, 4)
            assert [int(f[2]) for f in fields] == [bank[seq[i]] for i in raw_order]
            if board == 'w890':
                assert [f[0] for f in fields] == [f['object'] for f in expected]
    for board, other in [('w790', 'w890'), ('w890', 'w790')]:
        capture = {'schema': 1, 'board': board, 'pci_vendor': 0x8086, 'gnr_sp': board == 'w890',
                   'action': 'rails-refresh'}
        check(dict(capture, inputs={'reads': ec_replies(sequences[other])}))
        wrong_third = list(sequences[board])
        wrong_third[2] = sequences[other][2]
        check(dict(capture, inputs={'reads': ec_replies(wrong_third)}))

    for row in report['tr5']:
        addrs = [entry[1] for entry in row.get('requests', []) if entry[0] == 'read'] or [0x88, 0xa0]
        inputs = {'probe_status': row['status_0x6c'], 'devices': [{'raw': words[a, 0x28]} for a in addrs]}
        capture = {'schema': 1, 'board': row['declared'], 'pci_vendor': int(row['vendor'], 16),
                   'dmi_product': row['dmi'], 'action': 'loadline-refresh', 'inputs': inputs}
        fields = check(capture, 'tr5_mb2' if row['result'] == 'read' else None)
        if fields:
            assert [f[0] for f in fields] == ['label_20', 'label_27']
            assert [int(f[3]) for f in fields] == row['load_line_levels']
            assert [f[2] for f in fields] == [f'0x{a:02x}[0x28]=0x{words[a, 0x28]:04x}' for a in addrs]

    # The second original-instruction oracle executes the constructor D2 probe,
    # both FD helpers and the complete refresh using synthetic EC/SMBus devices.
    clocks = run_path(str(HERE.with_name('replay-board-wrx90e.py')))['investigate']()
    seen = set()
    for row in report['tr5']:
        key = (row['declared'], row['vendor'], row['dmi'])
        if key in seen:
            continue
        seen.add(key)
        for ref in (clocks['cases'][0], clocks['cases'][2]):
            regs = ref['clock_bytes_E7_E6_E5_E4_F0_E0']
            capture = {'schema': 1, 'board': row['declared'], 'pci_vendor': int(row['vendor'], 16),
                       'dmi_product': row['dmi'], 'action': 'clocks-refresh',
                       'inputs': {'fd1': regs[:5], 'fd0': regs[:4] + regs[5:], 'responds_at_d2': ref['probe_D2']}}
            fields = check(capture, 'tr5_mb2' if row['result'] == 'read' else None)
            if fields:
                assert [f[0] for f in fields] == ['d1_5', 'd1_6']
                assert [f[3] for f in fields] == ref['d1_5_d1_6_label_8_label_40'][:2]
                assert [f[4] for f in fields] == ['1', '1' if ref['probe_D2'] else '0']
            rails_capture = dict(capture, action='vcore0-refresh',
                                 inputs={'ec_selector0': ref['ec_selector_0_bytes_7_8_5_9_10']})
            fields = check(rails_capture, 'tr5_mb2' if row['result'] == 'read' else None)
            if fields:
                assert [f[0] for f in fields] == ['label_8', 'label_40']
                assert [f[3] for f in fields] == ref['d1_5_d1_6_label_8_label_40'][2:]

    # Both boards share the original Apply button, even for ignored writes
    # which still produce the confirmation before displaying the old levels.
    tr_apply = json.loads((REPORT.parent / 'six-trx50.json').read_text(encoding='utf-8'))
    for ref in (case for case in tr_apply['cases'] if case['case'] == 'enable-checkbox-refresh'):
        original = ref['events'][-1]
        assert original[0] == 'setChecked'
        for board in ('wrx90e', 'trx50'):
            capture = {'schema': 1, 'board': board, 'pci_vendor': 0x1022, 'dmi_product': board.upper(),
                       'action': 'enable-refresh', 'inputs': {'ec_5d_02': ref['ec_byte']}}
            fields = check(capture, 'tr5_mb2')
            assert [f[:2] for f in fields] == [['checkBox', 'Enable']]
            assert fields[0][3] == ('true' if original[-1] else 'false')
    for ref in (case for case in tr_apply['cases'] if case['case'] == 'apply'):
        events = ref['events']
        first = next(event[1] for event in events if event[0] == 'read')
        reads = [event for event in events if event[0] == 'read']
        writes = [event for event in events if event[0] == 'write']
        labels = [event[-1] for event in events if event[0] == 'label']
        for board in ('wrx90e', 'trx50'):
            accept = not ref['backend_ignores_writes']
            capture = {'schema': 1, 'board': board, 'pci_vendor': 0x1022, 'dmi_product': board.upper(),
                       'action': 'loadline-apply', 'inputs': {
                           'probe_status': 1 if first == 0x88 else 0,
                           'devices': [{'raw': w, 'accepts_write': accept} for w in (0xc88c, 0xc835)],
                           'vcore0': ref['fields'][0], 'vcore1': ref['fields'][1]}}
            fields = check(capture, 'tr5_mb2')
            assert [f[2] for f in fields[:-3]] == [f'0x{a:02x}[0x28]=0x{w:04x}' for _, a, _, w in writes]
            assert [f[3] for f in fields[:-3]] == [('Accepted' if accept else 'Rejected') + ' by simulation'] * len(writes)
            assert fields[-3][:4] == ['pushButton_2', 'Write', '', 'Applied!']
            assert [f[2] for f in fields[-2:]] == [f'0x{a:02x}[0x28]=0x{w:04x}' for _, a, _, w in reads]
            assert [f[3] for f in fields[-2:]] == labels

    # Identical first-target VRM vector supplied to the other Intel board.
    # Only the W890 panel interprets this vector as a single flat sequence.
    vrm = json.loads((REPORT.parent / 'six-w890.json').read_text(encoding='utf-8'))
    for ref in vrm['cases']:
        for board in ('w790', 'w890'):
            capture = {'schema': 1, 'board': board, 'pci_vendor': 0x8086, 'gnr_sp': board == 'w890',
                       'action': 'vrm-refresh', 'inputs': {'gamer_values': ref['vector']}}
            accepted = board == 'w890' and ref['outcome'] == 'first-target-refreshed'
            fields = check(capture, 'w890_vrm_module' if accepted else None)
            for _, label, raw, display, _ in fields:
                value = ref['fields'][label]
                if label in vrm['qt_options']:
                    items = vrm['qt_options'][label]
                    assert int(raw) == value
                    assert display == (items[value] if 0 <= value < len(items) else '')
                else:
                    assert display == value
    return {'entry': 'octool::core::decodeBoardPanelCapture', 'probe': 'analysis/tools/board-boundary-probe.cpp',
            'native_captures_passed': sum(counts.values()), 'by_action': counts,
            'additional_original_oracles': ['analysis/tools/replay-board-wrx90e.py', 'docs/validation/six-trx50.json',
                                           'docs/validation/six-w890.json']}


def rea_evidence(directory):
    def record(filename):
        return json.loads((directory / filename).read_text(encoding='utf-8'))['structuredContent']

    manifest = json.loads((directory.parent / 'manifest.json').read_text(encoding='utf-8'))
    opened = record('open.json')['result']
    if manifest['source_elf_sha256'] != ELF_SHA or opened['sha256'] != manifest['view_sha256']:
        raise ValueError('REA session was not bound to the certified ELF page view')
    sites = {
        0xa2c390: (0xa2c3c4, 0xa2c3ef, 0xa2c41a, 0xa2c3e4, 0xa2c40f, 0xa2c434),
        0xa3e080: (0xa3e0b4, 0xa3e0df, 0xa3e10a, 0xa3e135, 0xa3e160,
                   0xa3e0d4, 0xa3e0ff, 0xa3e12a, 0xa3e155, 0xa3e17a),
        0xa382f0: (0xa38629, 0xa38b22, 0xa3853d, 0xa38764, 0xa386ca),
    }
    functions = []
    for address, checkpoints in sites.items():
        response = record(f'rea-{address:x}.json')
        value = response['normalized_result']
        lines = {int(line.split(':', 1)[0], 16): line for line in value['instructions']}
        functions.append({'address': hex(address), 'evidence_id': response['evidence_id'],
                          'instructions': [lines[pc] for pc in checkpoints]})
    path = record('w890-path.json')
    edge = path['normalized_result']
    if (edge['start'], edge['goal'], edge['goal_status']) != ('0xa3e080', '0x3a4180', 'reached'):
        raise AssertionError('REA could not confirm W890-to-EC call edge')
    return {'scope': manifest['scope'], 'source_elf_sha256': ELF_SHA, 'view_sha256': manifest['view_sha256'],
            'elf_page_hashes': manifest['sections'],
            'server': json.loads((directory / 'initialize.json').read_text(encoding='utf-8'))['serverInfo'],
            'provider': path['provider'], 'read_function_instructions': functions,
            'trace_call_path': {'start': edge['start'], 'goal': edge['goal'], 'evidence_id': path['evidence_id']},
            'analyze_function': {'procedure': '0xa3e080', 'evidence_id': record('w890-summary.json')['evidence_id']}}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binary', type=Path, help='extract fresh slices from the original SHA-256 checked ELF')
    parser.add_argument('--output', type=Path, help='write the deterministic verification report')
    parser.add_argument('--core-probe', type=Path, help='also verify the native board-boundary-probe executable')
    parser.add_argument('--rea-records', type=Path, help='attach the independent REA MCP records directory')
    parser.add_argument('--export-rea-view', type=Path, help='write the static REA view and page manifest to a scratch directory')
    args = parser.parse_args()
    if not __debug__:
        parser.error('run without Python optimization so the comparisons execute')
    if args.export_rea_view:
        if not args.binary:
            parser.error('--export-rea-view requires --binary')
        export_rea_view(args.binary, args.export_rea_view)
    reference = json.loads(REPORT.read_text(encoding='utf-8')) if REPORT.is_file() else {}
    if args.binary:
        slices = from_binary(args.binary)
    else:
        slices = reference['original_slices']
    report = verify(slices)
    separate = ('core_crosscheck', 'rea_static_evidence')
    if not args.binary and report != {key: value for key, value in reference.items() if key not in separate}:
        raise ValueError('replay differs from the checked-in report')
    if args.rea_records:
        report['rea_static_evidence'] = rea_evidence(args.rea_records)
    elif 'rea_static_evidence' in reference:
        report['rea_static_evidence'] = reference['rea_static_evidence']
    if args.core_probe:
        report['core_crosscheck'] = verify_core(args.core_probe, report)
        if not args.binary and 'core_crosscheck' in reference and report['core_crosscheck'] != reference['core_crosscheck']:
            raise ValueError('native core cross-check differs from the checked-in report')
        print(f"{report['core_crosscheck']['native_captures_passed']} native captures passed")
    if args.output:
        args.output.write_text(json.dumps(report, indent=2, ensure_ascii=False) + '\n', encoding='utf-8', newline='\n')
    print(f"{report['cases']} cross-board original-instruction cases passed")


if __name__ == '__main__':
    main()

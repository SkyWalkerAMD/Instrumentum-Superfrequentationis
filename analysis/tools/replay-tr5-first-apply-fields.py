#!/usr/bin/env python3
"""Run both original TR5 first Apply and refresh against one simulated EC and Qt panel."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import runpy
import struct

from unicorn.x86_const import UC_X86_REG_RAX, UC_X86_REG_RDI, UC_X86_REG_RDX, UC_X86_REG_RIP, UC_X86_REG_RSI, UC_X86_REG_RSP

TOOLS = Path(__file__).resolve().parent
refresh = runpy.run_path(str(TOOLS / 'replay-board-wrx90e.py'))
qt = runpy.run_path(str(TOOLS / 'replay-tr5-qt-loadline-input.py'))
require = refresh['require']
base = refresh['base']
FIXTURE = TOOLS.parent / 'fixtures/legacy-tr5-first-apply.json'
FIXTURE_SHA = '06265001c3dd22b34ea40049b92d0c62e9ae6d090e0aa7715d166320da20b50d'
SLOT = 'tr5_mb2::on_pushButton_clicked'
DEFAULT_INITIAL = {'selector0': [1, 2, 1, 0, 7], 'bank2': [0x31, 0xff, 0x44, 0xa0]}
EC_REGS = (7, 8, 5, 9, 10)
BANK2_REGS = (0x58, 0x5c, 0x59, 0x5d)
EDITS = ('lineEdit', 'lineEdit_2', 'lineEdit_3', 'lineEdit_4', 'lineEdit_5', 'lineEdit_7',
         'lineEdit_12', 'lineEdit_17', 'lineEdit_20', 'lineEdit_21', 'lineEdit_22', 'lineEdit_23')
CAPTIONS = ('Vcore0', 'VSOC', 'VDDIO', '1.8VPLL', 'Vcore1', 'MC Volt', 'C1V0', 'TMC',
            'Core0 Offset', 'Soc Offset', 'Misc Offset', 'Core1 Offset')
CAPTION_LEAS = (0x9c8f60, 0x9c8faf, 0x9c93ba, 0x9c9409, 0x9c9458, 0x9c94a7,
                0x9c94f6, 0x9c917a, 0x9c9590, 0x9c95df, 0x9c962e, 0x9c967d)
QT_SPACE = ''.join(chr(x) for x in [*range(9, 14), 32, 0x85, 0xa0, 0x1680, *range(0x2000, 0x200b),
                                   0x2028, 0x2029, 0x202f, 0x205f, 0x3000])
EXTERNAL = {0xddc6d0: 'get_edit', 0x1431730: 'int', 0x14317a0: 'uint', 0xdbb350: 'is_checked',
            0xe96ab0: 'message_ctor', 0xd2d610: 'set_base_size', 0x142ec90: 'from_ascii',
            0xe97a60: 'information', 0xe93cd0: 'message_dtor'}
CONSTANTS = {0x15cd120: struct.pack('<d', 6.25), 0x162e2fd: b'Applied!\0', 0x15ea1e4: b'Write\0'}


def model_integer(text, signed):
    value = text.strip(QT_SPACE).replace('\u2212', '-')
    if not re.fullmatch(r'[+-]?[0-9]+', value) or (not signed and value.startswith('-')):
        return 0
    digits = value.lstrip('+-').lstrip('0')
    if len(digits) > 10:
        return 0
    integer = int(digits or '0') * (-1 if value.startswith('-') else 1)
    low, high = (-(1 << 31), 1 << 31) if signed else (0, 1 << 32)
    return integer if low <= integer < high else 0


class OriginalQt(qt['OriginalQt']):
    def check_ui_bindings(self):
        def cstring(lea):
            data = self.uc.mem_read(lea, 7)
            require(data[1] == 0x8d, 'expected RIP-relative literal')
            addr = lea + 7 + struct.unpack('<i', data[3:])[0]
            return bytes(self.uc.mem_read(addr, 64)).split(b'\0')[0].decode()

        require(self.uc.mem_read(0x9cb82f, 7) == bytes.fromhex('4c89bd70010000') and
                cstring(0x9cb83b) == 'pushButton', 'first button setup')
        require(self.uc.mem_read(0x9c9755, 7) == bytes.fromhex('4c8bb370010000') and
                cstring(0x9c9764) == 'Apply', 'first button caption')
        jump = self.uc.mem_read(0xa79968, 5)
        require(jump[0] == 0xe9 and 0xa7996d + struct.unpack('<i', jump[1:])[0] == 0x9ce3e0,
                'Qt metacall slot 1 does not reach first Apply')
        for i, (name, caption, lea) in enumerate(zip(EDITS, CAPTIONS, CAPTION_LEAS)):
            offset = 0xf8 + 8 * i
            store = 0x9cafd6 + 0x8b * i
            require(self.uc.mem_read(store, 7) == bytes.fromhex('4c89bd') + struct.pack('<I', offset), name)
            require(cstring(store + 12) == name and cstring(lea) == caption, 'Qt edit or caption differs')
            # The caption, value and edit columns insert these twelve widgets in the same order.
            for address, arguments, call_offset in (
                (0x9ca823 + 0x87 * i, bytes.fromhex('488b7d78488bb5') + struct.pack('<I', 0x80 + 8*i), 15),
                (0x9ca12e + 0x7e * i, bytes.fromhex('488b7d08488b75') + bytes([0x10 + 8*i]), 12),
                (0x9cb02e + 0x8b * i, bytes.fromhex('488bbdf0000000488bb5') + struct.pack('<I', offset), 18),
            ):
                require(self.uc.mem_read(address, len(arguments)) == arguments, 'layout row differs')
                call = address + call_offset
                op = self.uc.mem_read(call, 5)
                require(op[0] == 0xe8 and call + 5 + struct.unpack('<i', op[1:])[0] == 0xd17e90, 'expected addWidget')

    def integer(self, text, signed):
        raw = text.encode('utf-16-le')
        require(len(raw) < 480, 'Qt oracle witnesses must fit its inline scratch buffer')
        self.uc.mem_write(qt['STRING'], struct.pack('<iiQQ', -1, len(raw) // 2, 0, 24) + raw + bytes(2))
        self.uc.mem_write(qt['STACK'], struct.pack('<Q', qt['STOP']))
        for reg, value in [(UC_X86_REG_RSP, qt['STACK']), (UC_X86_REG_RDI, qt['DESCRIPTOR']),
                           (UC_X86_REG_RSI, 0), (UC_X86_REG_RDX, 10)]:
            self.uc.reg_write(reg, value)
        self.uc.emu_start(0x1431730 if signed else 0x14317a0, qt['STOP'], count=100000)
        require(self.uc.reg_read(UC_X86_REG_RIP) == qt['STOP'], 'native Qt did not return')
        result = self.uc.reg_read(UC_X86_REG_RAX) & 0xffffffff
        return result - (1 << 32) if signed and result >= 1 << 31 else result


def load(elf):
    fixture, constants = refresh['load_fixture'](elf)
    raw = FIXTURE.read_bytes()
    require(hashlib.sha256(raw).hexdigest() == FIXTURE_SHA, 'first Apply fixture mismatch')
    apply = json.loads(raw)
    require(apply['source_elf_sha256'] == base.SOURCE_SHA, 'wrong original program')
    fn, = apply['functions']
    if elf:
        anchors = [dict(address=hex(fn['address']), size=fn['size'], hex=fn['code_hex'], label=SLOT)]
        anchors.extend(dict(address=hex(addr), size=len(data), hex=data.hex(), label=hex(addr))
                       for addr, data in CONSTANTS.items())
        refresh['verify_elf'](elf, anchors)
    fn['calls'] = [dict(target=addr, symbols=[name]) for addr, name in EXTERNAL.items()]
    fixture['functions'].append(fn)
    oracle = OriginalQt(elf) if elf else None
    if oracle:
        oracle.check_ui_bindings()
    return fixture, constants, oracle


class FirstApply(refresh['PanelMachine']):
    def __init__(self, source, edits, checked, initial, accept):
        fixture, constants, self.oracle = source
        super().__init__(fixture, constants, {'clock_registers': [0, 0, 0, 0, 100, 50]})
        for addr, data in CONSTANTS.items():
            self.map(addr, len(data))
            self.uc.mem_write(addr, data)
        require(set(edits) <= set(EDITS), 'unknown Qt edit name')
        require(all(isinstance(v, str) for v in edits.values()), 'expected QString inputs')
        self.edits = {0xf8 + 8 * i: edits.get(name, '') for i, name in enumerate(EDITS)}
        self.checked = checked
        self.accept = accept
        def registers(regs, values):
            require(all(type(v) is int and 0 <= v <= 255 for v in values), 'expected register bytes')
            return dict(zip(regs, values, strict=True))
        self.rail = {}
        for selector in range(5):
            regs = EC_REGS if selector < 4 else EC_REGS[:3]
            values = initial['selector0'] if selector == 0 else initial.get(f'selector{selector}', [0]*len(regs))
            self.rail[selector] = registers(regs, values)
        self.enable_regs = registers(BANK2_REGS, initial['bank2'])
        self.smb_regs = registers((1, 2), initial.get('smb22', [0, 0]))
        self.apply_writes, self.enable_reads, self.readback, self.parsed = [], [], [], []
        self.all_field_reads = []
        self.notice, self.checked_after = None, None
        self.in_refresh = False

    def prepare(self, symbol):
        super().prepare(symbol)
        self.reg('rdi', self.panel_object)

    def hook(self, uc, pc, size, unused):
        if pc == 0x9cd670:
            require(self.notice == ['Write', 'Applied!'], 'refresh precedes original notice')
            self.in_refresh = True
        super().hook(uc, pc, size, unused)

    def make_string(self, text):
        encoded = text.encode('utf-16-le')
        data = self.alloc(26 + len(encoded))
        self.uc.mem_write(data, struct.pack('<iiQQ', -1, len(encoded) // 2, 0, 24) + encoded + bytes(2))
        self.texts[data] = text
        return data

    def external(self, name):
        arg, arg2, arg3, arg4 = (self.reg(reg) for reg in ('rdi', 'rsi', 'rdx', 'rcx'))
        result = 0
        if name == 'get_edit':
            text = self.edits[self.widgets[arg2]]
            self.put64(arg, self.make_string(text))
        elif name in ('uint', 'int'):
            require((arg2, arg3) == (0, 10), 'QString conversion arguments')
            text = self.texts[self.u64(arg)]
            result = model_integer(text, name == 'int')
            if self.oracle:
                require(result == self.oracle.integer(text, name == 'int'), 'Qt model differs from original')
            self.parsed.append([name, text, result])
        elif name == 'ec_write':
            require(arg == self.panel_object + 0xe8, 'unexpected EC object')
            if not self.in_refresh:
                self.apply_writes.append(['EC', arg2, arg3, arg4])
            if (arg2, arg3) == (2, 4):
                self.selector = arg4
            elif self.accept and arg3 == 4 and arg2 in EC_REGS:
                self.rail[self.selector][arg2] = arg4
            elif self.accept and arg3 == 2 and arg2 in self.enable_regs:
                self.enable_regs[arg2] = arg4
        elif name == 'ec_read':
            require(arg == self.panel_object + 0xe8, 'unexpected EC object')
            if arg3 == 4:
                result = self.rail[self.selector][arg2]
                self.all_field_reads.append(['EC', self.selector, arg2, 4, result])
                if self.selector == 0:
                    self.readback.append([arg2, arg3, result])
            elif arg3 == 2:
                result = self.enable_regs[arg2]
                (self.readback if self.in_refresh else self.enable_reads).append([arg2, arg3, result])
            else:
                raise ValueError('unexpected EC read bank')
        elif name == 'smb_write' and arg == 0x22:
            self.apply_writes.append(['SMB', arg, arg2, arg3])
            if self.accept:
                self.smb_regs[arg2] = arg3
        elif name == 'smb_read' and arg == 0x22:
            result = self.smb_regs[arg2]
            self.all_field_reads.append(['SMB', arg, arg2, result])
        elif name == 'is_checked':
            require(self.widgets[arg] == 0x158, 'wrong checkbox')
            result = self.checked
        elif name == 'set_checked':
            require(self.widgets[arg] == 0x158, 'wrong refreshed checkbox')
            self.checked_after = bool(arg2)
        elif name == 'from_ascii':
            result = self.make_string(bytes(self.uc.mem_read(arg, arg2)).decode('ascii'))
        elif name == 'information':
            require(arg == self.panel_object and arg4 == 0x400 and self.reg('r8') == 0, 'wrong Qt message')
            self.notice = [self.texts[self.u64(arg2)], self.texts[self.u64(arg3)]]
        elif name not in ('set_base_size', 'message_ctor', 'message_dtor'):
            return super().external(name)
        self.ret(result)

    def replay(self):
        require(self.run(SLOT)['outcome'] == 'returned', 'first Apply did not return')
        require(self.in_refresh and self.notice and self.checked_after is not None, 'incomplete refresh')
        return {'writes': self.apply_writes, 'before_enable': self.enable_reads, 'notice': self.notice,
                'readback': self.readback, 'vcore0': int(self.values[0x10]),
                'core0_offset': int(self.values[0x50]), 'enable': self.checked_after,
                'all_rail_displays': [int(self.values[offset]) for offset in range(0x10, 0x70, 8)],
                'conversions': self.parsed, 'all_field_reads': self.all_field_reads}


def run_case(edits, checked=False, initial=None, accept=True, *, elf=None):
    """Replay one panel. Initial selector0 order is 7,8,5,9,10 and bank2 order is 58,5c,59,5d."""
    return FirstApply(load(elf), edits, checked, DEFAULT_INITIAL if initial is None else initial, accept).replay()


def rail_transaction(selector, raw, offset=False):
    register = 9 if offset else 7
    return [['EC', 2, 4, selector], ['EC', register, 4, raw >> 8], ['EC', register + 1, 4, raw & 255],
            ['EC', 3, 4, 2 if offset else 1]]


def verify_qt_bmp(elf):
    oracle = OriginalQt(elf)
    comparisons = 0
    for code_point in range(0x10000):
        if 0xd800 <= code_point <= 0xdfff:
            continue
        char = chr(code_point)
        for text in (char + '7', '7' + char, '1' + char + '7'):
            for signed in (False, True):
                value = oracle.integer(text, signed)
                require(value == model_integer(text, signed),
                        f'Qt conversion mismatch for U+{code_point:04X}, signed={signed}, input={text!r}')
                comparisons += 1
    return comparisons


def investigate(elf):
    source = load(elf)
    cases = [
        ('empty', {}, False, [], 1535, 35),
        ('new voltage', {'lineEdit':'1540'}, True, rail_transaction(0, 259), 1540, 35),
        ('quantized voltage', {'lineEdit':'1536'}, True, rail_transaction(0, 258), 1535, 35),
        ('voltage suppresses offset', {'lineEdit':'1540','lineEdit_20':'-35'}, True, rail_transaction(0, 259), 1540, 35),
        ('space still suppresses offset', {'lineEdit':' ','lineEdit_20':'-35'}, False, rail_transaction(0, 0x3302), 65535, 35),
        ('signed offset', {'lineEdit_20':'-35'}, True, rail_transaction(0, 0xfff9, True), 1535, 327645),
        ('Unicode minus and truncation', {'lineEdit_20':'\u221236'}, True, rail_transaction(0, 0xfff9, True), 1535, 327645),
        ('signed minimum', {'lineEdit_20':'-2147483648'}, True, rail_transaction(0, 0x6667, True), 1535, 131075),
        ('signed overflow', {'lineEdit_20':'2147483648'}, False, rail_transaction(0, 0, True), 1535, 0),
        ('Unicode spaces', {'lineEdit':'\u00a0+1535\u3000'}, True, rail_transaction(0, 258), 1535, 35),
        ('embedded NUL', {'lineEdit':'7\0x'}, True, rail_transaction(0, 0x3302), 65535, 35),
        ('negative unsigned', {'lineEdit':'-1'}, False, rail_transaction(0, 0x3302), 65535, 35),
        ('unsigned overflow', {'lineEdit':'4294967296'}, True, rail_transaction(0, 0x3302), 65535, 35),
        ('subtract operand underflow', {'lineEdit':'244'}, False, rail_transaction(0, 0x3333), 65780, 35),
        ('zero raw voltage', {'lineEdit':'245'}, True, rail_transaction(0, 0), 0, 35),
    ]
    observed = []
    for name, edits, checked, writes, voltage, offset in cases:
        for accept in (True, False):
            result = FirstApply(source, edits, checked, DEFAULT_INITIAL, accept).replay()
            enable_writes = ([['EC', 0x58, 2, 2], ['EC', 0x5c, 2, 0xfd]] if checked else [])
            enable_writes += [['EC', 0x59, 2, 8], ['EC', 0x5d, 2, 0xa8 if checked else 0xa0]]
            require(result['writes'] == writes + enable_writes, f'{name}: {result["writes"]}')
            displays = [result['vcore0'], result['core0_offset'], result['enable']]
            require(displays == ([voltage, offset, checked] if accept else [1535, 35, False]), f'{name}: {displays}')
            require([row[:2] for row in result['readback']] == [[a, 4] for a in EC_REGS] + [[0x5d, 2]], name)
            observed.append(dict(case=name, edits=edits, checked=checked, accept=accept, writes=result['writes'],
                                 notice=result['notice'], readback=result['readback'], displays=displays))

    mixed = []
    for edits, expected in [
        (dict.fromkeys(EDITS[:8], '1250'), None),
        (dict.fromkeys(EDITS[8:], '10'), [0, 1, 3, 2]),
        ({'lineEdit_2':'1250', **dict.fromkeys(EDITS[8:], '10')}, [1, 0]),
        ({'lineEdit_3':'1250', **dict.fromkeys(EDITS[8:], '10')}, [3, 0, 1, 3, 2]),
    ]:
        result = FirstApply(source, edits, False, DEFAULT_INITIAL, True).replay()
        writes = result['writes'][:-2]
        selectors = [w[3] for w in writes if w[:3] == ['EC', 2, 4]]
        if expected is None:
            expected = [0, 1, 3, 2, 4]
            full = []
            for selector in (0, 1, 3, 2):
                full.extend(rail_transaction(selector, 201))
            full += rail_transaction(4, 320) + [['EC', 0x28, 0, 0], ['SMB', 0x22, 2, 183],
                                                ['SMB', 0x22, 1, 50], ['EC', 0x6e, 3, 0], ['EC', 0x6f, 3, 200]]
            require(writes == full, f'other editors: {writes}')
            require(result['all_rail_displays'][:8] == [1250,1250,1250,1250,1250,1250,1250,2400],
                    'rail display order or fixed TMC changed')
        require(selectors == expected, f'mixed selector order {selectors}')
        mixed.append(dict(edits=edits, field_writes=writes, selector_order=selectors, displays=result['all_rail_displays']))

    special = []
    for value in (0, 1, 999, 1000, 1005, 1635, 1640, 1799, 1800, 1809, 1810, 3070,
                  3080, 409600, 0x7fffffff, 0x80000000, 0xffffffff):
        edits = dict.fromkeys(('lineEdit_4', 'lineEdit_7', 'lineEdit_12', 'lineEdit_17'), str(value))
        result = FirstApply(source, edits, False, DEFAULT_INITIAL, True).replay()
        signed = value if value < 1 << 31 else value - (1 << 32)
        mc_word = ((abs(signed) * 32 // 125) * (-1 if signed < 0 else 1)) & 0xffff
        tmc_word = (value * 4 // 25) & 0xffff
        encoded = []
        for center, divisor in [(1800, 10), (1000, 5)]:
            delta = value - center if signed >= center else center - value
            magnitude = (delta & 0xffffffff) // divisor
            encoded.append((magnitude | (0x80 if signed < center else 0)) & 0xff)
        pll, c1 = encoded
        writes = rail_transaction(4, mc_word) + [['EC',0x28,0,0],['SMB',0x22,2,pll],['SMB',0x22,1,c1],
                                                ['EC',0x6e,3,tmc_word >> 8],['EC',0x6f,3,tmc_word & 255]]
        require(result['writes'][:-2] == writes, f'special encodings for {value}')
        displays = [result['all_rail_displays'][i] for i in (3,5,6,7)]
        def rendered(raw, center, divisor):
            return center + (raw & 127) * divisor * (-1 if raw & 128 else 1)
        require(displays == [rendered(pll,1800,10),mc_word*125//32,rendered(c1,1000,5),2400], 'special readback')
        special.append(dict(input_uint32=value, mc_word=mc_word, pll_byte=pll, c1v0_byte=c1, tmc_word=tmc_word,
                            displays_pll_mc_c1v0_tmc=displays))

    initial = dict(DEFAULT_INITIAL, selector1=[0,1,3,1,0], selector2=[0,3,0,0,8], selector3=[2,0,1,0,9],
                   selector4=[0,4,2], smb22=[0x81,0x80])
    sparse = FirstApply(source, {}, False, initial, False).replay()
    expected_order = [['EC', s, r, 4] for s in range(5) for r in (EC_REGS if s < 4 else EC_REGS[:3])]
    expected_order += [['SMB',0x22,1],['SMB',0x22,2]]
    require([r[:-1] for r in sparse['all_field_reads']] == expected_order, 'complete refresh order')
    require(sparse['all_rail_displays'] == [1535,0,2805,1800,260,1100,995,2400,35,1280,45,40],
            'independent readbacks and mode fallbacks')
    conversions = []
    for text, unsigned, signed in [('',0,0),('-1',0,-1),('4294967295',0xffffffff,0),
                                  ('4294967296',0,0),('2147483648',1 << 31,0),('-2147483648',0,-(1 << 31)),
                                  ('-2147483649',0,0),('7\0',0,0),('7\0x',0,0),('\u221235',0,-35),
                                  ('\u00a0+1535\u3000',1535,1535),('\uff0b8',0,0),('\uff18',0,0)]:
        require([model_integer(text,s) for s in (False,True)] == [unsigned,signed], 'Qt boundary model')
        if source[2]:
            require([source[2].integer(text,s) for s in (False,True)] == [unsigned,signed], 'original Qt conversion')
        conversions.append(dict(text=text, unsigned=unsigned, signed=signed))
    return {'schema':1, 'module':'OCPak_1506/octool-linux/octool', 'source_elf_sha256':base.SOURCE_SHA,
            'fixture_sha256':FIXTURE_SHA, 'handler':'tr5_mb2::on_pushButton_clicked at 0x9ce3e0',
            'button_binding':{'object_name':'pushButton','ui_member':'0x170','setup_store':'0x9cb82f',
                              'caption':'Apply','translation_load':'0x9c9755','qt_metacall_slot':1,'jump':'0xa79968'},
            'refresh':'tr5_mb2::refresh at 0x9cd670, called at 0x9cf06d after Write / Applied!',
            'rea_evidence':'tr5-first-apply-rea.json',
            'scope':'Original first Apply and refresh instructions with simulated EC, SMB and Qt calls. '
                    'The model echoes accepted register writes and supplies old register bytes on refusal. '
                    'Supplying the original ELF also runs both original Qt integer conversions and verifies extracted bytes.',
            'controls':[dict(control=edit,caption=caption,ui_member=hex(0xf8+i*8),setup_store=hex(0x9cafd6+i*0x8b),
                             caption_literal_reference=hex(lea)) for i,(edit,caption,lea) in enumerate(zip(EDITS,CAPTIONS,CAPTION_LEAS))],
            'cases_passed':len(observed)+len(mixed)+len(special)+1, 'selector0_cases':observed, 'multiple_selector_cases':mixed,
            'special_uint32_cases':special, 'independent_refresh':{'initial':initial,'reads':sparse['all_field_reads'],
            'displays':sparse['all_rail_displays']}, 'qt_conversion_pairs':conversions,
            'extended_qt_check':{'flag':'--verify-qt-bmp --elf <original>', 'unicode_bmp_scalars':63488,
            'input_forms':['X7','7X','1X7'], 'conversions':['QString::toUInt','QString::toInt'],
            'comparisons_per_run':380928}}


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--elf', type=Path, help='verify original bytes and execute original QString conversions')
    parser.add_argument('--verify-qt-bmp', action='store_true', help='compare every BMP scalar in three positions with both original Qt conversions')
    parser.add_argument('--output', type=Path)
    args = parser.parse_args()
    if args.verify_qt_bmp and not args.elf:
        parser.error('--verify-qt-bmp requires the original --elf')
    report = investigate(args.elf)
    if args.output:
        args.output.write_bytes((json.dumps(report, indent=2) + '\n').encode())
    print(f"{report['cases_passed']} first Apply and refresh cases passed")
    if args.verify_qt_bmp:
        print(f"{verify_qt_bmp(args.elf)} original Qt BMP comparisons passed")

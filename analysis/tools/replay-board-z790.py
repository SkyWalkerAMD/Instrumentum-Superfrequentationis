#!/usr/bin/env python3
"""Replay the original ADL Times selector and read-only mailbox fields using Unicorn."""
import argparse
import hashlib
import itertools
import json
from pathlib import Path
import struct
import subprocess
import tempfile

from unicorn import Uc, UcError, UC_ARCH_X86, UC_HOOK_CODE, UC_MODE_64
from unicorn import x86_const as x86


ELF_SHA = '44598dc8177050599afcc46f6355504161f942330d7917d1aaa010d864aaff10'
FUNCTIONS = {
    'adl_channel_prescence': (0x290eb0, 3475),
    'adl_timings_ctor': (0x6a89c0, 1899),
    'adl_timings_combo_changed': (0x6a89b0, 9),
    'adl_timings_refresh': (0x6a7ce0, 3276),
    'timings_adl3': (0x3043b0, 13982),
    'getval_frommem2': (0x23b000, 218),
    'getval_fromdword': (0x4b9dc0, 37),
    'max_valuefrombits': (0x4b32c0, 19),
}
CODE_RANGES = [(0x23b000, 0x23c000), (0x290000, 0x292000), (0x304000, 0x308000),
               (0x4b3000, 0x4b4000), (0x4b9000, 0x4ba000), (0x6a7000, 0x6aa000)]
DATA = 0x40000000
STACK = DATA + 0x10000
PANEL = DATA + 0x2000
STOP = DATA + 0x300
BASE = 0x200000


def sha(data):
    return hashlib.sha256(data).hexdigest()


class Image:
    def __init__(self, path):
        self.data = path.read_bytes()
        if sha(self.data) != ELF_SHA:
            raise ValueError('unexpected original Linux OCTool SHA-256')
        phoff = struct.unpack_from('<Q', self.data, 0x20)[0]
        size, count = struct.unpack_from('<HH', self.data, 0x36)
        self.loads = []
        for i in range(count):
            kind, _, offset, address, _, length, _, _ = struct.unpack_from(
                '<IIQQQQQQ', self.data, phoff + size * i)
            if kind == 1:
                self.loads.append((address, address + length, offset))

    def read(self, address, length):
        for start, end, offset in self.loads:
            if start <= address and address + length <= end:
                pos = offset + address - start
                return self.data[pos:pos + length]
        raise ValueError(f'unmapped ELF source address {address:#x}')

    def analysis_view(self, path):
        """Wrap original pages at their exact VAs for Windows REA's PE provider."""
        align = 0x1000
        header = bytearray(align)
        header[:2] = b'MZ'
        struct.pack_into('<I', header, 0x3c, 0x80)
        header[0x80:0x84] = b'PE\0\0'
        struct.pack_into('<HHIIIHH', header, 0x84, 0x8664, len(CODE_RANGES), 0, 0, 0, 0xf0, 0x22)
        opt = 0x98
        struct.pack_into('<H', header, opt, 0x20b)
        struct.pack_into('<I', header, opt + 4, sum(end - start for start, end in CODE_RANGES))
        struct.pack_into('<IIQII', header, opt + 16, 0x23b000 - BASE, 0x23b000 - BASE, BASE, align, align)
        struct.pack_into('<HH', header, opt + 40, 6, 0)
        struct.pack_into('<HH', header, opt + 48, 6, 0)
        struct.pack_into('<II', header, opt + 56, CODE_RANGES[-1][1] - BASE, align)
        struct.pack_into('<H', header, opt + 68, 3)
        struct.pack_into('<QQQQII', header, opt + 72, 0x100000, align, 0x100000, align, 0, 16)
        pages = bytearray()
        for i, (start, end) in enumerate(CODE_RANGES):
            length = end - start
            struct.pack_into('<8sIIIIIIHHI', header, opt + 0xf0 + i * 40,
                             f'.code{i}'.encode(), length, start - BASE, length,
                             align + len(pages), 0, 0, 0, 0, 0x60000020)
            pages.extend(self.read(start, length))
        path.write_bytes(header + pages)


class Machine:
    def __init__(self, image):
        self.image = image
        self.uc = Uc(UC_ARCH_X86, UC_MODE_64)
        self.uc.mem_map(DATA, 0x30000)
        self.uc.reg_write(x86.UC_X86_REG_FS_BASE, DATA)
        self.set('rsp', STACK)
        self.qword(STACK, STOP)
        self.heap = DATA + 0x18000
        self.callbacks = {}
        self.pages = set()
        for start, end in CODE_RANGES:
            self.uc.mem_map(start, end - start)
            self.uc.mem_write(start, image.read(start, end - start))
            self.pages.update(range(start, end, 0x1000))
        self.uc.hook_add(UC_HOOK_CODE, self.dispatch)

    def reg(self, name):
        return self.uc.reg_read(getattr(x86, 'UC_X86_REG_' + name.upper()))

    def set(self, name, value):
        self.uc.reg_write(getattr(x86, 'UC_X86_REG_' + name.upper()), value)

    def integer(self, address, size):
        return int.from_bytes(self.uc.mem_read(address, size), 'little')

    def qword(self, address, value):
        self.uc.mem_write(address, struct.pack('<Q', value))

    def alloc(self, size):
        result = self.heap
        self.heap += (size + 15) & ~15
        if self.heap >= DATA + 0x30000:
            raise ValueError('mock heap exhausted')
        return result

    def hook(self, address, callback):
        page = address & ~0xfff
        if page not in self.pages:
            self.uc.mem_map(page, 0x1000)
            self.pages.add(page)
        if not any(start <= address < end for start, end in CODE_RANGES):
            self.uc.mem_write(address, b'\xc3')
        self.callbacks[address] = callback

    def dispatch(self, _, address, size, user):
        if address in self.callbacks:
            result = self.callbacks[address]()
            if result is not None:
                self.set('rax', result)
            stack = self.reg('rsp')
            self.set('rip', self.integer(stack, 8))
            self.set('rsp', stack + 8)

    def run(self, start, stop):
        try:
            self.uc.emu_start(start, stop, count=60000)
        except UcError as error:
            raise RuntimeError(f'error at {self.reg("rip"):#x}, starting {start:#x}') from error
        current = self.reg('rip')
        if current != stop:
            raise RuntimeError(f'replay stopped at {current:#x}, expected {stop:#x}')


def presence(image, words):
    m = Machine(image)
    out = DATA + 0x800
    m.set('rdi', out)
    offsets = (0xe020, 0xe820, 0x1e020, 0x1e820)
    memory = {offset + 4 * i: dword for offset, pair in zip(offsets, words)
              for i, dword in enumerate(pair)}
    reads = []

    def mmio_read():
        address = m.reg('rsi')
        reads.append(address)
        return memory[address]

    def pci_read():
        assert (m.reg('ecx'), m.reg('edx')) == (0, 0x48)
        return 1

    def copy_vectors():
        dest, source, count = m.reg('rdi'), m.reg('rsi'), m.reg('edx')
        assert count == 8
        vectors = m.alloc(24 * count)
        m.uc.mem_write(vectors, bytes(m.uc.mem_read(source, 24 * count)))
        m.uc.mem_write(dest, struct.pack('<QQQ', vectors, vectors + 24 * count, vectors + 24 * count))

    def grow_bits():
        dest = m.reg('rdi')
        assert dest == out and m.integer(dest + 0x10, 8) == 0
        storage = m.alloc(8)
        m.qword(storage, m.reg('cl'))
        m.uc.mem_write(dest, struct.pack('<QQQQQ', storage, 0, storage, 1, storage + 8))

    for addr in [0x230de0, 0x230e90, 0x14a2a0]:
        m.hook(addr, lambda: None)
    m.hook(0x3ac770, pci_read)
    m.hook(0x230ea0, mmio_read)
    m.hook(0x14c6b0, lambda: m.alloc(m.reg('rdi')))
    m.hook(0x250580, copy_vectors)
    m.hook(0x22f980, grow_bits)
    m.run(0x290eb0, STOP)
    assert m.integer(out + 0x18, 4) == 4
    return m.integer(m.integer(out, 8), 1), reads


def selector(image, mask, row):
    m = Machine(image)
    flags, targets, ui, labels = DATA + 0x800, DATA + 0x820, DATA + 0x850, []
    m.set('rbp', PANEL)
    m.qword(flags, mask)
    m.qword(PANEL + 0x38, flags)
    m.qword(PANEL + 0x48, flags)
    m.qword(PANEL + 0x50, 4)
    m.qword(PANEL + 0x60, targets)
    m.qword(PANEL + 0x68, targets)
    m.qword(PANEL + 0x70, targets + 4)
    m.qword(PANEL + 0xf8, ui)
    m.qword(ui + 8, DATA + 0x900)
    strings = {}

    def from_ascii():
        handle = m.alloc(16)
        m.qword(handle, 0xffffffff)
        strings[handle] = image.read(m.reg('rdi'), m.reg('esi')).decode('ascii')
        return handle

    def insert_item():
        assert m.reg('esi') == len(labels)
        labels.append(strings[m.integer(m.reg('rcx'), 8)])

    m.hook(0x142ec90, from_ascii)
    m.hook(0xdc6fb0, lambda: len(labels))
    m.hook(0xdcc570, insert_item)
    for addr in [0x10af1b0, 0x10af1e0, 0x153c6e0]:
        m.hook(addr, lambda: None)
    m.run(0x6a8b44, 0x6a8eb6)
    assert m.reg('esi') == 0
    ids = list(m.uc.mem_read(targets, m.integer(PANEL + 0x68, 8) - targets))
    m.set('rbx', PANEL)
    m.hook(0xdc75c0, lambda: row & 0xffffffff)
    if 0 <= row < len(ids):
        m.run(0x6a7f43, 0x6a7fc3)
        selected = m.reg('edx')
    else:
        m.run(0x6a7f43, 0x6a891d)
        selected = None
    return {'labels': labels, 'targets': ids, 'row': row, 'selected': selected}


def mailbox(image, target, field, replies):
    """Run original field arguments, whole MSR polling helper and integer display."""
    m = Machine(image)
    writes, reads = [], []
    m.set('rbx', PANEL)
    m.qword(STACK + 8, target)

    def write_msr():
        writes.append([m.reg('edi'), m.reg('esi'), m.reg('edx')])

    def read_msr():
        assert m.reg('edi') == 0x150
        payload, status = replies[min(len(reads), len(replies) - 1)]
        reads.append(status)
        m.uc.mem_write(m.reg('rsi'), struct.pack('<I', payload))
        m.uc.mem_write(m.reg('rdx'), struct.pack('<I', status))

    m.hook(0x36f720, write_msr)
    m.hook(0x36f7d0, read_msr)
    if field == 'CMD Rate':
        m.run(0x3049d0, 0x3049ef)
        label = image.read(0x304a0d + struct.unpack('<i', image.read(0x304a09, 4))[0], 8).decode('ascii')
        encoded = m.integer(PANEL + 0x6c, 4)
        m.run(0x304a43, 0x304a47)
        m.run(0x304a9d, 0x304aa3)
    else:
        # Execute the constructor literals for index vector [6,6,8] and the first
        # high/low pair [12,8]. Feed them to the generic indexed row for tRPab_ext.
        m.set('rbp', STACK + 0x3b0)
        m.run(0x305cb5, 0x305ced)
        index = m.integer(m.reg('rsi'), 4)
        assert m.reg('edx') == 3
        m.hook(0x14c6b0, lambda: m.alloc(m.reg('rdi')))
        m.run(0x305cf2, 0x305d3e)
        limits = m.reg('rax')
        m.set('rdx', limits)
        m.set('rax', 8)
        m.set('rsi', index)
        m.run(0x305f15, 0x305f38)
        label = image.read(0x305c41 + struct.unpack('<i', image.read(0x305c3d, 4))[0], 9).decode('ascii')
        encoded = m.integer(PANEL + 0x6c, 4)
        m.run(0x305fbe, 0x305fc4)
    assert label == field and len(writes) == 1
    msr, low, high = writes[0]
    last_payload = replies[min(len(reads), len(replies)) - 1][0]
    return {'field': label, 'msr': hex(msr), 'request_low': hex(low), 'request_high': hex(high),
            'reads': len(reads), 'last_status': hex(reads[-1]), 'last_payload': hex(last_payload),
            'encoded': encoded, 'original_printed': m.reg('esi')}


def check_cli_case(binary, scratch, field, target, replies, result):
    # A single present channel makes row zero select that channel, even for
    # a sparse high target. Build the request from the observed native call.
    order = [1, 3, 2, 4]
    rtl = ['0x19ff19ff19ff19ff'] * 4
    channel = order.index(target)
    rtl[channel] = '0x19ff19ff19ff1900'
    request = int(result['request_high'], 16) << 32 | int(result['request_low'], 16)
    raw_reads = [f'0x{(status << 32) | payload:016x}' for payload, status in
                 itertools.islice(itertools.chain(replies, itertools.repeat(replies[-1])), result['reads'])]
    capture = {'format': 'octool-intel-adl-timings-v1', 'cpu': 'intel-06_b7', 'host_bridge': '8086:a700',
               'rtl': rtl, 'selected_row': 0,
               'transactions': [{'request': f'0x{request:016x}', 'reads': raw_reads}]}
    path = scratch / 'timings.json'
    path.write_text(json.dumps(capture), encoding='utf-8')
    cmd = subprocess.run([str(binary), 'intel-memory-decode', '--file', str(path)],
                         capture_output=True, text=True, check=True, timeout=20)
    decoded = json.loads(cmd.stdout)
    data = decoded['data']
    assert decoded['ok'] and data['offline'] and not data['hardware_accessed']
    memory = data['memory']
    assert (memory['presence_mask'], memory['target_id']) == (1 << channel, target)
    value = next(value for value in memory['fields'] if value['name'] == field)
    assert (value['encoded'], value['display']) == (result['encoded'], result['original_printed'])
    assert int(value['last_reply'], 16) == int(raw_reads[-1], 16)
    last_status = int(result['last_status'], 16)
    assert value['original_display_reached'] and value['confirmed'] == (last_status & 0x800000ff == 0)


def verify(image, cli=None, scratch=None):
    absent = (0x19191919, 0xffffffff)
    empty = [absent] * 4
    presence_cases = [
        ('no visible row', empty, 0, 0, 32),
        ('opposite controller and channel, last byte valid', [
            absent, (0xffffffff, 0x18ffffff), (0x19191900, 0xffffffff), absent], 6, 1, 25),
        ('only final channel, zero is accepted', [absent, absent, absent, (0, 0)], 8, 0, 25),
        ('all rows in native order', [(0, 0)] * 4, 15, 2, 4),
    ]
    channel_results = []
    for label, words, expected_mask, row, expected_reads in presence_cases:
        mask, reads = presence(image, words)
        assert mask == expected_mask and len(reads) == expected_reads
        # Each access is to the original native RTL dword including repeated reads
        # when earlier bytes in that dword matched the two sentinel values.
        channel_results.append({
            'case': label, 'rtl_low_high_dwords': [[hex(a), hex(b)] for a, b in words],
            'presence_mask': hex(mask), 'simulated_mmio_reads': [hex(x) for x in reads],
            'selection': selector(image, mask, row),
        })
    rows_checked = 0
    for mask in range(16):
        expected = [(label, target) for bit, (label, target) in enumerate([
            ('MC0 CH0', 1), ('MC0 CH1', 3), ('MC1 CH0', 2), ('MC1 CH1', 4)]) if mask & 1 << bit]
        for row in range(-1, len(expected) + 1):
            observed = selector(image, mask, row)
            assert list(zip(observed['labels'], observed['targets'])) == expected
            assert observed['selected'] == (expected[row][1] if 0 <= row < len(expected) else None)
            rows_checked += 1
    busy = 0x80000000
    fields = [
        ('zero encoding with neighboring bits set', 1, 'CMD Rate', [(0xffffffe7, 0)], 1, 1),
        ('second command-rate encoding', 3, 'CMD Rate', [(0x8, 0)], 2, 1),
        ('use only the final ready payload', 2, 'CMD Rate', [(0x18, busy), (0x10, 0)], 3, 2),
        ('maximum command-rate encoding', 4, 'CMD Rate', [(0x18, 0)], 4, 1),
        ('first extension encoding, neighboring bits set', 3, 'tRPab_ext', [(0xffffe0ff, 0)], 0, 1),
        ('unscaled extension field', 2, 'tRPab_ext', [(0x1100, 0)], 17, 1),
        ('maximum extension', 1, 'tRPab_ext', [(0x1fff, 0)], 31, 1),
        ('completed with nonzero status', 4, 'tRPab_ext', [(0x1b00, 3)], 27, 1),
        ('busy at poll limit', 3, 'CMD Rate', [(0x8, busy)], 2, 101),
        ('ready on final permitted read', 2, 'tRPab_ext', [(0x1f00, busy)] * 100 + [(0xa00, 0)], 10, 101),
    ]
    field_results = []
    for case, target, field, replies, printed, reads in fields:
        result = mailbox(image, target, field, replies)
        index = 0x17 if field == 'CMD Rate' else 6
        assert (result['original_printed'], result['reads']) == (printed, reads)
        assert (result['request_low'], result['msr']) == ('0x0', '0x150')
        assert int(result['request_high'], 16) == 0x8000001e | target << 16 | index << 8
        if cli:
            check_cli_case(cli, scratch, field, target, replies, result)
        field_results.append({'case': case, 'target': target, **result})
    return {
        'module': 'OCPak_1506/octool-linux/octool', 'source_sha256': ELF_SHA,
        'scope': 'Original non-ARL ADL Times panel, including the ADL/RPL route used for the Z790 reference. The original formatter does not identify the board DMI or establish physical effects.',
        'hardware_accessed': False, 'original_process_executed': False,
        'method': 'Unicorn x86-64, synthetic MSR/MMIO/PCI and Qt/library services. Source code and string literals are read directly from the SHA-pinned ELF.',
        'functions': {name: {'elf_va': hex(start), 'size': size, 'sha256': sha(image.read(start, size))}
                      for name, (start, size) in FUNCTIONS.items()},
        'ui_route': {
            'menu': 'Memory Timings', 'action': '0x8ebd10', 'reference': 'docs/legacy-menu-routing.md',
            'original_adl_predicate': {
                'elf_va': '0x378b30', 'sha256': sha(image.read(0x378b30, 112)),
                'pci_vendor': '0x8086', 'pci_device': ['0x4648', '0x4668', '0x4660', '0xa700..0xa780'],
                'instructions': ['0x378b4a', '0x378b76', '0x378b79', '0x378b80', '0x378b90', '0x378b94'],
                'reconstruction_scope': 'The existing B7/A700 product profile is narrower than the original PCI predicate. No Z790 DMI match in the predicate.',
            },
            'non_arl_presence_call': '0x6a8ef3', 'constructor_label_leas': ['0x6a8b8f','0x6a8c69','0x6a8d43','0x6a8e1d'],
            'combo_current_index_call': '0x6a7f4e', 'compressed_target_load': '0x6a7fad',
            'empty_or_invalid_row_range_error': '0x6a891d', 'native_formatter_call': '0x6a7fc3',
            'text_edit_set_text_call': '0x6a85a2',
        },
        'fields': {
            'CMD Rate': {'mailbox_index': '0x17', 'bits': [4,3], 'get_call': '0x3049e7',
                         'label': '0x304a06', 'add_one': '0x304a43', 'integer_stream_call': '0x304aa3'},
            'tRPab_ext': {'mailbox_index': '0x06', 'bits': [12,8], 'label': '0x305c3a',
                         'index_vector': '0x305cb5', 'first_bit_pair': '0x305d20', 'get_call': '0x305f30',
                         'integer_stream_call': '0x305fc4'},
        },
        'hardware_validity': 'The original passes the final low dword to its formatter even on persistent BUSY or nonzero completion status. Such output has no successful-read confirmation. MCHBAR timing fields, SPD requirements and the two mailbox results have separate provenance.',
        'presence': channel_results, 'exhaustive_presence_masks': 16,
        'valid_and_out_of_range_selector_rows_replayed': rows_checked, 'mailbox_cases': field_results,
    }


def rea_record(image, directory):
    """Extract original-VA instruction observations from the independent REA session."""
    from capstone import Cs, CS_ARCH_X86, CS_MODE_64

    def response(name):
        message = json.loads((directory / (name + '.json')).read_text(encoding='utf-8'))
        if message.get('isError'):
            raise ValueError(f'REA failed for {name}')
        return message['structuredContent']

    session = response('session')['result']
    view = (directory / 'six-z790-view.exe').read_bytes()
    digest = sha(view)
    assert session['open'] and session['sha256'] == digest
    offset = 0x1000
    view_ranges = []
    for start, end in CODE_RANGES:
        length = end - start
        source = image.read(start, length)
        assert view[offset:offset + length] == source
        view_ranges.append({'elf_start_va': hex(start), 'end_va_exclusive': hex(end),
                            'view_file_offset': hex(offset), 'sha256': sha(source)})
        offset += length
    assert offset == len(view)
    anchors = {
        'adl_timings_refresh': [0x6a7f4e,0x6a7f60,0x6a7f67,0x6a7fa4,0x6a7fa7,0x6a7fad,0x6a7fc3,0x6a85a2],
        'adl_channel_prescence': [0x290f21,0x290f39,0x290fa4,0x291039,0x2910ce,0x2917dc,
                                   0x291814,0x291819,0x291820,0x291825],
        'timings_adl3': [0x3049d4,0x3049da,0x3049e2,0x3049e7,0x304a06,0x304a43,0x304a9d,0x304aa3,
                         0x305c3a,0x305cb5,0x305d20,0x305f15,0x305f22,0x305f30,0x305fbe,0x305fc4],
        'getval_frommem2': [0x23b00d,0x23b014,0x23b018,0x23b029,0x23b057,0x23b067,0x23b072,
                            0x23b074,0x23b08f,0x23b092,0x23b09d,0x23b09f,0x23b0af,0x23b0b1,0x23b0b6],
    }
    decoder = Cs(CS_ARCH_X86, CS_MODE_64)
    observations = []
    for name, addresses in anchors.items():
        evidence = response(name + '-instructions')
        assert evidence['subject']['digest']['sha256'] == digest
        result = evidence['normalized_result']
        base, length = FUNCTIONS[name]
        assert int(result['procedure']['address'], 16) == base
        listing = {int(line.split(':', 1)[0], 16): line.split(': ', 1)[1]
                   for line in result['instructions']}
        native = {i.address: i for i in decoder.disasm(image.read(base, length), base)}
        instructions = []
        for address in addresses:
            original = native[address]
            instructions.append({'va': hex(address), 'elf_bytes': bytes(original.bytes).hex(),
                                 'rea_ghidra': listing[address]})
        observations.append({'elf_symbol': name, 'elf_va': hex(base), 'instructions': instructions,
                             'rea_evidence_id': evidence['evidence_id'],
                             'ghidra_instructions_within_elf_symbol':
                                 sum(base <= address < base + length for address in listing)})
    analysis = response('getval_frommem2-analysis')
    analyzed = analysis['normalized_result']
    assert int(analyzed['procedure']['address'], 16) == FUNCTIONS['getval_frommem2'][0]
    response('close')
    return {
        'elf_sha256': ELF_SHA, 'analysis_view_sha256': digest,
        'analysis_view': 'Synthetic PE64 header and six byte-identical ranges from the original ELF. Each range retains its original virtual address. No original or derived application process executed.',
        'provider': session['analysis_provider_binding']['provider'],
        'rea_version': session['server_identity']['package']['version'],
        'tools': ['open_binary','binary_session','read_function_instructions','analyze_function','close_binary'],
        'method': 'The analyst seeded addresses from the original ELF symbol table. The instruction excerpts come from REA/Ghidra. Bytes and symbol extents are checked against the pinned ELF. Qt text, the native SysV calling convention, and printed values come from the original ELF replay.',
        'view_ranges': view_ranges, 'function_instruction_results': observations,
        'getval_frommem2_analysis': {'rea_evidence_id': analysis['evidence_id'],
                                    'observed_blocks': len(analyzed['basic_blocks']),
                                    'known_callees': [callee['address'] for callee in analyzed['callees']],
                                    'unresolved_call_sites': [call['address'] for call in analyzed['unresolved_calls']]},
        'limits': 'The view omits Qt, libc and environment-specific low-level helper targets. Ghidra can extend a body past its ELF symbol size. Only listed anchors within the pinned ELF symbol are used.',
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('binary', type=Path)
    parser.add_argument('--output', type=Path)
    parser.add_argument('--cli', type=Path,
                        help='also compare all ten original mailbox results with a locally executable octool-cli')
    parser.add_argument('--analysis-view', type=Path,
                        help='write byte-verified PE64 view for Windows REA, preserving original VAs')
    parser.add_argument('--rea-results', type=Path, help='read saved REA/Ghidra MCP responses from a private session')
    parser.add_argument('--rea-output', type=Path, help='write compact REA evidence alongside the replay report')
    args = parser.parse_args()
    if bool(args.rea_results) != bool(args.rea_output):
        parser.error('--rea-results and --rea-output must be supplied together')
    image = Image(args.binary)
    if args.analysis_view:
        image.analysis_view(args.analysis_view)
    if args.cli:
        work = Path(__file__).resolve().parents[2] / '.tmp-codex' / 'six-z790-rea' / 'tmp'
        work.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(prefix='cli-', dir=work) as temporary:
            report = verify(image, args.cli.resolve(), Path(temporary))
    else:
        report = verify(image)
    if args.output:
        args.output.write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8', newline='\n')
    if args.rea_results:
        record = rea_record(image, args.rea_results)
        args.rea_output.write_text(json.dumps(record, indent=2) + '\n', encoding='utf-8', newline='\n')
    print(f'{len(report["presence"])} MMIO scans, {report["valid_and_out_of_range_selector_rows_replayed"]} '
          f'selector rows, {len(report["mailbox_cases"])} mailbox field replays')
    if args.cli:
        print('10 offline CLI field comparisons passed')


if __name__ == '__main__':
    main()

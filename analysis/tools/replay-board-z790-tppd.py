#!/usr/bin/env python3
"""Replay Z790's two original tPPD display paths against separate simulated sources."""
import argparse
import importlib.util
import json
from pathlib import Path
import struct


spec = importlib.util.spec_from_file_location('z790_replay', Path(__file__).with_name('replay-board-z790.py'))
original = importlib.util.module_from_spec(spec)
spec.loader.exec_module(original)
Image, PANEL, STACK, DATA = original.Image, original.PANEL, original.STACK, original.DATA
# Extend the isolated module's original-address page list for both Unicorn and the Windows REA view.
original.CODE_RANGES = sorted(original.CODE_RANGES + [
    (0x230000, 0x231000), (0x36e000, 0x370000), (0x8aa000, 0x8b1000), (0x8b5000, 0x8b6000)])
FUNCTIONS = {'timings_adl3': (0x3043b0, 13982), 'getval_frommem2': (0x23b000, 218),
             'intel_memtime_ctor': (0x8b5390, 375), 'intel_memtime_timings_adl': (0x8aa9e0, 25054),
             'rd_mmio': (0x230ea0, 27), 'read_mmio': (0x36ef70, 228)}


class Machine(original.Machine):
    def run(self, start, stop):
        # A repeated row can re-enter a cached translation block at the new stop PC.
        hook = self.uc.hook_add(original.UC_HOOK_CODE, lambda uc, address, size, _: uc.emu_stop(),
                                begin=stop, end=stop)
        try:
            super().run(start, stop)
        finally:
            self.uc.hook_del(hook)


def copy_vector(machine, item_bytes):
    dest, src, count = (machine.reg(r) for r in ('rdi', 'rsi', 'rdx'))
    size = count * item_bytes
    address = machine.alloc(size)
    machine.uc.mem_write(address, bytes(machine.uc.mem_read(src, size)))
    machine.uc.mem_write(dest, struct.pack('<QQQ', address, address + size, address + size))


def replay_mailbox(image, target, traces):
    """Each item in each trace is one 64-bit simulated read. A short trace stays incomplete."""
    m = Machine(image)
    m.set('rbx', PANEL)
    m.set('rbp', STACK + 0x3b0)
    m.qword(STACK + 8, target)
    m.hook(0x254770, lambda: copy_vector(m, 4))
    m.hook(0x14c6b0, lambda: m.alloc(m.reg('rdi')))
    m.run(0x305cb5, 0x305dd2)
    indices = m.integer(STACK + 0x240, 8)
    # The original has three rows. Keep its first two distinct vector<int>{high,low}
    # instances and the third slot in the vector bounds, then observe the first two iterations.
    pairs = m.alloc(3 * 24)
    m.uc.mem_write(pairs, bytes(m.uc.mem_read(STACK + 0x3b0, 48)))
    m.qword(STACK + 0x260, pairs)
    m.qword(STACK + 0x268, pairs + 3 * 24)
    m.qword(STACK + 0x28, indices)
    m.qword(STACK + 0x68, 3)
    m.qword(STACK + 0x40, 3)
    m.set('r12', 0)
    transactions = []

    def write_msr():
        assert m.reg('edi') == 0x150 and m.reg('esi') == 0
        transactions.append({'request': hex(m.reg('edx') << 32), 'reads': [], 'display': None})

    class TraceEnd(Exception):
        pass

    def read_msr():
        row = len(transactions) - 1
        position = len(transactions[row]['reads'])
        if row >= len(traces) or position >= len(traces[row]):
            raise TraceEnd
        reply = traces[row][position]
        transactions[row]['reads'].append(hex(reply))
        m.uc.mem_write(m.reg('rsi'), struct.pack('<I', reply & 0xffffffff))
        m.uc.mem_write(m.reg('rdx'), struct.pack('<I', reply >> 32))

    m.hook(0x36f720, write_msr)
    m.hook(0x36f7d0, read_msr)
    for i, label in enumerate(('tRPab_ext', 'tPPD')):
        assert m.reg('r12') == i
        try:
            m.run(0x305eb0, 0x305f38)
        except TraceEnd:
            transactions[-1].update(field=label, trace_complete=False)
            break
        m.run(0x305fbe, 0x305fc4)
        transactions[-1].update(field=label, display=m.reg('esi'), trace_complete=True)
        # Iostream insertion and bookkeeping have no effect on the index. Use the actual loop edge.
        m.run(0x305e95, 0x305eb0)
    return transactions


def replay_mmio(image, rtl, words):
    """Replay native bank selection and tPPD row, including the non-kmod null-mapping return.

    rtl holds four 64-bit words in original label order. words maps offsets to a DWORD
    or None (an observed mapping failure). An absent entry represents a missing capture.
    """
    if len(rtl) != 4:
        raise ValueError('the comparison fixture requires four RTL words')
    m = Machine(image)
    frame = STACK + 0x4000
    m.set('rbp', frame)
    m.set('rsp', STACK - 0x800)
    m.hook(0x14c6b0, lambda: m.alloc(m.reg('rdi')))
    m.hook(0x8aa060, lambda: copy_vector(m, 4))
    m.hook(0x8aa110, lambda: copy_vector(m, 24))
    m.run(0x8aa9ff, 0x8aae44)
    register_offsets = m.integer(frame - 0xbc0, 8)
    m.set('r14', register_offsets)
    fake_base = 0xf7a00000
    m.qword(frame - 0xbe8, PANEL)
    m.qword(PANEL + 0x18, fake_base)
    m.set('r15', frame - 0xbd0)
    m.uc.mem_map(0x1c7c000, 0x1000)  # MY_KMOD_LOADED is zero: emulate the null-mapping alternative.
    m.uc.mem_map(0x1661000, 0x1000)
    m.uc.mem_write(0x1661000, image.read(0x1661000, 0x1000))
    values = dict(words)
    for first, value in zip([0xe020, 0xe820, 0x1e020, 0x1e820], rtl):
        values[first] = value & 0xffffffff
        values[first + 4] = value >> 32
    reads = []

    class Missing(Exception):
        pass

    def mapped_dword():
        offset = m.reg('rdi') - fake_base
        assert m.reg('rsi') == 4
        reads.append(offset)
        if offset not in values:
            raise Missing(hex(offset))
        if values[offset] is None:
            return 0
        data = m.alloc(4)
        m.uc.mem_write(data, struct.pack('<I', values[offset]))
        return data

    m.hook(0x36ea40, mapped_dword)
    m.hook(0x14e738, lambda: None)
    m.run(0x8ab126, 0x8ab1e8)
    bank = m.integer(frame - 0xbe0, 4)
    # Recreate the original table of E000/E000/E008/E008 and its four high/low pairs.
    # Preserve the earlier stack aliases for the same compiler's temporary vectors.
    m.set('r14', m.integer(frame - 0xbd8, 8))
    m.run(0x8ac93f, 0x8aca8a)
    m.set('r12', 1)
    m.set('r15', frame - 0xbd0)
    try:
        m.run(0x8acb28, 0x8acbba)
    except Missing:
        return {'offset': reads[-1], 'bank': bank, 'reads': reads, 'display': None, 'captured': False}
    m.run(0x8acbf4, 0x8acbf7)
    return {'offset': reads[-1], 'bank': bank, 'reads': reads, 'display': m.reg('esi'),
            'captured': True, 'read_ok': values[reads[-1]] is not None}


def verify(image):
    literals = {}
    for va, expected in [(0x305c4e, 'tPPD'), (0x8ac884, 'tPPD'), (0x8b53ff, 'Intel Mem Timings')]:
        displacement = struct.unpack('<i', image.read(va + 3, 4))[0]
        target = va + 7 + displacement
        assert image.read(target, len(expected) + 1) == expected.encode('ascii') + b'\0'
        literals[hex(va)] = {'address': hex(target), 'text': expected}
    offsets = struct.unpack('<4I', image.read(0x16616f0, 16))
    assert offsets == (0xe000, 0xe000, 0xe008, 0xe008)
    sentinel = 0xff19ff19ff19ff19
    # The 0xe800/0x1e800 values deliberately disagree with both selected banks.
    words = {0xe000: 0xb00000, 0xe800: 0xf00000, 0x1e000: 0x300000, 0x1e800: 0x800000}
    cases = [
        ('sparse MC0 CH1 and MC1 CH0', [sentinel, sentinel & ~255, 0, sentinel], 0, 3, 0xe000, 11),
        ('MC0 CH1 active but dropdown picks MC1 CH0', [sentinel, sentinel & ~255, 0, sentinel], 1, 2, 0xe000, 11),
        ('MC0 final byte only', [sentinel, 0x00ffffffffffffff, sentinel, 0], 1, 4, 0xe000, 11),
        ('MC0 absent, MC1 CH0 available', [sentinel, sentinel, 0, sentinel], 0, 2, 0x1e000, 3),
        ('MC0 absent, only MC1 CH1 available', [sentinel, sentinel, sentinel, 0], 0, 4, 0x1e000, 3),
        ('no dropdown targets still reads bank one', [sentinel] * 4, 0, None, 0x1e000, 3),
        ('out of range row leaves independent MMIO path available', [0, sentinel, sentinel, sentinel], 1, None, 0xe000, 11),
    ]
    table = []
    for label, rtl, row, target, offset, value in cases:
        mask, _ = original.presence(image, [(v & 0xffffffff, v >> 32) for v in rtl])
        dropdown = original.selector(image, mask, row)
        assert dropdown['selected'] == target
        mmio = replay_mmio(image, rtl, words)
        assert (mmio['offset'], mmio['display']) == (offset, value)
        assert not ({0xe800, 0x1e800, 0x1e020, 0x1e820} & set(mmio['reads']))
        tx = []
        if target is not None:
            tx = replay_mailbox(image, target, [[0x401a00], [0x701b00]])
            assert [t['display'] for t in tx] == [26, 7]
            assert [t['request'] for t in tx] == [hex((0x8000061e | target << 16) << 32)] * 2
        table.append({'case': label, 'rtl': [hex(x) for x in rtl], 'dropdown': dropdown,
                      'mailbox': tx, 'mmio': mmio})
    busy = 1 << 63
    states = [
        ('distinct successive replies', [[0x1ffe], [0xf07f3903]], [31, 7], [1, 1]),
        ('same last value in both fields by coincidence', [[0x700], [0x700000]], [7, 7], [1, 1]),
        ('ready after one busy read', [[0x1200], [busy | 0xf00000, 0x200000]], [18, 2], [1, 2]),
        ('nonzero completion still printed', [[0x1200], [(5 << 32) | 0x900000]], [18, 9], [1, 1]),
        ('busy at native read limit', [[0x1200], [busy | 0x400000] * 101], [18, 4], [1, 101]),
        ('ready on last native read', [[0x1200], [busy | 0xf00000] * 100 + [0x300000]], [18, 3], [1, 101]),
        ('truncated trace after one busy reply', [[0x1200], [busy | 0x500000]], [18, None], [1, 1]),
        ('no second-row reply recorded', [[0x1200], []], [18, None], [1, 0]),
        ('first row incomplete before second starts', [[busy], [0x100000]], [None], [1]),
    ]
    freshness = []
    for label, replies, displays, reads in states:
        result = replay_mailbox(image, 3, replies)
        assert [r['display'] for r in result] == displays
        assert [len(r['reads']) for r in result] == reads
        compact = []
        for r in result:
            compact.append({k: v for k, v in r.items() if k != 'reads'} | {
                'read_count': len(r['reads']), 'first_reply': next(iter(r['reads']), None),
                'last_reply': r['reads'][-1] if r['reads'] else None,
            })
        freshness.append({'case': label, 'transactions': compact})
    null_mapping = replay_mmio(image, [sentinel]*4, {0x1e000: None})
    valid_zero = replay_mmio(image, [sentinel]*4, {0x1e000: 0})
    missing = replay_mmio(image, [sentinel]*4, {})
    assert null_mapping['display'] == valid_zero['display'] == 0
    assert not null_mapping['read_ok'] and valid_zero['read_ok'] and not missing['captured']
    assert missing['display'] is None
    return {
        'original': 'OCPak_1506/octool-linux/octool', 'sha256': original.ELF_SHA,
        'original_application_executed': False, 'hardware_accessed': False,
        'scope': 'ADL predicate path (including 8086:A700), ARL false. No board DMI or DRAM type test around either tPPD display row. The existing stricter DDR4 register-field interpretation is separate.',
        'original_functions': {n: {'va': hex(a), 'bytes': l, 'sha256': original.sha(image.read(a,l))}
                               for n,(a,l) in FUNCTIONS.items()},
        'anchors': {
            'ADL Times': ['0x6a7fc3 formatter call', '0x305c4e tPPD string', '0x305cb5 second index 6',
                          '0x305d77 second pair [23,20]', '0x305f30 getval_frommem2 for each row',
                          '0x305fc4 numerical stream output', '0x305e9d advance to next row'],
            'Intel Mem Timings': ['0x8b5483 ADL initializer call', '0x8ab151 scan MC0 RTL',
                                  '0x8ab1c5 and 0x8ab1d0 check ff/19', '0x8ab1d9 bank 0',
                                  '0x8b0191 bank 0x10000 after 16 sentinels', '0x8ac884 tPPD label',
                                  '0x8ac993 read offset table at 0x16616f0', '0x8ac9f9 second pair [23,20]',
                                  '0x8acb40 read 32-bit MMIO', '0x8acbac getval_fromdword',
                                  '0x8acbf7 numerical stream output', '0x8afce4 QTextEdit::setText'],
            'MMIO failure': ['0x230ea8 and 0x230eac base plus offset','0x36f02f request four bytes',
                             '0x36f03c..0x36f043 null mapping returns 0; mapped DWORD is loaded'],
        },
        'elf_literal_references': literals, 'mmio_row_offset_table': [hex(v) for v in offsets],
        'mock_mmio_registers': {hex(k):hex(v) for k,v in words.items()},
        'paired_cases': table, 'mailbox_state_cases': freshness,
        'mmio_read_cases': {'observed_null_mapping': null_mapping,'valid_zero_word': valid_zero,
                            'uncaptured_selected_offset': missing},
        'limits': 'Within one claimed refresh, a short trace stops at the first missing reply and cannot establish that its next row ran. A separately observed later row does not reconstruct an earlier transaction. A busy or error-coded reply printed by the original is not confirmed. Null-mapping zero is demonstrated specifically for non-kmod Read_MMIO. No synchronization, equivalence, physical units or priority between the two windows was established.',
    }


def rea_observations(image, directory):
    from capstone import Cs, CS_ARCH_X86, CS_MODE_64

    def get(label):
        reply = json.loads((directory / (label + '.json')).read_text(encoding='utf-8'))
        if reply.get('isError'):
            raise ValueError('REA error for ' + label)
        return reply['structuredContent']

    anchors = {
        'timings_adl3': (0x305c4e, 0x305cb5, 0x305d77, 0x305ed2, 0x305f15, 0x305f22, 0x305f30, 0x305fbe, 0x305fc4, 0x305e9d),
        'getval_frommem2': (0x23b029, 0x23b057, 0x23b067, 0x23b074, 0x23b092, 0x23b09f, 0x23b0b6),
        'intel_memtime_ctor': (0x8b53ff, 0x8b5443, 0x8b5451, 0x8b5483),
        'intel_memtime_timings_adl': (0x8aaa11, 0x8aaa4a, 0x8aaa62, 0x8aaa7a, 0x8ab13c, 0x8ab151,
                                    0x8ab1c5, 0x8ab1d0, 0x8ab1d9, 0x8b0191, 0x8ac884, 0x8ac993,
                                    0x8ac9f9, 0x8acb36, 0x8acb3c, 0x8acb40, 0x8acbac,
                                    0x8acbf4, 0x8acbf7, 0x8af512, 0x8afce4),
        'rd_mmio': (0x230ea8, 0x230eac, 0x230eaf, 0x230eb8),
        'read_mmio': (0x36ef8c, 0x36efcd, 0x36f02f, 0x36f034, 0x36f03c, 0x36f041, 0x36f043),
    }
    view = (directory / 'tppd-view.exe').read_bytes()
    digest = original.sha(view)
    session = get('active')['result']
    assert session['open'] and session['sha256'] == get('open')['result']['sha256'] == digest
    offset = 0x1000
    ranges = []
    for start, end in original.CODE_RANGES:
        size = end - start
        original_bytes = image.read(start, size)
        assert view[offset:offset + size] == original_bytes
        ranges.append({'start_va': hex(start), 'end_va_exclusive': hex(end),
                       'view_file_offset': hex(offset), 'source_sha256': original.sha(original_bytes)})
        offset += size
    assert offset == len(view)
    decoder = Cs(CS_ARCH_X86, CS_MODE_64)
    records = []
    for name, selected in anchors.items():
        response = get(name)
        assert response['subject']['digest']['sha256'] == digest
        result = response['normalized_result']
        va, length = FUNCTIONS[name]
        assert int(result['procedure']['address'], 16) == va
        listing = {int(row.split(':',1)[0],16): row.split(': ',1)[1] for row in result['instructions']}
        source = {i.address: bytes(i.bytes).hex() for i in decoder.disasm(image.read(va, length), va)}
        records.append({'function': name, 'evidence_id': response['evidence_id'],
                        'selected': [{'va': hex(addr), 'elf_bytes': source[addr], 'ghidra': listing[addr]}
                                     for addr in selected]})
    path = get('ctor-path')
    route = path['normalized_result']
    assert route['goal_status'] == 'reached' and route['traversal_path'] == ['0x8b5390','0x8aa9e0']
    analysis = get('mmio-dossier')
    callees = [callee['address'] for callee in analysis['normalized_result']['callees']]
    assert '0x36ef70' in callees
    get('close')
    return {
        'server': 'REA ' + session['server_identity']['package']['version'],
        'provider': session['analysis_provider_binding']['provider'],
        'original_sha256': original.ELF_SHA, 'view_sha256': digest,
        'method': 'Windows REA analyzed a PE view with original ELF bytes at unchanged virtual addresses. Entry functions were seeded from the original ELF symbol table. Qt and external-service calls outside the view are modeled in the separate Unicorn replay.',
        'view_ranges': ranges, 'read_function_instructions': records,
        'trace_call_path': {'evidence_id': path['evidence_id'], 'goal_status': route['goal_status'],
                            'path': route['traversal_path']},
        'analyze_function': {'evidence_id': analysis['evidence_id'], 'function': '0x230ea0', 'callees': callees},
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('binary', type=Path, help='SHA-pinned original Linux OCTool')
    parser.add_argument('--analysis-view', type=Path, help='write original-VA pages for an independent REA session')
    parser.add_argument('--rea-results', type=Path, help='read raw REA MCP responses from a completed session')
    parser.add_argument('--output', type=Path)
    parser.add_argument('--check', type=Path, help='compare all generated sections with a saved report')
    args = parser.parse_args()
    image = Image(args.binary)
    if args.analysis_view:
        image.analysis_view(args.analysis_view)
    report = {'replay': verify(image)}
    if args.rea_results:
        report['rea'] = rea_observations(image, args.rea_results)
    if args.check:
        saved = json.loads(args.check.read_text(encoding='utf-8'))
        for key, value in report.items():
            if value != saved.get(key):
                raise ValueError('unexpected difference in ' + key)
    if args.output:
        args.output.write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8', newline='\n')
    result = report['replay']
    print(f'{len(result["paired_cases"])} independent window comparisons, '
          f'{len(result["mailbox_state_cases"])} mailbox cases, {len(result["mmio_read_cases"])} MMIO return cases')


if __name__ == '__main__':
    main()

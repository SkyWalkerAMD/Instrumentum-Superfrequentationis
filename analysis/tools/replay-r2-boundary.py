#!/usr/bin/env python3
"""Cross-check independent original panel sources and the real offline C++ decoders."""
import argparse
import hashlib
import json
from pathlib import Path
from runpy import run_path
import subprocess
import sys

from unicorn import Uc, UC_ARCH_X86, UC_MODE_64
from unicorn.x86_const import UC_X86_REG_EAX, UC_X86_REG_R12D


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
ELF_SHA = '44598dc8177050599afcc46f6355504161f942330d7917d1aaa010d864aaff10'
REPORT = ROOT / 'docs/validation/r2-boundary-crosscheck.json'


def rea_view(elf, directory):
    builder = run_path(str(HERE / 'rea-tr5-panel-view.py'))
    builder['FUNCTIONS'].clear()
    builder['FUNCTIONS'].update({
        'tr5_mb2_refresh': (0x9cd670, 3049), 'controller_152c_vcore': (0x3b73f0, 0x98),
        'controller_152c_fivra': (0x3b7490, 0x98), 'controller_1528': (0x3b84d0, 0x98),
        'controller_192c': (0x3ad020, 0xab), 'read_ec_word': (0x3a4250, 0xfe),
    })
    builder['DATA'].clear()
    content, manifest = builder['build'](elf)
    directory.mkdir(parents=True, exist_ok=True)
    (directory / 'boundary-view.dll').write_bytes(content)
    (directory / 'manifest.json').write_text(json.dumps(manifest, indent=2), encoding='utf-8')


def expect(condition, context):
    if not condition:
        raise AssertionError(context)


class Native:
    def __init__(self, path):
        self.path = path
        self.count = 0
        self.modes = {}

    def run(self, args, data=None):
        self.count += 1
        self.modes[args[0]] = self.modes.get(args[0], 0) + 1
        return subprocess.run([str(self.path), *map(str, args)], input=json.dumps(data) if data else None,
                              text=True, capture_output=True, check=True).stdout

    def board(self, capture, panel=None):
        header, *rows = self.run(['board'], capture).splitlines()
        error, actual_panel = header.split('\t')
        if panel is None:
            expect(int(error) != 0 and not rows, ('expected atomic rejection', capture, header, rows))
        else:
            expect(error == '0' and actual_panel == panel, (capture, header))
        return [row.split('\t') for row in rows]


def classifier(read, initial, body, words):
    """Use the original R12 initializer and the complete per-controller branch table."""
    machine = Uc(UC_ARCH_X86, UC_MODE_64)
    start, stop = body
    page = initial & ~4095
    machine.mem_map(page, ((stop - page + 4095) // 4096) * 4096)
    machine.mem_write(initial, read(initial, 6))
    machine.mem_write(start, read(start, stop - start))
    values = []
    for value in words:
        machine.emu_start(initial, initial + 6, count=5)
        machine.reg_write(UC_X86_REG_EAX, value)
        machine.emu_start(start, stop, count=32)
        values.append(machine.reg_read(UC_X86_REG_R12D))
    return values


def workstation_cases(elf, native):
    dual = run_path(str(HERE / 'replay-board-w890-dual.py'))
    legacy = dual['w890']
    read = legacy.elf_reader(elf)
    words = [0xc880, 0xc88b, 0xc88c, 0xc87f, 0xc814, 0, 0xffff]
    classifications = {}
    for name, initial, body in [('w790_152c_VCore', 0x3b73f6, (0x3b7424, 0x3b7475)),
                                ('w790_152c_FIVRA', 0x3b7496, (0x3b74c4, 0x3b7515)),
                                ('w790_1528', 0x3b84d6, (0x3b8504, 0x3b8555)),
                                ('tr5_192c', 0x3ad026, (0x3ad058, 0x3ad0b3))]:
        values = classifier(read, initial, body, words)
        classifications[name] = {'r12_initializer': hex(initial), 'span': [hex(x) for x in body],
                                 'bytes_sha256': hashlib.sha256(read(body[0], body[1] - body[0])).hexdigest(),
                                 'levels': values}
    expect([row['levels'][0] for row in classifications.values()] == [2, 1, 6, 5], 'four different 0xc880 levels')
    expect(all(row['levels'][-2:] == [8, 1] for row in classifications.values()), '16-bit endpoint levels')

    def transactions(a, b, target):
        out = []
        for raw in (a, b):
            out.extend([{'op': 'write-ec', 'register': 0, 'bank': 4, 'value': 0},
                        {'op': 'write-byte', 'address': target, 'command': 0, 'value': 0},
                        {'op': 'read-word', 'address': target, 'command': 0x28, 'value': raw},
                        {'op': 'write-ec', 'register': 0, 'bank': 4, 'value': 2}])
        return out

    def capture(board, action, inputs):
        return {'schema': 1, 'board': board, 'pci_vendor': 0x8086, 'gnr_sp': board == 'w890',
                'action': action, 'inputs': inputs}

    minimum = [[11, 22, 1.25, 2, 52, 239], [31, 42, 2.5, 1, 1, 182]]
    fixture = legacy.instruction_fixture(read, dual['SCOPE'])
    numbers = legacy.qt_module.QtGeneralNumber(elf)
    dual_rows = []
    for rows in [minimum, [minimum[0][:5], minimum[1]], [minimum[0], minimum[1][:5]], [minimum[0]]]:
        machine = dual['Dual'](fixture, read, numbers, rows)
        outcome = machine.run('refresh')['outcome']
        writes = list(machine.writes)
        if native:
            inputs = {'gamer_values': rows}
            actual = native.board(capture('w890', 'vrm-dual-refresh', inputs), 'w890_vrm_module' if writes else None)
            native.board(capture('w790', 'vrm-dual-refresh', inputs))
            native.board(capture('w890', 'vrm-refresh', inputs))
            if writes:
                expect([field[2] if isinstance(value, int) else field[3] for field, (_, _, value) in zip(actual, writes)]
                       == [str(value) for _, _, value in writes] and len(actual) == len(writes),
                       ('W890 dual row projection', actual, writes))
        dual_rows.append({'lengths': list(map(len, rows)), 'outcome': outcome, 'qt_writes': writes})
    expect([w[-1] for w in dual_rows[0]['qt_writes'][:8]] == [2, 1, 52, 1, 4, 6, 3, 11], 'W890 source nibbles')
    if native:
        for index, word in enumerate(words):
            inputs = {'transactions': transactions(word, word, 0xbe)}
            fields = native.board(capture('w790', 'loadline-refresh', inputs), 'w790_mb')
            expect([f[0] for f in fields] == ['label_24', 'label_25'], 'W790 word destinations')
            expect([int(f[3]) for f in fields] == [classifications[name]['levels'][index]
                   for name in ('w790_152c_VCore', 'w790_152c_FIVRA')], 'W790 classifier mismatch')
        for address in (0xbc, 0xa4):
            native.board(capture('w790', 'loadline-refresh', {'transactions': transactions(0xc880, 0xc880, address)}))
        native.board(capture('w890', 'vrm-dual-refresh', {'gamer_values': minimum[0]}))
        native.board(capture('w890', 'vrm-dual-refresh', {'transactions': transactions(0xc880, 0xc880, 0xbe)}))
    return {'input_words': words, 'original_classifiers': classifications,
            'dual_source': 'w890_vrm_module::refresh (0xa479d0), selector 0x78d, parent+0x38, vrm1929 at 0xa4',
            'dual_input': minimum, 'dual_rows': dual_rows}


def z790_cases(elf, native):
    original = run_path(str(HERE / 'replay-board-z790-tppd.py'))
    image = original['Image'](elf)
    fixture = json.loads((ROOT / 'analysis/fixtures/z790-adl-timings-simulated.json').read_bytes())
    fixture.update(format='octool-intel-adl-timings-v2')
    rows = []
    sentinel = 0xff19ff1919ff19ff
    for rtl, expected_target, offset in [([sentinel, 0, 0, sentinel], 3, 0xe000),
                                         ([sentinel, sentinel, sentinel, 0], 4, 0x1e000)]:
        mask, _ = original['original'].presence(image, [(word & 0xffffffff, word >> 32) for word in rtl])
        selector = original['original'].selector(image, mask, 0)
        target = selector['selected']
        expect(target == expected_target, ('selected row 0', selector))
        mailbox = original['replay_mailbox'](image, target, [[0x00f00b00], [0x00701a00]])
        words = {0xe000: 0x00b00000, 0xe800: 0x00d00000, 0x1e000: 0x00300000, 0x1e800: 0x00900000}
        mmio = original['replay_mmio'](image, rtl, words)
        displays = [mailbox[1]['display'], mmio['display']]
        expect(mailbox[0]['request'] == mailbox[1]['request'] and mmio['offset'] == offset, 'independent transaction/bank')
        expect(displays == [7, 11 if offset == 0xe000 else 3], ('mailbox vs MMIO', displays))
        if native:
            capture = dict(fixture, rtl=[f'0x{x:016x}' for x in rtl], selected_row=0,
                           transactions=[{'field': t['field'], 'request': t['request'],
                                          'reads': [f'0x{int(value, 16):016x}' for value in t['reads']]} for t in mailbox],
                           tppd_mmio={'offset':f'0x{offset:08x}', 'raw':f'0x{words[offset]:08x}'})
            err, body = native.run(['z790'], capture).splitlines()
            result = json.loads(body)
            expect(err == '0' and result['tppd_comparison'] == 'different', ('Z790 native', err, result))
            expect([result['fields'][i]['display'] for i in (2, 3)] == displays, 'Z790 native fields')
        rows.append({'target': target, 'rtl': [hex(x) for x in rtl], 'mailbox': mailbox, 'mmio': mmio,
                     'poison_offsets': [hex(0xe800), hex(0x1e800)]})
    return rows


def tr5_cases(elf, native):
    original = run_path(str(HERE / 'replay-tr5-first-apply-fields.py'))
    initial = {'selector0': [1, 2, 1, 0, 7], 'bank2': [0x31, 0xff, 0x44, 0xa0]}
    out = []
    for vcore, offset, checked, accept in [('1540', '-35', True, True), (' ', '-35', True, True),
                                           ('', '-35', False, True), ('1540', '-35', True, False),
                                           ('', '', False, False)]:
        edits = {'lineEdit': vcore, 'lineEdit_20': offset}
        ref = original['run_case'](edits, checked, initial, accept, elf=elf)
        front = [w for w in ref['writes'] if w[2] == 4]
        enable = [w for w in ref['writes'] if w[2] == 2]
        # The original supplies separate read/write arrays. Their order across
        # the two handler blocks is fixed by the first bank-2 read at 0x9ceef0.
        expected_steps = ([('EC write', w[1:]) for w in front]
                          + [('EC read', r) for r in ref['before_enable']]
                          + [('EC write', w[1:]) for w in enable])
        inputs = {'ec_selector0': initial['selector0'], 'enable_ec': dict(zip(('58','5c','59','5d'), initial['bank2'])),
                  'edits': edits, 'checked': checked, 'accepts_writes': accept}
        if native:
            for board, dmi in [('wrx90e','Pro WS WRX90E-SAGE SE'), ('trx50','Pro WS TRX50-SAGE WIFI'),
                               ('wrx90e','TRX50 / WRX90E')]:
                capture = {'schema': 1, 'board': board, 'pci_vendor': 0x1022, 'dmi_product': dmi,
                           'action': 'first-apply', 'inputs': inputs}
                fields = native.board(capture, 'tr5_mb2')
                e = [('EC[bank=0x%02x reg=0x%02x]=0x%02x' % (bank, reg, value)) for _, (reg, bank, value) in expected_steps]
                notice_at = next(i for i, f in enumerate(fields) if f[0] == 'pushButton')
                expect([f[1] for f in fields[:notice_at]] == [op for op, _ in expected_steps] and
                       [f[2] for f in fields[:notice_at]] == e, ('first Apply transaction order', fields, expected_steps))
                for f, (kind, (reg, bank, value)) in zip(fields, expected_steps):
                    display = str(value)
                    if kind == 'EC write':
                        accepted = (bank, reg) == (4, 2) or accept
                        display = 'Accepted by simulation' if accepted else 'Rejected by simulation'
                    expect(f[3] == display, 'read reply/write acknowledgement diverged')
                expect(fields[notice_at][1:4:2] == ref['notice'], 'wrong confirm label/text')
                expect([f[3] for f in fields[notice_at + 1:]] == [str(ref['vcore0']), str(ref['core0_offset']),
                       str(ref['enable']).lower()], ('incorrect readback', fields, ref))
            for board, vendor, dmi in [('trx50',0x1022,'TRX50 / WRX90E'), ('wrx90e',0x8086,'WRX90E'),
                                       ('trx50',0x1022,'trx50')]:
                native.board({'schema':1, 'board':board, 'pci_vendor':vendor, 'dmi_product':dmi,
                              'action':'first-apply', 'inputs':inputs})
        out.append({'edits': edits, 'checked': checked, 'accepts_writes': accept, 'original': {
            key: ref[key] for key in ('writes', 'before_enable', 'notice', 'readback', 'vcore0', 'core0_offset', 'enable')}})
    subset = []
    document = json.loads((ROOT / 'docs/validation/tr5-first-enable.json').read_bytes())
    for case in (c for c in document['cases'] if c['case'] in ('reject 5d set', 'reject 5d clear', 'reject 5c and 59')):
        # This independent original replay's initial order differs from the
        # native capture object. Keep the original register addresses explicit.
        bank = dict(zip(('5c','58','5d','59'), case['initial']))
        writes = [step for step in case['events'] if step[0] == 'write']
        checked_after = case['events'][-1]
        expect(checked_after[0] == 'setChecked', 'missing original checkbox readback')
        if native:
            for board in ('wrx90e','trx50'):
                capture = {'schema': 1, 'board': board, 'pci_vendor': 0x1022, 'dmi_product': board.upper(),
                           'action': 'first-apply', 'inputs': {'ec_selector0': initial['selector0'], 'enable_ec': bank,
                                      'edits': {}, 'checked': case['requested'], 'reject_enable_writes': case['reject_writes']}}
                fields = native.board(capture, 'tr5_mb2')
                emitted = [f for f in fields if f[1] == 'EC write']
                expect([f[2] for f in emitted] == ['EC[bank=0x%02x reg=0x%02x]=0x%02x' % tuple(w[1:4]) for w in writes],
                       'selectively rejected requests diverged')
                expect([f[3] for f in emitted] == ['Accepted by simulation' if w[4] else 'Rejected by simulation' for w in writes],
                       'selective rejection was dropped')
                expect(fields[-1][3] == str(checked_after[1]).lower(), 'independent checkbox readback lost')
        subset.append({'case': case['case'], 'writes': writes, 'readback': checked_after[1]})
    return {'cases': out, 'selective_enable_rejections': subset}


def provenance_cases(scratch, native, dxe, smu, study, optional_reference):
    directory = scratch / 'pairs'
    evidence = scratch / 'pair-run.json'
    generator = HERE / 'firmware-granite-shaper-capture-pair.py'
    cmd = [sys.executable, '-B', str(generator), '--dxe', str(dxe), '--smu', str(smu),
           '--study', str(study), '--output', str(evidence),
           '--examples', str(directory)]
    subprocess.run(cmd, check=True, capture_output=True, text=True)
    original = json.loads(evidence.read_bytes())
    expect(original['physical_boot_provenance'] is False, 'simulator cannot certify a physical boot')
    rows = []
    for row in original['cases']:
        host = directory / (row['host'] + '.bin')
        local = directory / (row['local'] + '.bin')
        if native:
            err, base, saved, match = map(int, native.run(['x870e', host, local]).split())
            if row['comparison'] is None:
                expect(err != 0, 'truncated capture accepted')
            else:
                expect(err == 0 and [base, saved, bool(match)] == row['comparison'], (row, err, base, saved, match))
        rows.append({'host': row['host'], 'local': row['local'], 'same_simulator_instance': row['same_emulator_instance'],
                     'content_comparison': row['comparison']})
    expect(any(r['same_simulator_instance'] is False and r['content_comparison'] == [15, 15, True] for r in rows)
           and any(r['same_simulator_instance'] is True and r['content_comparison'] == [15, 12, False] for r in rows),
           'both provenance counterexamples are required')
    # A copied static SMU span passes all comparison checks. The independent
    # DXE default differs at two non-shaper offsets even before execution.
    static_host = scratch / 'smu-static-prefix.bin'
    template = smu.read_bytes()[0x134c4:0x134c4 + 0x594]
    expect(len(template) == 0x594 and hashlib.sha256(template).hexdigest() ==
           '508ead55e0354ff74866dbc197c1a8860400bd24949953c8dc3663107e393ace', 'unexpected static SMU span')
    static_host.write_bytes(template)
    if optional_reference is not None:
        expect(optional_reference.read_bytes() == template, 'additional SMU reference copy differs')
    host_tools = run_path(str(generator))['UPLOAD']['HOST']
    loaded = host_tools['pinned_image'](dxe, host_tools['REFERENCE'])
    dxe_template = loaded[0x8830:0x8830 + 0x594]
    deltas = [[hex(i), x, y] for i, (x, y) in enumerate(zip(dxe_template, template)) if x != y]
    expect(deltas == [['0x59', 1, 0], ['0x75', 255, 0]], 'DXE vs SMU static prefix changed')
    static_dxe = scratch / 'dxe-static-prefix.bin'
    static_dxe.write_bytes(dxe_template)
    if native:
        expect(native.run(['x870e', static_host, smu]).strip() == '0 15 15 1', 'static SMU prefix copy')
        expect(native.run(['x870e', static_dxe, smu]).strip() == '0 15 15 0', 'independent DXE static prefix')
    return {'platform': [original['board'], original['bios'], original['smu']],
            'dxe_sha256': original['dxe_sha256'], 'smu_sha256': original['smu_sha256'], 'physical_boot_verified': False,
            'smu_prefix_copy': {'smu_offset': '0x134c4', 'bytes': len(template), 'sha256': hashlib.sha256(template).hexdigest(),
                                'comparison_to_smu': [15, 15, True]},
            'dxe_static_default': {'dxe_rva': '0x8830', 'bytes': len(dxe_template),
                                   'sha256': hashlib.sha256(dxe_template).hexdigest(), 'comparison_to_smu': [15, 15, False],
                                   'different_bytes_offset_dxe_smu': deltas},
            'interpretation': 'A shared capture run or boot identifier must independently bind both file hashes to their acquisition events. Content and template identity only compare bytes.',
            'observations': rows}


def rea_records(directory):
    def load(name):
        return json.loads((directory / (name + '.json')).read_bytes())['structuredContent']

    identity = load('view')['result']['sha256']
    manifest = json.loads((directory.parent / 'manifest.json').read_bytes())
    expect(manifest['source_elf_sha256'] == ELF_SHA and identity == manifest['view_sha256'],
           'unexpected REA input')
    procedures = []
    for address in (0x3b73f0, 0x3b7490, 0x3b84d0, 0x3ad020):
        entry = load(f'ins-{address:x}')
        comparisons = [line for line in entry['normalized_result']['instructions'] if ': CMP ' in line and '0xc' in line]
        expect(len(comparisons) == 7, ('unexpected original classifier', hex(address), comparisons))
        procedures.append({'va': hex(address), 'evidence_id': entry['evidence_id'], 'comparisons': comparisons})
    path = load('word-path')
    result = path['normalized_result']
    expect((result['start'], result['goal'], result['goal_status']) == ('0x3b73f0','0x3a4250','reached'),
           'missing VRM word read edge')
    return {'view_sha256': identity, 'source_elf_sha256': ELF_SHA, 'scope': manifest['scope'],
            'provider': path['provider'], 'read_function_instructions': procedures,
            'trace_call_path': {'start': result['start'], 'goal': result['goal'], 'evidence_id': path['evidence_id']}}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--elf', type=Path, required=True)
    parser.add_argument('--scratch', type=Path, required=True, help='private project-local directory for simulated firmware captures')
    parser.add_argument('--dxe', type=Path, default=ROOT / 'build/firmware-input/uefi-granite-register-service.bin')
    parser.add_argument('--smu', type=Path, default=ROOT / 'build/firmware-input/smu-62-54-body.bin')
    parser.add_argument('--study', type=Path, default=ROOT / 'build/firmware-evidence/smu/smu-study.json')
    parser.add_argument('--static-reference', type=Path, help='optionally compare another copy of the static SMU configuration prefix')
    parser.add_argument('--probe', type=Path, help='compiled r2-boundary-probe.cpp linked to the recovered shared core')
    parser.add_argument('--output', type=Path)
    parser.add_argument('--check', type=Path)
    parser.add_argument('--export-rea-view', type=Path, help='write original classifier pages to a static Ghidra view')
    parser.add_argument('--rea-records', type=Path, help='read the independent REA MCP records for the four controllers')
    args = parser.parse_args()
    if not __debug__:
        parser.error('run without Python optimization to retain original replay assertions')
    expect(hashlib.sha256(args.elf.read_bytes()).hexdigest() == ELF_SHA, 'unexpected original ELF')
    if args.export_rea_view:
        rea_view(args.elf, args.export_rea_view)
    args.scratch.mkdir(parents=True, exist_ok=True)
    native = Native(args.probe.resolve()) if args.probe else None
    result = {'schema': 1, 'source_elf_sha256': ELF_SHA, 'scope': 'Original instruction replays; simulated EC, SMBus, MSR and MMIO.',
              'workstations': workstation_cases(args.elf, native), 'tr5_first_apply': tr5_cases(args.elf, native),
              'z790_tppd': z790_cases(args.elf, native),
              'x870e_provenance': provenance_cases(args.scratch, native, args.dxe, args.smu, args.study, args.static_reference),
              'reproduce': {'command': 'python analysis/tools/replay-r2-boundary.py --elf OCTOOL_ELF --dxe DXE_IMAGE --smu SMU_BODY --study SMU_STUDY_JSON --scratch .tmp-codex/r2-check --probe NATIVE_PROBE --check docs/validation/r2-boundary-crosscheck.json',
                            'probe': 'Build analysis/tools/r2-boundary-probe.cpp with -Igui/core and the octool_core library. Omit --probe to replay only original instructions.'}}
    if native:
        result['native_decoder_invocations'] = native.count
        result['native_decoder_by_mode'] = native.modes
    if args.rea_records:
        result['rea_static'] = rea_records(args.rea_records)
    elif REPORT.is_file():
        prior = json.loads(REPORT.read_bytes())
        if 'rea_static' in prior:
            result['rea_static'] = prior['rea_static']
    if args.check:
        expected = json.loads(args.check.read_bytes())
        if not native:
            expected.pop('native_decoder_invocations', None)
            expected.pop('native_decoder_by_mode', None)
        expect(json.loads(json.dumps(result)) == expected, 'observations differ from the baseline')
    if args.output:
        args.output.write_text(json.dumps(result, indent=2, ensure_ascii=False) + '\n', encoding='utf-8', newline='\n')
    print('Four cross-platform studies passed; native decoder invocations:', native.count if native else 0)


if __name__ == '__main__':
    main()

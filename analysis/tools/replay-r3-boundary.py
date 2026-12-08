#!/usr/bin/env python3
"""Compare the third board recovery round to bounded original instruction replays."""
import argparse
import copy
import hashlib
import json
from pathlib import Path
from runpy import run_path
import struct
import subprocess
import sys
import tempfile
from zipfile import ZipFile, ZipInfo

from unicorn import x86_const as x86


TOOLS = Path(__file__).resolve().parent
ROOT = TOOLS.parents[1]
FIXTURES = ROOT / 'analysis/fixtures'
ORIGINAL = '44598dc8177050599afcc46f6355504161f942330d7917d1aaa010d864aaff10'


def must(test, detail):
    if not test:
        raise AssertionError(detail)


def fixture(name):
    return json.loads((FIXTURES / name).read_bytes())


class Probe:
    def __init__(self, program):
        self.program = program.resolve()
        self.counts = {}

    def call(self, mode, *args, capture=None):
        self.counts[mode] = self.counts.get(mode, 0) + 1
        return subprocess.run([str(self.program), mode, *map(str, args)], input=json.dumps(capture) if capture else None,
                              check=True, capture_output=True, text=True).stdout.splitlines()

    def board(self, capture, panel=None):
        header, state, *lines = self.call('board', capture=capture)
        error, name = header.split('\t')
        fields = [row.split('\t') for row in lines]
        if panel is None:
            must(int(error) != 0 and not fields, ('expected atomic board rejection', capture, header, fields))
        else:
            must(int(error) == 0 and name == panel, (capture, header, fields))
        return fields, [int(v) for v in state.split()]


def workstation_capture(board, action, inputs):
    return dict(schema=1, board=board, action=action, pci_vendor=0x8086, gnr_sp=board == 'w890', inputs=inputs)


def w790_reader(elf, raw_by_page):
    source = run_path(str(TOOLS / 'replay-board-w790-loadline.py'))
    image = source['Image'](elf, ORIGINAL)
    machine = source['Replay']()
    obj = source['base']['PANEL'] + 0x500
    for start, size in ((0x3b7e80, 0x13), (0x3b84d0, 0x98), (0x3b8570, 0x9b)):
        machine.put(start, image.read(start, size))
    machine.cpu.reg_write(x86.UC_X86_REG_RSP, source['base']['STACK'] + 0xfc8)
    machine.cpu.reg_write(x86.UC_X86_REG_RDI, obj)
    machine.cpu.emu_start(0x3b7e80, 0x3b7e93)
    events, levels = [], []
    selected = None

    def bus(uc, pc, *_):
        nonlocal selected
        addr = uc.reg_read(x86.UC_X86_REG_DIL)
        cmd = uc.reg_read(x86.UC_X86_REG_SIL)
        if pc == source['WRITE_BYTE']:
            selected = uc.reg_read(x86.UC_X86_REG_DL)
            events.append({'op':'write-byte', 'address':addr, 'command':cmd, 'value':selected})
        else:
            must(selected in raw_by_page, ('unavailable simulated page', addr, selected))
            word = raw_by_page[selected]
            events.append({'op':'read-word', 'address':addr, 'command':cmd, 'value':word})
            uc.reg_write(x86.UC_X86_REG_EAX, word)

    def gate(_, pc, *__):
        events.append({'op':'write-ec', 'register':0, 'bank':4, 'value':0 if pc == 0x3b82b0 else 2})

    for address in (source['WRITE_BYTE'], source['READ_WORD']):
        machine.hook(address, bus)
    for address in (0x3b82b0, 0x3b8300):
        machine.hook(address, gate)
    for address in (0x3b84d0, 0x3b8570):
        machine.cpu.reg_write(x86.UC_X86_REG_RDI, obj)
        machine.run(address)
        levels.append(machine.cpu.reg_read(x86.UC_X86_REG_EAX))
    must([events[i]['value'] for i in (1,5)] == [0,1] and all(events[i]['address'] == 0xbc for i in (1,2,5,6)),
         'the original selected unexpected vrm1528 pages/addresses')
    return events, levels


def w790(elf, native):
    action = 'faon-ehv-loadline-refresh'
    cases = []
    for pair, expected in [([0xc880, 0xc880], [6,6]), ([0xc99a, 0xc83c], [1,8]),
                           ([0xc83c, 0xc99a], [8,1]), ([0xffff, 0], [1,8])]:
        events, levels = w790_reader(elf, dict(enumerate(pair)))
        must(levels == expected, ('W790 original words', pair, levels))
        if native:
            capture = workstation_capture('w790', action, {'transactions':events})
            fields, _ = native.board(capture, 'w790_mb')
            must([(f[0],f[1],int(f[3])) for f in fields] ==
                 [('label_44','FAON LL',levels[0]), ('label_45','EHV LL',levels[1])], fields)
        cases.append({'raw_by_page':pair, 'original_levels':levels, 'selected_pages':[events[i]['value'] for i in (1,5)]})
    if native:
        events, _ = w790_reader(elf, {0:0xc99a, 1:0xc83c})
        for first, second, attribute, value in [(1,2,'address',0xbe), (5,6,'address',0xa8),
                                                (5,5,'value',0), (2,2,'command',0x29)]:
            wrong = copy.deepcopy(events)
            for index in {first, second}:
                wrong[index][attribute] = value
            native.board(workstation_capture('w790', action, {'transactions':wrong}))
        native.board(workstation_capture('w790', 'loadline-refresh', {'transactions':events}))
        native.board(workstation_capture('w890', 'vrm-ehv-refresh', {'transactions':events}))
    source = run_path(str(TOOLS / 'replay-w790-bc-panel.py'))
    image = source['Image'](elf, ORIGINAL)
    qt = run_path(str(TOOLS / 'replay-tr5-qt-loadline-input.py'))['OriginalQt'](elf)
    applied = []
    for faon, ehv, retain in [('', '8',True), ('','8',False),('4','7',True),('2','',False)]:
        capture = fixture('board-w790-faon-ehv-loadline-apply.json')
        inputs = capture['inputs']
        inputs['edits'] = dict(lineEdit_20=faon,lineEdit_21=ehv)
        device = inputs['device']
        device.update(page_words=[0xc880,0xc99a], accepts_ehv_word=retain, accepts_faon_block=retain, accepts_faon_word=retain)
        original = source['Panel'](image,qt,device['page_words'],bytes(device['f2']),persist=retain)
        original.edits = {0x188:faon,0x190:ehv}
        original.invoke(2)
        notice = original.events.index(('information','Write','Applied!'))
        before = original.events[:notice]
        transfers, selected = [], []
        for entry in before:
            if entry[0] == 'select':
                selected.append(entry[1])
            if entry[0] == 'write_word':
                transfers.append({'select':selected,'page':entry[1],'word':entry[2]})
                selected = []
        levels = source['reported_levels'](original)
        must(all(event['page'] == 0 for event in transfers), transfers)
        if native:
            fields, _ = native.board(capture,'w790_mb')
            measured = [f for f in fields if f[1] in ('FAON LL write','EHV LL write')]
            expected = ['select['+','.join(map(str,t['select']))+f'] 0xbc/page0[0x28]=0x{t["word"]:04x}' for t in transfers]
            must([f[2] for f in measured] == expected, (transfers,measured))
            must(all(f[3] == ('Accepted by simulation' if retain else 'Rejected by simulation') for f in measured),
                 measured)
            must(fields[-3][:4] == ['pushButton_2','Write','','Applied!'] and
                 [int(f[3]) for f in fields[-2:]] == levels, (fields,levels))
            if faon:
                actual = next(f for f in fields if f[1] == 'FAON LL F2 block write')
                requested = next(e[-1] for e in before if e[0] == 'write_f2')
                must(requested in actual[2].replace(' ',''), (requested,actual))
            if ehv and not faon and retain:
                native.board(workstation_capture('w890','vrm-ehv-refresh',inputs))
                wrong = copy.deepcopy(capture)
                wrong['inputs']['device']['address'] = 0xa8
                native.board(wrong)
        applied.append({'inputs':[faon,ehv],'writes_persist':retain,'requests':transfers,'displayed_levels':levels})
    return {'handlers':['vrm1528::rd_ll 0x3b84d0', 'vrm1528::rd_ll2 0x3b8570', 'w790_mb Apply2 0xa2da80'],
            'address':0xbc, 'command':0x28,
            'scope':'Original vrm1528 constructor and read/write handlers with simulated EC, SMBus and Qt.',
            'refresh_cases':cases,'apply_cases':applied}


def w890(elf, native):
    source = run_path(str(TOOLS / 'replay-w890-78e.py'))['Replays'](elf)
    base = [11.9, 22.7, 1.25, 2.9, 52.75]
    out = []
    for vector in (base, base + [186], base + [15], base[:4]):
        machine, outcome = source.refresh(values=vector)
        fields = list(machine.ehv_fields.items())
        if native:
            capture = workstation_capture('w890', 'vrm-ehv-refresh', {'selector':0x78e, 'gamer_values':vector})
            actual, _ = native.board(capture, 'w890_vrm_module' if fields else None)
            if fields:
                must([(f[1], f[2] if isinstance(v,int) else f[3]) for f, (_,v) in zip(actual,fields)] ==
                     [('EHV_1.8v_In / ' + label,str(v)) for label,v in fields] and len(actual)==len(fields), (fields, actual))
                for wrong in (0x78c, 0x78d):
                    native.board(dict(capture, inputs={'selector':wrong, 'gamer_values':vector}))
        out.append({'length':len(vector), 'sixth_input':vector[5] if len(vector) > 5 else None,
                    'outcome':outcome, 'fields':dict(fields)})
    must(out[0]['fields'] == out[1]['fields'] == out[2]['fields'] and not out[-1]['fields'],
         'the fifth and sixth input are not interchangeable')
    ec = fixture('board-w890-ehv-ec-refresh.json')
    t = ec['inputs']['ec_trace']['transactions']
    bus = {'page_exponents':[-8,-1], 'words':{t[i]['command']:t[i]['value'] for i in (2,3)},
           'blocks':{bytes(t[i]['bytes']).hex():bytes(t[i+1]['bytes']).hex() for i in (4,6,8,10)}}
    run, _ = source.refresh(bus=bus)
    must(run.transfers[-2] == ['write-block',0xa8,0xcd,4,'00000000'], run.transfers)
    if native:
        f, _ = native.board(ec, 'w890_vrm_module')
        must([field[2] if isinstance(value,int) else field[3] for field,value in zip(f,run.ehv_fields.values())]
             == [str(value) for value in run.ehv_fields.values()], 'source EC readback differs')
        for edit in ('no-clear','incorrect-clear','wrong-address','wrong-page'):
            wrong = copy.deepcopy(ec)
            tx = wrong['inputs']['ec_trace']['transactions']
            if edit == 'no-clear': del tx[-2]
            elif edit == 'incorrect-clear': tx[-2]['bytes'][1] = 5
            elif edit == 'wrong-address': tx[-2]['address'] = 0xa4
            else: tx[1]['value'] = 1
            native.board(wrong)
        native.board(dict(ec, action='vrm-dual-refresh'))
        native.board(workstation_capture('w790','faon-ehv-loadline-refresh',ec['inputs']))
    return {'target':'0x78e', 'panel_member':'0x40', 'VRM_address':'0xa8',
            'vector_cases':out, 'original_EC':run.transfers}


def tr5(elf, native):
    full = run_path(str(TOOLS / 'replay-trx50-full-refresh.py'))
    fields = run_path(str(TOOLS / 'replay-tr5-first-apply-fields.py'))
    path = FIXTURES / 'board-trx50-first-apply-full-refresh.json'
    original, constants = full['make_fixture'](elf)
    cfg = full['capture_config'](path)
    cfg['fields'][0x130] = '46125'
    first = fields['run_case']({'lineEdit_17':'46125'}, checked=True, elf=elf)
    tmc = [event for event in first['writes'] if event[0] == 'EC' and event[2] == 3]
    must(tmc == [['EC',0x6e,3,0x1c], ['EC',0x6f,3,0xd4]], tmc)
    output = []
    stalls = [(None,None,17), ('FD1:e7',{'clock':'fd1','reg':0xe7},0),
              ('FD0:e0',{'clock':'fd0','reg':0xe0},1), ('S2:08',{'selector':2,'reg':8},2),
              ('SMB:22:01',{'address':0x22,'reg':1},2), ('SMB:b0:28',{'address':0xb0,'reg':0x28},2),
              ('Enable',None,16)]
    for pending, wait, expected_count in stalls:
        row = full['run_case'](original, constants, dict(cfg, stalled=pending))
        must(row['wait'] == pending, row['wait'])
        must(len(row['updates']) == expected_count, row['updates'])
        must(not any(e[0] == 'ec_read' and e[1] == 3 and e[-1] in (0x6e,0x6f) for e in row['requests']),
             'Original panel refresh sampled the TMC sideband')
        output.append({'wait':pending, 'updated':row['updates'], 'hidden':row['hidden']})
        if not native:
            continue
        rejected_cases = ([],[0x6e],[0x6f],[0x6e,0x6f]) if pending is None else ([],)
        for board, dmi in [('wrx90e','Pro WS WRX90E-SAGE SE'),('trx50','Pro WS TRX50-SAGE WIFI')]:
            for rejected in rejected_cases:
                capture = json.loads(path.read_bytes())
                capture['board'], capture['dmi_product'] = board, dmi
                inputs = capture['inputs']
                inputs.update(ec_tmc=[0xa5,0x5a], reject_tmc_writes=rejected)
                inputs['edits']['lineEdit_17'] = '46125'
                if wait:
                    inputs['full_refresh']['wait'] = wait
                elif pending == 'Enable':
                    inputs['enable_wait'] = {'phase':'refresh','reg':0x5d}
                actual, state = native.board(capture, 'tr5_mb2')
                high, low = 0x6e not in rejected, 0x6f not in rejected
                stored = ((0x1c if high else 0xa5) << 8) | (0xd4 if low else 0x5a)
                must(state == [1,1,int(high),int(low),0xa55a,0x1cd4,stored], (board,pending,rejected,state))
                notice = next(i for i,f in enumerate(actual) if f[0] == 'pushButton' and f[3] == 'Applied!')
                updates = [(f[0],f[3]) for f in actual[notice+1:] if f[3] != 'Waiting for data']
                expected = [(key,str(value).lower() if isinstance(value,bool) else value) for key,value in row['updates']]
                must(updates == expected, (board,pending,updates,expected))
                if len(updates) >= 2:
                    must(actual[notice+2][0] == 'd1_6' and actual[notice+2][4] == '0', actual[notice+2])
                must(sum(f[3] == 'Waiting for data' for f in actual) == int(pending is not None), actual[-1])
            if pending is None:
                # The DMI comparator tests WRX90E first, even when TRX50 occurs earlier in the string.
                mixed = dict(capture, dmi_product='TRX50 / WRX90E')
                native.board(mixed, 'tr5_mb2' if board == 'wrx90e' else None)
                native.board(dict(capture, dmi_product=dmi.lower()))
                native.board(dict(capture, pci_vendor=0x8086))
    return {'handlers':['tr5_mb2::on_pushButton_clicked 0x9ce3e0', 'tr5_mb2::refresh 0x9cd670'],
            'TMC_source_writes':tmc, 'TMC_initial_word':0xa55a,
            'TMC_per_byte_rejection_results':[0x1cd4,0xa5d4,0x1c5a,0xa55a],
            'TMC_panel_instruction':'0x9cdd7f immediate 2400', 'original_refresh_cases':output}


def z790(elf, native):
    source = run_path(str(TOOLS / 'replay-z790-kmod-tppd.py'))
    image = source['Image'](elf)
    cases = []
    word = 0xdeadbeef00b00000
    for completion, returned, status in [([0,2,0x100000001],word,'ok'), ([2,1],word,'error'),
                                        ([0x100000001,1],0,'ok'), ([1],None,'ok'),
                                        ([1,2],word,None), ([],None,None)]:
        want = source['replay_kmod'](image, completion, returned)
        record = {'completion_reads':[f'0x{v:016x}' for v in completion]}
        if returned is not None:
            record['returned_word'] = f'0x{returned:016x}'
        if status:
            record['request_status'] = status
        if native:
            capture = fixture('z790-kmod-tppd-simulated.json')
            capture['tppd_mmio']['kmod_result'] = record
            error, *lines = native.call('z790', capture=capture)
            must(int(error) == 0, (record,lines))
            output = json.loads(''.join(lines))['fields']
            bank, mailbox = output[3], output[2]
            observed = int(bank['accessor_return'],16) if bank['accessor_return'] is not None else None
            last = completion[want['samples_consumed']-1] if want['samples_consumed'] else None
            must((bank['display'],bank['completion_reached'],observed,bank['last_completion']) ==
                 (want['display'],want['completion_reached'],want['observed_low_dword'],
                  f'0x{last:016x}' if last is not None else None), (record,want,bank))
            must(bank['confirmed'] == (want['display'] is not None and status != 'error') and mailbox['display']==7,
                 (bank,mailbox))
        cases.append(dict(capture=record, original_observation=want))
    other = source['replay_non_kmod'](image, False)
    must(other['display'] == 0, other)
    if native:
        capture = fixture('z790-kmod-tppd-simulated.json')
        capture['tppd_mmio'] = {'offset':'0x0000e000','mapping_failed':True}
        error, *lines = native.call('z790', capture=capture)
        must(int(error) == 0 and json.loads(''.join(lines))['fields'][3]['display'] == other['display'], lines)
        for patch in ({'offset':'0x0000e800'}, {'raw':'0x00000000'}):
            conflict = fixture('z790-kmod-tppd-simulated.json')
            conflict['tppd_mmio'].update(patch)
            error, *_ = native.call('z790', capture=conflict)
            must(int(error) != 0, conflict)
    return {'window':'intel_memtime::timings_adl', 'completion_predicate':'0x36e150',
            'cases':cases, 'non_kmod_null_mapping':other}


def independent_grid(elf, native):
    # The original panel and grid have distinct read functions. Exercise the grid against a
    # newly selected bank and a stale selection with deliberately different return bytes.
    original = run_path(str(TOOLS / 'replay-wrx90-tmc.py'))
    grid = original['Grid'](elf, original['native_hex_cells'](elf))
    bus = {(3,0x6e):0xa5, (3,0x6f):0xd4, (2,0x6e):0x21, (2,0x6f):0x43}
    checks = []
    for cached, active, expected in [(0,2,[0xa5,0xd4]), (3,2,[0x21,0x43]), (3,3,[0xa5,0xd4])]:
        observed = grid.scan(bus, '3', cached, active)
        pair = observed['row6_cols_d_to_f'][1:]
        must(observed['published'] and pair == expected, observed)
        capture = fixture('board-wrx90e-tmc-state.json')
        # User-facing capture accepts an independently observed pair. It does not guess
        # a second window's active bank from the panel's original edit or label.
        capture['inputs']['tmc_grid_bytes'] = pair
        for board, dmi in [('wrx90e','WRX90E'), ('trx50','TRX50')]:
            capture['board'], capture['dmi_product'] = board, dmi
            error, seen, high, low = native.call('grid', capture=capture)[0].split('\t')
            must(error == '0' and seen == '1' and [high,low] == observed['grid_tmc_cells'] and
                 [int(high,16),int(low,16)] == expected, (capture,high,low))
            fields, state = native.board(capture, 'tr5_mb2')
            must(state[-1] == 0xa5d4 and next(f[3] for f in fields if f[0]=='label_35') == '2400',
                 (fields,state))
        checks.append({'cached_bank':cached,'active_bank':active,'bank_select_writes':observed['bank_select_writes'],
                       'observed_registers_6e_6f':pair})
    return {'handler':'RW_ECRAM::refreshit 0x698c20', 'cases':checks}


def x870e(args, native, work):
    # Rebuild all binary inputs from their pinned original PEI, SMU and MP5 sources in this run.
    report_path = work / 'original-granite.json'
    firmware = ['producer','consumer','allocator','smu','smu_study','mp5','mp5_study']
    cmd = [sys.executable, '-B', str(TOOLS / 'firmware-granite-hob-pm-r3-consumer.py')]
    for key in firmware:
        cmd.extend(['--' + key.replace('_','-'), str(getattr(args, key))])
    cmd += ['--output', str(report_path), '--examples', str(work)]
    subprocess.run(cmd, check=True)
    source = json.loads(report_path.read_bytes())
    must(not source['same_boot_verified'] and not source['physical_binding'], 'synthetic input provenance')
    cases = {c['name']:c for c in source['cases']}
    native_rows = []

    def project(hob, pm, version, row, valid=True):
        header, *cells = native.call('x870e', hob, pm, hex(version), row)
        hob_error, error, count = map(int, header.split())
        cells = [list(map(int,line.split())) for line in cells]
        if valid:
            must(hob_error == 0 and error == 0 and cells, (hob,version,row,header))
        else:
            must(error != 0 and not cells, (hob,pm,row,header,cells))
        return count, cells

    for name, short in [('single-target1','target1'), ('sparse-dual','dual')]:
        case = cases[name]
        hob, pm = (FIXTURES / f'granite-hob-pm-{short}.{ext}' for ext in ('hob','pm'))
        for suffix, path in [('hob',hob),('pm',pm)]:
            data = path.read_bytes()
            must((work / f'{name}.{suffix}').read_bytes() == data and
                 hashlib.sha256(data).hexdigest() == case[suffix+'_sha256'], (case['name'],path))
        version = int(case['pm_version'],16)
        # Row 2 is the row populated by the original MP5 accumulation path for these fixtures.
        expected = [[c['target'],c['local_core'],8*c['pm_ccd_slot']+c['local_core'],
                     c['row2_offset'],int(c['row2_word'],16),c['state']] for c in case['cells']]
        count, cells = project(hob,pm,version,2)
        must(cells == expected and count == case['consumer']['non_fuse_excluded_count'], (case['name'],cells))
        native_rows.append({'case':name,'hob_sha256':case['hob_sha256'],'pm_sha256':case['pm_sha256'],
                            'consumer_nonzero_states':count,'row2_core7':[c for c in cells if c[1]==7]})
        for row in (0,17):
            changed = bytearray(pm.read_bytes())
            width = len(cells)//8
            sentinels = [0x7fc01234,0x80000000]  # retain NaN payload and negative zero as exact raw words
            for c in cells:
                if c[1] == 7:
                    struct.pack_into('<I', changed, 0x4b4+4*(row*8*width+c[2]), sentinels[c[0]])
            injected = work / f'{name}-row{row}.capture'
            injected.write_bytes(changed)
            _, observed = project(hob,injected,version,row)
            want = []
            for target,local,slot,_,_,state in cells:
                offset = 0x4b4 + 4*(row*8*width+slot)
                want.append([target,local,slot,offset,struct.unpack_from('<I',changed,offset)[0],state])
            must(observed == want, (name,row,observed,want))
        project(hob,pm,version,18,False)
        project(hob,pm,0x620205 if version == 0x620105 else 0x620105,2,False)
        short_pm = work / (name+'-truncated.pm')
        short_pm.write_bytes(pm.read_bytes()[:-1])
        project(hob,short_pm,version,2,False)
    # One upper mask bit alters the original SMU's compact command ordering. Equal raw
    # HOB and PM captures cannot recover that distinction.
    for suffix in ('hob','pm'):
        must((work / ('sparse-dual.'+suffix)).read_bytes() == (work / ('first-has-upper-only.'+suffix)).read_bytes(),
             'mask alias')
    aliases = [cases[key]['cells'][-1]['first_thread_command'] for key in ('sparse-dual','first-has-upper-only')]
    must(len(aliases[0]) and aliases[0] != aliases[1], aliases)
    permutation = []
    for variant in source['selector_cases']:
        original = variant['name']
        hob, pm = (work / (original + ext) for ext in ('.hob','.pm'))
        _, observed = project(hob,pm,0x620105,2)
        must(hob.read_bytes() == (work/'single-target1.hob').read_bytes(), original)
        ends = [[c[1],c[3],c[4]] for c in observed if c[1] in (0,7)]
        expected = [[c['local_core'],c['row2_offset'],int(c['row2_word'],16)] for c in variant['cells']
                    if c['local_core'] in (0,7)]
        must(ends == expected, (ends,expected))
        permutation.append({'source':original, 'native_local_core_offset_raw':ends})
    first,second = [v['native_local_core_offset_raw'] for v in permutation]
    must(first[0][2] != first[1][2] and [first[0][2],first[1][2]] == [second[1][2],second[0][2]] and
         source['changed_words_after_selector_swap'] == [0x4f4,0x510], permutation)
    lookups = []
    for name in ('first_sparse','first_dual','no_matching_guid','empty'):
        item = source['ordered_lists'][name]
        file = work / (name + '.hobs')
        error, offset, mask, valid = map(int,native.call('hob-list', file)[0].split())
        if item['selected'] is None:
            must(error != 0 and not valid, (name,error,offset,mask))
        else:
            expected_mask = 2 if name == 'first_sparse' else 3
            must(error == 0 and valid == 1 and offset == item['selected'] and mask == expected_mask,
                 (name,error,offset,mask))
        lookups.append({'case':name,'first_match_offset':item['selected'],'native_present_mask':mask})
    data = bytearray((work / 'first_sparse.hobs').read_bytes())
    must(bytes(data) == (FIXTURES / 'granite-hob-pm-target1.hoblist').read_bytes(), 'curated list changed')
    selected = source['ordered_lists']['first_sparse']['selected']
    data[selected+24+0x74+4*8:selected+24+0x74+4*8+4] = (42).to_bytes(4,'little')
    corrupted = work/'corrupted-first.hobs'
    corrupted.write_bytes(data)
    error, _, _, valid = map(int,native.call('hob-list', corrupted)[0].split())
    must(error != 0 and not valid, 'invalid first match incorrectly fell through to a later valid record')
    if args.rea_captures:
        args.rea_captures.mkdir(exist_ok=True, parents=True)
        for name in ('sparse-dual','first-has-upper-only','single-target1'):
            with ZipFile(args.rea_captures/(name+'.zip'), 'w') as archive:
                for suffix in ('hob','pm'):
                    entry = ZipInfo('capture.'+suffix,(1980,1,1,0,0,0))
                    entry.create_system = 0
                    archive.writestr(entry,(work/(name+'.'+suffix)).read_bytes())
    return {'board':source['board'], 'BIOS':source['bios'], 'SMU':source['smu'], 'source_SHA256':source['sources'],
            'SMU_SHA256':source['smu_sha256'], 'MP5_SHA256':source['mp5_sha256'], 'row2':native_rows,
            'command_indices_for_identical_dual_inputs':aliases, 'independent_sensor_selector_inputs':permutation,
            'first_match_cases':lookups,
            'custom_raw_word_cases':{'rows':[0,17], 'target0_local7':'0x7fc01234', 'target1_local7':'0x80000000'},
            'same_boot_verified':False,'physical_core_binding':False}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--elf', required=True, type=Path)
    parser.add_argument('--probe', required=True, type=Path)
    parser.add_argument('--scratch', required=True, type=Path)
    parser.add_argument('--rea-captures',type=Path,help='Write three deterministic ZIP inventories for REA compare_artifacts.')
    inputs = ROOT/'build/firmware-input'
    studies = ROOT/'build/firmware-evidence'
    for key in ('producer','consumer','allocator'):
        parser.add_argument('--'+key, type=Path, default=inputs/f'uefi-granite-core-status-{key}.bin')
    for key in ('smu','mp5'):
        parser.add_argument('--'+key, type=Path, default=inputs/f'{key}-62-54-body.bin')
        parser.add_argument('--'+key+'-study', type=Path, default=studies/key/'smu-study.json')
    parser.add_argument('--output',type=Path)
    parser.add_argument('--check',type=Path)
    args = parser.parse_args()
    must(__debug__ and hashlib.sha256(args.elf.read_bytes()).hexdigest() == ORIGINAL, 'unexpected executable or Python -O')
    args.scratch.mkdir(exist_ok=True,parents=True)
    native = Probe(args.probe)
    with tempfile.TemporaryDirectory(dir=args.scratch, prefix='boundaries-') as temporary:
        report = {'schema':1,'original_ELF_SHA256':ORIGINAL, 'hardware_accessed':False,
                  'w790':w790(args.elf,native),'w890':w890(args.elf,native),'wrx90e_trx50':tr5(args.elf,native),
                  'tr5_external_EC_grid':independent_grid(args.elf,native),'z790':z790(args.elf,native),
                  'x870e':x870e(args,native,Path(temporary)), 'native_calls':native.counts,
                  'reproduce':{
                    'probe':'Build analysis/tools/r3-boundary-probe.cpp against gui/core/octool_core using C++11.',
                    'command':'python analysis/tools/replay-r3-boundary.py --elf OCTOOL_ELF --probe NATIVE_PROBE --scratch .tmp-codex/r3-check --check docs/validation/r3-boundary-crosscheck.json',
                    'external_inputs':'Outside the project build directory, pass --producer --consumer --allocator --smu --smu-study --mp5 --mp5-study using the original BIOS 2503 extractions and disassemblies.'}}
    if args.check:
        must(json.loads(args.check.read_bytes()) == report, 'report differs from '+str(args.check))
    if args.output:
        args.output.write_text(json.dumps(report,indent=2)+'\n',encoding='utf-8',newline='\n')
    print(f'{sum(native.counts.values())} native comparisons: {native.counts}')


if __name__ == '__main__':
    main()

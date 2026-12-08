#!/usr/bin/env python3
"""Verify Z790 public offline reports against fixed public observations and finite state cases.

Run with the Linux octool-cli using --cli, --scratch and --report. To batch command parsing
and file reads, link r7-z790-state-probe.cpp with the same octool_commands, octool_linux
and octool_core libraries, then supply the executable using --probe as well.
Use --build-dir with the ordinary source checkout to build both measured Linux programs.
"""

import argparse
import copy
import errno
import hashlib
import json
import subprocess
from collections import Counter
from dataclasses import dataclass, replace
from pathlib import Path
from typing import Optional


BOARD = 'board-panel-decode'
MEMORY = 'intel-memory-decode'
CHANNELS = {1: 'MC0 CH0', 2: 'MC1 CH0', 3: 'MC0 CH1', 4: 'MC1 CH1'}
BASE = Path(__file__).resolve().parents[2]


def encoded(value):
    return json.dumps(value, separators=(',', ':'), ensure_ascii=True).encode('ascii')


def board(action, **inputs):
    return dict(schema=1, board='z790', pci_vendor=0x8086, action=action, inputs=inputs)


def field(control, raw, display=None, *, visible=True, label=None):
    item = dict(control=control, raw=str(raw), display=str(raw if display is None else display), visible=visible)
    if label is not None:
        item['label'] = label
    return item


@dataclass
class Case:
    group: str
    name: str
    content: Optional[bytes]
    expected: dict
    command: str = BOARD
    error: int = 0
    edit: str = ''
    source_match: bool = False
    cli_sample: bool = False


def report_case(group, name, content, panel, fields, **options):
    expected = dict(panel=panel, action=content['action'], fields=fields)
    return Case(group, name, encoded(content), expected, **options)


def denied(group, name, content, *, edit='', command=BOARD, error=-errno.EINVAL, cli_sample=False):
    return Case(group, name, content, {}, command=command, error=error, edit=edit, cli_sample=cli_sample)


class Sources:
    def __init__(self, root):
        self.root = root
        self.digests = {}

    def read(self, relative):
        data = (self.root / relative).read_bytes()
        self.digests[relative] = hashlib.sha256(data).hexdigest()
        return json.loads(data)

    def fixture(self, stem):
        return self.read('analysis/fixtures/' + stem + '.json')

    def reference(self, role):
        return self.read('docs/validation/r7-z790-' + role + '-rea.json')


def timing_cases(source, evidence):
    capture = source.fixture('r7-z790-a-self-refresh')
    rows = capture['mmio_reads']
    ordinary = next(s for s in evidence['timing_cases'] if s['case'] == 'independent words at every row'
                    and s['mode'] == 'mapped' and s['bank'] == 0)
    layout = evidence['timing_fields']
    assert [r['raw'] for r in rows[11:]] == ordinary['tail_dwords'] and len(rows) == 26
    values = ordinary['tail_values']
    for size in range(len(rows) + 1):
        for published in ([False, True] if size == len(rows) else [False]):
            doc = dict(capture, mmio_reads=rows[:size], set_text_observed=published)
            expected = dict(format=capture['format'], set_text_observed=published, row_count=len(rows), rows={})
            for i, (item, value) in enumerate(zip(layout, values), 11):
                expected['rows'][i] = dict(name=item['name'], buffered=value if i < size else None,
                                           display=value if published else None,
                                           original_line=item['name'].ljust(50) + str(value) + '\n' if published else None)
            yield Case('b7-timing', f'{size}-calls-published-{int(published)}', encoded(doc), expected, MEMORY,
                       source_match=published, cli_sample=published or size == 0)
    short = dict(capture, mmio_reads=rows[:-1], set_text_observed=True)
    yield denied('b7-timing', 'premature-publication', encoded(short), command=MEMORY)


def report_events(trace):
    return [{key: read[key] for key in ('command', 'ordinal', 'target', 'ready_low')} for read in trace]


def core_report_cases(evidence):
    for kind, records in [('ratio', evidence['detail_reports']), ('frequency', evidence['frequency_tables'])]:
        for index, rec in enumerate(records):
            action = 'core-' + kind + '-report'
            inputs = {key: rec[key] for key in ('type_codes', 'group_by_ordinal', 'target_by_ordinal')}
            inputs.update(pci_device=0xa700, hedt_bdf=-1)
            fixed = [field(f'topology_{i}', hex(code), f'{"P" if code == 64 else "E"} / group {group} / target {target}')
                     for i, (code, group, target) in enumerate(zip(*[inputs[k] for k in
                         ('type_codes', 'group_by_ordinal', 'target_by_ordinal')]))]
            if kind == 'ratio':
                inputs['ccp_support'] = rec['ccp_support']
                reads = report_events(rec['ratio_events'] + rec['granular_events'])
                groups = [(f'ratio_{row[1]}', 2, format(row[3], '.6g')) for row in rec['ratio_rows']]
                groups += [(f'granular_{row[1]}', 1, format(row[3], '.6g')) for row in rec['granular_rows']]
            else:
                inputs.update(group_count=rec['group_count'], arl=rec['arl'],
                              first_config_word=rec['first_config_word'], bclk_mhz=rec['bclk'])
                fixed.append(field('group_count', rec['group_count']))
                reads = report_events(rec['original_query_trace'])
                groups = [(f'frequency_{i}', sum(event['ordinal'] == i for event in reads), str(text))
                          for i, text in enumerate(rec['formatted_frequency_fields'])]
            assert len(reads) == sum(width for _, width, _ in groups)
            # A prefix stops at its first missing sample. A present observation with an unknown value
            # keeps its place and permits later, independently observed rows to display.
            variants = [(cut, None) for cut in range(len(reads) + 1)]
            variants.extend((len(reads), missing) for missing in range(len(reads)))
            for cut, missing in variants:
                supplied = [dict(read) for read in reads[:cut]]
                if missing is not None:
                    supplied[missing]['ready_low'] = None
                fields = list(fixed)
                offset = 0
                for control, width, value in groups:
                    samples = [supplied[i]['ready_low'] if i < cut else None for i in range(offset, offset + width)]
                    fields.append(field(control, ' / '.join(s or 'unobserved' for s in samples),
                                        value if all(samples) else 'unobserved'))
                    offset += width
                    if offset > cut:
                        boundary = reads[cut]
                        fields.append(field('boundary', boundary['command'],
                                            f"Capture ended at Core{boundary['ordinal']} {boundary['command']}"))
                        break
                fixed_match = cut == len(reads) and missing is None
                yield report_case('core-' + kind, f'{index}-prefix-{cut}-null-{missing}',
                                  board(action, **inputs, reads=supplied), 'intel_report', fields,
                                  source_match=fixed_match, cli_sample=index == 0 and fixed_match)
            empty = dict(inputs, type_codes=[], group_by_ordinal=[], target_by_ordinal=[], reads=[])
            yield report_case('core-' + kind, f'{index}-empty-topology', board(action, **empty), 'intel_report',
                              [field('group_count', rec['group_count'])] if kind == 'frequency' else [])


def event_samples(events, name):
    return [event[2] for event in events if event[:2] == [name, 'read']]


def ocmb_capture(samples, count, pe):
    polls = samples[:-1] if pe else samples
    out = {'poll': polls[:count]}
    if pe and count == len(samples):
        out['after_ready'] = samples[-1]
    return out


def ocmb_cases(evidence):
    for edition, edition_data in evidence['editions'].items():
        pe = edition == 'pe'
        base = dict(source_build='windows-1506' if pe else 'linux-1506', pci_device=0xa700, hedt_bdf=-1)
        for index, observed in enumerate(edition_data['report_rows']):
            captures = [event_samples(observed['events'], domain) for domain in ('ring', 'atom')]
            lengths = list(map(len, captures))
            for ring_count in range(lengths[0] + 1):
                for atom_count in range(lengths[1] + 1):
                    supplied = [ring_count, atom_count]
                    inputs = dict(base, view='report')
                    for domain, words, count in zip(('ring', 'atom'), captures, supplied):
                        inputs[domain] = ocmb_capture(words, count, pe)
                    fields = []
                    for j, domain in enumerate(('ring', 'atom')):
                        fields.append(field(domain + '_reads_used', supplied[j], visible=False))
                        if supplied[j] < lengths[j]:
                            phase = 'post-ready reply' if pe and supplied[j] == lengths[j] - 1 else 'ready reply'
                            fields.append(field('capture_state', domain + ' ' + phase, 'awaiting_capture'))
                            break
                        label, value = observed['rows'][j]
                        fields.append(field(label.strip(), value, label=label))
                    else:
                        fields.append(field('capture_state', 'report', 'complete'))
                    complete = supplied == lengths
                    yield report_case('ocmb-pair', f'{edition}-{index}-ring-{ring_count}-atom-{atom_count}',
                                      board('ocmb-ring-atom-read', **inputs), 'intel_report', fields, source_match=complete,
                                      cli_sample=complete and index in (0, 3))
        for index, observed in enumerate(edition_data['limit_report']):
            words = event_samples(observed['events_before_limit_read'], 'ring')
            for limits_present in (False, True):
                inputs = dict(base, view='ring-report', ring=ocmb_capture(words, len(words), pe),
                              limit_word=observed['limit_capture'] if limits_present else None)
                fields = [field('ring_reads_used', len(words), visible=False), field('ocmb_ring_candidate', observed['ocmb_candidate'])]
                if limits_present:
                    maximum, minimum = observed['max_then_min']
                    fields.extend([field('ring_limit_max', maximum), field('ring_limit_min', minimum),
                                   field('reported_ring_ratio', observed['combined_report_candidate']),
                                   field('capture_state', 'ring-report', 'complete')])
                else:
                    fields.append(field('capture_state', 'ring limits', 'awaiting_capture'))
                yield report_case('ocmb-limits', f'{edition}-{index}-limits-{int(limits_present)}',
                                  board('ocmb-ring-atom-read', **inputs), 'intel_report', fields, source_match=limits_present)


def channel_cases(source, evidence):
    oracles = {item['target']: item['rows'] for item in evidence['pages']}
    pages = {target: source.fixture('r7-z790-c-adl-times-' + name.lower().replace(' ', '-'))['inputs']['refresh']
             for target, name in CHANNELS.items()}
    assert set(oracles) == set(pages) and all(len(rows) == 44 for rows in oracles.values())
    for target, page in pages.items():
        for previous in (None, *pages):
            for count in range(len(page['rows']) + 1):
                complete = count == len(page['rows'])
                display = target if complete else previous
                state = 'published' if complete else 'retained' if previous else 'pending'
                inputs = dict(source_build='linux-1506', refresh=dict(target=target, rows=page['rows'][:count]))
                if previous:
                    inputs['previous'] = pages[previous]
                fields = [field('requested_target', target, CHANNELS[target]), field('capture_state', count, state)]
                if display:
                    fields.append(field('displayed_target', display, CHANNELS[display]))
                    for i, (read, original) in enumerate(zip(pages[display]['rows'], oracles[display])):
                        fields.append(field(f'report_row_{i}', read['ready_low'], original['value'], label=original['label']))
                yield report_case('adl-channel', f'{target}-previous-{previous}-prefix-{count}',
                                  board('adl-times-channel-report', **inputs), 'ADL Times', fields,
                                  source_match=complete and previous is None, cli_sample=complete and previous is None)
        # Windows has no independently verified per-channel row table. The public Linux page also has no editor.
        full = board('adl-times-channel-report', source_build='linux-1506', refresh=page)
        yield denied('adl-read-only', f'{target}-edit', encoded(full), edit='TCL=32', cli_sample=target == 1)
        full['inputs']['source_build'] = 'windows-1506'
        yield denied('adl-read-only', f'{target}-windows-edition', encoded(full))
        # Keep the channel selector identical while replacing every successful reply with the words
        # from another public page. This distinguishes old/new content even when the title matches.
        donor = target % len(pages) + 1
        alternate = dict(target=target, rows=[dict(label=old['label'], ready_low=new['ready_low'])
                                              for old, new in zip(page['rows'], pages[donor]['rows'])])
        for count in (0, 1, 43, 44):
            inputs = dict(source_build='linux-1506', previous=page,
                          refresh=dict(target=target, rows=alternate['rows'][:count]))
            complete = count == len(page['rows'])
            view = alternate if complete else page
            values = oracles[donor] if complete else oracles[target]
            fields = [field('requested_target', target, CHANNELS[target]),
                      field('capture_state', count, 'published' if complete else 'retained'),
                      field('displayed_target', target, CHANNELS[target])]
            fields.extend(field(f'report_row_{i}', read['ready_low'], value['value'], label=original['label'])
                          for i, (read, value, original) in enumerate(zip(view['rows'], values, oracles[target])))
            yield report_case('adl-same-channel', f'{target}-new-content-{count}',
                              board('adl-times-channel-report', **inputs), 'ADL Times', fields)


def scan_points(record):
    points = []
    for row in record['points']:
        _, _, ready, after, reads, _, _ = row
        point = dict(busy=reads - 1 - int(after is not None), ready=ready)
        if after is not None:
            point['after_ready'] = after
        points.append(point)
    return points


def vf_row(domain, index, point, text, visible=True):
    return field(f'{domain}.listWidget.{index}', point.get('after_ready', point['ready']), text, visible=visible)


def vf_cases(evidence):
    for edition, data in evidence['editions'].items():
        pe = edition == 'pe'
        base = dict(cpu='intel-06_b7', pci_device=0xa700, source_build='windows-1506' if pe else 'linux-1506')
        scans = {(s['stage'], s['domain'], s['origin']): s for s in data['enumerations']}
        publications = {(p['stage'], p['domain']): p for p in data['publications']}
        for domain in ('core', 'ring'):
            scan = scans['refresh', domain, 'list']
            samples = scan_points(scan)
            text = publications['refresh', domain]['rows']
            total = len(samples)
            assert total == len(text) == 15
            post_ready = 'after_ready' in samples[0]
            for previous in (total, 0, 1):
                # The same process receives a populated list, fifteen genuine zero-valued replies,
                # an empty observation and each ordinary completion boundary.
                variants = [('full', total), ('zero', total), ('short', 0)]
                variants += [('short', i) for i in range(1, total)]
                for size in (0, total - 1):
                    variants.extend([('denied', size), ('timeout', size)])
                    if post_ready:
                        variants.extend([('post-denied', size), ('post-timeout', size)])
                for mode, size in variants:
                    points = copy.deepcopy(samples[:size])
                    count = sum(row[4] for row in scan['points'][:size])
                    rows = text
                    if mode == 'zero':
                        for point in points:
                            point['ready'] = '0x00000000'
                            if post_ready:
                                point['after_ready'] = '0x00000000'
                        rows = [f'VF Point {i} : 0MHz : 0mv' for i in range(1, total + 1)]
                    complete = size == total
                    fields = [field(domain + '.show_me.1', previous, visible=False)]
                    if previous:
                        fields.extend([field(domain + '.cleared_rows', previous, visible=False),
                                       field(domain + '.show_me.2', 0, visible=False)])
                    if mode.endswith(('denied', 'timeout')):
                        fault = dict(busy=2, fault=mode.split('-')[-1])
                        count += 2
                        if mode.startswith('post-'):
                            fault['ready'] = samples[size]['ready']
                            count += 1
                        points.append(fault)
                    fields.append(field(domain + '.list.reads', count, visible=False))
                    if complete:
                        fields.append(field(domain + '.list.rows', total, visible=False))
                        fields.extend(vf_row(domain, i, p, t, bool(previous)) for i, (p, t) in enumerate(zip(points, rows), 1))
                        if previous:
                            fields.append(field(domain + '.selected_row', 0))
                        else:
                            fields.extend([field(domain + '.published_selection', 0, visible=False),
                                           field(domain + '.show_me.2', total, visible=False),
                                           field(domain + '.cleared_rows', total, visible=False),
                                           field(domain + '.selected_row', -1, 'No selection')])
                        fields.append(field('capture_state', 'Refresh', 'complete'))
                    else:
                        phase = 'post-ready reply' if mode.startswith('post-') else 'ready reply'
                        state = 'awaiting_capture' if mode == 'short' else mode.split('-')[-1]
                        fields.append(field('capture_state', f'{domain}.list point {size + 1} {phase}', state))
                    doc = board('vf-points-refresh', **base, domain=domain, previous_rows=previous, list={'points': points})
                    yield report_case('vf-refresh', f'{edition}-{domain}-prior-{previous}-{mode}-{size}', doc,
                                      'vfpoints_ring' if domain == 'ring' else 'vfpoints', fields,
                                      source_match=mode == 'full' and previous == total,
                                      cli_sample=previous == total and mode in ('full', 'zero') and domain == 'core')
        for gate in data['typed_menu_gate_runs']:
            counts = gate['typed_vector_row_counts']
            inputs = dict(base)
            fields = []
            for i, domain in enumerate(('core', 'ring')):
                capture = {'menu': {'returned_rows': counts[i]}}
                inputs[domain] = capture
                if domain in gate['shown_windows']:
                    if pe and domain == 'core':
                        capture['constructor'] = {'points': scan_points(scans['menu', domain, 'constructor'])}
                    points = scan_points(scans['menu', domain, 'list'])
                    capture['list'] = {'points': points}
                    table = publications['menu', domain]
                    fields.extend(vf_row(domain, n, p, t) for n, (p, t) in enumerate(zip(points, table['rows']), 1))
                    fields.append(field(domain + '.selected_row', table['selected_row']))
                    fields.append(field(domain + '.window', 'vfpoints_ring' if domain == 'ring' else 'vfpoints',
                                        domain.title() + ' Domain', visible=False))
            fields.append(field('capture_state', 'VF Points', 'complete'))
            case = report_case('vf-menu', f'{edition}-gates-{counts[0]}-{counts[1]}', board('vf-points-list', **inputs),
                               'VF Points', fields, source_match=True, cli_sample=counts == [0, 0])
            case.expected['visible_list_events'] = True
            yield case


def legacy_cases(source):
    memory = source.fixture('r6-z790-refresh-rows')
    yield Case('legacy-r6', 'timing-import', encoded(memory),
               dict(format='octool-intel-adl-refresh-rows-v1', set_text_observed=True, row_count=13,
                    rows={10: dict(name='tREFIx9', buffered=57, display=57)}), MEMORY, cli_sample=True)
    ratio = source.fixture('r6-z790-ocmb-report')
    # 42 sampled ratio units minus 25 MHz / 100, using the pre-R7 capture schema.
    case = report_case('legacy-r6', 'ratio-import', ratio, 'intel_report', [field('ratio', '42', '41.75')], cli_sample=True)
    case.expected['only_controls'] = ['ratio']
    yield case


def import_cases(cases):
    samples = [('timing', 'b7-timing', '26-calls-published-1'), ('channel', 'adl-channel', '1-previous-None-prefix-44'),
               ('ocmb', 'ocmb-pair', 'elf-0-ring-1-atom-1'), ('vf', 'vf-refresh', 'elf-core-prior-15-zero-15')]
    for label, group, name in samples:
        base = next(c for c in cases if (c.group, c.name) == (group, name))
        for size in (65535, 65536, 65537):
            content = base.content.ljust(size, b' ')
            if size > 65536:
                yield denied('file-import', f'{label}-{size}', content, command=base.command, error=-errno.EFBIG, cli_sample=True)
            else:
                yield replace(base, group='file-import', name=f'{label}-{size}', content=content, source_match=False, cli_sample=True)
        yield replace(base, group='file-import', name=label + '-bom-at-limit',
                      content=(b'\xef\xbb\xbf' + base.content).ljust(65536, b' '), source_match=False)
        for suffix, value in [('empty', b''), ('missing-closing-brace', base.content[:-1]),
                              ('trailing-data', base.content + b'{}')]:
            yield denied('file-import', label + '-' + suffix, value, command=base.command)
        yield denied('file-import', label + '-missing', None, command=base.command, error=-errno.ENOENT)
        yield replace(base, group='file-import', name=label + '-valid-retry', source_match=False, cli_sample=True)


def cases_and_anchors(source):
    a, b, c, d = [source.reference(role) for role in 'abcd']
    cases = [*timing_cases(source, a), *core_report_cases(a), *ocmb_cases(b), *channel_cases(source, c),
             *vf_cases(d), *legacy_cases(source)]
    cases.extend(list(import_cases(cases)))
    assert len(set((case.group, case.name) for case in cases)) == len(cases)
    references = {
        'original_image_sha256_from_existing_reports': {e: v['source_sha256'] for e, v in d['editions'].items()},
        'core_ratio_and_frequency': {'edition': 'Linux 1506', 'ratio_tables': len(a['detail_reports']),
                                    'frequency_tables': len(a['frequency_tables']),
                                    'b7_self_refresh_tail_rows': len(a['timing_fields'])},
        'ocmb_ring_and_atom': {e: {'paired_reports': len(v['report_rows']), 'ring_limit_reports': len(v['limit_report'])}
                              for e, v in b['editions'].items()},
        'adl_times_public_rows': {str(p['target']): len(p['rows']) for p in c['pages']},
        'vf_points': {e: {'qt_publications': len(v['publications']), 'qt_list_rows': sum(len(p['rows']) for p in v['publications']),
                          'menu_gate_observations': len(v['typed_menu_gate_runs'])} for e, v in d['editions'].items()},
    }
    return cases, references


class Checks:
    def __init__(self, case):
        self.case = f'{case.group}/{case.name}'
        self.count = 0
        self.fields = 0

    def equal(self, label, actual, expected):
        if actual != expected:
            raise ValueError(f'{self.case} {label}: {actual!r} != {expected!r}')
        self.count += 1

    def selection(self, label, actual, expected):
        self.equal(label, {k: actual.get(k) for k in expected}, expected)
        self.equal(label + ' members exist', all(k in actual for k in expected), True)
        self.fields += 1


def verify(case, code, result):
    check = Checks(case)
    data = result['data']
    check.equal('command/operation/status', (result['command'], code, result['ok'], result['error']),
                (case.command, 3 if case.error else 0, not case.error, case.error))
    check.equal('offline/hardware', (data['offline'], data['hardware_accessed']), (True, False))
    expected = case.expected
    if case.error:
        if case.command == BOARD:
            check.equal('rejected fields/editors', (data['fields'], data.get('panel_inputs')), ([], None))
        else:
            check.equal('rejected memory publication', data['memory'], None)
    elif case.command == MEMORY:
        memory = data['memory']
        check.equal('memory schema/publication/row count',
                    (memory['format'], memory['set_text_observed'], len(memory['fields'])),
                    (expected['format'], expected['set_text_observed'], expected['row_count']))
        for ordinal, row in expected['rows'].items():
            check.selection(f'memory row {ordinal}', memory['fields'][ordinal], row)
    else:
        check.equal('board/panel/action/editors', (data['board'], data['panel'], data['action'], data.get('panel_inputs')),
                    ('z790', expected['panel'], expected['action'], None))
        actual = data['fields']
        if expected.get('visible_list_events'):
            actual = [row for row in actual if '.listWidget.' in row['control'] or row['control'].endswith(('.selected_row', '.window'))
                      or row['control'] == 'capture_state']
        if 'only_controls' in expected:
            actual = [row for row in actual if row['control'] in expected['only_controls']]
        check.equal('ordered public field count', len(actual), len(expected['fields']))
        for index, (row, want) in enumerate(zip(actual, expected['fields'])):
            check.selection(f'field {index}', row, want)
    return check


def requests(cases, scratch):
    scratch.mkdir(parents=True, exist_ok=True)
    result = []
    for i, case in enumerate(cases):
        path = (scratch / f'{i:04d}-{case.group}-{case.name}.json').resolve()
        if case.content is None:
            if path.exists():
                raise ValueError(f'Missing-file scenario requires absent {path}')
        else:
            path.write_bytes(case.content)
        args = [case.command, '--file', str(path)]
        if case.edit:
            args.extend(['--panel-edit', case.edit])
        result.append(args)
    return result


def batch(probe, commands):
    lines = ['\t'.join([args[0], args[2], *args[4:]]) for args in commands]
    process = subprocess.run([probe], input='\n'.join(lines) + '\n', text=True, capture_output=True, check=True)
    replies = []
    for line in process.stdout.splitlines():
        code, content = line.split('\t', 1)
        replies.append((int(code), json.loads(content)))
    if len(replies) != len(commands):
        raise ValueError(f'{len(replies)} batch results for {len(commands)} requests')
    return replies


def standalone(cli, args):
    run = subprocess.run([cli, *args], text=True, capture_output=True)
    return run.returncode, json.loads(run.stdout)


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def build_programs(source, build, jobs):
    source, build = source.resolve(), build.resolve()
    subprocess.run(['cmake', '-S', str(source / 'cli'), '-B', str(build), '-DBUILD_TESTING=ON',
                    '-DCMAKE_BUILD_TYPE=Debug', '-DCMAKE_CXX_FLAGS_DEBUG=-O0 -g0', '-DCMAKE_C_FLAGS_DEBUG=-O0 -g0',
                    '-DCMAKE_EXPORT_COMPILE_COMMANDS=ON'], check=True)
    subprocess.run(['cmake', '--build', str(build), '--parallel', str(jobs), '--target', 'octool-cli'], check=True)
    probe = build / 'r7-z790-state-probe'
    subprocess.run(['g++', '-std=c++11', '-O0', '-g0', '-Wall', '-Wextra', '-Werror', '-Wconversion', '-Wsign-conversion',
                    '-I' + str(source / 'cli'), '-I' + str(source / 'gui'), str(BASE / 'analysis/tools/r7-z790-state-probe.cpp'),
                    str(build / 'liboctool_commands.a'), str(build / 'liboctool_linux.a'), str(build / 'core/liboctool_core.a'),
                    '-pthread', '-o', str(probe)], check=True)
    return build / 'octool-cli', probe


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cli', type=Path, help='Product octool-cli. With --probe, rerun designated process examples.')
    parser.add_argument('--probe', type=Path, help='Optional Linux batch probe linked with the same CLI command library.')
    parser.add_argument('--root', type=Path, default=BASE)
    parser.add_argument('--compiled-source-root', type=Path, help='Source checkout used to build the supplied binaries.')
    parser.add_argument('--build-dir', type=Path, help='CMake and batch-probe build directory for a fresh Linux reproduction.')
    parser.add_argument('--build-jobs', type=int, default=2, help='Parallel jobs for the optional CMake build.')
    parser.add_argument('--scratch', type=Path, required=True, help='Directory for generated ordinary capture files.')
    parser.add_argument('--report', type=Path, required=True)
    parser.add_argument('--build-scope', choices=('supplied-build', 'isolated-registration', 'integrated-product'),
                        default='supplied-build')
    args = parser.parse_args()
    if args.build_dir:
        if args.cli or args.probe or args.build_jobs < 1:
            parser.error('--build-dir requires a positive --build-jobs and supplies both --cli and --probe')
        args.compiled_source_root = args.compiled_source_root or args.root
        args.cli, args.probe = build_programs(args.compiled_source_root, args.build_dir, args.build_jobs)
        args.build_scope = 'integrated-product'
    if not (args.cli or args.probe):
        parser.error('Supply --cli, --probe or --build-dir')
    source = Sources(args.root)
    cases, anchors = cases_and_anchors(source)
    commands = requests(cases, args.scratch)
    replies = batch(args.probe.resolve(), commands) if args.probe else None
    results = {}
    process_examples = []
    output_hash = hashlib.sha256()
    for i, (case, command) in enumerate(zip(cases, commands)):
        run = replies[i] if replies else standalone(args.cli.resolve(), command)
        check = verify(case, *run)
        count = results.setdefault(case.group, Counter())
        count.update(scenarios=1, field_records_compared=check.fields, assertions=check.count,
                     fixed_output_comparisons=int(case.source_match), expected_rejections=int(bool(case.error)))
        if args.cli and (not replies or case.cli_sample):
            if replies:
                direct = standalone(args.cli.resolve(), command)
                check.equal('standalone process output equals command dispatch', direct, run)
                count.update(assertions=1)
            count.update(standalone_processes=1)
            if case.cli_sample:
                process_examples.append(f'{case.group}/{case.name}')
        result = copy.deepcopy(run[1])
        result['data'].pop('path', None)
        output_hash.update(encoded([case.group, case.name, run[0], result]) + b'\n')
    totals = dict(sum((Counter(group) for group in results.values()), Counter()))
    totals['finite_model_property_cases'] = totals['scenarios'] - totals['fixed_output_comparisons']
    totals['batch_command_invocations'] = len(cases) if replies else 0
    totals['new_original_executions'] = 0
    totals['new_original_static_anchors'] = 0
    report = {
        'schema': 1, 'platform': 'Z790', 'track': 'R7 Wave 3 offline state and legacy verification',
        'baseline': 'ef0846966ca380b03d87546c1da618b506dde429', 'build_scope': args.build_scope,
        'hardware_accessed': False, 'status': 'passed', 'counts': totals, 'by_group': results,
        'source_sha256': dict(sorted(source.digests.items())), 'existing_public_observations': anchors,
        'binary_sha256': {key: digest(exe) for key, exe in [('cli', args.cli), ('probe', args.probe)] if exe},
        'checked_output_sha256_excluding_file_paths': output_hash.hexdigest(), 'standalone_examples': process_examples,
        'method': [
            'All cases open regular input files through the compiled board-panel-decode or intel-memory-decode command and the production bounded Linux file reader. Missing-file cases use absent paths.',
            'The optional batch probe calls the CLI dispatcher for every capture in one process. A requested hardware backend would fail the probe. The standalone examples rerun the same paths and compare the entire command result.',
            'Fixed successful public observations are reused from R7 source reports. Each reported field record checks its projected values and the presence of every required attribute. All other scenarios check the offline application contract.',
            'The VF menu gate and row assertions combine the recorded typed menu return counts with independent successful list publications. Captured previous ADL pages and prior VF row counts are explicit inputs for each request.'
        ],
        'findings': [
            'OCMB ring/Atom reports preserve the first visible ratio while the second getter is pending. A successful zero reply is distinct from a missing reply. Windows consumes an additional post-ready sample.',
            'Fifteen completed zero VF samples produce fifteen zero-valued list rows with a nonempty starting list. An empty observation publishes no rows and awaits point 1. Starting the two-pass Refresh empty clears its newly populated rows and leaves no selection.',
            'All four complete Linux ADL Times pages publish 44 rows. Every shorter prefix either waits or retains the supplied complete page. Same-channel tests use changed successful words so the displayed values distinguish the previous page from its replacement.',
            'Files of 65,535 and 65,536 bytes decode, including a UTF-8 BOM within the limit. The bounded reader rejects 65,537 bytes with EFBIG. A truncated JSON object fails with EINVAL and the next valid file decodes independently.'
        ],
        'limits': [
            'Windows parity for ADL Times row labels and values and the numeric ADL editor remain unresolved. Only existing public read-only Linux page evidence supplies row expectations.',
            'The B7 timing and core ratio/frequency references are Linux-only. Offline incomplete observations, retries and retained-page behavior are model cases. Device, Windows GUI, and live polling behavior remain unmeasured.',
            'The four-channel oracle contains previously captured public labels and values. New executable measurements in this report cover the project CLI and decoders.'
        ],
    }
    if args.compiled_source_root:
        paths = ['cli/commands.cpp', 'cli/CMakeLists.txt', 'cli/main.cpp', 'cli/json.cpp',
                 'gui/platform/linux_inventory_native.cpp', 'gui/platform/linux_hwio.cpp',
                 'gui/platform/linux_amd_pm.cpp', 'port/hal/octool_hwio.c', 'gui/core/amd_pm.cpp',
                 'gui/core/board_panel.cpp', 'gui/core/board_panel.h', 'gui/core/bounded_json.h',
                 'gui/core/intel_memory.cpp', 'gui/core/r4_z790_a.cpp', 'gui/core/CMakeLists.txt']
        paths.extend(f'gui/core/r7_z790_{role}.{ext}' for role in 'abcd' for ext in ('cpp', 'h'))
        report['compiled_source_sha256'] = {name: hashlib.sha256((args.compiled_source_root / name).read_bytes().replace(
            b'\r\n', b'\n')).hexdigest() for name in sorted(paths)}
        if args.probe:
            probe_source = BASE / 'analysis/tools/r7-z790-state-probe.cpp'
            report['probe_source_sha256_lf'] = hashlib.sha256(probe_source.read_bytes().replace(b'\r\n', b'\n')).hexdigest()
    args.report.write_bytes((json.dumps(report, indent=2, ensure_ascii=False) + '\n').encode('utf-8'))
    print(json.dumps(totals, sort_keys=True))


if __name__ == '__main__':
    main()

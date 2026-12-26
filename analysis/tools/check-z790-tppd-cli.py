#!/usr/bin/env python3
"""Compare the two tPPD displays in the shipped CLI with original instruction replay."""
import argparse
import json
import subprocess
import tempfile
from pathlib import Path


def hexword(value, digits):
    number = int(value, 16) if isinstance(value, str) else value
    return f'0x{number:0{digits}x}'


def capture(rtl, row, transactions=()):
    return {'format': 'octool-intel-adl-timings-v2', 'cpu': 'intel-06_b7', 'host_bridge': '8086:a700',
            'rtl': [hexword(word, 16) for word in rtl], 'selected_row': row, 'transactions': list(transactions)}


def transaction(entry, reads):
    return {'field': entry['field'], 'request': hexword(entry['request'], 16),
            'reads': [hexword(word, 16) for word in reads]}


def check_mmio(memory, original):
    field = memory['fields'][3]
    assert (field['name'], field['source']) == ('tPPD', 'intel_memtime::timings_adl')
    assert int(field['offset'], 16) == original['offset']
    assert (field['display'], field['original_display_reached'], field['confirmed']) == (
        original['display'], original['captured'], original.get('read_ok', False)), (original, field)


def compare(replay, decode):
    paired = replay['paired_cases']
    for case in paired:
        dropdown, mmio = case['dropdown'], case['mmio']
        request = capture(case['rtl'], dropdown['row'], [transaction(e, e['reads']) for e in case['mailbox']])
        word = replay['mock_mmio_registers'][hex(mmio['offset'])]
        request['tppd_mmio'] = {'offset': hexword(mmio['offset'], 8), 'raw': hexword(word, 8)}
        memory = decode(request)
        assert memory['target_id'] == dropdown['selected'], case['case']
        mailbox = memory['fields'][1:3]
        assert [f['name'] for f in mailbox] == ['tRPab_ext', 'tPPD']
        assert all(f['source'] == 'intel_adl_memtime::timings_adl3' for f in mailbox)
        expected = [e['display'] for e in case['mailbox']] if case['mailbox'] else [None, None]
        assert [f['display'] for f in mailbox] == expected, case['case']
        assert [f['confirmed'] for f in mailbox] == [d is not None for d in expected]
        check_mmio(memory, mmio)

    states = replay['mailbox_state_cases']
    for case in states:
        entries = case['transactions']
        request = capture(paired[0]['rtl'], paired[0]['dropdown']['row'])
        for entry in entries:
            # In these original inputs every intermediate busy poll repeats the first reply.
            count = entry['read_count']
            reads = [entry['first_reply']] * (count - 1) + [entry['last_reply']] if count else []
            request['transactions'].append(transaction(entry, reads))
        if len(entries) == 1:
            # The emulated code stopped in tRPab_ext. This supplied next reply must stay unreached.
            request['transactions'].append(transaction(dict(entries[0], field='tPPD'), [0x100000]))
        memory = decode(request)
        for entry, field in zip(entries, memory['fields'][1:3]):
            assert field['name'] == entry['field']
            assert field['original_display_reached'] == entry['trace_complete'], case['case']
            if entry['trace_complete']:
                assert field['display'] == entry['display'], case['case']
            last = int(entry['last_reply'], 16) if entry['last_reply'] is not None else None
            assert field['last_reply'] == (hexword(last, 16) if last is not None else None)
            assert field['confirmed'] == (last is not None and (last >> 32) & 0x800000ff == 0)
        if len(entries) == 1:
            following = memory['fields'][2]
            assert following['previous_row_incomplete'] and not following['original_display_reached']

    mmio_cases = replay['mmio_read_cases']
    for original in mmio_cases.values():
        request = capture(['0xff19ff19ff19ff19'] * 4, 0)
        if original['captured']:
            request['tppd_mmio'] = {'offset': hexword(original['offset'], 8)}
            if original['read_ok']:
                request['tppd_mmio']['raw'] = hexword(0, 8)
            else:
                request['tppd_mmio']['mapping_failed'] = True
        memory = decode(request)
        check_mmio(memory, original)
        assert (memory['fields'][3]['raw'] is not None) == original.get('read_ok', False)
    return len(paired), len(states), len(mmio_cases)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('cli', type=Path)
    parser.add_argument('report', type=Path, help='JSON output of replay-board-z790-tppd.py')
    parser.add_argument('--scratch', type=Path, required=True, help='project-local writable directory')
    args = parser.parse_args()
    cli = args.cli.resolve()
    args.scratch.mkdir(exist_ok=True, parents=True)
    with tempfile.TemporaryDirectory(dir=args.scratch) as tmp:
        path = Path(tmp) / 'capture.json'

        def decode(request):
            path.write_text(json.dumps(request), encoding='utf-8')
            proc = subprocess.run([str(cli), 'intel-memory-decode', '--file', str(path)],
                                  capture_output=True, text=True, timeout=20, check=True)
            result = json.loads(proc.stdout)
            assert result['ok'] and result['data']['offline'] and not result['data']['hardware_accessed']
            return result['data']['memory']

        counts = compare(json.loads(args.report.read_bytes())['replay'], decode)
    assert counts == (7, 9, 3), counts
    print(f'{sum(counts)} original Z790 CLI comparisons passed ({counts[0]} paired, '
          f'{counts[1]} mailbox, {counts[2]} MMIO)')


if __name__ == '__main__':
    main()

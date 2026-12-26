"""Check source pointers, raw R7 marker coverage and deduplicated risk counts."""

import argparse
import hashlib
import json
from collections import Counter, defaultdict
from functools import lru_cache
from pathlib import Path
import os
import re
import tempfile


ROOT = Path(__file__).resolve().parents[2]
BOARDS = ('wrx90', 'w790', 'w890', 'trx50', 'z790', 'x870e')
GROUPS = BOARDS + ('global',)
GLOBALS = ('dialogs', 'ec', 'init', 'ioctl', 'profiles', 'registers', 'route', 'smbus')
IDENTIFIER = re.compile(r'[a-z][a-z0-9]*(?:_[a-z0-9]+){2,}')
MARKER_KEYS = {'legacy_quirk', 'legacy_quirks', 'new_quirk_ids'}
CODE_MARKER = re.compile(r'//\s*legacy_quirk[: ]+([a-z][a-z0-9_]+)')


def source_groups():
    groups = {
        'platform_original': [f'{board}-{track}-rea' for board in BOARDS for track in 'abcd'],
        'global_original': [f'global-{surface}-rea' for surface in GLOBALS],
        'platform_simulator': [f'{board}-{track}-sim' for board in BOARDS for track in 'abcd'],
        'global_simulator': [f'global-{surface}-sim' for surface in ('bus', 'host', 'profiles', 'route')],
        'inventory': [f'{board}-inventory' for board in BOARDS],
        'edition': [f'{board}-edition' for board in BOARDS],
        'state': [f'{board}-state' for board in BOARDS],
    }
    return {group: sorted(f'docs/validation/r7-{name}.json' for name in names)
            for group, names in groups.items()}


@lru_cache(maxsize=None)
def load_json(path):
    return json.loads((ROOT / path).read_text(encoding='utf-8-sig'))


def sha256_lf(path):
    return hashlib.sha256((ROOT / path).read_bytes().replace(b'\r\n', b'\n')).hexdigest()


def declared_markers(groups):
    declarations = defaultdict(set)

    def scan(value, file, parts):
        if isinstance(value, dict):
            for key, child in value.items():
                entry = parts + [key]
                if parts and parts[-1] in MARKER_KEYS and IDENTIFIER.fullmatch(key) and isinstance(child, str):
                    declarations[key].add(file + '#/' + '/'.join(entry))
                else:
                    scan(child, file, entry)
        elif isinstance(value, list):
            for index, child in enumerate(value):
                scan(child, file, parts + [str(index)])
        elif isinstance(value, str) and IDENTIFIER.fullmatch(value) and MARKER_KEYS.intersection(parts):
            declarations[value].add(file + '#/' + '/'.join(parts))

    for files in groups.values():
        for file in files:
            scan(load_json(file), file, [])
    for file in sorted((ROOT / 'gui/core').glob('r7_*.cpp')):
        for line_no, line in enumerate(file.read_text(encoding='utf-8-sig').splitlines(), 1):
            for match in CODE_MARKER.finditer(line):
                declarations[match[1]].add(f'{file.relative_to(ROOT).as_posix()}:{line_no}')
    return {key: sorted(values) for key, values in sorted(declarations.items())}


def counts(rows):
    c = Counter((r['status'], r['classification']) for r in rows)
    return {
        'new_display_only': c['new', 'display_only'],
        'new_write_hazard': c['new', 'write_hazard'],
        'previous_display_only': c['previously_observed', 'display_only'],
        'previous_write_hazard': c['previously_observed', 'write_hazard'],
        'distinct_records': len(rows),
    }


def count_table(rows):
    return {
        'distinct': counts(rows),
        'credited_once': {group: counts([r for r in rows if r['count_owner'] == group])
                          for group in GROUPS},
        'applies_to': {group: counts([r for r in rows if group in r['platforms']])
                       for group in GROUPS},
    }


def validate_reference(reference):
    name, sep, pointer = reference.partition('#')
    if not (ROOT / name).is_file():
        raise ValueError(f'missing source {reference}')
    if sep:
        try:
            if not pointer.startswith('/'):
                raise ValueError('pointer must start with /')
            value = load_json(name)
            for key in pointer[1:].split('/'):
                key = key.replace('~1', '/').replace('~0', '~')
                value = value[int(key)] if isinstance(value, list) else value[key]
        except (KeyError, IndexError, TypeError, ValueError) as exc:
            raise ValueError(f'missing pointer {reference}') from exc


def verify(ledger):
    current = load_json('docs/validation/r7-firmware-audit.json')['originals']
    input_names = ('elf', 'windows', 'wrx90_cap', 'mbec', 'x870e_cap', 'smu', 'mp5')
    if {name: current[name]['sha256'] for name in input_names} != ledger['input_sha256']:
        raise ValueError('fixed original identities differ from independent firmware audit')
    groups = source_groups()
    names = set()
    resolutions = {}
    for kind, entries in [('record', ledger['records']), ('disposition', ledger['dispositions'])]:
        for entry in entries:
            canonical = entry['id']
            for name in [canonical] + entry.get('aliases', []):
                if not IDENTIFIER.fullmatch(name) or name in names:
                    raise ValueError(f'invalid or duplicate name {name}')
                resolutions[name] = canonical
                names.add(name)
            if not any('-rea.json' in ref for ref in entry['evidence']):
                raise ValueError(f'{canonical} lacks original-source evidence')
            for reference in entry['evidence'] + entry.get('prior_evidence', []) + entry.get('related_prior_sources', []):
                validate_reference(reference)
            if kind == 'disposition':
                if entry['disposition'] not in ('expected_contract', 'unconfirmed_effect'):
                    raise ValueError(f'invalid disposition for {canonical}')
                continue
            if entry['classification'] not in ('display_only', 'write_hazard'):
                raise ValueError(f'invalid class for {canonical}')
            if entry['status'] == 'previously_observed':
                if not entry.get('prior_evidence'):
                    raise ValueError(f'{canonical} lacks its earlier source')
            elif entry['status'] != 'new':
                raise ValueError(f'invalid history for {canonical}')
            if (len(entry['platforms']) != len(set(entry['platforms']))
                    or not set(entry['platforms']).issubset(GROUPS)
                    or entry['count_owner'] not in entry['platforms']):
                raise ValueError(f'invalid platform or credit for {canonical}')
    seen = declared_markers(groups)
    expected = {key: {'canonical': resolutions[key], 'declared_in': refs} for key, refs in seen.items()}
    if expected != ledger['marker_index']:
        raise ValueError('marker index differs from current sources')
    if count_table(ledger['records']) != ledger['counts']:
        raise ValueError('counts differ from the records')
    peer = load_json(ledger['scope']['peer_review'])
    peer_writes = {r['id']: (r['history'], r['platform_credit'], r['effect'], r['grade'])
                   for r in peer['findings']}
    writes = {r['id']: ('historical_reobserved' if r['status'] == 'previously_observed' else 'new',
                        r['count_owner'], r['write_effect'], r['write_grade'])
              for r in ledger['records'] if r['classification'] == 'write_hazard'}
    if writes != peer_writes:
        raise ValueError('write-side IDs, status, owners, effects or grades differ from peer review')
    for reference in ledger['historical_sources'] + ledger['corroborating_sources']:
        validate_reference(reference)
    if list(sorted(groups)) != list(sorted(ledger['reviewed_sources'])):
        raise ValueError('unexpected report groups')
    for group, files in groups.items():
        if {file: sha256_lf(file) for file in files} != ledger['reviewed_sources'][group]:
            raise ValueError(f'source set or digest differs in {group}')
    markdown = (ROOT / 'docs/legacy-quirks.md').read_text(encoding='utf-8-sig').split('## R7 原版行为', 1)[1]
    if any(f'`{entry["id"]}`' not in markdown for entry in ledger['records'] + ledger['dispositions']):
        raise ValueError('Chinese index is missing a canonical name')
    report_markers = sum(any('#/' in ref for ref in rr) for rr in seen.values())
    record_ids = {r['id'] for r in ledger['records']}
    excluded_ids = {r['id'] for r in ledger['dispositions']}
    accounting = {
        'explicit_report_names': report_markers,
        'additional_core_comment_names': len(seen) - report_markers,
        'declared_names_resolved_as_aliases': sorted(n for n in seen if resolutions[n] != n),
        'declared_names_outside_risk_count': sorted(n for n in seen if resolutions[n] in excluded_ids),
        'independently_sourced_records_without_an_explicit_r7_marker': sorted(record_ids - {resolutions[n] for n in seen}),
    }
    if accounting != ledger['name_accounting']:
        raise ValueError('named and independently sourced record accounting differs')
    return {'reviewed_reports': sum(map(len, groups.values())), 'explicit_report_markers': report_markers,
            'report_and_source_markers': len(seen), 'distinct': counts(ledger['records']),
            'excluded': len(ledger['dispositions']), 'peer_write_ids_matched': len(writes)}


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--check', type=Path, default=ROOT / 'docs/validation/r7-legacy-quirks.json')
    parser.add_argument('--refresh-reviewed-source', action='append', default=[], metavar='REPOSITORY_PATH',
                        help='Update only the digest of this already re-reviewed R7 report; may be repeated.')
    args = parser.parse_args()
    original_bytes = args.check.read_bytes()
    ledger = json.loads(original_bytes)
    refreshed = {}
    for name in args.refresh_reviewed_source:
        matching = [values for values in ledger['reviewed_sources'].values() if name in values]
        if len(matching) != 1:
            parser.error(f'not a primary reviewed source: {name}')
        digest = sha256_lf(name)
        if matching[0][name] != digest:
            refreshed[name] = {'before': matching[0][name], 'after': digest}
            matching[0][name] = digest
    result = verify(ledger)
    if refreshed:
        project_temp = (ROOT / '.tmp-codex').resolve()
        scratch = Path(os.environ.get('TMPDIR') or project_temp / 'tmp').resolve()
        if project_temp != scratch and project_temp not in scratch.parents:
            scratch = project_temp / 'tmp'
        scratch.mkdir(parents=True, exist_ok=True)
        with tempfile.NamedTemporaryFile(dir=scratch, delete=False) as tmp:
            staging = Path(tmp.name)
        try:
            with staging.open('w', encoding='utf-8', newline='\n') as output:
                json.dump(ledger, output, ensure_ascii=False, indent=2)
                output.write('\n')
            if args.check.read_bytes() != original_bytes:
                raise ValueError('ledger changed while verifying the reviewed sources')
            os.replace(staging, args.check)
        finally:
            staging.unlink(missing_ok=True)
        result['refreshed_source_sha256_lf'] = refreshed
    print(json.dumps(result, sort_keys=True))

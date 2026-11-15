#!/usr/bin/env python3
"""Select unchanged-ELF diagnostics from the existing distro matrix."""
import argparse
import json
import platform
from pathlib import Path

MATRIX = Path(__file__).resolve().parents[1] / 'ci/targets.json'


def targets(path=MATRIX):
    rows = json.loads(path.read_text(encoding='utf-8'))
    if not rows or len({row['id'] for row in rows}) != len(rows):
        raise ValueError('empty or duplicate target matrix')
    for row in rows:
        if row['family'] not in ('rpm', 'deb') or row['display'] not in ('xvfb', 'xwayland'):
            raise ValueError('unsupported diagnostic target: ' + row['id'])
    return rows


def select(requested, rows=None):
    rows = targets() if rows is None else rows
    if requested == 'all':
        return rows
    names = [name.strip() for name in requested.split(',')]
    known = {row['id'] for row in rows}
    if not all(names) or len(names) != len(set(names)) or any(name not in known for name in names):
        raise ValueError('select all or distinct target IDs from port/ci/targets.json')
    return [row for row in rows if row['id'] in names]


def target(name):
    rows = select(name)
    if len(rows) != 1:
        raise ValueError('one target required')
    return rows[0]


def validate_system(row, release, architecture=None):
    """Require the requested distro, not the container host's kernel version."""
    architecture = platform.machine() if architecture is None else architecture
    if architecture != 'x86_64':
        raise ValueError('legacy ELF requires x86_64')
    fields = {}
    for line in release.splitlines():
        if '=' in line:
            key, value = line.split('=', 1)
            fields[key] = value.strip().strip('"').strip("'")
    name, os_id, version = row['id'], fields.get('ID'), fields.get('VERSION_ID', '')
    if name == 'el7':
        match = os_id == 'ol' and version.split('.')[0] == '7'
    elif name.startswith('el'):
        match = os_id in ('rocky', 'almalinux', 'rhel') and version.split('.')[0] == name[2:]
    elif name.startswith('ubuntu'):
        match = os_id == 'ubuntu' and version == name[len('ubuntu'):]
    elif name.startswith('debian'):
        match = os_id == 'debian' and version.split('.')[0] == name[len('debian'):]
    else:
        match = False
    if not match:
        raise ValueError('diagnostic image does not match requested target ' + name)


def display_command(row):
    if row['display'] == 'xwayland':
        return ['xwfb-run', '-c', 'mutter', '-s', r'\-geometry', '-s', '1600x1000', '--']
    if row['display'] == 'xvfb':
        return ['xvfb-run', '-a', '-s', '-screen 0 1600x1000x24 -noreset']
    raise ValueError('unsupported display backend')


def package_command(row):
    if row['family'] == 'rpm':
        return ['rpm', '-q', 'glibc', 'libstdc++']
    if row['family'] == 'deb':
        return ['dpkg-query', '-W', '-f=${binary:Package}\t${Version}\n', 'libc6', 'libstdc++6']
    raise ValueError('unsupported package family')


def main():
    parser = argparse.ArgumentParser(__doc__)
    choices = parser.add_mutually_exclusive_group()
    choices.add_argument('--select', default='all', help='all or comma-separated target IDs')
    choices.add_argument('--display', help='print the display backend of one target')
    args = parser.parse_args()
    try:
        if args.display:
            print(target(args.display)['display'])
        else:
            print(json.dumps({'include': select(args.select)}))
    except ValueError as error:
        parser.error(str(error))


if __name__ == '__main__':
    main()

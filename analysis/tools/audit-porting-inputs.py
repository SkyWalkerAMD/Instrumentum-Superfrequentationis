#!/usr/bin/env python3
"""Inventory the original Linux bundle and the supplied Windows reference.

Static bytes only: never extract/install/load/execute an input. Requires the
existing requirements-reference.txt environment (pyelftools and pefile).
Filename coverage is not dynamic-loader, symbol-version or hardware validation.
"""
import argparse
import hashlib
import io
import json
import re
import xml.etree.ElementTree as ET
import zipfile
from pathlib import Path, PurePosixPath

import pefile
from elftools.elf.elffile import ELFFile


WINDOWS_SELECTED = (
    'Tool.exe', 'Tool_Win7.exe', 'Qt5Core.dll', 'WinRing0.dll',
    'WinRing0x64.dll', 'WinRing0.sys', 'WinRing0x64.sys',
    'inpout32.dll', 'inpoutx64.dll', 'Device.dll', 'Platform.dll',
    'ControlLib.dll', 'IntelControlLib.dll', 'amigendrv.dll',
)
SOURCE_SUFFIXES = {'.c', '.cpp', '.h', '.hpp', '.pro', '.ui', '.qrc',
                   '.sln', '.vcxproj', '.pdb'}


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def elf_metadata(data):
    elf = ELFFile(io.BytesIO(data))
    result = {'machine': elf['e_machine'], 'type': elf['e_type'],
              'bits': elf.elfclass, 'needed': [], 'soname': None,
              'rpaths': [], 'required_versions': []}
    dynamic = elf.get_section_by_name('.dynamic')
    if dynamic is not None:
        for tag in dynamic.iter_tags():
            if tag.entry.d_tag == 'DT_NEEDED':
                result['needed'].append(tag.needed)
            elif tag.entry.d_tag == 'DT_SONAME':
                result['soname'] = tag.soname
            elif tag.entry.d_tag in ('DT_RPATH', 'DT_RUNPATH'):
                result['rpaths'].append(getattr(tag, tag.entry.d_tag[3:].lower()))
    requirements = elf.get_section_by_name('.gnu.version_r')
    if requirements is not None:
        result['required_versions'] = sorted({aux.name
            for _, entries in requirements.iter_versions() for aux in entries})
    result['version_maxima'] = {}
    for namespace in ('GLIBC', 'GLIBCXX', 'CXXABI'):
        matches = [v for v in result['required_versions']
                   if re.fullmatch(namespace + r'_\d+(?:\.\d+)+', v)]
        if matches:
            result['version_maxima'][namespace] = max(
                matches, key=lambda v: tuple(map(int, v.split('_', 1)[1].split('.'))))
    result['interpreter'] = next((segment.get_interp_name()
        for segment in elf.iter_segments() if segment['p_type'] == 'PT_INTERP'), None)
    result['gnu_stack_flags'] = [segment['p_flags'] for segment in elf.iter_segments()
                                 if segment['p_type'] == 'PT_GNU_STACK']
    modinfo = elf.get_section_by_name('.modinfo')
    if modinfo is not None:
        result['modinfo'] = [v.decode('utf-8', 'replace')
                             for v in modinfo.data().split(b'\0') if v]
    return result


def pe_metadata(data, include_exports=False):
    pe = pefile.PE(data=data, fast_load=True)
    try:
        pe.parse_data_directories(directories=[0, 1, 2, 13])
        versions = []
        for group in getattr(pe, 'FileInfo', []):
            for item in group:
                for table in getattr(item, 'StringTable', []):
                    versions.append({k.decode('ascii', 'replace'): v.decode('utf-8', 'replace')
                        for k, v in table.entries.items() if k in (
                            b'FileVersion', b'ProductVersion', b'ProductName',
                            b'FileDescription', b'OriginalFilename')})
        result = {
            'machine': hex(pe.FILE_HEADER.Machine),
            'versions': versions,
            'hard_imports': sorted(entry.dll.decode('ascii')
                                  for entry in getattr(pe, 'DIRECTORY_ENTRY_IMPORT', [])),
            'delay_imports': sorted(entry.dll.decode('ascii')
                                   for entry in getattr(pe, 'DIRECTORY_ENTRY_DELAY_IMPORT', [])),
        }
        if include_exports:
            result['named_exports'] = sorted(symbol.name.decode('ascii', 'replace')
                for symbol in getattr(getattr(pe, 'DIRECTORY_ENTRY_EXPORT', None), 'symbols', [])
                if symbol.name)
        return result
    finally:
        pe.close()


def linux_inventory(path):
    records, text_files = {}, {}
    with zipfile.ZipFile(path) as archive:
        for item in sorted(archive.infolist(), key=lambda i: i.filename):
            if item.is_dir():
                continue
            relative = PurePosixPath(item.filename)
            if relative.parts[0] != 'octool-linux' or len(relative.parts) < 2:
                raise ValueError('unexpected Linux archive root: ' + item.filename)
            name = str(PurePosixPath(*relative.parts[1:]))
            if '..' in relative.parts or name in records:
                raise ValueError('ambiguous archive member: ' + item.filename)
            data = archive.read(item)
            row = {'file': name, 'bytes': len(data), 'sha256': sha256(data)}
            if data.startswith(b'\x7fELF'):
                row.update({'kind': 'elf', 'elf': elf_metadata(data)})
            elif data.startswith(b'IntxLNK\x01'):
                row.update({'kind': 'intx_link_file',
                            'target': data[8:].decode('utf-16-le').rstrip('\0')})
            else:
                row['kind'] = 'other'
            if name in ('run_lib.sh', 'aptinstalls.sh', 'com.octool.qt.policy', 'readme.txt'):
                text_files[name] = data.decode('utf-8')
            records[name] = row
    needed = records['octool']['elf']['needed']
    coverage = {'elf_at_needed_filename': [], 'non_elf_at_needed_filename': [],
                'absent_needed_filename': []}
    for name in needed:
        row = records.get('mylib/' + name)
        key = ('absent_needed_filename' if row is None else 'elf_at_needed_filename'
               if row['kind'] == 'elf' else 'non_elf_at_needed_filename')
        coverage[key].append(name)
    for entries in coverage.values():
        entries.sort()
    coverage['scope'] = 'Direct DT_NEEDED filename coverage only; no closure or ABI verdict.'
    policy = ET.fromstring(text_files['com.octool.qt.policy'])
    actions = [{'id': action.attrib['id'],
                'annotations': {a.attrib['key']: a.text for a in action.findall('annotate')}}
               for action in policy.findall('action')]
    script_lines = {}
    for name in ('run_lib.sh', 'aptinstalls.sh'):
        script_lines[name] = [{'line': number, 'text': line}
            for number, line in enumerate(text_files[name].splitlines(), 1)
            if line.strip()]
    return {'input_name': path.name, 'sha256': sha256(path.read_bytes()),
            'file_count': len(records),
            'mylib_file_count': sum(n.startswith('mylib/') for n in records),
            'files': list(records.values()), 'direct_needed_filename_coverage': coverage,
            'policy_actions': actions, 'script_lines': script_lines}


def windows_inventory(root, previous):
    rows, selected = [], {}
    for path in sorted(root.rglob('*')):
        if not path.is_file():
            continue
        if path.is_symlink() or root.resolve() not in path.resolve().parents:
            raise ValueError('reference file is a link or outside input directory: ' + str(path))
        data = path.read_bytes()
        name = path.relative_to(root).as_posix()
        rows.append({'file': name, 'bytes': len(data), 'sha256': sha256(data)})
        if name in WINDOWS_SELECTED:
            selected[name] = pe_metadata(data, include_exports=name not in (
                'Tool.exe', 'Tool_Win7.exe', 'Qt5Core.dll'))
    current = {row['file']: row for row in rows}
    old = {row['name'].split('/', 1)[1]: row['size']
           for row in previous['windows_archive']['files'] if not row['name'].endswith('/')}
    reference = {
        'scope': 'Historical manifest compares names and sizes; SHA comparison only for two EXEs.',
        'missing_files': sorted(set(old) - set(current)),
        'added_files': sorted(set(current) - set(old)),
        'changed_sizes': sorted(name for name in set(current) & set(old)
                                if current[name]['bytes'] != old[name]),
        'main_exe_sha_matches': {name: current.get(name, {}).get('sha256') == previous[key]
            for name, key in (('Tool.exe', 'windows_binary_sha256'),
                              ('Tool_Win7.exe', 'windows7_binary_sha256'))},
    }
    root_names = {name.casefold() for name in current if '/' not in name}
    tool_imports = selected.get('Tool.exe', {}).get('hard_imports', [])
    return {'input_name': root.name, 'file_count': len(rows),
            'total_bytes': sum(row['bytes'] for row in rows), 'files': rows,
            'selected_pe': selected,
            'selected_files_absent': sorted(set(WINDOWS_SELECTED) - set(current)),
            'source_candidates': [name for name in current
                if PurePosixPath(name).suffix.casefold() in SOURCE_SUFFIXES
                or PurePosixPath(name).name in ('CMakeLists.txt', 'Makefile')],
            'historical_comparison': reference,
            'opencv_world4140': {
                'hard_imported_by_tool': 'opencv_world4140.dll' in tool_imports,
                'present_in_root': 'opencv_world4140.dll' in root_names,
                'scope': 'Host DLL search paths were not inspected; program was not executed.'}}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--linux-zip', required=True, type=Path)
    parser.add_argument('--windows-dir', required=True, type=Path)
    parser.add_argument('--previous', required=True, type=Path)
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    if not args.windows_dir.is_dir():
        parser.error('Windows reference directory does not exist')
    destination = args.output.resolve()
    if (destination in (args.linux_zip.resolve(), args.previous.resolve()) or
            args.windows_dir.resolve() == destination or
            args.windows_dir.resolve() in destination.parents):
        parser.error('output must not overwrite reference inputs')
    previous_data = args.previous.read_bytes()
    previous = json.loads(previous_data)
    linux = linux_inventory(args.linux_zip)
    linux['archive_sha_matches_previous'] = linux['sha256'] == previous['linux_archive']['sha256']
    report = {
        'schema': 1, 'method': 'Static archive, ELF, PE and text inspection',
        'inputs_executed': False, 'drivers_loaded': False, 'inputs_modified': False,
        'producer': {'file': Path(__file__).name, 'sha256': sha256(Path(__file__).read_bytes()),
                     'previous_evidence_sha256': sha256(previous_data)},
        'linux': linux, 'windows': windows_inventory(args.windows_dir, previous),
        'limitations': [
            'Dependency filenames and exports do not prove ABI or semantic equivalence.',
            'No target OS, module load, elevated GUI, hardware or full feature validation.',
            'PE imports do not describe all LoadLibrary/GetProcAddress paths.',
            'Absent DT_NEEDED is not proof a library is unused by every execution path.',
        ],
    }
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(report, ensure_ascii=False, indent=2) + '\n', encoding='utf-8')
    print(json.dumps({'output': str(args.output), 'linux_files': linux['file_count'],
                      'mylib_files': linux['mylib_file_count'],
                      'windows_files': report['windows']['file_count'],
                      'inputs_executed': False}))


if __name__ == '__main__':
    main()

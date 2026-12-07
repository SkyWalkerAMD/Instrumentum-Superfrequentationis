#!/usr/bin/env python3
"""Extract pinned ASUS ProArt X870E-CREATOR WIFI 2503 research inputs only."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import struct
import subprocess
import zipfile
import zlib

ARCHIVE_SHA = 'fc7211637882a09ccf01059d4ee1681c0a9876e2aff58d57949d903664012d9d'
CAPSULE_SHA = 'f34be92fa4577c976b299495d29f66e437839165cfecf2856d030487880b20a9'
CAPSULE_NAME = 'ProArt-X870E-CREATOR-WIFI-ASUS-2503.CAP'
INPUTS = {
    'smu': ((0x100200, 0x5d0200), 137472, 136953,
            '5d7951d30fefea6c5f435ac219fe4879adb0d8f66727211e32af1ff89d6b7596'),
    'mp5': ((0x184700, 0x654700), 64144, 63621,
            'fb5d96c17b909cc4f681523ccc931796e27c7457ba5ad637a3d4fce1c78ce556'),
}
MODULES = {
    '060644B6-6A7F-4A97-900C-49645DA956D7':
        ('dxe-pcd-token', '51e7702b0b798ec9ffe66bbab0a968662de3323a56ad9066495562960f93f08f'),
    'CC8A8528-23F3-427E-AF41-C91E3297B622':
        ('fabric-topology', '4ec3a9dd5c115f221349071bc5aceb3cc0901190808dc3fea4e72ae80801cea0'),
    '9521A9E1-759B-48F6-96A1-EB7B8997243E':
        ('topology-provider-a', '8ea4e45882f053775e87943b20b092d2086787a9500a120fb9f35af62d424295'),
    'EC052FF7-E33B-484B-BD4D-8C7E4DC9572D':
        ('topology-provider-b', 'c4828555b14a4d8b8e84c7f94f2258b941a778a553cbb7666aac603b251a56b4'),
    '9FB8AC55-D266-4F86-AC43-BF2BA74F5A7A':
        ('topology', '78e0fae1bbe0c4a35d6edaf1e50f0b1c5572066fdf63f9da5b8b59517d93b813'),
    '308612BE-4783-4B9B-9E7A-A39244D34929':
        ('transport', '563fbf5d9350c95a9f8a063e4f98a6fbe4d22d3e2bc11d2a3346a4e3320578c9'),
    '69233953-AFD7-40D7-BBEB-CFBCDFC8A646':
        ('transport2', '9ca8b4e78e40f98853163c8414cd61745005ed8d4cd8f7a8463c76e6b16a280e'),
    'AC991242-FBB0-42FA-AEF4-AA9746FD68E1':
        ('register-service', '61a6f2850ea3cd207264d4c831dbaff253a53137eefcc5a3890e254698c10963'),
    '50578334-FCFD-4DCA-B3AF-47DD76E946CF':
        ('register-service-alternate', '70436e25f99305a3688739a1f91d83ddd15364834114034a58f0bc6a9a6899d5'),
}
DXE_DEPENDENCIES = {
    'AC991242-FBB0-42FA-AEF4-AA9746FD68E1':
        (108, 'cb0df3ca206600e080ebcb01157ba86df125c033ca2dc082315dd7e0ccda17e6'),
    '50578334-FCFD-4DCA-B3AF-47DD76E946CF':
        (126, 'd8713fee06b06cd31991979cab9081ec4e4e14cd99943373fcfc077a9079d7ad'),
}
TE = runpy.run_path(str(Path(__file__).resolve().with_name('firmware-te-pe.py')))


def digest(data):
    return hashlib.sha256(data).hexdigest()


def extract(capsule, name):
    if digest(capsule) != CAPSULE_SHA:
        raise ValueError('Unexpected capsule')
    offsets, packed_size, compressed_size, expected = INPUTS[name]
    packed = capsule[offsets[0]:offsets[0] + packed_size]
    if packed != capsule[offsets[1]:offsets[1] + packed_size]:
        raise ValueError('Firmware duplicates differ')
    u32 = lambda off: struct.unpack_from('<I', packed, off)[0]
    if (packed[0x10:0x14] != b'$PS1' or u32(0x48) != 1 or
            u32(0x50) != 262144 or u32(0x54) != compressed_size or u32(0x60) != 0x625400 or
            compressed_size + 0x100 > len(packed)):
        raise ValueError('Unexpected PSP header')
    decoder = zlib.decompressobj()
    body = decoder.decompress(packed[0x100:0x100 + compressed_size], 262145)
    if (len(body) != 262144 or not decoder.eof or decoder.unused_data or decoder.unconsumed_tail or
            digest(body) != expected):
        raise ValueError('Unexpected decompressed firmware')
    return body, dict(component=name, body_sha256=expected, body_bytes=len(body),
                      capsule_offsets=list(offsets), packed_sha256=digest(packed))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--archive', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--uefi-extract', type=Path)
    args = parser.parse_args()
    if digest(args.archive.read_bytes()) != ARCHIVE_SHA:
        raise ValueError('Unexpected official BIOS archive')
    with zipfile.ZipFile(args.archive) as archive:
        entries = [info for info in archive.infolist() if info.filename == CAPSULE_NAME]
        if len(entries) != 1 or entries[0].file_size != 33558528:
            raise ValueError('Expected one pinned capsule')
        capsule = archive.read(entries[0])
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    manifest = dict(schema=1, archive_sha256=ARCHIVE_SHA, capsule_sha256=CAPSULE_SHA,
        source_url='https://dlcdnets.asus.com/pub/ASUS/mb/BIOS/ProArt-X870E-CREATOR-WIFI-ASUS-2503.ZIP',
        board='ASUS ProArt X870E-CREATOR WIFI', bios='2503', header_version='0x00625400',
        installed_bios_known=False, hardware_execution=False, components=[], modules=[])
    for name in INPUTS:
        body, entry = extract(capsule, name)
        (output / (name + '-62-54-body.bin')).write_bytes(body)
        manifest['components'].append(entry)
    capsule_path = output / CAPSULE_NAME
    capsule_path.write_bytes(capsule)
    if args.uefi_extract:
        # Caller verifies the analysis tool; never execute vendor firmware.
        subprocess.run([str(args.uefi_extract.resolve()), str(capsule_path), 'unpack'], check=True)
        dump = Path(str(capsule_path) + '.dump')
        for guid, (name, expected) in MODULES.items():
            body = (dump / ('Section_PE32_image_' + guid + '_body.bin')).read_bytes()
            if digest(body) != expected:
                raise ValueError('Unexpected UEFI module: ' + guid)
            (output / ('uefi-granite-' + name + '.bin')).write_bytes(body)
            entry = dict(guid=guid, name=name, bytes=len(body), sha256=expected)
            if guid in DXE_DEPENDENCIES:
                length, expected_depex = DXE_DEPENDENCIES[guid]
                dependency = (dump / ('Section_DXE_dependency_' + guid + '_body.bin')).read_bytes()
                if len(dependency) != length or digest(dependency) != expected_depex:
                    raise ValueError('Unexpected DXE dependency: ' + guid)
                depex_name = 'uefi-granite-' + name + '.depex.bin'
                (output / depex_name).write_bytes(dependency)
                entry.update(depex_file=depex_name, depex_bytes=length, depex_sha256=expected_depex)
            manifest['modules'].append(entry)
        # Keep original producer, consumer and PEI allocator TE identities;
        # their separate PE32 derivatives are only static-analysis inputs.
        for name, profile in TE['GRANITE_TE_MODULES'].items():
            body = (dump / ('Section_TE_image_' + profile['guid'] + '_body.bin')).read_bytes()
            wrapped, evidence = TE['pinned_wrapper'](name, body)
            original_name = 'uefi-granite-' + name + '.bin'
            analysis_name = 'uefi-granite-' + name + '.analysis-pe.bin'
            report_name = 'uefi-granite-' + name + '.analysis-pe.json'
            (output / original_name).write_bytes(body)
            (output / analysis_name).write_bytes(wrapped)
            (output / report_name).write_text(json.dumps(evidence, indent=2) + '\n', encoding='utf-8')
            manifest['modules'].append(dict(guid=profile['guid'], name=name,
                bytes=len(body), sha256=profile['sha256'], format='IA32 TE',
                original_file=original_name, analysis_file=analysis_name,
                analysis_wrapper=evidence, analysis_report=report_name))
    (output / 'granite-input-manifest.json').write_text(json.dumps(manifest, indent=2) + '\n', encoding='utf-8')
    print('Verified Granite Ridge reference inputs; no hardware execution')


if __name__ == '__main__':
    main()

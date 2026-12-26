#!/usr/bin/env python3
"""Compare distinct raw Curve Shaper captures that produce identical MP5 matrices."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import struct
import zlib


TOOLS = Path(__file__).resolve().parent
PAIR = runpy.run_path(str(TOOLS / 'firmware-granite-shaper-capture-pair.py'))
SAVE = PAIR['SAVE']
SHAPER = SAVE['SHAPER']
TOPOLOGY = SHAPER['T']
BASELINE, SAVED, SIZE = PAIR['BASELINE'], PAIR['SAVED'], PAIR['SIZE']
MATRIX = SHAPER['MP5_STORED']
FIXTURE = TOOLS.parent / 'fixtures' / 'granite-shaper-upload-host.qz'
FIXTURE_SHA = '6b0f6b51b1af45e59237dcf0d83457c976f23d29cd353a5ac2fbe4e3f78d4908'


def sha(data):
    return hashlib.sha256(data).hexdigest()


def decode_template():
    compressed = FIXTURE.read_bytes()
    assert sha(compressed) == FIXTURE_SHA
    expected, = struct.unpack_from('>I', compressed)
    data = zlib.decompress(compressed[4:])
    assert len(data) == expected == 0x598
    return data


def one_timeline(name, template, cells, outputs, image, smu, smu_code, mp5, mp5_code):
    host_table = bytearray(template)
    host_table[BASELINE:SAVED + 15] = bytes(30)
    for i, (baseline, saved) in enumerate(cells):
        host_table[BASELINE + i] = baseline & 255
        host_table[SAVED + i] = saved & 255
    host, pre, upload = PAIR['upload_run'](image, smu, smu_code, host_table, name)
    assert host.data[SIZE:] == template[SIZE:]  # Untransferred host allocation tail.
    assert PAIR['compare'](host, pre) == (15, 15, True)

    # This is an explicit observation of the native rebuild in the same SMU
    # RAM as the upload. Initiating a callback or setter is outside this test.
    rebuilder = SAVE['child_of'](pre.machine, 0x4ff00)
    packets = []
    rebuilder.run(0x2ab74, None, hooks={0x1d760: lambda vm: packets.append((vm.r['a10'], vm.r['a11']))})
    post = PAIR['local_dump'](pre.machine, name + '-after-rebuild')
    # legacy_quirk x870e_curve_shaper_forwarded_signed_byte_wrap: the native
    # sender transmits the low byte after adding the signed baseline to the
    # clamped saved count. The receiver turns that byte back into signed float.
    expected_values = [*outputs, *([0] * 13)]
    assert len(packets) == 6 and packets[-1] == (0x47, 0x80)
    receiver = SHAPER['Slice'](mp5, mp5_code)
    for i in range(15):
        receiver.putf(MATRIX + 4*i, -99.0)
    expected_matrix = struct.pack('<15f', *(expected_values[3*tier+point] for point in range(3) for tier in range(5)))
    for tier, (message, word) in enumerate(packets[:5]):
        assert message == 0x47 and word & 255 == tier
        assert SHAPER['mp5_apply'](mp5, mp5_code, word, receiver.ram) == ['ack']
    before_commit = SAVE['read_bytes'](receiver, MATRIX, 60)
    assert before_commit == expected_matrix
    commit_calls = SHAPER['mp5_apply'](mp5, mp5_code, packets[-1][1], receiver.ram)
    assert commit_calls == ['rebuild_fuse_plus_margin_model', 'rebuild_core_interpolations', 'ack']
    after_commit = SAVE['read_bytes'](receiver, MATRIX, 60)
    assert after_commit == before_commit
    same_host = PAIR['compare'](host, post)
    assert same_host == ((15, 15, True) if cells[0][1] in range(-50, 31) else (15, 14, False))
    return {
        'name': name, 'initial_two_cells': cells, 'committed_table_sha256': sha(after_commit),
        'upload_trace': upload, 'native_rebuild_trace_sha256': sha(b''.join(struct.pack('<I', pc) for pc in rebuilder.trace)),
        'message_words': [f'0x{word:08x}' for _, word in packets], 'output_two_cells': outputs,
        'mp5_before_commit_equals_after': True, 'commit_service_calls': commit_calls,
        'own_host_vs_pre': [15, 15, True], 'own_host_vs_post': same_host,
        'host_sha256': sha(host.data), 'pre_sha256': sha(pre.data), 'post_sha256': sha(post.data),
    }, (host, pre, post, after_commit)


def byte_window(code, body, pc):
    entry = code[pc]
    raw = bytes.fromhex(entry['bytes'])
    assert body[pc:pc+len(raw)] == raw
    return dict(pc=hex(pc), bytes=raw.hex(), text=entry['text'])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('dxe', 'smu', 'smu-study', 'mp5', 'mp5-study'):
        parser.add_argument('--'+name, type=Path, required=True)
    parser.add_argument('--examples', type=Path, help='write synthetic binary captures for the offline CLI')
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument('--output', type=Path)
    group.add_argument('--check', type=Path)
    args = parser.parse_args()
    if not __debug__:
        parser.error('original instruction replay requires assertions')
    host_reference = PAIR['UPLOAD']['HOST']
    image = host_reference['pinned_image'](args.dxe, host_reference['REFERENCE'])
    smu, mp5 = args.smu.read_bytes(), args.mp5.read_bytes()
    smu_code = TOPOLOGY['instructions'](args.smu_study, smu, TOPOLOGY['SMU_SHA'])
    mp5_code = TOPOLOGY['instructions'](args.mp5_study, mp5, TOPOLOGY['MP5_SHA'])
    data = decode_template()
    timelines, cross, import_controls = [], [], []
    for family, first, second, forwarded in (
            ('upper', [(1, 29), (127, 1)], [(0, 31), (-128, 0)], [30, -128]),
            ('lower', [(2, -49), (-128, -1)], [(3, -51), (127, 0)], [-47, 127])):
        captured = []
        for variant, cells in (('a',first), ('b',second)):
            name = family + '-' + variant
            result, captures = one_timeline(name, data, cells, forwarded, image, smu, smu_code, mp5, mp5_code)
            timelines.append(result)
            captured.append(captures)
            if args.examples:
                args.examples.mkdir(parents=True, exist_ok=True)
                for label, content in zip(('host','pre','post','mp5'), (captures[0].data, captures[1].data, captures[2].data, captures[3])):
                    (args.examples / (name + '-' + label + '.bin')).write_bytes(content)
        host_a, pre_a, _, matrix_a = captured[0]
        host_b, pre_b, _, matrix_b = captured[1]
        assert pre_a.machine is not pre_b.machine
        assert host_a.data != host_b.data and pre_a.data != pre_b.data
        assert matrix_a == matrix_b
        for host, other, name in ((host_a, pre_b, 'A-host/B-local'), (host_b, pre_a, 'B-host/A-local')):
            assert PAIR['compare'](host, other) == (13, 13, False)
            cross.append(dict(family=family, comparison=name, matching_host_baselines=13, matching_host_saved=13,
                              upload_prefix_matches=False, matching_mp5_points=15, matrix_sha256=sha(matrix_a),
                              same_emulator_instance=False, same_boot_verified=False, mp5_commit_verified=False))
        # The MP5 output exists in full. Cut the caller's capture, independently
        # of packet delivery. No firmware routine receives a truncated file.
        for kept in (0, 55, 56, 57, 58, 59, 60):
            capture = matrix_a[:kept]
            complete = len(capture) == 60
            import_controls.append(dict(family=family, mp5_capture_bytes=kept, complete_binary32_words=kept//4,
                                        complete_table=complete, expected_cli_matching_points=15 if complete else None,
                                        same_boot_verified=False))
        if args.examples:
            (args.examples / (family + '-mp5-short59.bin')).write_bytes(matrix_a[:59])
    report = dict(platform='ASUS ProArt X870E-CREATOR WIFI BIOS 2503', smu='98.84.0',
                  hardware_accessed=False, same_boot_verified=False, schema=1,
                  source_sha256=dict(dxe=host_reference['REFERENCE'].sha256, smu=TOPOLOGY['SMU_SHA'],
                                     mp5=TOPOLOGY['MP5_SHA'], synthetic_host_qz=FIXTURE_SHA),
                  instruction_anchors={
                      'dxe_rva':'0xe91', 'dxe_entry_bytes':image[0xe91:0xe99].hex(),
                      'smu_image_pc':[byte_window(smu_code, smu, pc) for pc in (0x2ab74,0x2ab9a,0x2aba3)],
                      'mp5_image_pc':[byte_window(mp5_code, mp5, pc) for pc in (0x2a048,0x2a073)]},
                  counts=dict(native_timelines=len(timelines), native_mp5_receives=6*len(timelines),
                              cross_capture_comparisons=len(cross), offline_length_controls=len(import_controls)),
                  legacy_quirk=['x870e_curve_shaper_forwarded_signed_byte_wrap'],
                  timelines=timelines, cross_capture=cross, offline_capture_lengths=import_controls,
                  evidence_scope='Original DXE register/upload sequence, SMU upload/rebuild slices and MP5 handler. '
                                 'Host memory, delivery and completion are simulated. The rebuild is entered explicitly; '
                                 'physical callback invocation, MP5 commit and capture identity cannot be inferred from files. '
                                 'Commit services are observed at their call boundaries. Short files are import controls.')
    if args.check:
        assert json.loads(args.check.read_bytes()) == json.loads(json.dumps(report)), 'fresh replay differs from evidence'
    else:
        args.output.write_bytes((json.dumps(report, indent=2)+'\n').encode())
    print('4 native upload/rebuild timelines, 24 native MP5 receives, 4 cross-capture comparisons, 14 offline length controls')


if __name__ == '__main__':
    main()

#!/usr/bin/env python3
"""Compare a DXE input and SMU-local RAM at observed points in a synthetic run."""
import argparse
from dataclasses import dataclass
import hashlib
import json
from pathlib import Path
import runpy
import struct


UPLOAD = runpy.run_path(str(Path(__file__).with_name('firmware-granite-shaper-host-upload.py')))
SAVE = UPLOAD['SAVE']
CONFIG, SIZE = UPLOAD['CONFIG'], UPLOAD['LENGTH']
BASELINE, SAVED = 0x4c0, 0x4cf
LOCAL_BYTES = CONFIG + SIZE


@dataclass
class Snapshot:
    machine: object
    name: str
    data: bytes


def local_dump(vm, name):
    # Only the materialized RAM overlay is a fixture. Unwritten addresses in
    # this synthetic base-zero dump are zero-filled, never read from the ROM.
    return Snapshot(vm, name, bytes(vm.ram.get(i, 0) for i in range(LOCAL_BYTES)))


def upload_run(image, body, code, host_table, name, incomplete=False):
    vm = SAVE['Slice'](body, code)
    address = 0x2fc012340
    before = Snapshot(vm, name + '-host', bytes(host_table))
    vm.put(0x82fd, 0x29, 1)
    packets, host_trace = UPLOAD['host_upload'](image, address, True)
    if incomplete:
        # Deliver the upload before the registration to the same synthetic
        # mailbox. The native readiness branch must leave local bytes intact.
        packets = packets[1:]
    block, moves, acknowledgements, smu_trace = UPLOAD['smu_upload'](
        body, code, packets, address, before.data, vm=vm)
    after = local_dump(vm, name + '-smu-local')
    assert after.data[CONFIG:] == block
    assert (moves, acknowledgements) == (([], [255]) if incomplete else ([(address, CONFIG, SIZE)], [1]))
    assert block == (b'\xa5' * SIZE if incomplete else before.data[:SIZE])
    witness = dict(name=name, dxe_instruction_trace=host_trace, smu_instruction_trace=smu_trace,
                   delivered_selectors=[p[0] for p in packets], transfers=moves, upload_ack=acknowledgements)
    return before, after, witness


def change_saved(vm):
    # Replay one write to tier 2. Retain this very machine from the upload.
    # Input, capability, outgoing MP5 packets and ack are software endpoints.
    tier, triple = 2, (-17, 4, 22)
    word = tier | sum((x & 255) << (8 * (j + 1)) for j,x in enumerate(triple))
    assert struct.unpack_from('<II', vm.body, 0x6fa4 + 8 * 0xa6) == (0x2abcc, 6)
    outgoing, acknowledgements = [], []
    vm.r.update(a1=0x50000, a2=0)

    def rebuild(parent):
        child = SAVE['child_of'](parent, 0x4ff00)
        child.run(0x2ab74, None, hooks={0x1d760: lambda v: outgoing.append((v.r['a10'], v.r['a11']))})
        parent.trace.extend(child.trace)

    def permission(v):
        assert v.r['a10'] == 2
        v.r['a10'] = 1

    vm.run(0x2abcc, None, hooks={0x15dc: lambda v: v.r.update(a10=word), 0x2c910: permission,
                                 0x2ab74: rebuild, 0x14ec: lambda v: acknowledgements.append(v.r['a11'])})
    assert len(outgoing) == 6 and acknowledgements == [1]
    assert SAVE['read_bytes'](vm, CONFIG + SAVED + 3 * tier, 3) == bytes(x & 255 for x in triple)
    return local_dump(vm, 'a-after-save-edit-smu-local'), dict(
        handler='0x2abcc', apply='0x2ab74', mailbox='0xa6', word=f'0x{word:08x}',
        target_tier=tier, signed_points=triple, ack=acknowledgements,
        simulated_output_packets=outgoing)


def compare(host, smu):
    if len(host.data) not in (SIZE, 0x598, 0x59c) or not LOCAL_BYTES <= len(smu.data) <= 0x100000:
        return None
    local = smu.data[CONFIG:CONFIG+SIZE]
    same = [x == y for x,y in zip(host.data[:SIZE], local)]
    return (sum(same[BASELINE:BASELINE+15]), sum(same[SAVED:SAVED+15]), all(same))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('dxe','smu','study','output'):
        parser.add_argument('--' + name, type=Path, required=True)
    parser.add_argument('--examples', type=Path, help='Write raw offline test inputs to a project-local directory')
    args = parser.parse_args()
    if not __debug__:
        parser.error('instruction replay requires enabled assertions')
    host = UPLOAD['HOST']
    image = host['pinned_image'](args.dxe, host['REFERENCE'])
    body = args.smu.read_bytes()
    version = SAVE['SHAPER']['T']
    code = version['instructions'](args.study, body, version['SMU_SHA'])
    # A synthetic pre-upload buffer, seeded from the reference 0x598 template.
    table = bytearray(image[0x8830:0x8830 + 0x598])
    table[BASELINE:SAVED] = bytes((11 * i - 67) & 255 for i in range(15))
    table[SAVED:SAVED+15] = bytes((3 * i - 24) & 255 for i in range(15))
    a, a_local, a_log = upload_run(image, body, code, table, 'a')
    b, b_local, b_log = upload_run(image, body, code, table, 'b-identical')
    assert a.machine is not b.machine and a.data == b.data and a_local.data == b_local.data
    other = bytearray(table)
    other[BASELINE+4] ^= 0x80
    other[SAVED+11] ^= 0x80
    c, _, c_log = upload_run(image, body, code, other, 'c-different')
    other = bytearray(table)
    other[0x100] ^= 0xff
    d, _, d_log = upload_run(image, body, code, other, 'd-nonshaper')
    other = bytearray(table)
    other[SIZE:] = b'\xef' * (len(other) - SIZE)
    e, _, e_log = upload_run(image, body, code, other, 'e-tail')
    rejected_host, rejected, rejected_log = upload_run(image, body, code, table, 'a-rejected', incomplete=True)
    edited, edit_log = change_saved(a.machine)
    valid_cases = [(a, a_local, (15,15,True)), (b, a_local, (15,15,True)),
                   (c, a_local, (14,14,False)), (d, a_local, (15,15,False)),
                   (e, a_local, (15,15,True)), (a, edited, (15,12,False)),
                   (rejected_host, rejected, (0,0,False))]
    truncated_host = Snapshot(a.machine, 'truncated-host', a.data[:SIZE-1])
    truncated_local = Snapshot(a.machine, 'truncated-local', a_local.data[:-1])
    all_cases = valid_cases + [(truncated_host, a_local, None), (a, truncated_local, None)]
    results = []
    for pre,post,expected in all_cases:
        result = compare(pre,post)
        assert result == expected
        results.append(dict(host=pre.name, local=post.name,
                            same_emulator_instance=pre.machine is post.machine, comparison=result))
    snapshots = [a,a_local,b,b_local,c,d,e,edited,rejected_host,rejected,truncated_host,truncated_local]
    if args.examples:
        args.examples.mkdir(parents=True, exist_ok=True)
        for capture in snapshots:
            (args.examples / (capture.name + '.bin')).write_bytes(capture.data)
    report = dict(board='ASUS ProArt X870E-CREATOR WIFI', bios='2503', smu='98.84.0',
                  dxe_sha256=host['REFERENCE'].sha256, smu_sha256=version['SMU_SHA'],
                  hardware_execution=False, physical_boot_provenance=False,
                  runs=[a_log,b_log,c_log,d_log,e_log,rejected_log], cases=results,
                  same_instance_later_setter=edit_log,
                  file_sha256={s.name:hashlib.sha256(s.data).hexdigest() for s in snapshots},
                  scope=['same_emulator_instance comes from object identity at each capture event',
                         'the host input and the SMU RAM overlay are sampled before and after the native transfer',
                         'the accepted local snapshot is taken at SMU 0x1f9c6, before subsequent initialization',
                         'a fresh emulator can reproduce both files byte for byte',
                         'a later native setter changes the saved points in the same emulator',
                         'the original host gate, mailbox words and SMU copy use synthetic hardware replies',
                         'raw file bytes, content hashes and firmware version cannot authenticate a physical boot'])
    args.output.write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')
    print(f"Checked {len(report['runs'])} synthetic runs and {len(results)} pairing cases.")


if __name__ == '__main__':
    main()

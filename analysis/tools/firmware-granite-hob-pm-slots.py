#!/usr/bin/env python3
"""Compose the pinned PEI HOB and SMU/MP5 PM slot paths with common fixtures."""
import argparse
import hashlib
import itertools
import json
from pathlib import Path
import runpy
import struct


def study(name):
    return runpy.run_path(str(Path(__file__).with_name('firmware-granite-' + name + '.py')))


TOPOLOGY = study('topology')
HOB = study('map-binding')
SMU = study('slot-binding')
FUSE = study('map-inputs')
COPY = study('proof')['replay']
HOB_PAYLOAD = 24
SMU_STATE = 0x8164
CAPTURE_PRESENCE = 0x5d3bc


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('producer', 'consumer', 'allocator', 'smu', 'smu-study', 'mp5', 'mp5-study', 'output'):
        parser.add_argument('--' + name, type=Path, required=True)
    args = parser.parse_args()
    smu, mp5 = args.smu.read_bytes(), args.mp5.read_bytes()
    smu_code = TOPOLOGY['instructions'](args.smu_study, smu, TOPOLOGY['SMU_SHA'])
    mp5_code = TOPOLOGY['instructions'](args.mp5_study, mp5, TOPOLOGY['MP5_SHA'])
    replay = HOB['Replay'](*(HOB['TeImage'](getattr(args, role), HOB[role.upper() + '_SHA'])
                             for role in ('producer', 'consumer', 'allocator')))

    trace = hashlib.sha256()
    counts = dict(cases=0, absent_target_cases=0, packets=0, scattered_core_positions=0,
                  overlap_cases=0, high_only_active_target_cases=0)
    indistinguishable = {}
    masks = (0, 1, 0x81, 0x100, 0xff)
    for present, first, second, smt, disabled in itertools.product(
            range(4), masks, masks, (False, True), ((0, 0), (0x181, 0xc1))):
        raw_presence = (present << 22) | 0x1200805
        # Bit 10 is sampled by the SMU; the PEI HOB only records an aggregate of bit 8.
        controls = ((not smt) << 10, ((not smt) << 10) | 0x100)
        raw_masks = (first | 0xa5a50000, second | 0xa5a50000)
        hob = replay.produce(raw_presence, disabled, raw_masks, controls)
        hob_presence = struct.unpack_from('<I', hob, HOB_PAYLOAD + 12)[0]
        smu_presence, reads, _ = FUSE['fuse'](smu, smu_code, 0x1df6, 2, raw_presence, 0x5a5affff)
        assert smu_presence == hob_presence == present and (reads[-1][0] & 0xfffff) == CAPTURE_PRESENCE

        vm, command_table, details = SMU['initialize'](smu, smu_code, smu_presence, (first, second), smt, 0xa5a50000)
        stored_masks = tuple(vm.get(SMU_STATE + 0x34 + 2 * target, 2) for target in range(2))
        hob_masks = struct.unpack_from('<2I', hob, HOB_PAYLOAD + 0x40)
        assert tuple(mask & 0xff for mask in stored_masks) == hob_masks
        for target, selector, coord, raw_value in details['register_requests']:
            if selector == 0x203c003c:
                assert coord == 0x203c003c | target << 23 and raw_value == raw_masks[target]

        expected_targets = [target for target in range(2) if hob_presence & (1 << target)]
        packets = TOPOLOGY['startup_packets'](smu, smu_code, smu_presence, details['active_mask'],
                                              stored_masks, SMU['Slice'])
        layout = [(packet[0], packet[0x18], packet[0x11]) for packet in packets]
        assert layout == [(target, rank, len(expected_targets)) for rank, target in enumerate(expected_targets)]
        # One real scatter per presence mask is sufficient to bind fixed local
        # core positions within a slot. Other cases check the transmitted rank.
        if disabled == (0, 0) and first == second == 0 and not smt:
            for target, rank, width in layout:
                words, _ = COPY(mp5, mp5_code, width, rank)
                for row, core in itertools.product(range(18), range(8)):
                    assert words[0x4b4 + 4 * (row * 8 * width + rank * 8 + core)] == 0x3f000000 + row * 8 + core
                counts['scattered_core_positions'] += 8
        if present == 3 and second == 1 and first in (0, 0x100) and disabled == (0, 0):
            indistinguishable[first, smt] = (hob, tuple(layout), tuple(command_table))

        counts['cases'] += 1
        counts['absent_target_cases'] += present != 3
        counts['packets'] += len(packets)
        counts['overlap_cases'] += bool(any(hob_masks[t] & disabled[t] for t in range(2)))
        counts['high_only_active_target_cases'] += any(mask and not mask & 0xff for mask in stored_masks)
        trace.update(json.dumps((present, stored_masks, smt, disabled, layout), separators=(',', ':')).encode())
        trace.update(hob)
        for packet in packets:
            trace.update(packet)

    base = indistinguishable[0, True]
    upper, smt = indistinguishable[0x100, True], indistinguishable[0, False]
    assert base[:2] == upper[:2] == smt[:2] and len({base[2], upper[2], smt[2]}) == 3
    assert counts['scattered_core_positions'] == 32
    report = dict(schema=1, hardware_execution=False, source_sha256=dict(pei=HOB['PRODUCER_SHA'],
        smu=TOPOLOGY['SMU_SHA'], mp5=TOPOLOGY['MP5_SHA']), **counts,
        trace_sha256=trace.hexdigest(), same_hob_and_pm_slots_with_different_command_ranks=True,
        same_hob_and_pm_slots_with_different_smt=True, matching_synthetic_inputs=True,
        same_boot_verified=False, physical_mapping_verified=False)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')
    print(f"Checked {counts['cases']} composed HOB/SMU cases, {counts['packets']} startup packets")


if __name__ == '__main__':
    main()

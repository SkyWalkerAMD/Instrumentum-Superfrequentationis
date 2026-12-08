#!/usr/bin/env python3
"""Replay the BIOS 2503 PEI core-status consumer and MP5 PM exporter offline."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import struct


PREVIOUS = runpy.run_path(str(Path(__file__).with_name('firmware-granite-hob-pm-slots.py')))
HOB, MAP, TOPOLOGY = (PREVIOUS[key] for key in ('HOB', 'SMU', 'TOPOLOGY'))
MP5 = MAP['H']
METADATA = PREVIOUS['study']('proof')['metadata']
u, x = HOB['u'], HOB['x']
CORE_ROWS, CORE_LOCAL, COMMON = 18, 8, 0x4b4
GUID = HOB['HOB_GUID']
PHIT = struct.pack('<HHI', 1, 0x38, 0) + bytes(48)
END = struct.pack('<HHI', 0xffff, 8, 0)
NON_GUID = struct.pack('<HHI', 0xb, 8, 0)


def hx(value):
    return f'0x{value:08x}'


def cstr(vm, address, limit):
    raw = bytes(vm.mem_read(address, limit))
    return raw[:raw.index(0)].decode('ascii')


def consumer(replay, records):
    """The actual GetHobList service, search, HOB copy and diagnostics."""
    image, allocator = replay.consumer, replay.allocator
    vm = HOB['vm_for'](image)
    allocator.install(vm)
    head, output = HOB['HOB'], HOB['OUTPUT']
    vm.mem_write(head, PHIT + b''.join(records) + END)
    sentinel = b'\xa5' * 0x400
    vm.mem_write(output, sentinel)
    vm.mem_write(HOB['IDTR'] - 4, struct.pack('<I', HOB['SERVICES']))
    vm.mem_write(HOB['SERVICES'], struct.pack('<I', allocator.base + 0x6700))
    vm.mem_write(HOB['SERVICES'] + 0x60, struct.pack('<I', head))
    vm.mem_write(HOB['STACK'] + 4, struct.pack('<I', output))
    assert struct.unpack_from('<I', allocator.memory, 0x6730)[0] == allocator.base + 0x32af
    visited, matched, labels = [], [], []
    native_count = 0

    def hook(cpu, address, size, _):
        nonlocal native_count
        if allocator.base <= address < allocator.base + len(allocator.memory):
            allocator.instruction(cpu, address, size, ((0x32af, 0x32bf),))
            return
        rva = image.instruction(cpu, address, size, ((0, len(image.memory)),))
        native_count += 1
        if rva in (0x1fbb, 0x42da):
            cpu.mem_write(cpu.reg_read(x.UC_X86_REG_EAX), struct.pack('<HI', 0x3ff, HOB['IDTR']))
            cpu.reg_write(x.UC_X86_REG_EIP, address + size)
        elif rva == 0x4328:
            tested = cpu.reg_read(x.UC_X86_REG_EDX) - 8
            assert bytes(cpu.mem_read(cpu.reg_read(x.UC_X86_REG_ECX), 16)) == GUID
            visited.append(tested - head)
        elif rva == 0x1fd3:
            result = cpu.reg_read(x.UC_X86_REG_EAX)
            if result:
                matched.append(result-head)
        elif rva == 0x3503:
            sp = cpu.reg_read(x.UC_X86_REG_ESP)
            dest, bound, fmt, target = struct.unpack('<IIII', cpu.mem_read(sp+4, 16))
            assert bound == 100 and cstr(cpu, fmt, 16) == 'CCD%d :'
            labels.append(dict(target=target, address=dest))
        elif rva == 0x2191:
            row = labels[-1]
            row['text'] = cstr(cpu, row.pop('address'), 100)
        elif rva == 0x21b7:
            cpu.emu_stop()

    vm.hook_add(u.UC_HOOK_CODE, hook)
    vm.emu_start(image.base + 0x1f7b, HOB['STOP'], count=100000)
    if not matched:
        assert vm.reg_read(x.UC_X86_REG_EIP) == HOB['STOP']
        assert vm.reg_read(x.UC_X86_REG_EAX) == 0x8000000e
        assert bytes(vm.mem_read(output, len(sentinel))) == sentinel
        return dict(status='EFI_NOT_FOUND', compared=visited, selected=None, rows=[],
                    non_fuse_excluded_count=None, unchanged_output_bytes=len(sentinel))
    assert vm.reg_read(x.UC_X86_REG_EIP) == image.base + 0x21b7
    return dict(status='consumed', compared=visited, selected=matched[0], rows=labels,
                non_fuse_excluded_count=vm.mem_read(output+8, 1)[0], native_instructions=native_count)


def pm_export(body, code, packet, selectors=None):
    """Follow original local sensor selection, accumulation, normalization and copy."""
    vm = MP5['Slice'](body, code)
    target, width, slot = packet[0], packet[0x11], packet[0x18]
    packet_address, = struct.unpack_from('<I', body, 0x18e38)
    destination, = struct.unpack_from('<I', packet, 0x3c)
    assert len(packet) == 0x70 and packet_address == 0x19d20 and destination == 0x15660
    # The SMU supplies the whole packet at this target-local address. The MP5
    # output code subsequently reads the width, slot and actual destination.
    for offset, value in enumerate(packet):
        vm.put(packet_address + offset, value, 1)
    MP5['seed_accumulation'](vm)
    acc, core_base = MP5['ACC'], MP5['CORE']
    # Give each target/local pair its own readings, including disabled cells.
    # Sensor conversion and the max of every group of three run in the image.
    for sensor in range(64):
        eighths = (20 + 32 * target) * 8 + sensor
        vm.put(0x12b44 + 4*sensor, ((392 + eighths) << 11) | (1 << 10))
        vm.putf(0x12c44 + 4*sensor, -100.0)
    if selectors is None:
        selectors = tuple(tuple(3*c+j for j in range(3)) for c in range(CORE_LOCAL))
    assert len(selectors) == CORE_LOCAL
    for c, indices in enumerate(selectors):
        assert len(indices) == 3 and all(0 <= index < 64 for index in indices)
        for j, index in enumerate(indices):
            vm.put(core_base + c*0x1bc + 0x84 + j, index, 1)
    vm.run(0x2c0e3, 0x2c15f)
    for c in range(8):
        expected = 20 + 32 * target + max(selectors[c])/8
        assert vm.getf(core_base + c*0x1bc + 0x28) == expected
    # One prior synthetic accumulator sample differentiates the other rows.
    # Row 2's prior sample uses the same per-local sensor value as the second.
    for i in range(156):
        previous = 80 + target*128 + i/8
        if 16 <= i < 24:
            previous = vm.getf(core_base + (i-16)*0x1bc + 0x28)
        vm.putf(acc+4*i, previous)
    vm.put(acc+0x270, 1)
    vm.run(0x2f370, 0x2f536)
    assert vm.get(acc+0x270) == 2
    vm.r['a1'] = 0x50000
    vm.run(0x2f54c, 0x2f565)
    assert vm.f['f0'] == 2 and vm.r['a2'] == width and vm.get(vm.r['a1']+4) == slot
    vm.f['f0'] = 0.5  # Exact reciprocal of the two synthetic accumulated samples.
    vm.run(0x2f568, 0x2f657)
    address_mask, = struct.unpack_from('<I', body, 0x18d58)
    mapped_base, = struct.unpack_from('<I', body, 0x19744)
    native_destination = mapped_base + 0x200 + (destination & address_mask)
    assert native_destination == 0x1315660
    words = {}
    for row in range(CORE_ROWS):
        for c in range(CORE_LOCAL):
            word_index = row*8*width + 8*slot + c
            word = vm.get(native_destination + 4*word_index)
            assert word == vm.get(acc + 4*(8*row+c))
            if row == 2:
                expected = 20 + 32*target + max(selectors[c])/8
                assert word == struct.unpack('<I', struct.pack('<f', expected))[0]
            words[COMMON+4*word_index] = word
    for row in range(12):
        index = 144*width + row*width + slot
        word = vm.get(native_destination + 4*index)
        assert word == vm.get(acc + 4 * (144 + row))
        words[COMMON + 4*index] = word
    assert len(words) == 156
    return words


def sample(replay, bodies, presence, masks, disabled, name, selectors=None):
    smu, scode, mp5, mcode = bodies
    raw = replay.produce(presence << 22, disabled, masks)
    readout = consumer(replay, [NON_GUID, raw])
    assert readout['selected'] == len(PHIT) + len(NON_GUID)
    state, command_table, details = MAP['initialize'](smu, scode, presence, masks, True)
    packets = TOPOLOGY['startup_packets'](smu, scode, presence, details['active_mask'],
                                         tuple(state.get(0x8198+2*t,2) for t in range(2)), MAP['Slice'])
    n = len(packets)
    metadata_entry, = struct.unpack_from('<I', smu, 0x6fa4 + 5 * 8)
    assert metadata_entry == 0x2d1a0
    metadata, _ = METADATA(smu, scode, metadata_entry, n, variant=0)
    alternative, _ = METADATA(smu, scode, metadata_entry, n, variant=1)
    assert metadata[1] == alternative[1] == COMMON + 4 * 156 * n
    assert metadata[0] != alternative[0]
    pm = bytearray(metadata[1])
    published = set()
    joined = []
    non_fuse = 0
    for packet, line in zip(packets, readout['rows'], strict=True):
        target, slot, width = packet[0], packet[0x18], packet[0x11]
        assert width == n and line['target'] == target
        words = pm_export(mp5, mcode, packet, selectors)
        assert published.isdisjoint(words)
        for offset, word in words.items():
            struct.pack_into('<I', pm, offset, word)
        published.update(words)
        tokens = []
        for local in range(CORE_LOCAL):
            status, = struct.unpack_from('<I',raw,24+0x74+4*(8*target+local))
            tokens.append((' x ', ' 1 ', ' 0 ')[status])
            non_fuse += status != 0
            off = COMMON + 4*(2*8*width + slot*8 + local)
            encoded = MAP['encoded'](True,0,target,0,local,0)
            selected = [idx for idx,v in enumerate(command_table) if v == encoded]
            joined.append(dict(target=target, pm_ccd_slot=slot, local_core=local, state=status,
                               row2_offset=off, row2_word=hx(words[off]), first_thread_command=selected))
        assert line['text'] == f'CCD{target} :' + ''.join(tokens)
    assert readout['non_fuse_excluded_count'] == non_fuse
    assert published == set(range(COMMON, len(pm), 4))
    return raw, bytes(pm), dict(
        name=name, presence=presence, raw_masks=masks, disabled_masks=disabled,
        pm_version=hx(metadata[0]), alternative_metadata_variant_version=hx(alternative[0]),
        consumer=readout, cells=joined,
        checked_export_words=len(published),
        hob_sha256=hashlib.sha256(raw).hexdigest(), pm_sha256=hashlib.sha256(pm).hexdigest())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('producer', 'consumer', 'allocator', 'smu', 'smu-study', 'mp5', 'mp5-study', 'output'):
        parser.add_argument('--' + name, required=True, type=Path)
    parser.add_argument('--examples', type=Path)
    args = parser.parse_args()
    if not __debug__:
        parser.error('original instruction replay requires assertions')
    images = [HOB['TeImage'](getattr(args, role), HOB[role.upper() + '_SHA'])
              for role in ('producer', 'consumer', 'allocator')]
    replay = HOB['Replay'](*images)
    smu, mp5 = args.smu.read_bytes(), args.mp5.read_bytes()
    bodies = (smu, TOPOLOGY['instructions'](args.smu_study, smu, TOPOLOGY['SMU_SHA']),
              mp5, TOPOLOGY['instructions'](args.mp5_study, mp5, TOPOLOGY['MP5_SHA']))
    cases = []
    if args.examples:
        args.examples.mkdir(parents=True, exist_ok=True)
    for name, present, masks, disabled in (
            ('single-target1', 2, (0, 0x80), (0, 0x01)),
            ('sparse-dual', 3, (0, 0x81), (0x44, 0x81)),
            ('first-has-upper-only', 3, (0x100, 0x81), (0x44, 0x81)),
            ('both-active', 3, (0x42, 0x81), (0x04, 0x10)),
            ('only-target0', 1, (1, 255), (0, 255))):
        raw, pm, case = sample(replay, bodies, present, masks, disabled, name)
        if args.examples:
            (args.examples / (name + '.hob')).write_bytes(raw)
            (args.examples / (name + '.pm')).write_bytes(pm)
        cases.append((raw, pm, case))
    original, single_pm, first = cases[0]
    dual, dual_pm, second = cases[1]
    assert first['cells'][7]['first_thread_command'] == [0]
    assert first['cells'][7]['pm_ccd_slot'] == 0 and first['cells'][7]['local_core'] == 7
    assert dual == cases[2][0] and dual_pm == cases[2][1]
    assert second['cells'][-1]['first_thread_command'] == [2]
    assert cases[2][2]['cells'][-1]['first_thread_command'] == [34]
    assert dual != cases[3][0] and dual_pm == cases[3][1]
    assert len(single_pm) == len(cases[4][1]) and single_pm != cases[4][1]

    # Retain the previous target-1 inputs and change only the three sensor
    # selectors. First use the actual 24 bytes of the MP5 data image, then
    # exchange the local 0 and 7 triplets in simulated RAM.
    selectors = []
    for local in range(CORE_LOCAL):
        offset = MP5['CORE'] + 0x1bc * local + 0x84
        selectors.append(tuple(mp5[offset:offset+3]))
    assert selectors[0] == (1, 2, 3) and selectors[7] == (42, 43, 44)
    exchanged = [selectors[7], *selectors[1:7], selectors[0]]
    selector_cases = []
    selector_buffers = []
    for name, sensor_indices in (('single-target1-image-selectors', selectors),
                                 ('single-target1-swapped-selectors', exchanged)):
        raw, pm, case = sample(replay, bodies, 2, (0, 0x80), (0, 1), name, sensor_indices)
        assert raw == original and case['consumer'] == first['consumer']
        assert [c['first_thread_command'] for c in case['cells']] == [
            c['first_thread_command'] for c in first['cells']]
        case['sensor_triplets'] = sensor_indices
        selector_cases.append(case)
        selector_buffers.append(pm)
        if args.examples:
            (args.examples / (name + '.hob')).write_bytes(raw)
            (args.examples / (name + '.pm')).write_bytes(pm)
    image_pm, swapped_pm = selector_buffers
    changed_words = [i for i in range(0, len(image_pm), 4) if image_pm[i:i+4] != swapped_pm[i:i+4]]
    assert changed_words == [0x4f4, 0x510]
    assert image_pm[0x4f4:0x4f8] == swapped_pm[0x510:0x514]
    assert image_pm[0x510:0x514] == swapped_pm[0x4f4:0x4f8]
    foreign = bytearray(original)
    foreign[8] ^= 1
    ordered = {}
    for name, records in (
            ('first_sparse', [NON_GUID, bytes(foreign), original, dual]),
            ('first_dual', [NON_GUID, bytes(foreign), dual, original]),
            ('no_matching_guid', [bytes(foreign), NON_GUID]),
            ('empty', [])):
        found = consumer(replay, records)
        selected = found['selected']
        if name.startswith('first'):
            assert selected == len(PHIT) + len(NON_GUID) + len(foreign)
            assert found['rows'] == (first if name == 'first_sparse' else second)['consumer']['rows']
        else:
            assert selected is None
        ordered[name] = found
        if args.examples:
            (args.examples / (name + '.hobs')).write_bytes(PHIT + b''.join(records) + END)
    report = dict(
        board='ASUS ProArt X870E-CREATOR WIFI', bios='2503', smu='98.84.0',
        physical_binding=False, same_boot_verified=False, executed_on_hardware=False,
        sources={k: HOB[k.upper() + '_SHA'] for k in ('producer', 'consumer', 'allocator')},
        smu_sha256=TOPOLOGY['SMU_SHA'], mp5_sha256=TOPOLOGY['MP5_SHA'],
        cases=[case for _, _, case in cases], selector_cases=selector_cases,
        changed_words_after_selector_swap=changed_words, ordered_lists=ordered,
        scope=['PEI producer and consumer and SMU startup share synthetic origin inputs.',
               'Sensor words, prior accumulated samples, exact reciprocal and PM common prefix are fixtures.',
               'Native lookup uses the PEI core service table. Consumer stops just after storing the count.',
               'Reported positions describe firmware storage and formatting-buffer contents.'])
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes((json.dumps(report, indent=2) + '\n').encode('utf-8'))
    print(f'Checked {len(cases)} PEI/SMU/MP5 configurations, {len(selector_cases)} sensor selections '
          f'and {len(ordered)} original HOB-list searches.')


if __name__ == '__main__':
    main()

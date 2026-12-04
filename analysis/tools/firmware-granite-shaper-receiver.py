#!/usr/bin/env python3
"""Replay the Shaper configuration save/restore slot and MP5 receiver matrix."""
import argparse
import hashlib
import itertools
import json
from pathlib import Path
import runpy
import struct


HERE = Path(__file__).parent
SHAPER = runpy.run_path(str(HERE / 'firmware-granite-curve-shaper.py'))
CONFIGURATION = runpy.run_path(str(HERE / 'firmware-granite-shaper-config.py'))
Slice = SHAPER['Slice']
CONFIG = CONFIGURATION['CONFIG_START']
SIZE = CONFIGURATION['CONFIG_BYTES']
MATRIX = SHAPER['MP5_STORED']
BUFFER = 0x90000
DIRECTORY = BUFFER + 0x20
FIRMWARE_FLAGS = 0xca70
SLOT = 5


def put_bytes(vm, address, payload):
    for index, value in enumerate(payload):
        vm.put(address + index, value, 1)


def read_bytes(vm, address, size):
    return bytes(vm.get(address + i, 1) for i in range(size))


def run_slot(vm, entry, events):
    caller = Slice(vm.body, vm.code)
    caller.ram = vm.ram
    caller.r.update(a1=0x4e000, a2=vm.r['a10'], a3=vm.r['a11'], a4=vm.r['a12'])
    assert (caller.r['a2'], caller.r['a3'], caller.r['a4']) == (CONFIG, SIZE, SLOT)

    def descriptor(c):
        mem = Slice(c.body, c.code)
        mem.ram = c.ram
        mem.r.update(a1=0x4d000, a2=c.r['a10'])

        def copy(m):
            raw = read_bytes(m, m.r['a10'], 12)
            kind, flags, length, source, destination = struct.unpack('<BBHII', raw)
            assert kind == 2 and flags in (4, 8) and length in (4, SIZE)
            if length == SIZE:
                assert (source == CONFIG) == (entry == 0x352f0)
                assert (destination == CONFIG) == (entry == 0x35384)
            data = read_bytes(m, source, length)
            put_bytes(m, destination, data)
            events.append((flags, length, source, destination))

        mem.run(0x34f30, None, hooks={0x3bb64: lambda _: None, 0x3b248: copy,
            0x01ce8: lambda m: events.append(('wait', m.r['a10'])), 0x3bc38: lambda _: None})
        c.trace.extend(mem.trace)

    try:
        caller.run(entry, None, budget=512, hooks={0x34f30: descriptor})
    finally:
        vm.trace.extend(caller.trace)


def persistence(body, code):
    trace = hashlib.sha256()
    for literal, value in ((0x11724, CONFIG), (0x1284c, FIRMWARE_FLAGS), (0x12850, FIRMWARE_FLAGS + 0x10)):
        assert struct.unpack_from('<I', body, literal)[0] == value
    assert code[0x3d4af]['text'] == 'call8 0x000352f0'
    assert code[0x3d5a3]['text'] == 'call8 0x00035384'
    assert code[0x3d5a6]['text'] == 'call8 0x0001fa28'
    cases = 0
    for existing, offset, pattern in itertools.product((False, True), (0x100, 0x1200), (0, 11, 127, 255)):
        vm = Slice(body, code)
        vm.r['a1'] = 0x50000
        next_free = 0x2900 if existing else offset
        control = (BUFFER, 0, 8, DIRECTORY, next_free, 0, 0)
        put_bytes(vm, FIRMWARE_FLAGS, struct.pack('<7I', *control))
        vm.put(DIRECTORY + 4 * SLOT, offset if existing else 0)
        vm.put(BUFFER + 8, 0x6000)
        payload = bytes((pattern + 31 * index) % 256 for index in range(SIZE))
        put_bytes(vm, CONFIG, payload)
        put_bytes(vm, BUFFER + offset - 1, b'\xa5' * (SIZE + 2))
        events = []
        vm.run(0x3d4a7, 0x3d4b2, hooks={0x352f0: lambda v: run_slot(v, 0x352f0, events)})
        first = (8, 4, DIRECTORY + 4 * SLOT, FIRMWARE_FLAGS + 0x14)
        saved = (4, SIZE, CONFIG, BUFFER + offset)
        expected = [first, ('wait', 2)]
        if not existing:
            expected.extend([(4, 4, FIRMWARE_FLAGS + 0x14, DIRECTORY + 4 * SLOT), ('wait', 2)])
        expected.extend([saved, ('wait', 2)])
        if not existing:
            expected.extend([(4, 4, FIRMWARE_FLAGS + 0x10, BUFFER + 8), ('wait', 2)])
        assert events == expected
        assert read_bytes(vm, BUFFER + offset - 1, SIZE + 2) == b'\xa5' + payload + b'\xa5'
        assert vm.get(DIRECTORY + 4 * SLOT) == offset and read_bytes(vm, CONFIG, SIZE) == payload
        assert vm.get(FIRMWARE_FLAGS + 0x10) == (next_free if existing else offset + SIZE)
        assert vm.get(FIRMWARE_FLAGS + 0x14) == offset + SIZE
        assert vm.get(FIRMWARE_FLAGS + 0x18) == BUFFER + offset
        assert vm.get(BUFFER + 8) == (0x6000 if existing else offset + SIZE)
        trace.update(json.dumps(events, separators=(',', ':')).encode())
        put_bytes(vm, CONFIG, bytes(SIZE))
        events.clear()
        vm.run(0x3d59b, 0x3d5a9, hooks={0x35384: lambda v: run_slot(v, 0x35384, events),
                                       0x1fa28: lambda _: events.append('post_restore')})
        assert events == [first, ('wait', 2), (8, SIZE, BUFFER + offset, CONFIG), ('wait', 2), 'post_restore']
        assert read_bytes(vm, CONFIG, SIZE) == payload
        trace.update(json.dumps(events, separators=(',', ':')).encode())
        trace.update(payload + struct.pack('<I?', offset, existing))
        cases += 1
    vm = Slice(body, code)
    vm.r['a1'] = 0x50000
    put_bytes(vm, FIRMWARE_FLAGS, struct.pack('<7I', BUFFER, 0, 8, DIRECTORY, 0x100, 0, 0))
    vm.put(DIRECTORY + 4 * SLOT, 0)
    put_bytes(vm, CONFIG, b'\xa5' * SIZE)
    events = []
    try:
        vm.run(0x3d59b, 0x3d5a6, hooks={0x35384: lambda v: run_slot(v, 0x35384, events)})
    except ValueError as error:
        assert str(error) == 'Bounded instruction budget exceeded' and vm.trace[-1] == 0x353c6
    else:
        raise AssertionError('Missing slot unexpectedly returned')
    assert events == [(8, 4, DIRECTORY + 4 * SLOT, FIRMWARE_FLAGS + 0x14), ('wait', 2)]
    assert read_bytes(vm, CONFIG, SIZE) == b'\xa5' * SIZE
    return dict(cases=cases, slot=SLOT, local_address=hex(CONFIG), bytes=SIZE,
                missing_slot_replay_budget_exhausted=True, descriptor_copy_and_wait_are_fixtures=True,
                post_restore_is_fixture=True, host_acquisition_verified=False, trace_sha256=trace.hexdigest())


def receiver(smu, smu_code, mp5, mp5_code):
    trace = hashlib.sha256()
    cases = full_before_commit = 0
    for start, received in itertools.product(range(0, 256, 17), range(6)):
        baseline = [(start + 19 * index) % 256 for index in range(15)]
        saved = [(start + 37 * index) % 256 for index in range(15)]
        vm = Slice(smu, smu_code)
        vm.r['a1'] = 0x50000
        put_bytes(vm, SHAPER['BASELINE'], baseline)
        put_bytes(vm, SHAPER['STORED'], saved)
        sent = []
        vm.run(0x2ab74, None, hooks={0x1d760: lambda v: sent.append((v.r['a10'], v.r['a11']))})
        assert len(sent) == 6 and sent[-1] == (0x47, 0x80)
        expected = [SHAPER['signed8'](base + SHAPER['clamp'](offset)) for base, offset in zip(baseline, saved)]
        original = [127 if value != 127 else -128 for value in expected]
        target = Slice(mp5, mp5_code)
        for tier in range(5):
            for point in range(3):
                target.putf(MATRIX + 4 * (5 * point + tier), original[3 * tier + point])
        for i, (message, word) in enumerate(sent[:received]):
            assert message == 0x47 and word & 255 == i
            assert SHAPER['mp5_apply'](mp5, mp5_code, word, target.ram) == ['ack']
        observed = read_bytes(target, MATRIX, 60)
        values = expected[:received * 3] + original[received * 3:]
        assert observed == struct.pack('<15f', *(values[3 * t + p] for p in range(3) for t in range(5)))
        full_before_commit += received == 5
        if received == 5:
            assert SHAPER['mp5_apply'](mp5, mp5_code, sent[-1][1], target.ram) == [
                'rebuild_fuse_plus_margin_model', 'rebuild_core_interpolations', 'ack']
            assert read_bytes(target, MATRIX, 60) == observed
        trace.update(observed)
        cases += 1
    return dict(cases=cases, full_match_without_commit=full_before_commit, matrix_bytes=60,
                matrix_order='little-endian binary32, index = 5*point+tier',
                rebuild_handlers_are_fixtures=True, applied_effects_verified=False, trace_sha256=trace.hexdigest())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('smu', 'smu-study', 'mp5', 'mp5-study', 'output'):
        parser.add_argument('--' + name, type=Path, required=True)
    args = parser.parse_args()
    smu, mp5 = args.smu.read_bytes(), args.mp5.read_bytes()
    topology = SHAPER['T']
    smu_code = topology['instructions'](args.smu_study, smu, topology['SMU_SHA'])
    mp5_code = topology['instructions'](args.mp5_study, mp5, topology['MP5_SHA'])
    report = dict(schema=1, hardware_execution=False,
                  sources={'smu': topology['SMU_SHA'], 'mp5': topology['MP5_SHA']},
                  persistence=persistence(smu, smu_code), receiver=receiver(smu, smu_code, mp5, mp5_code))
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')
    print(f"Checked {report['persistence']['cases']} Shaper persistence cases and {report['receiver']['cases']} receiver cases")


if __name__ == '__main__':
    main()

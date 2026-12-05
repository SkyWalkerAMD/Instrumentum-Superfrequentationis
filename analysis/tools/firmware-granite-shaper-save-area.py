#!/usr/bin/env python3
"""Replay the Granite SMU save-area directory and RSMU address reply offline."""
import argparse
import hashlib
import itertools
import json
from pathlib import Path
import runpy
import struct


RECEIVER = runpy.run_path(str(Path(__file__).with_name('firmware-granite-shaper-receiver.py')))
SHAPER, Slice = RECEIVER['SHAPER'], RECEIVER['Slice']
put_bytes, read_bytes = RECEIVER['put_bytes'], RECEIVER['read_bytes']
CONFIG, SIZE = RECEIVER['CONFIG'], RECEIVER['SIZE']
FLAGS, CACHE = RECEIVER['FIRMWARE_FLAGS'], RECEIVER['FIRMWARE_FLAGS'] + 0x18
DIRECTORY, DIRECTORY_SIZE, CURSOR = 0x80220, 0x800, 0x81560
FIRST_BLOCK, SLOT = CURSOR + 4, RECEIVER['SLOT']


def child_of(parent, stack, **registers):
    vm = Slice(parent.body, parent.code)
    vm.ram = parent.ram
    vm.r.update(a1=stack, **registers)
    return vm


def block(slot, length):
    return bytes((slot + 17 * i) & 255 for i in range(length))


def initialize(parent, base, reset, cursor):
    """Replay the mailbox 3 setup slice after its base mapping response."""
    caller = child_of(parent, 0x50000, a10=base)
    caller.put(0x82e4 + 0x19, int(not reset), 1)
    put_bytes(caller, base + DIRECTORY, b'\xa5' * DIRECTORY_SIZE)
    caller.put(base + CURSOR, cursor)
    events = []

    def init(v):
        registers = [v.r[f'a{i}'] for i in range(10, 15)]
        assert registers == [base, DIRECTORY, DIRECTORY_SIZE, CURSOR, int(reset)]
        vm = child_of(v, 0x51000, **{f'a{i}': x for i, x in enumerate(registers, 2)})

        def dma(d):
            kind, flags, length, start, end = struct.unpack('<BBHII', read_bytes(d, d.r['a10'], 12))
            assert kind == 2
            events.append((flags, length, start, end))
            if flags == 5:
                assert read_bytes(d, start, 4) == bytes(4)
                put_bytes(d, end, bytes(length))
            else:
                put_bytes(d, end, read_bytes(d, start, length))

        vm.run(0x1c40, None, hooks={0x34f30: dma})

    caller.run(0x1f322, 0x1f34e, hooks={0x1c40: init})
    assert tuple(caller.get(FLAGS + 4 * i) for i in range(5)) == (
        base, DIRECTORY, CURSOR, base + DIRECTORY, FIRST_BLOCK if reset else cursor)
    if reset:
        assert events == [(5, DIRECTORY_SIZE, 0x51000, base + DIRECTORY), (4, 4, FLAGS + 0x10, base + CURSOR)]
        assert read_bytes(caller, base + DIRECTORY, DIRECTORY_SIZE) == bytes(DIRECTORY_SIZE)
        assert caller.get(base + CURSOR) == FIRST_BLOCK
    else:
        assert events == [(8, 4, base + CURSOR, 0x51010)]
        assert read_bytes(caller, base + DIRECTORY, DIRECTORY_SIZE) == b'\xa5' * DIRECTORY_SIZE
        assert caller.get(base + CURSOR) == cursor
    return events


def transfer(parent, entry, directory, saved_order):
    src, length, slot = (parent.r[reg] for reg in ('a10', 'a11', 'a12'))
    child = child_of(parent, 0x51000, a2=src, a3=length, a4=slot)
    save = entry == 0x352f0
    data = block(slot, length)
    if save:
        put_bytes(child, src, data)
        saved_order.append(slot)

    def dma(v):
        kind, flags, count, start, end = struct.unpack('<BBHII', read_bytes(v, v.r['a10'], 12))
        assert kind == 2 and flags in (4, 8) and count in (4, length)
        put_bytes(v, end, read_bytes(v, start, count))

    child.run(entry, None, hooks={0x34f30: dma})
    target = child.get(FLAGS) + child.get(directory + slot * 4) if save else src
    assert read_bytes(child, target, length) == data


def save_blocks(parent, directory):
    vm = child_of(parent, 0x52000)
    order = []
    noop = lambda _: None
    vm.run(0x3d444, None, hooks={0x2e72c: noop, 0x3d10c: noop, 0x3d6d0: noop,
                                0x352f0: lambda v: transfer(v, 0x352f0, directory, order)})
    assert order == [0, 1, *range(4, 18)]


def route(body, code, mailbox, index, old_cache, reset, base, sample):
    vm = Slice(body, code)
    vm.r.update(a1=0x50000, a2=mailbox)
    table = struct.unpack_from('<I', body, 0x7eec + 4 * mailbox)[0]
    assert struct.unpack_from('<II', body, table + 8 * 0x75) == (0x3cf9c, 0x206)
    put_bytes(vm, 0x6abc, body[0x6abc:0x6ae0])
    argument, response = struct.unpack_from('<II', body, 0x6abc + 12 * mailbox)
    vm.put(argument, index)
    vm.put(response, 0)
    vm.put(CACHE, old_cache)
    callbacks = struct.unpack_from('<I', body, 0x12f20)[0]
    put_bytes(vm, callbacks, body[callbacks:callbacks + 24 * 4])

    def io(v, address):
        child = child_of(v, 0x53000, a2=v.r['a10'], a3=v.r['a11'])
        child.run(address, 0x153a if address == 0x14ec else None, hooks={})
        if address == 0x15dc:
            v.r['a10'] = child.r['a2']

    hooks = {entry: lambda v, address=entry: io(v, address) for entry in (0x15dc, 0x1580, 0x14ec)}
    if index >= 24:
        vm.run(0x3cf9c, None, hooks=hooks)
        assert vm.get(response) == 0xff and vm.get(argument) == index and vm.get(CACHE) == old_cache
        return [mailbox, index, old_cache, None, 0xff]

    vm.run(0x3cf9c, 0x3cfbb, hooks=hooks)
    callback = struct.unpack_from('<I', body, callbacks + index * 4)[0]
    assert vm.r['a8'] == callback
    ins = code[0x3cfbb]
    assert ins['text'] == 'callx8 a8' and bytes.fromhex(ins['bytes']) == body[0x3cfbb:0x3cfbe]
    reply = old_cache
    directory = base + DIRECTORY
    if index in (0, 1):
        initialize(vm, base, reset, FIRST_BLOCK + 24 * 0x800)
        if not reset:
            for slot in range(24):
                vm.put(directory + 4 * slot, FIRST_BLOCK + slot * 0x800)
    if index == 0:
        assert callback == 0x3d444
        save_blocks(vm, directory)
        start = vm.get(directory + 4 * SLOT)
        assert FIRST_BLOCK <= start <= vm.get(base + CURSOR) - SIZE
        assert read_bytes(vm, base + start, SIZE) == block(SLOT, SIZE)
        reply = old_cache or base + vm.get(directory)
        if not old_cache:
            assert reply != base + start and vm.get(directory) == FIRST_BLOCK
        if sample is not None:
            # Emit an offline fixture with file byte zero corresponding to the
            # synthetic save-area base and a complete written prefix.
            limit = vm.get(base + CURSOR)
            sample.write_bytes(bytes(vm.ram.get(base + offset, 0) for offset in range(limit)))
    if index == 1:
        assert callback == 0x3d590 and not reset
        put_bytes(vm, base + vm.get(directory + 4 * SLOT), block(SLOT, SIZE))
        child = child_of(vm, 0x52000)
        child.run(0x3d59b, 0x3d5a6, hooks={0x35384: lambda v: transfer(v, 0x35384, directory, [])})
        assert read_bytes(vm, CONFIG, SIZE) == block(SLOT, SIZE)
    # All other callbacks remain outside this proof.
    vm.run(0x3cfbe, None, hooks=hooks)
    assert vm.get(response) == 1 and vm.get(argument) == reply and vm.get(CACHE) == 0
    return [mailbox, index, old_cache, callback, reply]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('smu', 'study', 'output'):
        parser.add_argument('--' + name, type=Path, required=True)
    parser.add_argument('--example-area', type=Path)
    args = parser.parse_args()
    body = args.smu.read_bytes()
    source_sha = SHAPER['T']['SMU_SHA']
    code = SHAPER['T']['instructions'](args.study, body, source_sha)
    assert struct.unpack_from('<II', body, 0x770c) == (0x1f2f8, 6)
    assert struct.unpack_from('<I', body, 0x7ef8)[0] + 4 * 8 == 0x770c
    trace = hashlib.sha256()
    init_cases = 0
    for reset, base, next_free in itertools.product((False, True), (0x90000, 0x22000000), (FIRST_BLOCK, FIRST_BLOCK + 0x2800)):
        events = initialize(Slice(body, code), base, reset, next_free)
        trace.update(json.dumps([reset, base, next_free, events], separators=(',', ':')).encode())
        init_cases += 1
    cases = 0
    for mailbox, index, cache in itertools.product((1, 2), (*range(24), 24, 255, 0xffffffff), (0, 0x999000)):
        for reset in (False, True) if index == 0 else (False,):
            base = 0x90000
            sample = args.example_area if (mailbox, index, cache, reset) == (1, 0, 0, True) else None
            row = route(body, code, mailbox, index, cache, reset, base, sample)
            trace.update(json.dumps([reset, row], separators=(',', ':')).encode())
            cases += 1
    report = dict(schema=1, source_sha256=source_sha, hardware_execution=False,
                  initialization_cases=init_cases, dispatch_cases=cases,
                  directory_offset=DIRECTORY, directory_bytes=DIRECTORY_SIZE, cursor_offset=CURSOR,
                  first_data_offset=FIRST_BLOCK, shaper_slot=SLOT, shaper_bytes=SIZE,
                  cleared_cache_save_reply_is_first_slot=True, restore_replay_includes_only_shaper_slot=True,
                  base_mapping_and_dma_are_fixtures=True, slot2_and_slot3_subroutines_are_fixtures=True,
                  dispatcher_permission_verified=False, capture_origin_verified=False, hardware_readback_verified=False,
                  trace_sha256=trace.hexdigest())
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')
    print(f'Checked {init_cases} save-area initializations and {cases} indexed dispatches')


if __name__ == '__main__':
    main()

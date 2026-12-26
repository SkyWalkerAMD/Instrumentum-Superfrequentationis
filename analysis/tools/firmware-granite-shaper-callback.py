#!/usr/bin/env python3
"""Replay Granite's feature-bit-8 callback and configuration transfer tails.

The instruction listing is checked against the pinned SMU body. The replay
uses fixture RAM and stops at the firmware's transport and service boundaries.
"""
import argparse
import hashlib
import itertools
import json
from pathlib import Path
import runpy
import struct


HERE = Path(__file__).parent
SAVE_AREA = runpy.run_path(str(HERE / 'firmware-granite-shaper-save-area.py'))
RECEIVER = SAVE_AREA['RECEIVER']
SHAPER, Slice = SAVE_AREA['SHAPER'], SAVE_AREA['Slice']
put_bytes, read_bytes, child_of = SAVE_AREA['put_bytes'], SAVE_AREA['read_bytes'], SAVE_AREA['child_of']
shift64 = runpy.run_path(str(HERE / 'firmware-granite-map-inputs.py'))['shift64']

FEATURE = 8
DISPATCH, CALLBACK, REBUILD = 0x1def8, 0x29b94, 0x2ab74
GATE = 0x82fd
CONFIG, SIZE = RECEIVER['CONFIG'], RECEIVER['SIZE']
BASELINE, STORED = SHAPER['BASELINE'], SHAPER['STORED']


def dispatch(vm, mask, callback):
    # The dispatcher reads 55 callback slots beginning at table+0x20.
    table = struct.unpack_from('<I', vm.body, 0x11584)[0]
    end = table + 0x20 + 55 * 4
    put_bytes(vm, table, vm.body[table:end])
    assert vm.get(table + 0x20 + 4 * FEATURE) == CALLBACK
    state = 0x61000
    vm.put(0x8b34, state)
    vm.put(state + 1, 0xa5, 1)
    vm.r.update(a1=0x50000, a2=mask, a3=0)

    def right_shift(v):
        low, high, trace = shift64(v.body, v.code, 0x3f858, v.r['a10'], v.r['a11'], v.r['a12'])
        v.r.update(a10=low, a11=high)
        v.trace.extend(trace)

    def invoke(v):
        assert v.r['a10'] == CALLBACK and v.get(state + 1, 1) == FEATURE
        callback(v)

    vm.run(DISPATCH, None, hooks={0x3f858: right_shift, CALLBACK: invoke})
    assert vm.trace.count(0x1df1a) == int(bool(mask))
    assert vm.get(state + 1, 1) == 0xff


def init_case(body, code, mask, gate, request, notify):
    vm = Slice(body, code)
    for start, size in ((0x8000, 0x400), (0xae30, 0x180), (0x96a0, 4),
                        (0x11208, 8), (CONFIG, SIZE), (0x6814, 4)):
        put_bytes(vm, start, bytes(size))
    vm.put(GATE, gate, 1)
    vm.put(0x8304, int(notify), 1)
    vm.put(0xae6b, int(notify), 1)
    vm.put(CONFIG + 0x8a, request, 2)
    vm.putf(0x1120c, 0.125)
    baseline = bytes(range(15))
    offsets = bytes((31, 0xce, 127)) * 5
    put_bytes(vm, BASELINE, baseline)
    put_bytes(vm, STORED, offsets)
    emitted, events = [], []

    def rebuild(caller):
        shaper = child_of(caller, 0x4d000)
        shaper.run(REBUILD, None, hooks={0x1d760: lambda v: emitted.append((v.r['a10'], v.r['a11']))})
        caller.trace.extend(shaper.trace)

    def read_fuse(v):
        assert v.r['a11'] in (4, 8)
        v.r['a10'] &= 7  # Synthetic reply derived from the requested fuse field.

    def send_config(v):
        assert (v.r['a10'], v.r['a11'], v.r['a12']) == (0x32, v.r['a1'], 6)
        events.append(0x32)

    def callback(caller):
        frame = child_of(caller, 0x4f000)
        frame.run(CALLBACK, None, hooks={
            0x1e22c: read_fuse, 0x1d3e4: send_config,
            0x2a410: lambda _: events.append(0x2a410), REBUILD: rebuild,
            0x1d6fc: lambda v: events.append(v.r['a10']),
            0x2bde4: lambda _: None, 0x21120: lambda _: None,
            0x1dd8c: lambda v: events.append(v.r['a10']),
        })
        caller.trace.extend(frame.trace)

    dispatch(vm, mask, callback)
    rebuilt = bool(mask and gate == 0)
    assert vm.trace.count(CALLBACK) == int(bool(mask)) and vm.trace.count(REBUILD) == int(rebuilt)
    assert vm.get(0xae6a, 1) == int(bool(mask))
    expected_events = []
    if mask:
        if rebuilt and notify:
            expected_events.append(0x67)
        expected_events.append(0x32)
        if rebuilt:
            expected_events.append(0x2a410)
        expected_events.extend((0x21, 0x22, 0x24))
        if notify:
            expected_events.append(0x2f)
    assert events == expected_events

    expected_messages = []
    if rebuilt:
        for tier in range(5):
            values = [(baseline[3 * tier + point] + offset) & 255 for point, offset in enumerate((30, -50, 30))]
            expected_messages.append((0x47, int.from_bytes(bytes([tier, *values]), 'little')))
        expected_messages.append((0x47, 0x80))
    assert emitted == expected_messages
    assert read_bytes(vm, STORED, 15) == (bytes((30, 0xce, 30)) * 5 if rebuilt else offsets)
    assert read_bytes(vm, BASELINE, 15) == baseline
    return dict(mask=mask, gate=gate, request=request, notify=notify, emitted=emitted, events=events)


def transfer_case(body, code, source, force_control, gate):
    vm = Slice(body, code)
    for start, size in ((0x8000, 0x400), (0x8c30, 0x100), (0x11108, 12),
                        (0xc598, 0x40), (0x134a0, 0x24)):
        put_bytes(vm, start, bytes(size))
    vm.put(GATE, gate, 1)
    vm.put(0x8304, int(force_control), 1)
    payload = bytearray(SIZE)
    payload[BASELINE - CONFIG:STORED - CONFIG + 15] = bytes(range(30))
    events = []

    def post_transfer(caller):
        post = child_of(caller, 0x4d000)
        services = (0x1e51c, 0x1e410, 0x20d6c, 0x20de4, 0x20e18, 0x31788, 0x32f78)
        hooks = {entry: lambda _, entry=entry: events.append(entry) for entry in services}
        post.run(0x1fa28, None, hooks=hooks)
        caller.trace.extend(post.trace)

    if source == 'host_upload':
        RECEIVER['CONFIGURATION']['prepare_payload'](vm, payload, True)
        vm.run(0x1f9c6, None, hooks={0x1fa28: post_transfer, 0x14ec: lambda v: events.append(v.r['a11'])})
        assert events == ([0x1e51c, 0x1e410, 0x32f78, 1] if force_control else [0x1e51c, 0x32f78, 1])
    else:
        base, directory, flags, slot = (RECEIVER[key] for key in ('BUFFER', 'DIRECTORY', 'FIRMWARE_FLAGS', 'SLOT'))
        offset = 0x100
        put_bytes(vm, flags, struct.pack('<7I', base, 0, 8, directory, offset + SIZE, 0, 0))
        vm.put(directory + 4 * slot, offset)
        put_bytes(vm, base + offset, payload)
        put_bytes(vm, CONFIG, b'\xa5' * SIZE)

        def restore(v):
            descriptors = []
            RECEIVER['run_slot'](v, 0x35384, descriptors)
            assert descriptors == [(8, 4, directory + 4 * slot, flags + 0x14), ('wait', 2),
                                   (8, SIZE, base + offset, CONFIG), ('wait', 2)]
            events.append(slot)

        vm.r['a1'] = 0x50000
        vm.run(0x3d59b, 0x3d5a9, hooks={0x35384: restore, 0x1fa28: post_transfer})
        assert events == [slot, 0x1e51c, 0x32f78]
    assert vm.trace.count(0x1fa28) == 1 and set(vm.trace).isdisjoint((DISPATCH, CALLBACK, REBUILD))
    assert vm.get(GATE, 1) == gate
    assert read_bytes(vm, BASELINE, 30) == bytes(range(30))
    return dict(source=source, force_control=force_control, gate=gate, events=events)


def direct_call_closure(functions, root):
    """Follow listed direct call instructions, recording boundaries of the static check."""
    visited, pending = set(), [root]
    indirect_calls, external_branches, incomplete = [], [], []
    while pending:
        entry = pending.pop()
        if entry in visited:
            continue
        visited.add(entry)
        function = functions[entry]
        if function['instructions_truncated'] or function['bad_instruction_truncation']:
            incomplete.append(function['entry'])
        instructions = function['instructions']
        addresses = {int(ins['address'], 16) for ins in instructions}
        for ins in instructions:
            op, _, operands = ins['text'].partition(' ')
            if op.startswith('callx'):
                indirect_calls.append(ins['address'])
            elif op.startswith('call'):
                pending.append(int(operands, 16))
            elif op.startswith(('j', 'b', 'loop')):
                target = operands.split(',')[-1]
                if op == 'jx' or (target.startswith('0x') and int(target, 16) not in addresses):
                    external_branches.append((ins['address'], ins['text']))
    assert visited.isdisjoint((DISPATCH, CALLBACK, REBUILD))
    return dict(functions=len(visited), indirect_call_sites=sorted(indirect_calls),
                untraversed_branches=sorted(external_branches), incomplete_listings=sorted(incomplete),
                rebuild_reached_by_listed_direct_calls=False)


def gate_producers(body, code):
    table, count = (struct.unpack_from('<I', body, base + 4 * 3)[0] for base in (0x7eec, 0x7f5c))
    assert table == 0x76ec and count == 0x33
    assert struct.unpack_from('<II', body, table + 8 * 9) == (0x1fd20, 6)
    argument_table = struct.unpack_from('<I', body, 0xc34)[0]
    slot_entry = argument_table + 12 * 3
    argument_address = struct.unpack_from('<I', body, slot_entry)[0]
    rows = []
    for word in (0, 0xffffffff, *(1 << bit for bit in range(32))):
        vm = Slice(body, code)
        vm.r.update(a1=0x50000, a2=3)
        vm.put(slot_entry, argument_address)
        vm.put(argument_address, word)
        vm.put(GATE, 0xff, 1)

        def read_argument(caller):
            assert caller.r['a10'] == 3
            reader = child_of(caller, 0x4f000, a2=caller.r['a10'])
            reader.run(0x15dc, None, hooks={})
            caller.r['a10'] = reader.r['a2']
            caller.trace.extend(reader.trace)

        vm.run(0x1fd20, 0x1fd61, hooks={0x15dc: read_argument})
        assert vm.get(GATE, 1) == ((word >> 16) & 1)
        rows.append([word, vm.get(GATE, 1)])

    reset = Slice(body, code)
    put_bytes(reset, GATE - 1, b'\xa5\xff\x5a')
    reset.run(0x3ce56, 0x3ce60)
    assert read_bytes(reset, GATE - 1, 3) == b'\xa5\x00\x5a'
    return dict(mailbox_slot=3, selector='0x09', table_flags=6, handler='0x1fd20',
                argument_reader='0x15dc', argument_input_bit=16, gate_store='0x1fd5e',
                argument_cases=len(rows), rows=rows, reset_function='0x3cd78',
                reset_store='0x3ce5d', reset_value=0,
                host_transport_verified=False)


def gate_branch(body, code):
    """Observe the first instruction executed after the callback tests each byte."""
    assert struct.unpack_from('<I', body, 0x11528)[0] + 0x19 == GATE
    assert code[0x29ba5]['text'] == 'bnez a8,0x00029c3f'
    permits_rebuild = []
    for raw in range(256):
        vm = Slice(body, code)
        vm.r['a1'] = 0x50000
        vm.put(GATE, raw, 1)
        # Each stop is one instruction beyond the expected successor. Record
        # the PC actually fetched, before either path calls a service.
        vm.run(CALLBACK, 0x29bab if raw == 0 else 0x29c41)
        branch, successor = vm.trace[-2:]
        assert branch == 0x29ba5 and successor in (0x29ba8, 0x29c3f)
        permits_rebuild.append(successor == 0x29ba8)
    assert permits_rebuild == [True] + [False] * 255
    return dict(cases=len(permits_rebuild), branch='0x29ba5', rebuild_path='0x29ba8',
                bypass_path='0x29c3f', permits_rebuild_by_raw_byte=permits_rebuild)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('smu', 'study', 'output'):
        parser.add_argument('--' + name, type=Path, required=True)
    args = parser.parse_args()
    if not __debug__:
        parser.error('Run without -O to enable the byte and behavior checks')
    body = args.smu.read_bytes()
    topology = SHAPER['T']
    sha = topology['SMU_SHA']
    code = topology['instructions'](args.study, body, sha)
    assert struct.unpack_from('<I', body, 0x6908)[0] == CALLBACK
    assert code[0x1df1a]['text'] == 'callx8 a10'
    for address in (0x3d0e4, 0x1e0f2, 0x1e0f8):
        assert code[address]['text'] == 'call8 0x0001def8'
    init = [init_case(body, code, *case) for case in
            itertools.product((0, 1 << FEATURE), (0, 1, 0xff), (0, 1200), (False, True))]
    transfer = [transfer_case(body, code, *case) for case in
                itertools.product(('host_upload', 'restore_slot5'), (False, True), (0, 1))]
    gate = gate_producers(body, code)
    functions = {int(f['entry'], 16): f for f in json.loads(args.study.read_text(encoding='utf-8'))['functions']}
    assert code[0x3ce5d] in functions[0x3cd78]['instructions']
    closures = {hex(root): direct_call_closure(functions, root) for root in (0x1fa28, 0x1f9a4, 0x3d590)}
    trace = json.dumps([init, transfer], separators=(',', ':')).encode()
    report = dict(
        schema=1, source_sha256=sha, hardware_execution=False,
        execution='Byte-checked Xtensa instruction replay on synthetic RAM and service replies',
        feature_bit_index=FEATURE, callback_slot='0x6908', callback_entry=hex(CALLBACK),
        gate_address=hex(GATE), startup_dispatch_call='0x3d0e4', deferred_dispatch_calls=['0x1e0f2', '0x1e0f8'],
        callback_cases=len(init), transfer_cases=len(transfer), init=init, transfer=transfer,
        trace_sha256=hashlib.sha256(trace).hexdigest(), gate_producers=gate,
        gate_branch=gate_branch(body, code), direct_call_closures=closures,
        fixtures=['configuration, feature mask, mailbox argument and fuse values',
                  'buffer readiness, mapping, descriptor copy, wait and lock services',
                  'callback services and outgoing transport; post-transfer service callees'],
        actual_runtime_baseline_verified=False, physical_device_effect_verified=False,
    )
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')
    print(f"Checked {len(init)} callback cases, {len(transfer)} transfer tails, "
          f"{gate['argument_cases']} gate words and {report['gate_branch']['cases']} raw gate values")


if __name__ == '__main__':
    main()

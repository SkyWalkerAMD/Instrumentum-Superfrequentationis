#!/usr/bin/env python3
"""Replay the reference SMU's feature-mask scheduler on synthetic state."""
import argparse
import hashlib
import itertools
import json
from pathlib import Path
import runpy
import struct


HERE = Path(__file__).resolve().parent
MAP = runpy.run_path(str(HERE / 'firmware-granite-map-inputs.py'))
Slice, shift64 = MAP['Slice'], MAP['shift64']
STATE, STATUS_POINTER, STATUS = 0x68c8, 0x8b34, 0x61000
MODE, REGISTER, SENTINEL = 0x8197, 0x3210064, 0x80000000
EVENTS, CLOCK = 0x132a4, 0x32001e0
ENABLE, DISABLE = 0x1def8, 0x1df30
MASK64 = (1 << 64) - 1


def child(parent, *args):
    vm = Slice(parent.body, parent.code)
    vm.ram = parent.ram
    vm.r['a1'] = parent.r['a1'] - 0x400
    for n, value in enumerate(args, 2):
        vm.r[f'a{n}'] = value
    return vm


def machine(body, code, current=0, add=0, remove=0):
    vm = Slice(body, code)
    vm.r['a1'] = 0x50000
    vm.put(STATE, current, 8)
    vm.put(STATE + 0x10, add, 8)
    vm.put(STATE + 0x18, remove, 8)
    for offset in range(0x20, 0x1d8, 4):
        vm.put(STATE + offset, struct.unpack_from('<I', body, STATE + offset)[0])
    vm.put(STATUS_POINTER, STATUS)
    vm.put(STATUS, 0xffff, 2)
    return vm


def callbacks(body, entry, mask):
    offset = 0x20 if entry == ENABLE else 0xfc
    table = struct.unpack_from('<55I', body, STATE + offset)
    return [(i, target) for i, target in enumerate(table) if target and mask & (1 << i)]


def walk(parent, entry):
    """Follow all 55 original shifts and indirect calls up to callback entry."""
    lo, hi = parent.r['a10'], parent.r['a11']
    vm = child(parent, lo, hi)
    mask = lo | hi << 32
    observed = []

    def shift(v):
        result_lo, result_hi, _ = shift64(v.body, v.code, 0x3f858, v.r['a10'], v.r['a11'], v.r['a12'])
        v.r.update(a10=result_lo, a11=result_hi)

    def record(v):
        index = v.r['a4']
        if entry == ENABLE:
            assert v.get(STATUS + 1, 1) == index
        observed.append((index, v.r['a10']))

    hooks = {target: record for _, target in callbacks(vm.body, entry, MASK64)}
    hooks[0x3f858] = shift
    vm.run(entry, None, hooks=hooks)
    assert observed == callbacks(vm.body, entry, mask)
    assert vm.get(STATUS + 1, 1) == 0xff
    return observed


def digest(rows):
    return hashlib.sha256(json.dumps(rows, separators=(',', ':')).encode()).hexdigest()


def startup_cases(body, code):
    rows = []
    for mask in (0, *(1 << i for i in range(64)), MASK64):
        vm = machine(body, code, mask, MASK64, MASK64)
        calls = []

        def dispatch(v):
            assert v.r['a10'] | v.r['a11'] << 32 == mask
            calls.extend(walk(v, ENABLE))

        vm.run(0x3d0dd, 0x3d0e7, hooks={ENABLE: dispatch})
        assert 0x3d0e4 in vm.trace
        assert calls == callbacks(body, ENABLE, mask)
        assert vm.get(STATE, 8) == mask
        rows.append([mask, calls])
    return dict(cases=len(rows), dispatch_call='0x3d0e4', mask_source='0x68c8',
                callback_slots_scanned=55, trace_sha256=digest(rows))


def queue_cases(body, code):
    table, count = (struct.unpack_from('<I', body, addr)[0] for addr in (0x7eec, 0x7f5c))
    assert table == 0x6c0c and count > 4
    assert struct.unpack_from('<4I', body, table + 3 * 8) == (0x1e154, 6, 0x1e1a8, 0x206)
    low, high = (struct.unpack_from('<I', body, addr)[0] for addr in (0x115a0, 0x115a4))
    allowed = low | high << 32
    assert allowed == 0xff8800380160017f
    rows = []
    for entry, restrictive, word in itertools.product((0x1e154, 0x1e1a8), (0, 1),
                                                      (0, *(1 << i for i in range(64)), MASK64)):
        previous = 0x40a5000080000001
        vm = machine(body, code, 0xfedc76, previous, previous)
        vm.put(0x8304, restrictive, 1)
        vm.put(0x62000, word, 8)
        vm.r['a2'] = 0
        waits, replies = [], []

        def argument(v):
            assert v.r['a10'] == 0
            v.r['a10'] = 0x62000

        vm.run(entry, None, hooks={0x1608: argument, 0x1de0c: lambda v: waits.append(v.r['a10']),
                                  0x14ec: lambda v: replies.append((v.r['a10'], v.r['a11']))})
        adding = entry == 0x1e154
        accepted = word & allowed if adding and restrictive else word
        assert waits == ([1] if accepted else []) and replies == [(0, 1)]
        assert vm.get(STATE, 8) == 0xfedc76
        assert vm.get(STATE + 0x10, 8) == (previous | accepted if adding else previous)
        assert vm.get(STATE + 0x18, 8) == (previous if adding else previous | accepted)
        rows.append([entry, restrictive, word, accepted, waits])
    return dict(cases=len(rows), firmware_mailbox=0, add_selector=3, remove_selector=4,
                filtered_add_mask=hex(allowed), trace_sha256=digest(rows))


def register_events(vm):
    def initialize(v):
        # Replay the table fill between the interrupt-level save and restore.
        child(v).run(0x1ddb2, 0x1ddc1)

    def register(v):
        child(v, v.r['a10'], v.r['a11']).run(0x1dd8c, None, hooks={})

    vm.run(0x1dddc, None, hooks={0x1ddac: initialize, 0x1dd8c: register})
    registered = [vm.get(EVENTS + 4 * i) for i in range(0x35)]
    assert registered[0x32] == 0x1e0a8
    return registered


def deferred(vm):
    requests = []
    selected = []

    def normalize(v):
        child(v).run(0x1df6c, None, hooks={})

    def dispatch(entry, v):
        mask = v.r['a10'] | v.r['a11'] << 32
        call_site = v.trace[-1]
        requests.append([call_site, mask])
        selected.extend((entry, index, target) for index, target in walk(v, entry))

    vm.run(0x1e0a8, None, hooks={0x1df6c: normalize, ENABLE: lambda v: dispatch(ENABLE, v),
                                 DISABLE: lambda v: dispatch(DISABLE, v)})
    return requests, selected


def poll(vm):
    registered = register_events(vm)
    vm.put(CLOCK, 1234)
    vm.put(0x82e4 + 0x14, 0, 1)
    vm.put(EVENTS + 0x1b0, 0)
    slots, result = [], []

    def event(v):
        index = v.get(STATUS, 1)
        assert registered[index] == v.r['a8']
        slots.append(index)
        if index == 0x32:
            result.append(deferred(child(v)))

    hooks = {address: event for address in registered}
    hooks.update({0x3bb64: lambda _: None, 0x3bc38: lambda _: None})
    vm.run(0x1dcf4, None, hooks=hooks)
    assert slots == list(range(0x35)) and vm.get(STATUS, 1) == 0xff
    assert vm.get(EVENTS + 0x1b0) == 1 and len(result) == 1
    return result[0]


def transitions(body, code):
    six, eight = 1 << 6, 1 << 8
    low = (0, six, eight, six | eight)
    rows = []
    repeated = []
    for mode, register in ((0, 0), (1, SENTINEL), (1, SENTINEL | 1)):
        for current, add, remove in itertools.product(low, repeat=3):
            # Also exercise accepted bits above the low word and outside the 55 callbacks.
            for high in (0, (1 << 32) | (1 << 63)):
                old, pending, dropping = current | high, add | high, remove | high
                vm = machine(body, code, old, pending, dropping)
                vm.put(MODE, mode, 1)
                vm.put(REGISTER, register)
                requests, selected = poll(vm)
                if pending & six and not (old | pending) & eight:
                    pending &= ~six
                if dropping & eight and old & six:
                    dropping |= six
                filtered = mode != 0 and register != SENTINEL
                adding_mask = pending & ~old if filtered else pending
                dropping_mask = (old | pending) & dropping
                expected_requests = []
                if pending:
                    expected_requests.append([0x1e0f2 if filtered else 0x1e0f8, adding_mask])
                if dropping:
                    expected_requests.append([0x1e130, dropping_mask])
                assert requests == expected_requests
                expected_calls = [(entry, i, target) for entry, mask in
                                  ((ENABLE, adding_mask), (DISABLE, dropping_mask))
                                  for i, target in callbacks(body, entry, mask)]
                assert selected == expected_calls
                final = (old | pending) & ~dropping
                assert vm.get(STATE, 8) == final
                assert vm.get(STATE + 0x10, 8) == vm.get(STATE + 0x18, 8) == 0
                rows.append([mode, register, old, add | high, remove | high, requests, selected, final])
                if (current, add, remove, high) == (eight, eight, 0, 0):
                    repeated.append(dict(mode_byte=mode, register=hex(register),
                                         callbacks=[hex(target) for _, _, target in selected],
                                         final_current=hex(final)))
    return dict(cases=len(rows), polling_slots=53, scheduler_polling_index=50,
                feature8_enable_target='0x29b94', feature8_disable_target='0x29e2c',
                mode_byte=hex(MODE), comparison_register=hex(REGISTER), sentinel=hex(SENTINEL),
                repeated_feature8_request=repeated, trace_sha256=digest(rows))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('smu', 'study', 'output'):
        parser.add_argument('--' + name, type=Path, required=True)
    args = parser.parse_args()
    if not __debug__:
        parser.error('Run without -O to enable the byte and behavior checks')
    body = args.smu.read_bytes()
    sha = MAP['T']['SMU_SHA']
    code = MAP['T']['instructions'](args.study, body, sha)
    assert [struct.unpack_from('<I', body, STATE + base + 32)[0] for base in (0x20, 0xfc)] == [0x29b94, 0x29e2c]
    report = dict(schema=1, source_sha256=sha, startup=startup_cases(body, code),
                  queuing=queue_cases(body, code), deferred=transitions(body, code),
                  fixtures=['feature state and status pointer', 'mode byte, peripheral word and clock',
                            'request transport, wait boundary, unrelated polling slots and feature callback bodies'],
                  host_transport_verified=False, hardware_execution=False)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')
    print(f"Checked {report['startup']['cases']} startup masks, {report['queuing']['cases']} queue requests "
          f"and {report['deferred']['cases']} deferred transitions")


if __name__ == '__main__':
    main()

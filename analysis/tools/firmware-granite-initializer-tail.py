#!/usr/bin/env python3
"""Complete the pinned SMU topology initializer without hardware execution.

Original tail and register-wrapper instructions execute on synthetic RAM.
Peripheral reads/writes are callbacks. An independently replayed APOB route
tests (and rejects) a proposed common-register bridge; it does not create a
PM/APIC/physical identity from matching firmware target numbers.
"""
import argparse
import hashlib
import itertools
import json
from pathlib import Path
import runpy
import struct

HERE = Path(__file__).parent
B = runpy.run_path(str(HERE / 'firmware-granite-slot-binding.py'))
R = runpy.run_path(str(HERE / 'firmware-granite-register-targets.py'))
T, Slice = B['T'], B['Slice']
SELECTORS = (0x20370100, 0x20371100)
BASES = (0x20000000, 0x20800000)


def tail(body, code, vm, prior):
    """Continue an initialized VM, or an explicit standalone tail fixture."""
    assert vm.r['a2'] == B['TARGETS']
    active = vm.get(B['TARGETS'] + 2, 2)
    before = dict(vm.ram)
    bank = {BASES[t] + (s & 0x3fffff): prior[t][i]
            for t in range(2) for i, s in enumerate(SELECTORS)}
    initial_bank = dict(bank)
    events = []
    seen = set()

    def register(entry):
        def invoke(v):
            target, selector = v.r['a10'], v.r['a11']
            assert target in (0, 1) and selector in SELECTORS
            child = Slice(body, code)
            child.ram = v.ram
            child.r.update(a1=0x60000, a2=target, a3=selector, a4=v.r['a12'])

            def read(c):
                bus, address, mode = (c.r[f'a{i}'] for i in (10, 11, 12))
                assert (bus, address, mode) == (0, BASES[target] + (selector & 0x3fffff), 2)
                events.append(['read', target, selector, address, bank[address]])
                c.r['a10'] = bank[address]

            def write(c):
                bus, address, value, mode, flags = (c.r[f'a{i}'] for i in range(10, 15))
                assert (bus, address, mode, flags) == (0, BASES[target] + (selector & 0x3fffff), 2, 0)
                events.append(['write', target, selector, address, value])
                bank[address] = value

            child.run(entry, None, hooks={0x2b70: read, 0x2be4: write})
            seen.update(child.trace)
            if entry == 0x1db30:
                v.r['a10'] = child.r['a2']
        return invoke

    start = len(vm.trace)
    vm.run(0x1eafc, None, hooks={0x1db30: register(0x1db30),
                              0x1db50: register(0x1db50)})
    seen.update(vm.trace[start:])
    assert vm.ram == before, 'Tail changed core lists, remapping, or synthetic RAM'
    expected = []
    for target in range(2):
        if active & (1 << target):
            for operation in ('read', 'write'):
                for i, selector in enumerate(SELECTORS):
                    value = prior[target][i] | (3 if operation == 'write' else 0)
                    expected.append([operation, target, selector,
                                     BASES[target] + (selector & 0x3fffff), value])
    assert events == expected
    for address, value in bank.items():
        target = int(address >= BASES[1])
        assert value == (initial_bank[address] | (3 if active & (1 << target) else 0))
    return events, seen


def standalone_cases(body, code):
    values = (0, 1, 2, 3, 4, 0x80, 0x100, 0xffff, 0x80000000, 0xfffffffc, 0xffffffff)
    trace = hashlib.sha256()
    cases = calls = 0
    seen = set()
    for active, first, second in itertools.product(range(4), values, values):
        vm = Slice(body, code)
        vm.r.update(a1=0x50000, a2=B['TARGETS'])
        vm.put(B['TARGETS'] + 2, active, 2)
        for target, base in enumerate(BASES):
            vm.put(B['TARGETS'] + 0x14 + 4 * target, base)
        prior = ((first, second), (second ^ 0xa5a5a5a5, first ^ 0x5a5a5a5a))
        events, visited = tail(body, code, vm, prior)
        seen.update(visited)
        trace.update(json.dumps([active, prior, events], separators=(',', ':')).encode())
        cases += 1
        calls += len(events)
    return dict(cases=cases, register_callbacks=calls,
                original_instructions=len(seen), trace_sha256=trace.hexdigest())


def composed_initializer_cases(body, code):
    masks = (0, 1, 0x80, 0x81, 0x100, 0x8000, 0xffff)
    trace = hashlib.sha256()
    cases = empty_core_active_cases = 0
    examples = []
    for present, first, second, smt in itertools.product(range(4), masks, masks, (0, 1)):
        vm, remap, initialized = B['initialize'](body, code, present, [first, second], smt)
        prior = ((0xfffffffc, 0x80000000), (0x12345678, 0xa5a5a5a5))
        events, _ = tail(body, code, vm, prior)
        assert [vm.get(B['MAP'] + 2 * i, 2) for i in range(64)] == remap
        empty_core_active_cases += any(
            present & (1 << t) and m and not (m & 255)
            for t, m in enumerate((first, second)))
        record = dict(presence=present, masks=[first, second], smt=smt,
                      active_mask=initialized['active_mask'],
                      core_records=initialized['core_records'], events=events)
        trace.update(json.dumps(record, sort_keys=True, separators=(',', ':')).encode())
        cases += 1
        if (present, first, second, smt) in ((3, 0, 0x81, 1), (3, 0x100, 0x80, 1),
                                           (2, 0, 0x8000, 0), (0, 0xffff, 0xffff, 1)):
            examples.append(record)
    return dict(cases=cases, nonzero_high_byte_but_no_low_byte_core_cases=empty_core_active_cases,
                remap_unchanged=True, examples=examples, trace_sha256=trace.hexdigest())


def provider_comparison(provider):
    replay = R['Replay'](provider, 'a')
    route_by_id = {}
    read_registers = set()
    for stored_id, prefix in itertools.product(range(255), (1, 2)):
        data = R['H']['records']((stored_id,), (0,), (7,), (1, prefix - 1))
        status, events = replay.run(data, prior=0, core=0, thread=0)
        assert status == 0 and len(events) == 2
        register = events[0][2]
        assert events[1] == ('write', 0, register, 1)
        read_registers.add(register)
        route_by_id[stored_id] = register
    tail_registers = {b + (s & 0x3fffff) for b in BASES for s in SELECTORS}
    assert not read_registers & tail_registers
    aliases = [[i, route_by_id[i]] for i in range(255)
               if route_by_id[i] in (0x203c0020, 0x20bc0020)]
    assert aliases == [[0, 0x203c0020], [1, 0x20bc0020],
                       [64, 0x203c0020], [65, 0x20bc0020]]
    return dict(cases=replay.cases, distinct_register_coordinates=len(read_registers),
                tail_registers=sorted(tail_registers), common_registers=[],
                reference_target_block_aliases=aliases,
                trace_sha256=replay.trace.hexdigest(),
                same_register_hypothesis_rejected=True,
                different_offsets_do_not_prove_different_physical_targets=True,
                other_initialization_paths_not_excluded=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('smu', 'study', 'provider-a', 'output'):
        parser.add_argument('--' + name, type=Path, required=True)
    args = parser.parse_args()
    body = args.smu.read_bytes()
    code = T['instructions'](args.study, body, T['SMU_SHA'])
    assert tuple(struct.unpack_from('<I', body, a)[0] for a in (0x11640, 0x11644)) == SELECTORS
    assert tuple(struct.unpack_from('<I', body, B['TARGETS'] + 0x14 + t * 4)[0]
                 for t in range(2)) == BASES
    assert R['u'].__version__ == '2.1.4'
    sha = R['H']['PROVIDERS']['a'][0]
    provider = R['H']['image'](args.provider_a, sha)
    result = dict(schema=1, hardware_execution=False,
                  source_sha256={'smu': T['SMU_SHA'], 'provider_a': sha},
                  smu_initializer_tail_entry='0x1eafc',
                  standalone=standalone_cases(body, code),
                  composed_initializer=composed_initializer_cases(body, code),
                  apob_comparison=provider_comparison(provider),
                  peripheral_replies_and_write_effects_are_fixtures=True,
                  no_apob_record_read_by_initializer_tail=True,
                  apob_record_origin_verified=False, runtime_provider_verified=False,
                  physical_mapping_verified=False, pm_slot_mapping_verified=False,
                  os_cpu_mapping_verified=False, runtime_write_enabled=False,
                  limits='Original tail and register wrappers complete the previously stopped initializer. '
                  'Only the two initialized firmware targets and their nonzero low-16 core masks select '
                  'two OR-3 register updates. Provider A uses a distinct register offset and aliases '
                  'group IDs; no field-level connection to its APOB core ordinal is established. '
                  'All registers and topology records are synthetic, and neither peripheral effects '
                  'nor other firmware paths are tested.')
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(result, indent=2) + '\n', encoding='utf-8')
    print(json.dumps({k: ({a: b for a, b in v.items() if a != 'examples'}
                         if k == 'composed_initializer' else v) for k, v in result.items()}))


if __name__ == '__main__':
    main()

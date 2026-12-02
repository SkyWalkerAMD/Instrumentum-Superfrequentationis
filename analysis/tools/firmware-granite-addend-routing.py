#!/usr/bin/env python3
"""Trace two Granite model addends from selector input to the three composites."""
import argparse
import hashlib
import itertools
import json
from pathlib import Path
import runpy
import struct


HERE = Path(__file__).parent
T = runpy.run_path(str(HERE / 'firmware-granite-topology.py'))
H = runpy.run_path(str(HERE / 'firmware-granite-semantics.py'))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('smu', 'study', 'output'):
        parser.add_argument('--' + name, type=Path, required=True)
    args = parser.parse_args()
    body = args.smu.read_bytes()
    code = T['instructions'](args.study, body, T['SMU_SHA'])
    cases, instructions = 0, set()
    trace = hashlib.sha256()
    zero_ram = dict.fromkeys(range(0x8000, 0xd800), 0)
    for before, select, presence, first, second in itertools.product(
            (0, 1, 32, 255), range(16), (0, 1, 2, 3), (0.0, 0.25, 8.0), (0.0, 0.5, 4.0)):
        selected = select if select < 2 else before
        vm = H['Slice'](body, code)
        vm.ram = zero_ram.copy()
        vm.r['a1'] = 0x50000
        vm.put(0xf885a08c, 0x800003c3 | select << 2)
        vm.put(0x8170, before, 1)
        vm.run(0x1e3c0, 0x1e3e7)
        assert vm.get(0x8170, 1) == selected
        vm.r.update(a2=0xa3ec, a10=0)
        vm.putf(0xac2c + 4 * selected, first)
        vm.putf(0xac64 + 4 * selected, second)
        vm.run(0x28b62, 0x28b8e)
        assert (vm.getf(0xa6fc), vm.getf(0xa704)) == (first, second)

        # Fixed denominator; SVI source, aggregate records and other terms are
        # zero so the two routed sources can be identified independently.
        vm.put(0x8172, 2, 1)
        vm.put(0x8188, presence)
        for address, value in ((0xac44, 1.0), (0xac48, 2.0), (0xac4c, 3.0)):
            vm.putf(address, value)
        cache_calls = []

        def cache_boundary(caller):
            cache_calls.append((caller.r['a10'], caller.r['a11']))

        vm.run(0x27ed4, 0x27f4f, hooks={0x3534: cache_boundary})
        assert cache_calls == [(0xa1c0, 0x1c8)] and vm.f['f13'] == 2.0
        vm.f['f12'] = 0.5
        vm.run(0x27f52, 0x28064)
        output = tuple(vm.getf(address) for address in (0xa388, 0xa38c, 0xa390))
        assert output == (first + second, first + second, second), (selected, first, second, output)
        trace.update(struct.pack('<4B5f', before, select, presence, selected, first, second, *output))
        instructions.update(vm.trace)
        cases += 1
    report = dict(schema=1, source_sha256=T['SMU_SHA'], hardware_execution=False,
                  cases=cases, reached_instructions=len(instructions),
                  selector_address='0xf885a08c', selector_bits='5:2',
                  snapshot_sources=['0xac2c + 4*selector', '0xac64 + 4*selector'],
                  composite_effects={'0xa388': [1, 1], '0xa38c': [1, 1], '0xa390': [0, 1]},
                  finite_dyadic_inputs=True, read_words_and_tables_are_fixtures=True,
                  cache_maintenance_and_reciprocal_are_fixtures=True, new_physical_units={},
                  trace_sha256=trace.hexdigest())
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')
    print(f'Checked {cases} Granite model addend routes')


if __name__ == '__main__':
    main()

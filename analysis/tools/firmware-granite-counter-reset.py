#!/usr/bin/env python3
"""Replay the two MP5 CCD row-6 counter baseline tracks on synthetic memory."""
import argparse
import hashlib
import itertools
import json
from pathlib import Path
import runpy
import struct


TOOLS = Path(__file__).resolve().parent
T = runpy.run_path(str(TOOLS / 'firmware-granite-topology.py'))
S = runpy.run_path(str(TOOLS / 'firmware-granite-semantics.py'))
C = runpy.run_path(str(TOOLS / 'firmware-granite-counter-reference.py'))
Slice, f32 = C['ObservedSlice'], S['f32']
BASE, CONFIG, TIMER, COUNTER, AUX = (C[k] for k in ('BASE', 'CONFIG', 'TIMER', 'COUNTER', 'AUX'))
MASK, CORE, STRIDE = 0xffffffff, S['CORE'], 0x1bc
ROW6, INTERNAL_RATE = 0x128a8, 0x128cc


def hardware_words(vm, timer, counter, auxiliary=0):
    for address, value in ((TIMER, timer), (COUNTER, counter), (AUX, auxiliary)):
        vm.put(address, value & MASK)


def prime(vm, active=True):
    vm.r['a2'] = 0
    vm.run(0x2d698, 0x2d6b4 if active else None, hooks={0x26820: C['accessor']})
    if active:
        assert vm.code[0x2d6b4]['text'] == 'rsil a12,0x2'
        assert vm.code[0x2d6e0]['text'] == 'wsr a12,PS'
        vm.run(0x2d6b7, 0x2d6e0)
        vm.run(0x2d6e3, None, hooks={})


def reset(vm, active=True):
    # Run the original caller with its register window intact around the call.
    # The shared interpreter does not rotate windows, so preserve its registers.
    def call_prime(caller):
        assert caller.r['a10'] == 0
        previous_regs = caller.r.copy()
        prime(caller, active)
        caller.r = previous_regs

    vm.run(0x2d6e8, None, hooks={0x2d698: call_prime})


def consume(vm, elapsed):
    vm.run(0x2cae8, 0x2cb33)
    assert vm.r['a4'] == elapsed and vm.f['f9'] == f32(elapsed)
    assert vm.code[0x2cb33]['text'] == 'recip0.s f2,f9'
    vm.f['f2'] = f32(1 / elapsed)
    vm.run(0x2cb36, 0x2cb6a)
    return vm.getf(ROW6)


def seed(body, code, active=1, block3=0, block4=0):
    vm = Slice(body, code)
    vm.ram = dict.fromkeys(range(BASE, BASE + 0x400), 0)
    S['seed_accumulation'](vm)
    for off, value in ((0, active), (3, block3), (4, block4), (0x1d, 0)):
        vm.put(CONFIG + off, value, 1)
    vm.put(0x12e3b, 1, 1)
    vm.putf(0x12e18, 1.0)
    vm.putf(0x1302c, 65536)
    for off in (0x380, 0x384, 0x388, 0x38c, 0x394, 0x398, 0x39c, 0x3a0, 0x3a8, 0x3ac, 0x3b0):
        vm.put(BASE + off, 0xdead0000 + off)
    return vm


def expect_rate(count, ticks, consumer):
    scale = f32(0.1)
    count, inv = f32(count), f32(1 / ticks)
    if consumer:
        return f32(f32(count * scale) * inv)
    return f32(count * f32(inv * scale))


def check_reset(body, code, trace, instructions):
    mismatches = wraps = cases = 0
    example = None
    for timer, base_counter, elapsed, delta, (width, ordinal), samples in itertools.product(
            (0, 0xfffffff0), (0, 1, 64, 0xfffffff0), (8, 32), (1, 8, 32),
            ((1, 0), (2, 0), (2, 1)), (1, 2)):
        vm = seed(body, code)
        hardware_words(vm, timer, base_counter, 29)
        reset(vm)
        assert [vm.get(CORE + core * STRIDE + 0x120) for core in range(8)] == [timer] * 8
        assert (vm.get(0x1289c), vm.get(0x128a4)) == (timer, 0)
        assert (vm.get(0x12898), vm.get(0x128a0)) == (0xdead0380, 0xdead0388)
        assert (vm.get(0x128b0), vm.get(0x128ac), vm.get(0x128b4)) == (timer, base_counter, 29)
        assert all(vm.get(address) == 0 for address in (0x128b8, 0x128c0, 0x128c4, 0x128c8))
        assert vm.peripheral_reads == [(TIMER, timer), (TIMER, timer), (COUNTER, base_counter), (AUX, 29)]
        first_counter = (base_counter + delta) & MASK
        observed_rows = []
        for sample in range(1, samples + 1):
            C['snapshot'](vm, 1.0, (timer + sample * elapsed) & MASK,
                          (base_counter + sample * delta) & MASK, 29, True)
            assert vm.get(0x128bc) == elapsed
            internal = vm.getf(INTERNAL_RATE)
            row = consume(vm, elapsed)
            assert internal == expect_rate(delta, elapsed, False)
            assert row == expect_rate(first_counter if sample == 1 else delta, elapsed, True)
            vm.run(0x2f370, 0x2f536)
            observed_rows.append(row)
            if sample == 1:
                mismatches += int(row != internal)
                if example is None and row != internal and base_counter == 64:
                    example = dict(timer_ticks=elapsed, reset_counter=base_counter,
                                   first_counter=first_counter, true_delta=delta,
                                   row6=row, internal_rate=internal)
        output = S['export_snapshot'](vm, width, ordinal)
        expected = f32(f32(sum(observed_rows)) / samples)
        assert output[144 + 6] == expected
        trace.update(struct.pack('<4I3Bf', timer, base_counter, elapsed, delta, width, ordinal, samples, expected))
        instructions.update(vm.trace)
        wraps += int(timer + samples * elapsed > MASK or base_counter + samples * delta > MASK)
        cases += 1
    return dict(cases=cases, first_window_differences=mismatches, wrapping_cases=wraps,
                second_window_recovers_in_fixtures=True, example=example)


def check_primer_gates(body, code, trace, instructions):
    cases = 0
    for active, blocked3, blocked4 in itertools.product((0, 1), repeat=3):
        if active and not blocked3 and not blocked4:
            continue
        vm = seed(body, code, active, blocked3, blocked4)
        hardware_words(vm, 8, 71, 39)
        before = vm.ram.copy()
        prime(vm, False)
        assert vm.ram == before and not vm.peripheral_reads
        trace.update(bytes((active, blocked3, blocked4)))
        instructions.update(vm.trace)
        cases += 1
    return cases


def check_transition(body, code, trace, instructions):
    cases = differences = 0
    for start, first, skipped, last, count in itertools.product(
            (0, 0xfffffff0), (8, 32), (0, 16, 64), (8, 32), (1, 8, 32)):
        powers = (8, 16, 32, 64, 128)
        if first + last not in powers or first + skipped + last not in powers:
            # Keep every reciprocal denominator a power of two so no claims
            # depend on the real reciprocal approximation.
            continue
        vm = seed(body, code)
        # Begin with both viewpoints synchronized before the transition.
        for address in (0x12898, 0x1289c, 0x128b0):
            vm.put(address, start)
        for address in (0x128a0, 0x128a4, 0x128ac, 0x128b4, 0x128b8, 0x128c0, 0x128c4, 0x128c8):
            vm.put(address, 0)
        hardware_words(vm, (start + first) & MASK, count)

        def before_transition(caller):
            assert (caller.r['a10'], caller.r['a11']) == (0, 0)
            previous_regs = caller.r.copy()
            C['snapshot'](caller, 1.0, (start + first) & MASK, count, 0, False)
            caller.r = previous_regs

        def transition_fixture(caller):
            assert caller.r['a10'] == 0
            # The transition can consume time, and its real effect on counters
            # is out of scope. Independently supplied words distinguish the
            # two software intervals without emulating peripheral programming.
            hardware_words(caller, start + first + skipped, count + (count if skipped else 0))

        def after_transition(caller):
            assert caller.r['a10'] == 0
            previous_regs = caller.r.copy()
            prime(caller)
            caller.r = previous_regs

        vm.run(0x2a1f3, 0x2a20a,
               hooks={0x2d59c: before_transition, 0x27b54: transition_fixture, 0x2d698: after_transition})
        assert vm.get(0x128b8) == first
        assert vm.get(0x128c0) == count
        assert vm.get(0x128b0) == (start + first + skipped) & MASK
        final_count = count * (2 + bool(skipped))
        C['snapshot'](vm, 1.0, (start + first + skipped + last) & MASK, final_count, 0, True)
        assert vm.get(0x128bc) == first + last
        row = consume(vm, first + skipped + last)
        assert row == expect_rate(final_count, first + skipped + last, True)
        internal = vm.getf(INTERNAL_RATE)
        assert internal == expect_rate(2 * count, first + last, False)
        assert (row != internal) == bool(skipped)
        differences += bool(skipped)
        trace.update(struct.pack('<5I2f', start, first, skipped, last, count, row, internal))
        instructions.update(vm.trace)
        cases += 1
    return dict(cases=cases, differences=differences)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ('mp5', 'study', 'output'):
        parser.add_argument('--' + key, type=Path, required=True)
    args = parser.parse_args()
    body = args.mp5.read_bytes()
    code = T['instructions'](args.study, body, T['MP5_SHA'])
    assert code[0x2e441]['text'] == 'call8 0x0002d6e8'
    trace = hashlib.sha256()
    instructions = set()
    reset_results = check_reset(body, code, trace, instructions)
    gate_count = check_primer_gates(body, code, trace, instructions)
    transition = check_transition(body, code, trace, instructions)
    report = dict(schema=1, source_sha256=T['MP5_SHA'], study_sha256=hashlib.sha256(args.study.read_bytes()).hexdigest(),
                  reset_entry='0x2d6e8', reset_caller_call='0x2e441', prime_entry='0x2d698',
                  transition_call_sequence='0x2a1f3..0x2a207', reset_composition=reset_results,
                  primer_rejection_cases=gate_count, transition_composition=transition,
                  reached_instructions=len(instructions), trace_sha256=trace.hexdigest(),
                  hardware_execution=False, reciprocal_results_are_fixtures=True,
                  aperture_words_and_transition_are_fixtures=True, new_physical_units={})
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')
    print(f"{reset_results['cases']} reset/export cases, {gate_count} primer gate cases, {transition['cases']} transition cases")


if __name__ == '__main__':
    main()

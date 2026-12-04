#!/usr/bin/env python3
"""Relate Granite CCD counter acquisition to its software frequency reference.

Original instructions run against synthetic RAM. Reciprocal results and the
interrupt boundary are explicit fixtures; no timer frequency or event identity
is inferred from a numeric comparison with the GHz frequency model.
"""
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
Slice, f32 = H['Slice'], H['f32']
BASE, CONFIG, TIMER, COUNTER, AUX = 0x12518, 0x7820, 0x32001c0, 0x187f134, 0x187f14c
MASK = 0xffffffff


class ObservedSlice(Slice):
    def __init__(self, body, code):
        super().__init__(body, code)
        self.peripheral_reads = []

    def get(self, address, size=4):
        value = super().get(address, size)
        if address in (TIMER, COUNTER, AUX):
            assert size == 4
            self.peripheral_reads.append((address, value))
        return value


def accessor(caller):
    child = Slice(caller.body, caller.code)
    child.r['a2'] = caller.r['a10']
    child.run(0x26820, None, hooks={})
    caller.r['a10'] = child.r['a2']
    caller.trace.extend(child.trace)


def snapshot(vm, model, now, counter, auxiliary, latch):
    vm.putf(BASE + 0x364, model)
    for address, value in ((TIMER, now), (COUNTER, counter), (AUX, auxiliary)):
        vm.put(address, value)
    vm.r.update(a2=0, a3=int(latch))
    vm.run(0x2d59c, 0x2d5b9, hooks={0x26820: accessor})
    # RSIL/WSR only delimit the omitted interrupt-delivery model. Unlike a
    # register read, masking interrupts is not evidence of coherent sampling.
    assert vm.code[0x2d5b9]['text'] == 'rsil a9,0x2'
    assert vm.code[0x2d690]['text'] == 'wsr a9,PS'
    vm.run(0x2d5bc, 0x2d652 if latch else 0x2d690)
    if latch:
        assert vm.f['f4'] > 0 and vm.f['f15'] > 0
        vm.f['f2'] = f32(1 / vm.f['f4'])
        vm.run(0x2d655, 0x2d65b)
        vm.f['f1'] = f32(1 / vm.f['f15'])
        vm.run(0x2d65e, 0x2d690)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ('mp5', 'study', 'output'):
        parser.add_argument('--' + key, type=Path, required=True)
    args = parser.parse_args()
    body = args.mp5.read_bytes()
    code = T['instructions'](args.study, body, T['MP5_SHA'])
    word = lambda at: struct.unpack_from('<I', body, at)[0]
    assert word(0x1961c) == 0x41200000  # 10.0f
    assert word(0x18dd8) == 0x3dcccccd  # 0.1f
    assert word(0x18d90) == 0x3e800000  # 0.25f
    assert word(0x194e0) == BASE and word(0x18e58) + 0x334 == COUNTER
    assert word(0x18d88) + 0x3c0 == TIMER
    cases = truncations = wrapped = gate_cases = 0
    trace, reached = hashlib.sha256(), set()
    for elapsed, model, delta, extra, enabled, prior in itertools.product(
            (1, 8, 64), (0.125, 1.0, 4.0), (1, 4, 16), (0, 4, 16), (0, 1), (0, 0xfffffff0)):
        vm = ObservedSlice(body, code)
        vm.ram = dict.fromkeys(range(BASE, BASE + 0x400), 0)
        for offset, value in ((0, 1), (3, 0), (4, 0), (0x1d, enabled)):
            vm.put(CONFIG + offset, value, 1)
        for offset in (0x398, 0x394, 0x39c, 0x380, 0x384, 0x388, 0x38c):
            vm.put(BASE + offset, prior)
        # First capture accumulates but must not replace the latched values.
        snapshot(vm, model, (prior + elapsed) & MASK, (prior + delta) & MASK,
                 (prior + extra) & MASK, False)
        assert (vm.get(BASE + 0x380), vm.get(BASE + 0x388)) == (prior, prior)
        # A changing model distinguishes per-sample truncation/accumulation
        # from evaluating only the last model over the complete interval.
        second_model = model + 0.125
        snapshot(vm, second_model, (prior + 2 * elapsed) & MASK,
                 (prior + 2 * delta) & MASK, (prior + 2 * extra) & MASK, True)
        total_time, total_count = 2 * elapsed, 2 * delta
        reference_counts = int(elapsed * model * 10) + int(elapsed * second_model * 10)
        factor = f32(f32(1 / total_time) * f32(0.1))
        rate = f32(total_count * factor)
        reference = f32(reference_counts * factor)
        ratio = (2 * extra if enabled else 0) / total_count
        corrected = min(reference, f32(rate + f32(reference * ratio) * 0.25))
        observed = tuple(vm.getf(BASE + offset) for offset in (0x3b4, 0x3b8, 0x3bc, 0x3c0))
        assert observed == (rate, reference, ratio, corrected), (observed, rate, reference, ratio, corrected)
        assert all(vm.get(BASE + off) == 0 for off in (0x3a0, 0x3a8, 0x3ac, 0x3b0))
        assert vm.get(BASE + 0x3a4) == total_time
        assert vm.peripheral_reads == [
            (address, (prior + multiplier * step) & MASK)
            for multiplier in (1, 2)
            for address, step in ((TIMER, elapsed), (COUNTER, delta), (AUX, extra))]
        # Continue through the actual CCD row-6 consumer. Adjacent row-8
        # reconstruction inputs are zero fixtures, not event definitions.
        vm.put(0x12e3b, 1, 1)
        vm.putf(0x12e18, 1.0)
        vm.run(0x2cae8, 0x2cb33)
        assert vm.r['a4'] == total_time
        vm.f['f2'] = f32(1 / total_time)
        vm.run(0x2cb36, 0x2cb6a)
        assert vm.getf(0x128a8) == rate
        trace.update(struct.pack('<4I2B6f', elapsed, delta, extra, prior, enabled,
                                 int(reference_counts != elapsed * (model + second_model) * 10),
                                 model, second_model, *observed))
        truncations += int(reference_counts != elapsed * (model + second_model) * 10)
        wrapped += int(prior + 2 * max(elapsed, delta, extra) > MASK)
        reached.update(vm.trace)
        cases += 1
    for active, blocked3, blocked4 in itertools.product((0, 1), repeat=3):
        if active and not blocked3 and not blocked4:
            continue
        vm = ObservedSlice(body, code)
        vm.r.update(a2=0, a3=1)
        for off, value in ((0, active), (3, blocked3), (4, blocked4)):
            vm.put(CONFIG + off, value, 1)
        before = vm.ram.copy()
        vm.run(0x2d59c, None, hooks={0x26820: accessor})
        assert vm.ram == before and not vm.peripheral_reads
        reached.update(vm.trace)
        gate_cases += 1
    report = dict(schema=1, hardware_execution=False,
        source_sha256=T['MP5_SHA'], study_sha256=hashlib.sha256(args.study.read_bytes()).hexdigest(),
        acquisition_cases=cases, captured_samples=2 * cases, gate_cases=gate_cases,
        truncation_cases=truncations, wrapping_cases=wrapped, reached_instructions=len(reached),
        producer='0x2d59c', consumer='0x2cae8..0x2cb6a',
        reference_source='0x1287c', reference_source_kind='previously traced GHz frequency model',
        timer='0x32001c0', counter='0x187f134', gated_auxiliary_counter='0x187f14c',
        reference_counts='sum(trunc(float32(float32(uint32(timer_delta) * model) * 10.0f)))',
        observed_rate='float32(accumulated_counter_delta * float32(reciprocal(elapsed) * 0.1f))',
        ccd_row6_equal_in_test_domain=True, numeric_scale_comparison_is_not_physical_calibration=True,
        peripheral_words_are_fixtures=True, reciprocal_results_are_fixtures=True,
        interrupt_delivery_and_atomicity_verified=False, counter_event_verified=False,
        timer_hz_verified=False, new_physical_units={}, trace_sha256=trace.hexdigest())
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')
    print(f'Checked {cases} Granite counter/reference captures and {gate_cases} disabled gates')


if __name__ == '__main__':
    main()

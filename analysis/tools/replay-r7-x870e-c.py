#!/usr/bin/env python3
"""Replay Granite per-core and per-target counter acquisition, collection and PM scatter."""
import argparse
from collections import Counter
import hashlib
import json
from pathlib import Path
import runpy
import struct
from zipfile import ZipFile


TOOLS = Path(__file__).resolve().parent
ROOT = TOOLS.parents[1]
R4 = runpy.run_path(str(TOOLS / 'firmware-granite-r4-target-rows.py'))
REFERENCE = runpy.run_path(str(TOOLS / 'firmware-granite-counter-reference.py'))
RESET = runpy.run_path(str(TOOLS / 'firmware-granite-counter-reset.py'))
ORIGINAL = runpy.run_path(str(TOOLS / 'check-r4-evidence.py'))
EXTRACT = runpy.run_path(str(TOOLS / 'firmware-granite-input.py'))
H, T = R4['MP5'], R4['TOPOLOGY']
CORE, ACC, f32 = H['CORE'], H['ACC'], H['f32']
BASE, CONFIG, TIMER, COUNTER, AUX = (REFERENCE[k] for k in ('BASE', 'CONFIG', 'TIMER', 'COUNTER', 'AUX'))
MASK = 0xffffffff
STRIDE = 0x1bc
COMMON = 0x4b4
QUIRK = 'x870e_mp5_core_counter_recovery_averages_gated_zero'
LISTING_SHA = {'mp5': '08135dd0d1359241fbd0b8cd8c1ecaf3e98fa4c5de3f1fcf94f85516a82ab7bf',
               'smu': 'b9e0f8988b389633b4591f2bf30192a367df9b90c9121e9dcc45b8f719b5a7f1'}


def sha(data):
    return hashlib.sha256(data).hexdigest()


def word(value):
    return f'0x{R4["bits"](value):08x}'


def address(row, slot, width, ordinal):
    if row == 6:
        return COMMON + 4 * ((144 + row) * width + ordinal)
    return COMMON + 4 * (8 * row * width + 8 * ordinal + slot)


class CounterVM(H['Slice']):
    """The three peripheral replies are scalar fixtures, outside the local RAM map."""

    def __init__(self, body, code):
        super().__init__(body, code)
        self.replies = {}
        self.reads = []

    def put(self, address, value, size=4):
        if address in (TIMER, COUNTER, AUX):
            assert size == 4
            self.replies[address] = value & MASK
        else:
            super().put(address, value, size)

    def get(self, address, size=4):
        if address in self.replies:
            assert size == 4
            self.reads.append((address, self.replies[address]))
            return self.replies[address]
        return super().get(address, size)


def descriptor_table(body):
    entries = []
    for slot in range(8):
        offset = 0x15c00 + (slot % 2) * 0x180 + (slot // 2) * 0x60
        flags, size, source, dest = struct.unpack_from('<4I', body, offset)
        assert (flags, size, source, dest) == (
            0x08500000, 120, 0x160010c + 0x20000 * slot, CORE + STRIDE * slot + 0x138)
        entries.append(dict(local_slot=slot, descriptor=hex(offset), source=hex(source),
                            destination=hex(dest), byte_count=size,
                            core4_response_address=hex(source + 40), core12_response_address=hex(source + 48)))
    return entries


def app_witness(linux_zip, windows):
    with ZipFile(linux_zip) as archive:
        elf = archive.read('octool-linux/octool')
    rows = {}
    for key, raw, pc, dest in (('elf', elf, 0x259a7f, 0x15d0914),
                               ('windows', windows.read_bytes(), 0x71a74, 0xf99770)):
        image = ORIGINAL['Source'](key, raw)
        lea = image.read(pc, 7)
        assert lea[:3] in (b'\x48\x8d\x35', b'\x48\x8d\x15')
        assert pc + 7 + struct.unpack_from('<i', lea, 3)[0] == dest
        assert image.read(dest, 14) == b'CPPC Max Freq\0'
        rows[key] = dict(sha256=sha(raw), pm_monitor_lea_rva=hex(pc), bytes=lea.hex(),
                         label_rva=hex(dest), label='CPPC Max Freq')
    return rows


def initial_state(body, code, wrapped):
    vm = CounterVM(body, code)
    vm.ram = dict.fromkeys(range(CORE, BASE + 0x400), 0)
    H['seed_accumulation'](vm)
    vm.put(CONFIG, 1, 1)
    for offset in (3, 4, 0x1d):
        vm.put(CONFIG + offset, 0, 1)
    vm.put(0x19cf0 + 0x15, 0, 1)
    vm.put(0x12e3b, 1, 1)
    vm.putf(0x12e18, 1)
    start = 0xfffffff0 if wrapped else 64
    for offset in (0x380, 0x384, 0x388, 0x38c, 0x394, 0x398):
        vm.put(BASE + offset, start)
    for slot in range(8):
        state = CORE + STRIDE * slot
        vm.put(CONFIG + 0xd + slot, 1, 1)
        vm.put(state + 0xc8, start)
        for offset in (0x110, 0x114):
            vm.put(state + offset, start)
    return vm, start


def acquire_cores(vm, descriptors, now, current, gated_slot, gate):
    vm.put(TIMER, now)
    for entry, (counter4, counter12) in zip(descriptors, current):
        slot = entry['local_slot']
        state = CORE + STRIDE * slot
        current_gate = gate if slot == gated_slot else None
        # The controller's completed response and the descriptor's copy are explicit fixtures.
        response = bytearray(entry['byte_count'])
        if current_gate != 'empty':
            struct.pack_into('<I', response, 0, 1)
            struct.pack_into('<I', response, 4 * 10, counter4)
            struct.pack_into('<I', response, 4 * 12, counter12)
        dest = int(entry['destination'], 16)
        for off, (value,) in enumerate(struct.iter_unpack('<I', response)):
            vm.put(dest + 4 * off, value)
        vm.r.update(a12=state, a7=0x31ffe00)
        vm.run(0x2c1f4, 0x2c203)
        vm.r['a13'] = {'status27': 1 << 27, 'status28': 1 << 28}.get(current_gate, 0)
        vm.run(0x2c258, 0x2c267)
    vm.r.update(a2=CORE, a4=CONFIG, a5=STRIDE)
    vm.run(0x2c2d0, 0x2c2fd)
    for slot in range(8):
        state = CORE + STRIDE * slot
        assert vm.get(state + 0x89, 1) == int(slot == gated_slot and gate == 'empty')
        assert vm.get(state + 0x87, 1) == int(slot == gated_slot and gate in ('status27', 'status28'))


def produce_core(vm, slot):
    state = CORE + STRIDE * slot
    vm.r['a1'] = 0x50000
    vm.run(0x2c39c, 0x2c3e0)
    vm.r.update(a4=state, a5=CONFIG + slot)
    vm.run(0x2c401, 0x2c409)
    # This starts at the selected elapsed calculation after the independent +0xb0 producer.
    if vm.get(state + 0x87, 1) or vm.get(state + 0x89, 1):
        vm.run(0x2c474, 0x2c638)
    else:
        delta4 = (vm.get(state + 0x160) - vm.get(state + 0x110)) & MASK
        vm.run(0x2c474, 0x2c4c8)
        elapsed = int(vm.f['f14'])
        assert elapsed > 0 and elapsed & (elapsed - 1) == 0
        vm.f['f13'] = 1 / elapsed
        vm.run(0x2c4cb, 0x2c56f if delta4 else 0x2c578)
        if delta4:
            # Used only for neighboring ratio fields after row 4 has been stored.
            vm.f['f3'] = f32(1 / vm.f['f3'])
            vm.run(0x2c572, 0x2c578)
        vm.run(0x2c578, 0x2c638)
    return vm.getf(state + 0xf4), vm.getf(state + 0xf8)


def increments(target, sample, change):
    core4 = [2 + slot + 8 * target if sample == 0 else 9 + 2 * slot + 4 * target for slot in range(8)]
    core12 = [17 + 3 * slot + 16 * target if sample == 0 else 3 + slot + 8 * target for slot in range(8)]
    target6 = ((16, 4), (8, 32))[target][sample]
    if change and sample == change[0]:
        _, row, slot = change
        if row == 6:
            target6 *= 2
        else:
            (core4 if row == 4 else core12)[slot] *= 2
    return list(zip(core4, core12)), target6


def rate4(delta, ticks):
    return f32(f32(f32(delta) * f32(100 / ticks)) * f32(0.001))


def rate12(delta, ticks):
    return f32(f32(delta) * f32(100 / ticks))


def rate6(delta, ticks):
    return f32(f32(f32(delta) * f32(0.1)) * f32(1 / ticks))


def sequence(body, code, descriptors, packet, durations, *, wrapped=False,
             gated_slot=None, gates=(None, None), change=None):
    vm, start = initial_state(body, code, wrapped)
    target, width, ordinal = packet[0], packet[0x11], packet[0x18]
    now = target_counter = start
    current = [(start, start) for _ in range(8)]
    previous = list(current)
    pending = [0] * 8
    sums = [0.0] * 17
    observations = []
    for sample, (ticks, gate) in enumerate(zip(durations, gates)):
        core_deltas, target_delta = increments(target, sample, change)
        now = (now + ticks) & MASK
        current = [((x + dx) & MASK, (y + dy) & MASK)
                   for (x, y), (dx, dy) in zip(current, core_deltas)]
        target_counter = (target_counter + target_delta) & MASK
        acquire_cores(vm, descriptors, now, current, gated_slot, gate)
        REFERENCE['snapshot'](vm, 1.0, now, target_counter, 0, True)
        target_value = RESET['consume'](vm, ticks)
        assert target_value == rate6(target_delta, ticks)
        assert (vm.get(0x12898), vm.get(0x128a0)) == (now, target_counter)
        assert vm.reads == [(TIMER, now)] * 8 + [(TIMER, now), (COUNTER, target_counter), (AUX, 0)]
        vm.reads.clear()
        values = []
        used_ticks = []
        for slot in range(8):
            state = CORE + STRIDE * slot
            assert vm.get(state + 0xc8) == now and vm.get(state + 0xb4) == ticks
            actual = produce_core(vm, slot)
            pending[slot] += ticks
            if slot == gated_slot and gate:
                # legacy_quirk x870e_mp5_core_counter_recovery_averages_gated_zero
                # The original clears both rates, retaining the elapsed sum and accepted counter words.
                expected = (0.0, 0.0)
                used_ticks.append(0)
            else:
                d4, d12 = ((a - b) & MASK for a, b in zip(current[slot], previous[slot]))
                expected = rate4(d4, pending[slot]), rate12(d12, pending[slot])
                used_ticks.append(pending[slot])
                previous[slot] = current[slot]
                pending[slot] = 0
            assert actual == expected
            assert (vm.get(state + 0x110), vm.get(state + 0x114)) == previous[slot]
            assert vm.get(state + 0xb8) == pending[slot]
            values.extend(actual)
        values.append(target_value)
        expected_indices = [row * 8 + core for core in range(8) for row in (4, 12)] + [150]
        vm.run(0x2f370, 0x2f536)
        sums = [f32(a + b) for a, b in zip(sums, values)]
        assert [vm.getf(ACC + 4 * i) for i in expected_indices] == sums
        assert vm.get(ACC + 0x270) == sample + 1
        observations.append(dict(ticks=ticks, target_delta=target_delta, core_deltas=core_deltas,
                                 core_rate_ticks=used_ticks, values=values))

    output = R4['export'](vm, packet, 2)
    expected_offsets = [address(row, slot, width, ordinal) for slot in range(8) for row in (4, 12)]
    expected_offsets.append(address(6, None, width, ordinal))
    for offset, total in zip(expected_offsets, sums):
        assert output[offset] == R4['bits'](f32(total * 0.5))
    trace_counts = Counter(vm.trace)
    assert trace_counts[0x2f5ea] == 144 and trace_counts[0x2f62f] == 10 and trace_counts[0x2f650] == 2
    assert trace_counts[0x2f40a] == trace_counts[0x2f464] == 16 and trace_counts[0x2f524] == 2
    return output, observations, trace_counts


def windows(body, code, spans):
    rows = []
    for start, end, purpose in spans:
        pc = start
        instructions = 0
        while pc < end:
            raw = bytes.fromhex(code[pc]['bytes'])
            assert body[pc:pc + len(raw)] == raw
            pc += len(raw)
            instructions += 1
        assert pc == end, (hex(start), hex(end), hex(pc))
        rows.append(dict(purpose=purpose, rva=hex(start), end_exclusive=hex(end), instructions=instructions,
                         sha256=sha(body[start:end])))
    return rows


def originals(args):
    cap = (args.input_dir / 'ProArt-X870E-CREATOR-WIFI-ASUS-2503.CAP').read_bytes()
    assert sha(cap) == ORIGINAL['ORIGINALS']['x870e_cap']
    images, sources = {}, {}
    for role in ('smu', 'mp5'):
        name = role + '-62-54-body.bin'
        body, source = EXTRACT['extract'](cap, role)
        assert body == (args.input_dir / name).read_bytes()
        study = args.study_dir / role / 'smu-study.json'
        assert sha(study.read_bytes()) == LISTING_SHA[role]
        code = T['instructions'](study, body, ORIGINAL['ORIGINALS'][role])
        images[role] = body, code
        sources[role] = dict(file=name, sha256=sha(body), ghidra_listing_sha256=LISTING_SHA[role],
                             packed_sha256=source['packed_sha256'],
                             capsule_offsets=[hex(o) for o in source['capsule_offsets']])
    sources['smu']['windows'] = windows(*images['smu'], [(0x1d8aa, 0x1d8ce, 'startup packet width'),
                                                          (0x1d8e7, 0x1d8f9, 'compact target ordinal')])
    spans = [(0x2c1f4, 0x2c203, 'per-core timer'), (0x2c258, 0x2c267, 'completion gates'),
             (0x2c2d0, 0x2c2fd, '30-word emptiness scan'), (0x2c388, 0x2c38e, 'nonempty scan branch'),
             (0x2c39c, 0x2c3e0, 'producer constants'), (0x2c474, 0x2c4d4, 'elapsed and gates'),
             (0x2c54b, 0x2c5ed, 'counter deltas and output stores'), (0x2c61a, 0x2c638, 'gated zeros'),
             (0x2d59c, 0x2d695, 'target counter latch'), (0x2cae8, 0x2cb6a, 'target row 6 rate'),
             (0x2f370, 0x2f536, 'collection and one sample increment'),
             (0x2f54c, 0x2f56b, 'shared sample-count reciprocal'), (0x2f56c, 0x2f581, 'shared normalization loop'),
             (0x2f5db, 0x2f604, 'fixed core scatter'),
             (0x2f604, 0x2f657, 'target scatter')]
    sources['mp5']['windows'] = windows(*images['mp5'], spans)
    mp5, code = images['mp5']
    points = (0x2c285, 0x2c2ec, 0x2c388, 0x2c474, 0x2c482, 0x2c499, 0x2c49f, 0x2c4b0,
              0x2c566, 0x2c569, 0x2c5c0, 0x2c5ea, 0x2c623, 0x2c626, 0x2d5c8, 0x2d637,
              0x2d63a, 0x2cb67, 0x2f3a9, 0x2f40a, 0x2f419, 0x2f464, 0x2f509, 0x2f524,
              0x2f575, 0x2f57e, 0x2f5ea, 0x2f62f)
    sources['mp5']['anchors'] = [R4['native'](code, pc) for pc in points]
    literals = {0x18e40: CONFIG, 0x19134: CORE, 0x19774: ACC, 0x1949c: R4['bits'](100),
                0x18d48: R4['bits'](0.001), 0x18dd8: R4['bits'](0.1)}
    assert all(struct.unpack_from('<I', mp5, pc)[0] == value for pc, value in literals.items())
    sources['mp5']['literal_words'] = [dict(rva=hex(pc), bytes=mp5[pc:pc+4].hex(), value=f'0x{v:08x}')
                                       for pc, v in sorted(literals.items())]
    sources['application'] = app_witness(args.linux_zip, args.windows)
    return images, sources, sha(cap)


def experiment(mp5, descriptors, packet_sets):
    counts = Counter()
    trace = Counter()
    digest = hashlib.sha256()
    examples, layouts = [], []

    def run(packet, family, times, **kwargs):
        result, observed, ops = sequence(*mp5, descriptors, packet, times, **kwargs)
        counts[family] += 1
        trace.update(ops)
        for offset, value in sorted(result.items()):
            digest.update(struct.pack('<II', offset, value))
        return result, observed

    for present, packets in packet_sets:
        occupied = set()
        targets = [target for target in range(2) if present & (1 << target)]
        members = []
        for ordinal, (target, packet) in enumerate(zip(targets, packets)):
            width = len(targets)
            assert (packet[0], packet[0x11], packet[0x18]) == (target, width, ordinal)
            base, _ = run(packet, 'equal_period', (16, 16))
            wrapped, _ = run(packet, 'u32_wrapping', (16, 16), wrapped=True)
            assert base == wrapped and not occupied.intersection(base)
            occupied.update(base)
            unequal, observed = run(packet, 'unequal_period', (8, 32))
            offsets = [address(row, 0, width, ordinal) for row in (4, 12, 6)]
            pooled = [rate4(sum(o['core_deltas'][0][0] for o in observed), 40),
                      rate12(sum(o['core_deltas'][0][1] for o in observed), 40),
                      rate6(sum(o['target_delta'] for o in observed), 40)]
            # Target 1 has the same row-6 rate in both unequal periods, an equality control.
            pooled_differences = [unequal[off] != R4['bits'](value) for off, value in zip(offsets, pooled)]
            assert pooled_differences == [True, True, target == 0]
            members.append(dict(target=target, width=width, compact_ordinal=ordinal,
                                core0_row4_12_and_target6_offsets=list(map(hex, offsets)),
                                unequal_period_export_words=[f'0x{unequal[o]:08x}' for o in offsets],
                                endpoint_pooled_model_words=[word(v) for v in pooled],
                                endpoint_pooled_model_differs=pooled_differences))
            for sample in range(2):
                for row, slot in [(r, s) for r in (4, 12) for s in range(8)] + [(6, None)]:
                    altered, _ = run(packet, 'single_increment_changed', (8, 32), change=(sample, row, slot))
                    affected = [off for off in unequal if altered[off] != unequal[off]]
                    assert affected == [address(row, slot, width, ordinal)]
            for slot in (0, 7):
                for gates in (('status27', None), ('empty', None), (None, 'status28'), ('empty', 'status28')):
                    gated, states = run(packet, 'single_core_gate_sequence', (16, 16), gated_slot=slot, gates=gates)
                    offsets = [address(row, slot, width, ordinal) for row in (4, 12)]
                    changed = [off for off in base if base[off] != gated[off]]
                    monitored = {address(row, core, width, ordinal) for row in (4, 12) for core in range(8)}
                    monitored.add(address(6, None, width, ordinal))
                    assert monitored.intersection(changed) == set(offsets)
                    assert gated[address(6, None, width, ordinal)] == base[address(6, None, width, ordinal)]
                    if present == 2 and slot == 0:
                        examples.append(dict(target=target, width=width, compact_ordinal=ordinal, local_slot=slot,
                            gates=gates, elapsed_per_sample=[s['ticks'] for s in states],
                            core4_and_12_counter_deltas=[s['core_deltas'][slot] for s in states],
                            ticks_used_by_core_rate=[s['core_rate_ticks'][slot] for s in states],
                            core4_and_12_before_collect=[[word(v) for v in s['values'][2*slot:2*slot+2]] for s in states],
                            core4_and_12_file_offsets=list(map(hex, offsets)),
                            exported_core4_and_12=[f'0x{gated[o]:08x}' for o in offsets],
                            other_changed_file_offsets=[hex(o) for o in changed if o not in monitored],
                            exported_target6=f'0x{gated[address(6, None, width, ordinal)]:08x}'))
        assert len(packets) == len(targets)
        assert sorted(occupied) == list(range(COMMON, COMMON + 4 * 156 * len(targets), 4))
        layouts.append(dict(presence_mask=present, targets=members, disjoint_export_words=len(occupied)))
    sequences = sum(counts.values())
    assert trace[0x2f370] == trace[0x2cb67] == 2 * sequences
    assert trace[0x2c569] + trace[0x2c623] == trace[0x2c5ea] + trace[0x2c626] == 16 * sequences
    return dict(layouts=layouts, gated_witnesses=examples, sequence_counts=dict(sorted(counts.items())),
                two_sample_sequences=sequences, collected_samples=trace[0x2f370],
                exported_words=trace[0x2f5ea] + trace[0x2f62f] + trace[0x2f650],
                selected_export_words_checked=17 * sequences, mp5_interpreted_instructions=sum(trace.values()),
                mp5_distinct_interpreted_pcs=len(trace), target_latches=trace[0x2d63a],
                per_core_timer_samples=trace[0x2c200], target6_rate_stores=trace[0x2cb67],
                core4_valid_stores=trace[0x2c569], core4_gated_zero_stores=trace[0x2c623],
                core12_valid_stores=trace[0x2c5ea], core12_gated_zero_stores=trace[0x2c626],
                sorted_offset_word_stream_sha256=digest.hexdigest())


def report(args):
    images, sources, capsule_sha = originals(args)
    descriptors = descriptor_table(images['mp5'][0])
    packets = [(present, T['startup_packets'](*images['smu'], present, present,
                [0xff if present & (1 << i) else 0 for i in range(2)], H['Slice']))
               for present in (1, 2, 3)]
    runs = experiment(images['mp5'], descriptors, packets)
    return dict(schema='octool.r7.x870e-c.v1', platform='ASUS ProArt X870E-CREATOR WIFI', track='R7 C',
        compared_baseline='ef0846966ca380b03d87546c1da618b506dde429', bios='2503', smu='98.84.0',
        hardware_accessed=False, same_boot_verified=False, mp5_commit_verified=False,
        physical_core_binding_verified=False, counter_event_verified=False, timer_hz_verified=False,
        physical_units_verified=False, new_physical_units={}, capsule_sha256=capsule_sha, sources=sources,
        coordinates='ELF/PE use RVAs. Firmware instruction offsets and descriptor coordinates use the flat pinned image. PM file offsets include the 0x4b4-byte common prefix.',
        descriptors=descriptors, rows={
            'core4': dict(response_word=10, prior_offset='0x110', current_offset='0x160', producer_offset='0xf4',
                          collector_load='0x2f3a9', collector_store='0x2f40a', accumulator_offset='0x80 + 4*local_slot',
                          formula='f32(f32(f32(delta_u32) * f32(recip(elapsed) * 100)) * 0.001f)'),
            'core12': dict(response_word=12, prior_offset='0x114', current_offset='0x168', producer_offset='0xf8',
                           collector_load='0x2f419', collector_store='0x2f464', accumulator_offset='0x180 + 4*local_slot',
                           formula='f32(f32(delta_u32) * f32(recip(elapsed) * 100))'),
            'target6': dict(timer='0x32001c0', counter='0x187f134', snapshot_timer='0x12898', snapshot_counter='0x128a0',
                            prior_timer='0x1289c', prior_counter='0x128a4', producer='0x128a8',
                            collector_load='0x2f509', collector_store='0x2f524', accumulator_offset='0x258',
                            formula='f32(f32(f32(delta_u32) * 0.1f) * recip(elapsed))')},
        publication='The collector adds one binary32 sample per row and increments a common sample count once. Export normalizes both core rows and target row 6 by that count. There is no late scale on these three rows.',
        layout=dict(core_file_offset='0x4b4 + 4*(row*8*width + compact_ordinal*8 + local_slot)',
                    target_file_offset='0x4b4 + 4*((144+row)*width + compact_ordinal)',
                    width='count of present firmware targets', local_slots_per_target=8),
        legacy_quirk=[dict(id=QUIRK, producer='0x2c474/0x2c490/0x2c61a', collector='0x2f370/0x2f54c',
            effect='A gated core publishes zero for both counters. Its elapsed sum and last accepted counter words survive. The next valid sample uses the combined interval. The final mean includes the first zero and the valid recovery rate. Target row 6 follows its separate latch.')],
        baseline_evidence=['analysis/tools/firmware-granite-producers.py (separate arithmetic tails)',
                           'analysis/tools/firmware-granite-transfers.py (eight completed-block descriptor coordinates)',
                           'analysis/tools/firmware-granite-counter-reference.py and firmware-granite-counter-reset.py (target latch and baselines)',
                           'analysis/tools/firmware-granite-r4-target-rows.py (SMU packet, collection and scatter)'],
        replay_case_counts=dict(smu_presence_layouts=len(packets), **runs['sequence_counts'],
                                total=len(packets) + runs['two_sample_sequences']), original_cases=runs,
        limits=['Synthetic complete 30-word core responses, completion status, timer and target counter replies. Descriptor copies are supplied into local RAM. Controller, DMA, interrupt delivery, cache operations and coherent sampling are unverified.',
                'Selected elapsed and target-counter reciprocals in original replay have positive power-of-two denominators. Reciprocal estimates and the reciprocal-of-sample-count helper use supplied results. The neighboring ratio uses a rounded binary32 reciprocal fixture. Its accuracy is unverified.',
                'The core enable loop, timer and two gate slices, arithmetic, target latch and accumulation/scatter are replayed at separate original instruction boundaries. The privileged original binaries are never invoked. The application monitor label anchors identify UI context only. A specific 2503 row-to-monitor signal callback remains unresolved.',
                'Both durations and counter deltas are synthetic. Physical event identities, units, timer frequency, physical/OS identity and capture provenance remain unverified.'])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--input-dir', type=Path, default=ROOT / 'build/firmware-input')
    parser.add_argument('--study-dir', type=Path, default=ROOT / 'build/firmware-evidence')
    parser.add_argument('--linux-zip', type=Path, default=ROOT / 'dist/octool-linux.zip')
    parser.add_argument('--windows', type=Path, default=ROOT.parent / 'octool-windows/Tool.exe')
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument('--output', type=Path)
    mode.add_argument('--check', type=Path)
    args = parser.parse_args()
    if not __debug__:
        parser.error('The original firmware replay requires enabled assertions.')
    result = report(args)
    data = (json.dumps(result, indent=2) + '\n').encode()
    if args.output:
        args.output.write_bytes(data)
    elif json.loads(args.check.read_bytes()) != json.loads(data):
        raise ValueError('X870E R7 C counters report differs')
    runs = result['original_cases']
    print(f"{result['replay_case_counts']['smu_presence_layouts']} SMU layouts, {runs['two_sample_sequences']} two-sample MP5 sequences, "
          f"{runs['selected_export_words_checked']} selected PM words, {runs['exported_words']} total scattered words")


if __name__ == '__main__':
    main()

#!/usr/bin/env python3
"""Replay Granite Curve Shaper sender order, individual MP5 stores and early commits."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import struct
import zlib


TOOLS = Path(__file__).resolve().parent
SHAPER = runpy.run_path(str(TOOLS / 'firmware-granite-curve-shaper.py'))
TOPOLOGY = SHAPER['T']
Slice = SHAPER['Slice']
MATRIX = SHAPER['MP5_STORED']
FIXTURE = TOOLS.parent / 'fixtures' / 'granite-shaper-upload-local.qz'
FIXTURE_SHA = 'b493d3288ed6e25d9c4bc79292d8e033ae6e688115a99966ded80c6d69a9e5d3'
QUIRK = 'x870e_mp5_shaper_commit_ignores_tier_history'


def sha(data):
    return hashlib.sha256(data).hexdigest()


def signed_byte(raw):
    return (raw + 128) % 256 - 128


def different(value):
    return signed_byte(value + 1)


def encode_table(values):
    return struct.pack('<15f', *(values[3*tier + point] for point in range(3) for tier in range(5)))


def match_masks(table, expected):
    cells = struct.unpack('<15f', table)
    return [sum((cells[5*point + tier] == expected[3*tier + point]) << point for point in range(3))
            for tier in range(5)]


def source_fixture():
    packed = FIXTURE.read_bytes()
    assert sha(packed) == FIXTURE_SHA
    local = zlib.decompress(packed[4:])
    assert len(local) == struct.unpack_from('>I', packed)[0]
    return local


def send(body, code, baseline, saved):
    vm = Slice(body, code)
    vm.r['a1'] = 0x50000
    for base, values in ((SHAPER['BASELINE'], baseline), (SHAPER['STORED'], saved)):
        assert len(values) == 15
        for i, value in enumerate(values):
            vm.put(base + i, value, 1)
    sent = []
    vm.run(0x2ab74, None, hooks={0x1d760: lambda v: sent.append((v.r['a10'], v.r['a11']))})
    expected = []
    for b, s in zip(baseline, saved):
        expected.append(signed_byte(signed_byte(b) + max(-50, min(30, signed_byte(s)))))
    assert [msg for msg, _ in sent] == [0x47] * 6
    words = [word for _, word in sent]
    assert words == [int.from_bytes(bytes([tier] + [x & 255 for x in expected[3*tier:3*tier+3]]), 'little')
                     for tier in range(5)] + [0x80]
    return words, expected, vm.trace


class Receiver(Slice):
    """Observe each original binary32 store; model the transport and rebuild call boundaries."""

    def __init__(self, body, code, old):
        super().__init__(body, code)
        for i, byte in enumerate(encode_table(old)):
            self.put(MATRIX + i, byte, 1)
        self.stores = []

    def table(self):
        return bytes(self.get(MATRIX + i, 1) for i in range(60))

    def putf(self, address, value):
        assert self.trace[-1] == 0x2a07b and MATRIX <= address <= MATRIX + 56
        super().putf(address, value)
        self.stores.append((address - MATRIX, self.table()))

    def deliver(self, word):
        self.r.update(a1=0x4f000, a2=0x5678)
        self.stores.clear()
        events = []

        def input_word(cpu):
            assert cpu.r['a10'] == 0x5678
            cpu.r['a10'] = word

        def event(name):
            return lambda _cpu: events.append((name, self.table()))

        self.run(0x2a048, None, hooks={0x11b4: input_word, 0x29b14: event('rebuild_model'),
                                       0x29f9c: event('rebuild_cores'), 0x2e834: event('ack')})
        if word & 0x80:
            # legacy_quirk x870e_mp5_shaper_commit_ignores_tier_history. Check the two
            # actual calls independently of any preceding number of data packets.
            assert not self.stores and [s for s, _ in events] == ['rebuild_model', 'rebuild_cores', 'ack']
            assert all(snapshot == self.table() for _, snapshot in events)
        else:
            tier = word & 0x7f
            assert tier < 5 and events == [('ack', self.table())]
            assert [off for off, _ in self.stores] == [4*tier + 20*p for p in range(3)]
        return [s for s, _ in events]


def prove_prefixes(body, code, packets, expected):
    rows = []
    calls = 0
    for focus in range(5):
        for selected in range(8):
            masks = [7 if t < focus else selected if t == focus else 0 for t in range(5)]
            sample = [v if masks[i//3] & (1 << (i%3)) else different(v) for i, v in enumerate(expected)]
            observed = encode_table(sample)
            assert match_masks(observed, expected) == masks
            largest = next((t for t, mask in enumerate(masks) if mask != 7), 5)
            compatible = []
            for delivered in range(6):
                prior = [different(v) if i//3 < delivered else sample[i] for i, v in enumerate(expected)]
                chip = Receiver(body, code, prior)
                for word in packets[:delivered]:
                    chip.deliver(word)
                    calls += 1
                if chip.table() == observed:
                    compatible.append(delivered)
                    # The prior differs at every subsequently overwritten point.
                    assert delivered == 0 or encode_table(prior) != observed
            assert compatible == list(range(largest + 1))
            rows.append(dict(focus_tier=focus, masks=masks, table_sha256=sha(observed),
                             compatible_complete_prefix_lengths=compatible))
    return rows, calls


def trace_boundaries(body, code, packets, alternate, expected):
    prior = list(map(different, expected))
    chip = Receiver(body, code, prior)
    sequential = []
    calls = 0
    for tier, word in enumerate(packets[:5]):
        chip.deliver(word)
        calls += 1
        for point, (offset, table) in enumerate(chip.stores):
            masks = match_masks(table, expected)
            assert masks == [7]*tier + [(1 << (point+1))-1] + [0]*(4-tier)
            sequential.append(dict(tier=tier, point=point, mp5_offset=offset, masks=masks, table_sha256=sha(table)))
    torn_chip = Receiver(body, code, prior)
    for word in packets[:3]:
        torn_chip.deliver(word)
        calls += 1
    torn_table = torn_chip.stores[0][1]
    assert match_masks(torn_table, expected) == [7, 7, 1, 0, 0]

    commits = []
    for n in range(6):
        chip = Receiver(body, code, prior)
        for word in packets[:n]:
            chip.deliver(word)
            calls += 1
        before = chip.table()
        events = chip.deliver(packets[5])
        calls += 1
        assert before == chip.table() and match_masks(before, expected) == [7]*n + [0]*(5-n)
        commits.append(dict(complete_tiers=n, masks=match_masks(before, expected),
                            table_at_rebuild_sha256=sha(before), calls=events))
    histories = []
    # These are simulated delivery schedules. The original sender always supplies tiers in order.
    patterns = [('already-matching', expected, []), ('all-in-order', prior, packets[:5]),
                ('all-in-reverse', prior, list(reversed(packets[:5]))),
                ('one-duplicate', prior, [*packets[:3], packets[2], *packets[3:5]]),
                ('old-source-then-current', expected, [alternate[1], packets[1]]),
                ('all-then-commit', prior, packets), ('early-commit', expected, [packets[5]])]
    for name, old, words in patterns:
        chip = Receiver(body, code, old)
        for word in words:
            chip.deliver(word)
            calls += 1
        assert chip.table() == encode_table(expected)
        histories.append(dict(name=name, initial_sha256=sha(encode_table(old)),
                              words=[f'0x{w:08x}' for w in words], final_sha256=sha(chip.table())))
    assert len(set(h['final_sha256'] for h in histories)) == 1
    return sequential, commits, histories, torn_table, calls


def source(body, code, listing, name, start, end, anchors):
    return dict(file=name, sha256=sha(body), listing_sha256=sha(listing.read_bytes()),
                rva=hex(start), end_exclusive=hex(end), code_sha256=sha(body[start:end]),
                instructions=[dict(rva=hex(pc), bytes=code[pc]['bytes'], text=code[pc]['text']) for pc in anchors])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for arg in ('smu', 'smu-study', 'mp5', 'mp5-study'):
        parser.add_argument('--'+arg, required=True, type=Path)
    parser.add_argument('--examples', type=Path, help='write the local fixture and two synthetic MP5 tables')
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument('--output', type=Path)
    group.add_argument('--check', type=Path)
    args = parser.parse_args()
    if not __debug__:
        parser.error('Original-firmware replay requires assertions')
    smu, mp5 = args.smu.read_bytes(), args.mp5.read_bytes()
    sc = TOPOLOGY['instructions'](args.smu_study, smu, TOPOLOGY['SMU_SHA'])
    mc = TOPOLOGY['instructions'](args.mp5_study, mp5, TOPOLOGY['MP5_SHA'])
    assert struct.unpack_from('<I', mp5, 0x191a8)[0] == MATRIX
    assert struct.unpack_from('<II', mp5, 0x13298+8*0x47) == (0x2a048, 2)
    local = source_fixture()
    baseline, saved = (local[at:at+15] for at in (SHAPER['BASELINE'], SHAPER['STORED']))
    packets, expected, trace = send(smu, sc, baseline, saved)
    alternate, other, _ = send(smu, sc, list(map(different, expected)), [0]*15)
    assert all(a != b for a, b in zip(expected, other))
    rows, witness_calls = prove_prefixes(mp5, mc, packets, expected)
    sequential, commits, histories, torn, boundary_calls = trace_boundaries(mp5, mc, packets, alternate, expected)
    total = witness_calls + boundary_calls
    if args.examples:
        args.examples.mkdir(parents=True, exist_ok=True)
        for filename, data in [('smu-local.bin',local), ('mp5-partial.bin',torn), ('mp5-complete.bin',encode_table(expected))]:
            (args.examples / filename).write_bytes(data)
    result = dict(schema=1, platform='ProArt X870E-CREATOR WIFI', bios='2503', smu_version='98.84.0', track='B',
                  same_boot_verified=False, mp5_commit_verified=False, hardware_accessed=False,
                  sources={'smu':source(smu, sc, args.smu_study, 'smu-62-54-body.bin', 0x2ab74, 0x2abcb,
                                        (0x2ab74,0x2abb5,0x2abba,0x2abbc,0x2abbe,0x2abc3,0x2abc6)),
                           'mp5':source(mp5, mc, args.mp5_study, 'mp5-62-54-body.bin', 0x2a048, 0x2a083,
                                        (0x2a048,0x2a052,0x2a055,0x2a058,0x2a06a,0x2a06d,0x2a073,0x2a07b,0x2a07e))},
                  fixture=dict(file=FIXTURE.name, sha256=FIXTURE_SHA, local_sha256=sha(local),
                               torn_mp5_sha256=sha(torn), full_mp5_sha256=sha(encode_table(expected))),
                  original_instruction_replays=2+total,
                  counts=dict(smu_senders=2, mp5_receives=total, witness_receives=witness_calls,
                              tier_mask_cases=len(rows), distinct_mask_patterns=len({tuple(row['masks']) for row in rows}),
                              possible_delivery_histories_checked=6*len(rows),
                              ordered_store_snapshots=len(sequential), commit_boundaries=len(commits),
                              identical_full_matrix_histories=len(histories)),
                  sender_trace_sha256=sha(b''.join(struct.pack('<I', pc) for pc in trace)),
                  sender_words=[f'0x{w:08x}' for w in packets], legacy_quirk=[QUIRK],
                  prefix_assumptions='One canonical sender sequence, packets handled in order, unknown starting matrix, no independent writers. This is a set of compatible lengths, not observed progress.',
                  observations='RVA is the offset in the pinned, uncompressed firmware body. Both model rebuilds, acknowledgements and transport are observable call boundaries with synthetic returns. No live device or effect is inferred.',
                  r6_next='Enter the two rebuild callees on a mixed old/new receiver matrix. Record downstream model changes using the same synthetic fuse inputs and separate the two call effects.',
                  witness_cases=rows, sequential_stores=sequential, early_commits=commits, identical_table=histories)
    if args.check:
        assert json.loads(args.check.read_bytes()) == result, 'Fresh instruction replay differs from evidence'
    else:
        args.output.write_bytes((json.dumps(result, indent=2)+'\n').encode())
    print(f'2 SMU sends, {total} MP5 receives, {6*len(rows)} complete-prefix witnesses, {len(sequential)} individual stores')


if __name__ == '__main__':
    main()

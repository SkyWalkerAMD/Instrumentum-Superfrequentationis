#!/usr/bin/env python3
"""Replay the Granite save area's slot-2 feature mask and slot-5 shaper config in synthetic RAM."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import struct


ROOT = Path(__file__).resolve().parents[2]
SAVE = runpy.run_path(str(ROOT / 'analysis/tools/firmware-granite-shaper-save-area.py'))
Slice, child = SAVE['Slice'], SAVE['child_of']
put, read = SAVE['put_bytes'], SAVE['read_bytes']
DIRECTORY, CURSOR, FIRST, FLAGS = (SAVE[k] for k in ('DIRECTORY', 'CURSOR', 'FIRST_BLOCK', 'FLAGS'))
MASK, GATE, CONFIG, CONFIG_SIZE = 0x68c8, 0x82fd, SAVE['CONFIG'], SAVE['SIZE']
SIZE = 0xc4


def pattern(size, seed):
    return bytes((seed + 17 * i) & 255 for i in range(size))


def make_ram(body, code):
    vm = Slice(body, code)
    # Synthetic local state, safe finite floats, mapped register replies, and old stack padding.
    put(vm, 0x6800, pattern(0x17940 - 0x6800, 11))
    put(vm, 0xf885a820, pattern(32, 51))
    vm.put(0xf885a878, 0x63)
    for i, value in enumerate((0., -1., 1.5)):
        vm.putf(0x96a0 + 4 * i, value)
    vm.put(0x9e18 + 0x30, 0, 1)  # unrelated slot-3 record list is empty
    put(vm, 0x51000, bytes(SIZE))
    put(vm, 0x52000, bytes([0x33]) * SIZE)
    put(vm, 0x53000, bytes([0xcc]) * SIZE)
    return vm.ram


def step(parent, entry, end=None, stack=0x51000, hooks=None, **regs):
    vm = child(parent, stack, **regs)
    vm.run(entry, end, hooks={} if hooks is None else hooks)
    parent.trace.extend(vm.trace)


def roundtrip(body, code, initial_ram, mask, existing, gate, base, image=None):
    vm = Slice(body, code)
    vm.ram = initial_ram.copy()
    directory = base + DIRECTORY
    previous_cursor = FIRST + 18 * 0x600 + 0x84
    SAVE['initialize'](vm, base, not existing, previous_cursor)
    if existing:
        for slot in range(18):
            vm.put(directory + 4 * slot, FIRST + (17 - slot) * 0x600 + 0x80)
    vm.put(FLAGS + 0x18, 0)
    vm.put(MASK, mask, 8)
    vm.put(MASK + 8, mask ^ 0xb50c43e3a9f61001, 8)
    vm.put(GATE, gate, 1)
    config = pattern(CONFIG_SIZE, 113)
    put(vm, CONFIG, config)
    saved, restored, transfers, startup = [], [], [], []

    def dma(p):
        def submit(d):
            kind, flags, size, src, dst = struct.unpack('<BBHII', read(d, d.r['a10'], 12))
            assert kind == 2 and flags in (4, 8)
            put(d, dst, read(d, src, size))
            transfers.append([flags, size, src, dst])

        def wait(d):
            assert d.r['a10'] == 2

        step(p, 0x34f30, stack=0x56000, a2=p.r['a10'],
             hooks={0x3bb64: lambda _: None, 0x3b248: submit, 0x1ce8: wait, 0x3bc38: lambda _: None})

    def move(p, entry):
        src, size, slot = [p.r[r] for r in ('a10', 'a11', 'a12')]
        order = saved if entry == 0x352f0 else restored
        order.append((slot, size))
        if slot == 2:
            assert src == (0x52000 if entry == 0x352f0 else 0x53000) and size == SIZE
        if slot == 5:
            assert src == CONFIG and size == CONFIG_SIZE
        step(p, entry, stack=0x55000, a2=src, a3=size, a4=slot, hooks={0x34f30: dma})

    def save(p):
        move(p, 0x352f0)

    def restore(p):
        move(p, 0x35384)

    def save_slot2(p):
        step(p, 0x3d10c, stack=0x52000, hooks={0x352f0: save})

    def save_slot3(p):
        aux = child(p, 0x53000)
        aux.run(0x3d6d0, 0x3d6f7)
        assert aux.r['a8'] == 0 and code[0x3d6f7]['text'] == 'loopnez a8,0x0003d715'
        assert bytes.fromhex(code[0x3d6f7]['bytes']) == body[0x3d6f7:0x3d6fa] == bytes.fromhex('76981a')
        aux.trace.append(0x3d6f7)
        aux.run(0x3d715, None, hooks={0x352f0: save})
        p.trace.extend(aux.trace)

    step(vm, 0x3d444, hooks={0x2e72c: lambda _: None, 0x352f0: save,
                             0x3d10c: save_slot2, 0x3d6d0: save_slot3})
    assert [slot for slot, _ in saved] == list(range(18))
    cursor = vm.get(base + CURSOR)
    pos2, pos5 = (vm.get(directory + 4 * slot) for slot in (2, 5))
    if existing:
        assert cursor == previous_cursor and pos2 > pos5
    else:
        assert cursor == FIRST + sum(size for _, size in saved)
        assert pos2 == FIRST + sum(size for _, size in saved[:2])
        assert pos5 == FIRST + sum(size for _, size in saved[:5])
    header = struct.pack('<QQ', mask, mask ^ 0xb50c43e3a9f61001)
    slot2 = read(vm, base + pos2, SIZE)
    assert slot2[:16] == header and read(vm, base + pos5, CONFIG_SIZE) == config
    assert FIRST <= pos2 <= cursor - SIZE and FIRST <= pos5 <= cursor - CONFIG_SIZE

    # File byte zero is the synthetic base. Unwritten bytes read as zero.
    sample_digest = None
    if image is not None:
        dump = bytes(vm.ram.get(base + offset, 0) for offset in range(cursor))
        image.write_bytes(dump)
        sample_digest = hashlib.sha256(dump).hexdigest()
    baseline = read(vm, base + pos5 + 0x4c0, 15)
    assert baseline == config[0x4c0:0x4cf] and len(set(baseline)) == 15

    put(vm, MASK, bytes(value ^ 255 for value in header))
    put(vm, CONFIG, bytes(CONFIG_SIZE))
    vm.put(GATE, gate ^ 255, 1)

    def restore_slot2(p):
        # Original restore writes its feature words before these two unrelated calls.
        step(p, 0x3d258, stack=0x53000,
             hooks={0x35384: restore, 0x1f8f0: lambda _: None, 0x3c128: lambda _: None})

    step(vm, 0x3d590, 0x3d5f6, hooks={0x35384: restore, 0x3d258: restore_slot2,
        0x2e72c: lambda _: None, 0x1fa28: lambda _: None, 0x3c470: lambda _: None})
    assert [slot for slot, _ in restored] == [5, 4, 6, 1, 2]
    assert read(vm, MASK, 16) == header and read(vm, CONFIG, CONFIG_SIZE) == config
    assert vm.get(GATE, 1) == (gate ^ 255)
    step(vm, 0x3d0dd, 0x3d0e7,
         hooks={0x1def8: lambda p: startup.append(p.r['a10'] | p.r['a11'] << 32)})
    assert startup == [mask]
    assert [row for row in transfers if row[1] == SIZE] == [
        [4, SIZE, 0x52000, base + pos2], [8, SIZE, base + pos2, 0x53000]]
    return {'mask': f'{mask:016x}', 'sample_sha256': sample_digest, 'baseline_hex': baseline.hex(), 'feature8': bool(mask & (1 << 8)), 'slot2_offset': pos2,
            'slot5_offset': pos5, 'saved_slot2_sha256': hashlib.sha256(slot2).hexdigest(),
            'gate_at_save': gate, 'gate_after_restore': vm.get(GATE, 1), 'cursor': cursor,
            'instruction_trace_sha256': hashlib.sha256(b''.join(struct.pack('<I', pc) for pc in vm.trace)).hexdigest()}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('smu', 'study', 'output'):
        parser.add_argument('--' + name, type=Path, required=True)
    parser.add_argument('--example-area', type=Path, help='Write the original fresh slot directory and synthetic saved blocks')
    parser.add_argument('--reused-area', type=Path, help='Write the replay with an existing directory in reverse slot order')
    args = parser.parse_args()
    if not __debug__:
        parser.error('instruction replay requires enabled assertions')
    body = args.smu.read_bytes()
    sha = SAVE['SHAPER']['T']['SMU_SHA']
    code = SAVE['SHAPER']['T']['instructions'](args.study, body, sha)
    assert struct.unpack_from('<I', body, 0x11584) == (MASK,)
    assert struct.unpack_from('<I', body, 0x11528) == (GATE - 0x19,)
    initial_ram = make_ram(body, code)
    sample_mask = 0x8000000100000100
    masks = [sample_mask, 0, (1 << 64) - 1, *(1 << bit for bit in range(64))]
    trace = hashlib.sha256()
    examples = []
    count = 0
    for index, mask in enumerate(masks):
        for existing, base, image in ((False, 0x90000, args.example_area), (True, 0x22000000, args.reused_area)):
            gate = (index % 3) * 127
            row = roundtrip(body, code, initial_ram, mask, existing, gate, base, image if index == 0 else None)
            digest = row.pop('sample_sha256')
            if index == 0:
                evidence = dict(directory='existing_reversed' if existing else 'fresh', **row)
                if digest:
                    evidence['image_sha256'] = digest
                examples.append(evidence)
            trace.update(json.dumps(row, sort_keys=True, separators=(',', ':')).encode())
            count += 1
    probes = [roundtrip(body, code, initial_ram, sample_mask, False, gate, 0x90000) for gate in (0, 1, 255)]
    assert len({sample['saved_slot2_sha256'] for sample in probes}) == 1
    assert len({sample['instruction_trace_sha256'] for sample in probes}) == 1
    report = dict(
        schema=1, board='ASUS ProArt X870E-CREATOR WIFI', bios='2503', smu='98.84.0',
        module='smu-62-54-body.bin', source_sha256=sha, hardware_execution=False,
        firmware_offsets={
            'slot_directory': hex(DIRECTORY), 'slot2_entry': hex(DIRECTORY + 8),
            'slot5_entry': hex(DIRECTORY + 20), 'cursor': hex(CURSOR), 'first_data': hex(FIRST),
            'feature_mask': hex(MASK), 'separate_gate': hex(GATE), 'config': hex(CONFIG),
            'baseline_in_config': '0x4c0..0x4ce', 'baseline_in_local_memory': '0x13984..0x13992'},
        procedures={'save': '0x3d444', 'pack_slot2': '0x3d10c', 'restore': '0x3d590',
                    'unpack_slot2': '0x3d258', 'write_slot': '0x352f0', 'read_slot': '0x35384',
                    'descriptor_transfer': '0x34f30', 'restored_mask_call_input': '0x3d0dd..0x3d0e7'},
        slot2_bytes=SIZE, slot5_bytes=CONFIG_SIZE, mask_offset_in_slot2=0, mask_little_endian_bytes=8,
        roundtrips=count, distinct_masks=len(masks), trace_sha256=trace.hexdigest(), examples=examples,
        raw_gate_after_restore=[[r['gate_at_save'], r['gate_after_restore']] for r in probes],
        fixtures=['synthetic MMIO values and DMA memory copies, locks and waits',
                  'initialized local RAM, mapped memory, finite floats and old stack padding',
                  'slot-3 empty list follows its byte-checked LOOPNEZ exit',
                  'unrelated post-restore helpers and logger calls return immediately',
                  'slot-5 baseline bytes are independent synthetic source markers'],
        limitations=['the SMU save/restore copies supplied baseline bytes; firmware-granite-shaper-host-pcd.py tests the host initializers',
                     'caller of the feature dispatcher sampled independently after restore',
                     'saved mask cannot establish the gate, execution, capture provenance or hardware effect'])
    args.output.write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')
    print(f'Checked {count} original round trips and {len(probes)} independent gate probes')


if __name__ == '__main__':
    main()

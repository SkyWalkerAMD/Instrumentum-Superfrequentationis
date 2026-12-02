#!/usr/bin/env python3
"""Replay APOB descriptor publication through the original selector fallback."""
import argparse
import hashlib
import itertools
import json
from pathlib import Path
import runpy
import struct
import uuid


H = runpy.run_path(str(Path(__file__).with_name('firmware-granite-map-binding.py')))
u, x = H['u'], H['x']
HOB, PHIT, IDTR, DATA, STOP = (H[name] for name in ('HOB', 'PHIT', 'IDTR', 'DATA', 'STOP'))
GUID = uuid.UUID('30b174f3-7712-4cca-bd13-d0b8a8801997').bytes_le
DIRECTORY = DATA + 0x7000
BUFFERS = (DATA + 0x8000, DATA + 0x9000, DATA + 0xa000)
FIXTURE_ENTRIES = {0xa4e, 0xfd4, 0x3d46, 0x3f9b, 0x4141, 0x4a02, 0x8d0}


def publish(producer, allocator, rows, expect, sizes, signature):
    vm = H['vm_for'](producer)
    H['Replay'](producer, producer, allocator).prepare_allocator(vm, free_bytes=0x1800)
    vm.mem_write(DIRECTORY + 8, struct.pack('<I', len(rows)))
    for row, fields in enumerate(rows):
        vm.mem_write(DIRECTORY + 16 + 24 * row, struct.pack('<6I', *fields))
    for index, address in enumerate(BUFFERS):
        vm.mem_write(address, struct.pack('<4sII', signature, 0, sizes[index]))

    lookups, seen = [], set()
    fallback_calls = 0
    published = expect is not None and signature == b'APOB' and sizes[expect] not in (0, 0xffffffff)

    def instruction(vm, address, size, _):
        nonlocal fallback_calls
        if address >= producer.base and address < producer.base + len(producer.memory):
            rva = producer.instruction(vm, address, size, ((0x260, 0x299), (0x8bf, 0x8f9),
                (0xa4e, 0xa4f), (0xfd4, 0xfd5), (0x118a, 0x12bf), (0x3d46, 0x3d47),
                (0x3f9b, 0x3f9c), (0x4141, 0x4142), (0x4552, 0x4728), (0x4a02, 0x4a03)))
            if rva not in FIXTURE_ENTRIES:
                seen.add(rva)
            if rva == 0x4552:
                lookups.append(vm.reg_read(x.UC_X86_REG_ECX) & 255)
            if rva == 0xa4e:
                H['ret'](vm, 0)
            if rva == 0xfd4:
                H['ret'](vm, 1)
            if rva == 0x3d46:
                vm.mem_write(vm.reg_read(x.UC_X86_REG_ECX), struct.pack('<I', DIRECTORY))
                H['ret'](vm, 1)
            if rva == 0x4141:
                H['ret'](vm, 0)
            if rva == 0x3f9b:
                fallback_calls += 1
                vm.mem_write(vm.reg_read(x.UC_X86_REG_ECX), struct.pack('<I', DIRECTORY))
                H['ret'](vm, 1)
            if rva == 0x8d0:
                vm.mem_write(vm.reg_read(x.UC_X86_REG_EAX), struct.pack('<HI', 0x3ff, IDTR))
                vm.reg_write(x.UC_X86_REG_EIP, address + size)
            if rva == 0x4a02:
                H['ret'](vm, 0)
        else:
            allocator.instruction(vm, address, size, ((0x32bf, 0x335b),))

    def write(vm, access, address, size, value, _):
        assert (H['STACK_BASE'] <= address and address + size <= H['STACK_BASE'] + 0x20000 or
                HOB <= address and address + size <= HOB + 0x1020 or
                PHIT + 0x28 <= address and address + size <= PHIT + 0x38), hex(address)

    vm.hook_add(u.UC_HOOK_CODE, instruction)
    vm.hook_add(u.UC_HOOK_MEM_WRITE, write)
    try:
        vm.emu_start(producer.base + 0x118a, producer.base + 0x1291 if published else STOP, count=30000)
    except u.UcError as error:
        raise AssertionError((hex(vm.reg_read(x.UC_X86_REG_EIP) - producer.base), lookups)) from error
    assert lookups == [0x61, 0x70] and fallback_calls == 2
    if published:
        assert vm.reg_read(x.UC_X86_REG_EIP) == producer.base + 0x1291
        data = vm.mem_read(HOB, 40)
        assert data[:8] == struct.pack('<HHI', 4, 0x1018, 0) and data[8:24] == GUID
        version, length, pointer = struct.unpack_from('<B3xIQ', data, 24)
        assert (version, length, pointer) == (1, sizes[expect], BUFFERS[expect])
        return (version, length, pointer), seen
    assert vm.reg_read(x.UC_X86_REG_EIP) == STOP
    assert bytes(vm.mem_read(HOB, 8)) == b'\xa5' * 8
    return None, seen


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('producer', 'allocator', 'output'):
        parser.add_argument('--' + name, type=Path, required=True)
    args = parser.parse_args()
    producer = H['TeImage'](args.producer, H['PRODUCER_SHA'])
    allocator = H['TeImage'](args.allocator, H['ALLOCATOR_SHA'])
    cases, accepted, instructions = 0, 0, set()
    trace = hashlib.sha256()
    for types, subtype, length, signature in itertools.product(
            ((0x60, 0x61, 0x62), (0x61, 0x61, 0x61), (0x62, 0x60, 0x61), (0x60, 0x62, 0x60)),
            (0, 7, 15), (0, 64, 8192, 0xffffffff), (b'APOB', b'BAD!')):
        rows = [(kind | (subtype << 20), 0x30 + index, 0x80 + index, 0, BUFFERS[index], 0)
                for index, kind in enumerate(types)]
        selected = types.index(0x61) if 0x61 in types else None
        row, seen = publish(producer, allocator, rows, selected, [length] * 3, signature)
        cases += 1
        accepted += row is not None
        instructions.update(seen)
        trace.update(struct.pack('<5I4s', *types, subtype, length, signature))
        trace.update(struct.pack('<3I', *(row or (0, 0, 0))))
    report = dict(schema=1, hardware_execution=False, producer_sha256=H['PRODUCER_SHA'],
                  allocator_sha256=H['ALLOCATOR_SHA'], cases=cases, descriptors_published=accepted,
                  original_producer_instructions=len(instructions), descriptor_guid=str(uuid.UUID(bytes_le=GUID)),
                  selector='0x61 searches first matching directory entry with wildcard subtype 0xff',
                  directory_acquisition_is_fixture=True, alternate_providers_out_of_scope=True,
                  fixture_entries=sorted(hex(pc) for pc in FIXTURE_ENTRIES),
                  post_publish_memory_reservation_out_of_scope=True, pm_core_mapping_verified=False,
                  trace_sha256=trace.hexdigest())
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')
    print(f'Checked {cases} Granite APOB directory selection cases')


if __name__ == '__main__':
    main()

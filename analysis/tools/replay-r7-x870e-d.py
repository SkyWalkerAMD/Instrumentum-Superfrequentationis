#!/usr/bin/env python3
"""Run BIOS 2503 PEI and DXE GUID lookups on the same complete in-memory HOB lists."""
import argparse
from collections import Counter
import hashlib
from itertools import permutations
import json
import lzma
from pathlib import Path
import runpy
import struct
import uuid
from zipfile import ZipFile
import zlib

from capstone import Cs, CS_ARCH_X86, CS_MODE_32, CS_MODE_64


TOOLS = Path(__file__).resolve().parent
ROOT = TOOLS.parents[1]
INPUT = runpy.run_path(str(TOOLS / 'firmware-granite-input.py'))
PEI = runpy.run_path(str(TOOLS / 'firmware-granite-map-binding.py'))
DXE = runpy.run_path(str(TOOLS / 'firmware-granite-topology-protocol.py'))
ORIGINAL = runpy.run_path(str(TOOLS / 'check-r4-evidence.py'))
u, x = PEI['u'], PEI['x']
CORE_GUID = PEI['HOB_GUID']
APOB_GUID = uuid.UUID('30b174f3-7712-4cca-bd13-d0b8a8801997').bytes_le
LIST_BASE, LIST_CAPACITY = 0x500000, 0x10000
CORE_INPUTS = {
    'C0': ('granite-hob-pm-dual.hob', 'a2d1fe6026cd069df531520b9c8378dbbe61fa873d95fbe2a377b1846e2bd1f7'),
    'C1': ('granite-hob-pm-target1.hob', '49d1b7a861d74f4af278fd6ae672899cbef8836549e85d730eb3300ed69f7e38'),
}
DESCRIPTORS = {'A0': (1, 488, 0x23400000), 'A1': (1, 536, 0x123400000), 'Aoff': (0, 0, 0)}
MODULE_OFFSETS = {
    # Offsets start at the first byte of the decompressed GUID-defined section.
    'core-status-producer': (0xc63d8, 0xc6430),
    'core-status-consumer': (0x107ad0, 0x107b28),
    'core-status-allocator': (0x2e8, 0x304),
    'topology-provider-a': (0x1d3f10, 0x1d3f44),
    'topology-provider-b': (0x1d7b98, 0x1d7bcc),
}


def digest(data):
    return hashlib.sha256(data).hexdigest()


def load_modules(firmware_dir):
    """Verify the enclosing fixed capsule, FFS files, sections and local module copies."""
    capsule = (firmware_dir / INPUT['CAPSULE_NAME']).read_bytes()
    assert digest(capsule) == INPUT['CAPSULE_SHA']
    sources, sections = {}, {}
    pei_sections = INPUT['TE']['GRANITE_TE_MODULES']
    for family, offset, size, header, expanded, section_guid in (
        ('pei', 0x1c02fe8, 0xf608e, 0x118, 0x600020, 'ce3233f5-2cd6-4d87-9152-4a238bb6d1c4'),
        ('dxe', 0x10d1270, 0x628399, 0x18, 0x1514010, 'ee4e5898-3914-4259-9d6e-dc7bd79403cf'),
    ):
        section = capsule[offset:offset + size]
        assert int.from_bytes(section[:3], 'little') == size and section[3] == 2
        assert section[4:20] == uuid.UUID(section_guid).bytes_le
        assert struct.unpack_from('<HH', section, 20) == (24, 1)
        offsets = [offset]
        if family == 'pei':
            offsets.append(0x1e02fe8)
            assert section == capsule[offsets[1]:offsets[1] + size]
            inflater = zlib.decompressobj()
        else:
            inflater = lzma.LZMADecompressor(format=lzma.FORMAT_ALONE, memlimit=64 * 1024 * 1024)
        raw = inflater.decompress(section[header:], expanded + 1)
        assert inflater.eof and not inflater.unused_data and len(raw) == expanded
        sections[family] = dict(capsule_section_offsets=[hex(n) for n in offsets],
                                guid=section_guid, compression='zlib' if family == 'pei' else 'LZMA',
                                section_bytes=size, compressed_data_offset=hex(header),
                                decompressed_bytes=expanded, decompressed_sha256=digest(raw))
        for name, (ffs, at) in MODULE_OFFSETS.items():
            if (name in pei_sections) != (family == 'pei'):
                continue
            if family == 'pei':
                guid, expected = (pei_sections[name][key] for key in ('guid', 'sha256'))
            else:
                guid, expected = next((g, sha) for g, (n, sha) in INPUT['MODULES'].items() if name == n)
            path = firmware_dir / ('uefi-granite-' + name + '.bin')
            body = path.read_bytes()
            assert raw[ffs:ffs + 16] == uuid.UUID(guid).bytes_le
            assert raw[at - 1] == (0x12 if family == 'pei' else 0x10)
            assert int.from_bytes(raw[at - 4:at - 1], 'little') == len(body) + 4
            assert ffs + 24 <= at - 4 and at + len(body) <= ffs + int.from_bytes(raw[ffs + 20:ffs + 23], 'little')
            assert raw[at:at + len(body)] == body and digest(body) == expected
            sources[name] = dict(family=family, ffs_guid=guid, ffs_offset=hex(ffs),
                                 body_offset=hex(at), file=path.name, bytes=len(body), sha256=expected)
    assert set(sources) == set(MODULE_OFFSETS)
    return dict(file=INPUT['CAPSULE_NAME'], sha256=digest(capsule), bytes=len(capsule),
                compressed_sections=sections, modules=sources)


def app_anchors(linux_zip, windows):
    with ZipFile(linux_zip) as archive:
        elf = archive.read('octool-linux/octool')
    anchors = {}
    for key, body, pc, label in (('elf', elf, 0x8ea009, 0x1662b2f),
                                 ('windows', windows.read_bytes(), 0xbe4c97, 0x107770c)):
        image = ORIGINAL['Source'](key, body)
        ins = image.read(pc, 7)
        assert ins[:3] in (bytes.fromhex('488d35'), bytes.fromhex('4c8d0d'))
        assert pc + 7 + struct.unpack_from('<i', ins, 3)[0] == label and image.read(label, 5) == b'X870\0'
        anchors[key] = dict(sha256=digest(body), lea_rva=hex(pc), bytes=ins.hex(), x870_string_rva=hex(label))
    return anchors


def instructions(memory, pc_values, mode):
    decoder = Cs(CS_ARCH_X86, mode)
    rows = []
    for pc in pc_values:
        ins = next(decoder.disasm(bytes(memory[pc:pc + 16]), pc, count=1))
        rows.append(dict(rva=hex(pc), bytes=ins.bytes.hex(), text=ins.mnemonic + ' ' + ins.op_str))
    return rows


def producer_guids(image):
    """Run only the two 16-byte constant-copy blocks for already allocated GUID records."""
    output = PEI['OUTPUT']
    result = {}
    for name, start, stop, expected in (('core_status', 0x7e8, 0x80a, CORE_GUID),
                                        ('apob_descriptor', 0x1257, 0x1279, APOB_GUID)):
        vm = PEI['vm_for'](image)
        vm.mem_write(output, bytes(40))
        vm.reg_write(x.UC_X86_REG_EDX, output)
        written, visited = [], []

        def code(cpu, address, size, _):
            visited.append(image.instruction(cpu, address, size, ((start, stop),)))

        def write(_cpu, _access, address, size, value, _user):
            assert size == 4 and address == output + 8 + 4 * len(written)
            written.append(value)

        vm.hook_add(u.UC_HOOK_CODE, code)
        vm.hook_add(u.UC_HOOK_MEM_WRITE, write)
        vm.emu_start(image.base + start, image.base + stop, count=20)
        assert vm.reg_read(x.UC_X86_REG_EIP) == image.base + stop
        assert bytes(vm.mem_read(output + 8, 16)) == struct.pack('<4I', *written) == expected
        result[name] = dict(guid=str(uuid.UUID(bytes_le=expected)), guid_hob_offset=8,
                            instructions=instructions(image.memory, visited, CS_MODE_32))
    static = instructions(image.memory, (0x7d7, 0x7dd, 0x819, 0x11d1, 0x11d3, 0x122b, 0x1247), CS_MODE_32)
    assert image.memory[0x11d1:0x11d3] == bytes.fromhex('b161')
    assert 0x11d8 + struct.unpack_from('<i', image.memory, 0x11d4)[0] == 0x4552
    return dict(guid_publications=result, static_caller_anchors=static,
                core_status_entry='0x66d', apob_descriptor_entry='0x118a',
                apob_directory_selector='0x61', apob_directory_entry='0x4552')


def guid_record(guid, payload):
    size = 24 + len(payload)
    assert size % 8 == 0 and size <= 0xfff8
    return struct.pack('<HHI', 4, size, 0) + guid + payload


def fixtures(directory):
    records, catalog = {}, {}
    for label, (filename, expected_sha) in CORE_INPUTS.items():
        data = (directory / filename).read_bytes()
        assert digest(data) == expected_sha and len(data) == 528
        assert data[:24] == struct.pack('<HHI', 4, 528, 0) + CORE_GUID
        targets, width, _, mask = struct.unpack_from('<4I', data, 24)
        assert (targets, width) == (2, 8)
        states = [list(struct.unpack_from('<8I', data, 0x8c + 32 * t)) if mask & 1 << t else None
                  for t in range(targets)]
        assert all(v in (0, 1, 2) for row in states if row for v in row)
        records[label] = data
        catalog[label] = dict(file=filename, sha256=expected_sha, present_mask=mask, target_local_states=states)
    for label, (support, length, address) in DESCRIPTORS.items():
        data = guid_record(APOB_GUID, struct.pack('<B3xIQ', support, length, address) + bytes(0x1000 - 16))
        assert len(data) == 0x1018
        records[label] = data
        catalog[label] = dict(sha256=digest(data), bytes=len(data), supported=support,
                              declared_bytes=length, recorded_address=hex(address))
    # Each alternate GUID shares its first 15 bytes with one target GUID.
    for label, guid in (('FC', CORE_GUID), ('FA', APOB_GUID)):
        records[label] = guid_record(guid[:-1] + bytes([guid[-1] ^ 1]), bytes(8))
    records['CPU'] = struct.pack('<HHIBB6x', 6, 16, 0, 48, 16)
    return records, catalog


def list_fixture(order, records):
    # Include a complete version-9 PHIT and an end marker located by its absolute EFI address.
    order = ['FC', 'CPU', 'FA', *order]
    end_offset = 56 + sum(len(records[key]) for key in order)
    phit = struct.pack('<HHIII5Q', 1, 56, 0, 9, 0, LIST_BASE + LIST_CAPACITY, LIST_BASE,
                       LIST_BASE + LIST_CAPACITY, LIST_BASE + end_offset + 8, LIST_BASE + end_offset)
    data = phit + b''.join(records[key] for key in order) + struct.pack('<HHI', 0xffff, 8, 0)
    assert len(data) == end_offset + 8 < LIST_CAPACITY
    index, pos = {}, 56
    for key in order:
        kind, size, reserved = struct.unpack_from('<HHI', data, pos)
        assert size == len(records[key]) and size % 8 == 0 and reserved == 0
        if kind == 4:
            index[pos] = key
        pos += size
    assert pos == end_offset and data[pos:] == struct.pack('<HHI', 0xffff, 8, 0)
    return data, index


def expected_search(index, labels):
    examined = []
    for offset, label in index.items():
        examined.append(offset)
        if label in labels:
            return examined, offset
    return examined, None


def install_list(vm, data):
    vm.mem_map(LIST_BASE, LIST_CAPACITY)
    vm.mem_write(LIST_BASE, data)
    vm.mem_protect(LIST_BASE, LIST_CAPACITY, u.UC_PROT_READ)


def check_hob_reads(vm, data):
    reads = []

    def read(_cpu, _access, address, size, _value, _user):
        assert LIST_BASE <= address and address + size <= LIST_BASE + len(data)
        reads.append((address - LIST_BASE, size))

    vm.hook_add(u.UC_HOOK_MEM_READ, read, begin=LIST_BASE, end=LIST_BASE + LIST_CAPACITY - 1)
    return reads


def verify_payload_reads(data, reads, selected):
    """Every GUID data read must belong to the selected record."""
    pos = 0
    while pos < len(data):
        kind, size = struct.unpack_from('<HH', data, pos)
        if kind == 4 and pos != selected:
            assert all(off + width <= pos + 24 or off >= pos + size for off, width in reads)
        pos += size


def pei_lookup(image, allocator, data, counts):
    vm = PEI['vm_for'](image)
    allocator.install(vm)
    install_list(vm, data)
    reads = check_hob_reads(vm, data)
    out, idtr, services = (PEI[k] for k in ('OUTPUT', 'IDTR', 'SERVICES'))
    stack, stack_base, stop = (PEI[k] for k in ('STACK', 'STACK_BASE', 'STOP'))
    sentinel = bytes([0xa5]) * 0x100
    vm.mem_write(out, sentinel)
    vm.mem_write(stack + 4, struct.pack('<I', out))
    vm.mem_write(idtr - 4, struct.pack('<I', services))
    vm.mem_write(services, struct.pack('<I', allocator.base + 0x6700))
    vm.mem_write(services + 0x60, struct.pack('<I', LIST_BASE))
    assert struct.unpack_from('<I', allocator.memory, 0x6730)[0] == allocator.base + 0x32af
    visited, matches = [], []
    ranges = ((0x1f7b, 0x20ee), (0x229a, 0x22a1), (0x42cb, 0x435c), (0x43ca, 0x43ee))

    def code(cpu, address, size, _):
        if address in (stop, image.base + 0x20ee):
            cpu.emu_stop()
            return
        if allocator.base <= address < allocator.base + len(allocator.memory):
            pc = allocator.instruction(cpu, address, size, ((0x32af, 0x32bf),))
            counts['pei_core_service'][pc] += 1
            return
        pc = image.instruction(cpu, address, size, ranges)
        if pc in (0x1fbb, 0x42da):
            # Supply the two environment reads. The GetHobList service itself executes.
            dest = cpu.reg_read(x.UC_X86_REG_EAX)
            assert stack_base <= dest <= stack_base + 0x20000 - 6
            cpu.mem_write(dest, struct.pack('<HI', 0x3ff, idtr))
            cpu.reg_write(x.UC_X86_REG_EIP, address + size)
            counts['sidt_fixture'][pc] += 1
            return
        counts['pei_consumer'][pc] += 1
        if pc == 0x4328:
            assert bytes(cpu.mem_read(cpu.reg_read(x.UC_X86_REG_ECX), 16)) == CORE_GUID
            visited.append(cpu.reg_read(x.UC_X86_REG_EDX) - 8 - LIST_BASE)
        elif pc == 0x1fd3:
            pointer = cpu.reg_read(x.UC_X86_REG_EAX)
            matches.append(pointer - LIST_BASE if pointer else None)

    def write(_cpu, _access, address, size, _value, _user):
        assert (stack_base <= address and address + size <= stack_base + 0x20000
                or out <= address and address + size <= out + len(sentinel))

    vm.hook_add(u.UC_HOOK_CODE, code)
    vm.hook_add(u.UC_HOOK_MEM_WRITE, write)
    vm.emu_start(image.base + 0x1f7b, stop + 1, count=4000)
    selected, = matches
    verify_payload_reads(data, reads, selected)
    if selected is None:
        assert vm.reg_read(x.UC_X86_REG_EIP) == stop and vm.reg_read(x.UC_X86_REG_EAX) == 0x8000000e
        assert bytes(vm.mem_read(out, len(sentinel))) == sentinel
        return visited, None, None
    assert vm.reg_read(x.UC_X86_REG_EIP) == image.base + 0x20ee
    result = bytes(vm.mem_read(out, len(sentinel)))
    mask, = struct.unpack_from('<I', result, 9)
    assert result[1] == 2 and result[5] == 8 and result[2] == mask.bit_count()
    states = []
    for target in range(2):
        slots = result[0xe + 16 * target:0x16 + 16 * target]
        if mask & 1 << target:
            states.append(list(slots))
        else:
            assert slots == sentinel[:8]
            states.append(None)
    return visited, selected, dict(present_mask=mask, target_local_states=states)


def dxe_lookup(image, role, data, counts):
    """Run the selector through the support test and address load without mapping that address."""
    shift = 0 if role == 'a' else -0x90
    scan_shift = 0 if role == 'a' else 0x48
    cache = 0x36f0 if role == 'a' else 0x3720
    stack_base, stack, out, stop = 0x100000, 0x118008, 0x330000, 0xf000
    vm = u.Uc(u.UC_ARCH_X86, u.UC_MODE_64)
    for base, size in ((0, 0x10000), (stack_base, 0x20000), (out, 0x1000)):
        vm.mem_map(base, size)
    vm.mem_write(0, image)
    vm.mem_write(cache, struct.pack('<Q', LIST_BASE))
    vm.mem_protect(0, 0x10000, u.UC_PROT_READ | u.UC_PROT_EXEC)
    install_list(vm, data)
    reads = check_hob_reads(vm, data)
    vm.mem_write(stack, struct.pack('<Q', stop))
    vm.mem_write(stack + 0x28, struct.pack('<Q', out))
    vm.reg_write(x.UC_X86_REG_RSP, stack)
    vm.reg_write(x.UC_X86_REG_R8, 0x102)
    compared, matched = [], []
    # The cached-list branch and the ordinary selector branches exclude service initialization,
    # diagnostic handlers and the first instruction that reads an external APOB container.
    lookup = ((0x96c, 0x97c), (0x996, 0x99b), (0x99c, 0x9e8))
    caller = ((0x2ac0, 0x2ae2), (0x2b70, 0x2bae), (0x2bb0, 0x2c1e), (0x2dbd, 0x2de1))
    allowed = [(a + scan_shift, b + scan_shift) for a, b in lookup]
    allowed.extend((a + shift, b + shift) for a, b in caller)

    def code(cpu, pc, size, _):
        if pc in (stop, 0x2c1e + shift):
            cpu.emu_stop()
            return
        assert any(lo <= pc and pc + size <= hi for lo, hi in allowed), hex(pc)
        assert bytes(cpu.mem_read(pc, size)) == image[pc:pc + size]
        counts['dxe_' + role][pc] += 1
        if pc == 0x9cf + scan_shift:
            assert bytes(cpu.mem_read(cpu.reg_read(x.UC_X86_REG_RBX), 16)) == APOB_GUID
            compared.append(cpu.reg_read(x.UC_X86_REG_RAX) - LIST_BASE)
        elif pc == 0x2c11 + shift:
            matched.append(cpu.reg_read(x.UC_X86_REG_RDI) - LIST_BASE - 24)

    def write(_cpu, _access, address, size, _value, _user):
        assert (stack_base <= address and address + size <= stack_base + 0x20000
                or out <= address and address + size <= out + 8)

    vm.hook_add(u.UC_HOOK_CODE, code)
    vm.hook_add(u.UC_HOOK_MEM_WRITE, write)
    vm.emu_start(0x2bb0 + shift, stop + 1, count=1000)
    assert len(matched) <= 1
    verify_payload_reads(data, reads, matched[0] if matched else None)
    if not matched:
        assert vm.reg_read(x.UC_X86_REG_RIP) == stop and vm.reg_read(x.UC_X86_REG_RAX) == 0x800000000000000e
        return compared, None, None
    selected, = matched
    support, declared, address = struct.unpack_from('<B3xIQ', data, selected + 24)
    payload_reads = [(offset - selected, size) for offset, size in reads
                     if selected + 24 <= offset < selected + 0x1018]
    loaded = None
    if support:
        assert payload_reads == [(24, 1), (32, 8)]
        assert vm.reg_read(x.UC_X86_REG_RIP) == 0x2c1e + shift
        loaded = vm.reg_read(x.UC_X86_REG_RDI)
        assert loaded == address
    else:
        assert payload_reads == [(24, 1)]
        assert vm.reg_read(x.UC_X86_REG_RIP) == stop and vm.reg_read(x.UC_X86_REG_RAX) == 0x800000000000000e
    return compared, selected, dict(supported=support, file_declared_bytes=declared,
                                    file_recorded_address=hex(address),
                                    native_loaded_address=hex(loaded) if loaded is not None else None)


def lookup_cases():
    for order in permutations(('C0', 'C1', 'A0', 'A1')):
        yield '-'.join(order), order
    yield 'core-only', ('C1', 'C0')
    yield 'descriptor-only', ('A1', 'A0')
    yield 'foreign-guids-only', ()
    yield 'disabled-first', ('Aoff', 'C0', 'A0', 'C1')
    yield 'disabled-later', ('A1', 'C1', 'Aoff', 'C0')


def run(args):
    sources = load_modules(args.firmware_dir)
    inputs = sources['modules']
    images = {name: PEI['TeImage'](args.firmware_dir / info['file'], info['sha256'])
              if info['family'] == 'pei' else DXE['image'](args.firmware_dir / info['file'], info['sha256'])
              for name, info in inputs.items()}
    publish = producer_guids(images['core-status-producer'])
    records, fixtures_used = fixtures(args.fixtures)
    counts = {key: Counter() for key in ('pei_consumer', 'pei_core_service', 'sidt_fixture', 'dxe_a', 'dxe_b')}
    cases, combinations = [], Counter()
    core_projections, apob_projections = {}, {}
    for name, order in lookup_cases():
        data, index = list_fixture(order, records)
        core_visits, core_offset, core = pei_lookup(images['core-status-consumer'], images['core-status-allocator'],
                                                    data, counts)
        assert (core_visits, core_offset) == expected_search(index, CORE_INPUTS), name
        core_id = index.get(core_offset)
        if core_id is not None:
            assert core == {key: fixtures_used[core_id][key] for key in ('present_mask', 'target_local_states')}
            assert core_projections.setdefault(core_id, core) == core
        a = dxe_lookup(images['topology-provider-a'], 'a', data, counts)
        b = dxe_lookup(images['topology-provider-b'], 'b', data, counts)
        assert a == b, name
        apob_visits, apob_offset, descriptor = a
        assert (apob_visits, apob_offset) == expected_search(index, DESCRIPTORS), name
        apob_id = index.get(apob_offset)
        if apob_id is not None:
            support, declared, address = DESCRIPTORS[apob_id]
            assert descriptor == dict(supported=support, file_declared_bytes=declared, file_recorded_address=hex(address),
                                      native_loaded_address=hex(address) if support else None)
            assert apob_projections.setdefault(apob_id, descriptor) == descriptor
        if len(order) == 4 and set(order) == {'C0', 'C1', 'A0', 'A1'}:
            combinations[(core_id, apob_id)] += 1
        cases.append(dict(name=name, bytes=len(data), hoblist_sha256=digest(data),
                          first_core=core_id, first_core_offset=core_offset, core_guid_comparisons=core_visits,
                          first_apob=apob_id, first_apob_offset=apob_offset, apob_guid_comparisons=apob_visits,
                          loaded_descriptor_address=descriptor['native_loaded_address'] if descriptor else None))
    assert combinations == {(c, a): 6 for c in CORE_INPUTS for a in ('A0', 'A1')}
    assert len({case['hoblist_sha256'] for case in cases}) == len(cases)
    native = {key: dict(dynamic_instructions=sum(v.values()), distinct_instruction_addresses=len(v))
              for key, v in counts.items() if key != 'sidt_fixture'}
    static = {
        'pei_consumer': ('core-status-consumer', CS_MODE_32, (0x1fc2, 0x1fce, 0x1fd3, 0x2043, 0x207b,
                                                            0x434a, 0x4328, 0x4331, 0x43e3)),
        'pei_core_service': ('core-status-allocator', CS_MODE_32, (0x32af,)),
        'dxe_a': ('topology-provider-a', CS_MODE_64, (0x9b8, 0x9cf, 0x9d8, 0x2b7f, 0x2c11, 0x2c1a)),
        'dxe_b': ('topology-provider-b', CS_MODE_64, (0xa00, 0xa17, 0xa20, 0x2aef, 0x2b81, 0x2b8a)),
    }
    for key, (module, mode, pcs) in static.items():
        assert all(counts[key][pc] > 0 for pc in pcs)
        image = images[module]
        native[key]['executed_anchors'] = instructions(image.memory if mode == CS_MODE_32 else image, pcs, mode)
    return dict(schema='octool.r7.x870e.d.v1', platform='ASUS ProArt X870E-CREATOR WIFI', bios='2503',
                track='D', compared_baseline='ef0846966ca380b03d87546c1da618b506dde429',
                hardware_accessed=False, same_boot_verified=False, mp5_commit_verified=False,
                physical_core_binding_verified=False, installed_dxe_provider_verified=False,
                capsule=sources, applications=app_anchors(args.linux_zip, args.windows),
                app_scope='The two application anchors identify the X870 VRM label. The HOB evidence comes from the five firmware modules.',
                producer=publish, original_lookups=native, synthetic_records=fixtures_used,
                observed_core_projections=dict(sorted(core_projections.items())),
                observed_apob_projections=dict(sorted(apob_projections.items())),
                legacy_quirk=[dict(id='x870e_apob_descriptor_size_ignored', status='R4 reconfirmation',
                                   scope='Both selectors read support at +24 and load the address at +32 on the supported path. Neither reads the declared size at +28 in the executed lookup.')],
                case_counts=dict(complete_hob_lists=len(cases), duplicate_orders=sum(combinations.values()),
                                 pei_consumer_calls=len(cases), dxe_consumer_calls=2 * len(cases),
                                 original_lookup_calls=3 * len(cases), dxe_paired_comparisons=len(cases),
                                 publisher_guid_copy_slices=len(publish['guid_publications']),
                                 substituted_sidt_operations=sum(counts['sidt_fixture'].values())),
                independent_first_matches=[dict(core=c, apob=a, orders=n) for (c, a), n in sorted(combinations.items())],
                cases=cases, evidence_limits=[
                    'Offsets are relative to the first byte of the synthetic PHIT. FC and FA are complete foreign GUID records with a different final byte. CPU is a complete standard CPU HOB.',
                    'Core projection stops at PEI RVA 0x20ee. An absent target leaves eight output marker bytes untouched. Physical CCD, APIC and operating-system CPU identities remain unverified.',
                    'Descriptor support and address loading are observed in both DXE providers. Size is read for the file projection only. The two distinct stored addresses are unmapped and their low 32 bits agree.',
                    'The supported paths stop before external APOB memory is read. Directory acquisition, later topology or diagnostics, confirmed firmware dispatch and boot provenance are outside these observations.',
                    'Current inputs reproduce R3 core projection and R4 descriptor selection on the same complete list. Whether the original PC application joined these records is unresolved.',
                ])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--firmware-dir', type=Path, default=ROOT / 'build/firmware-input')
    parser.add_argument('--fixtures', type=Path, default=ROOT / 'analysis/fixtures')
    parser.add_argument('--linux-zip', type=Path, default=ROOT / 'dist/octool-linux.zip')
    parser.add_argument('--windows', type=Path, default=ROOT.parent / 'octool-windows/Tool.exe')
    outputs = parser.add_mutually_exclusive_group(required=True)
    outputs.add_argument('--output', type=Path)
    outputs.add_argument('--check', type=Path)
    args = parser.parse_args()
    if not __debug__:
        parser.error('original-byte replay requires assertions')
    result = run(args)
    if args.check:
        assert result == json.loads(args.check.read_bytes()), 'fresh GUID lookups differ from recorded evidence'
    else:
        args.output.write_bytes((json.dumps(result, indent=2) + '\n').encode('utf-8'))
    print(json.dumps(result['case_counts'], sort_keys=True))


if __name__ == '__main__':
    main()

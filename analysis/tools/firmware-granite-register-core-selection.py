#!/usr/bin/env python3
"""Compare two pinned UEFI core selection services on synthetic APOB and PCI memory.

The replay stops at the proposed update call. It never executes the register
data write, firmware installer, or subsequent firmware notification.
"""
import argparse
from dataclasses import dataclass
import hashlib
import itertools
import json
from pathlib import Path
import runpy
import struct
from uuid import UUID

import pefile
import unicorn as u
from unicorn import x86_const as x

TOPOLOGY = runpy.run_path(str(Path(__file__).with_name('firmware-granite-topology-protocol.py')))
STACK, DATA, CALLBACKS = 0x118008, 0x300000, 0x400000
BOOT, SERVICE, META, HOB, APOB = (DATA + offset for offset in (0, 0x1000, 0x2000, 0x4000, 0x8000))
LOCATE, METADATA, STOP = (CALLBACKS + offset for offset in (0, 0x10, 0x20))
PROTOCOL = UUID('8e169307-a77c-4785-a37f-c5248456a33f')
METADATA_PROTOCOL = UUID('756db75c-bb9d-4289-813a-df2105c4f80e')
HOB_GUID = UUID('30b174f3-7712-4cca-bd13-d0b8a8801997')
INVALID_PARAMETER, DEVICE_ERROR = TOPOLOGY['BAD'], TOPOLOGY['DEVICE_ERROR']
GRANITE_SIGNATURE, OTHER_SIGNATURE = 0x00b40f40, 0x00a60f12
OLD_INDEX = 0xfeedcafe


@dataclass(frozen=True)
class Profile:
    sha256: str
    depex_sha256: str
    entry: int
    update_call: int
    lookup: int
    lookup_returns: tuple
    boot_pointer: int
    hob_pointer: int
    diagnostic_gate: int
    publication: tuple
    ranges: tuple


REFERENCE = Profile('61a6f2850ea3cd207264d4c831dbaff253a53137eefcc5a3890e254698c10963',
    'cb0df3ca206600e080ebcb01157ba86df125c033ca2dc082315dd7e0ccda17e6',
    0x497c, 0x4d31, 0x7b74, ((0x4b6c, 0x48), (0x48ba, 0x218)),
    0x8f10, 0x8f60, 0x8f75, (0xc6e, 0xc83, 0x7eb0, 0x80c0, -0x39),
    ((0x497c, 0x4d95), (0x4898, 0x497a), (0x7a64, 0x7a87), (0x7b20, 0x7c2d),
     (0x7c40, 0x7c87), (0x7d15, 0x7d32), (0x7d81, 0x7da5), (0x632c, 0x6368),
     (0x2a0, 0x307), (0x63bc, 0x63f8), (0x6ce8, 0x6d0e), (0x5198, 0x523f),
     (0x5240, 0x52ca), (0x52cc, 0x533a), (0x53f0, 0x544c)))
ALTERNATE = Profile('70436e25f99305a3688739a1f91d83ddd15364834114034a58f0bc6a9a6899d5',
    'd8713fee06b06cd31991979cab9081ec4e4e14cd99943373fcfc077a9079d7ad',
    0x3890, 0x3ad2, 0xb068, ((0x398b, 0x48), (0x37e6, 0x218)),
    0x1bbc0, 0x1bc18, 0x1bd3d, (0xa6d, 0xa87, 0x127a0, 0x1aef0, 0x20),
    ((0x3890, 0x3b1b), (0x37c4, 0x388d), (0x962c, 0x9652), (0x2a0, 0x307),
     (0xb068, 0xb20b), (0xb018, 0xb068), (0xa3e8, 0xa417), (0xa418, 0xa454),
     (0x8eb8, 0x8f23), (0x9464, 0x9502), (0x9504, 0x9585), (0x9678, 0x96ca)))


def pinned_image(path, profile):
    body = path.read_bytes()
    assert hashlib.sha256(body).hexdigest() == profile.sha256
    pe = pefile.PE(data=body)
    assert pe.FILE_HEADER.Machine == 0x8664 and pe.OPTIONAL_HEADER.ImageBase == 0
    image = pe.get_memory_mapped_image()
    start, end, _, _, _ = profile.publication
    for lo, hi in (*profile.ranges, (start, end)):
        assert len(body[lo:hi]) == hi - lo and image[lo:hi] == body[lo:hi]
    return image


def pinned_prerequisites(path, profile):
    body = path.read_bytes()
    assert hashlib.sha256(body).hexdigest() == profile.depex_sha256
    # Both pinned expressions have n PUSH GUIDs, n-1 ANDs, then END.
    count, remainder = divmod(len(body), 18)
    assert count and not remainder and body[17 * count:] == b'\x03' * (count - 1) + b'\x08'
    dependencies = set()
    for start in range(0, 17 * count, 17):
        assert body[start] == 0x02
        dependencies.add(str(UUID(bytes_le=body[start + 1:start + 17])))
    assert len(dependencies) == count
    return dependencies


def dispatch_eligibility(reference, alternate):
    common = reference & alternate
    all_guids = sorted(reference | alternate)
    counts = dict(neither=0, reference_only=0, alternate_only=0, both=0)
    labels = {(False, False): 'neither', (True, False): 'reference_only',
              (False, True): 'alternate_only', (True, True): 'both'}
    for bits in itertools.product((False, True), repeat=len(all_guids)):
        present = {guid for guid, installed in zip(all_guids, bits) if installed}
        counts[labels[reference <= present, alternate <= present]] += 1
    assert len(common) == 4 and counts == dict(neither=501, reference_only=7, alternate_only=3, both=1)
    return dict(common_prerequisites=sorted(common), reference_only_prerequisites=sorted(reference - common),
                alternate_only_prerequisites=sorted(alternate - common), prerequisite_subsets=counts,
                runtime_dispatch_order_verified=False)


def load_image(image):
    vm = u.Uc(u.UC_ARCH_X86, u.UC_MODE_64)
    vm.mem_map(0, (len(image) + 0xfff) & ~0xfff)
    vm.mem_map(0x100000, 0x30000)
    vm.mem_write(0, image)
    return vm


def publication(image, profile):
    start, call, guid, table, handle_offset = profile.publication
    vm = load_image(image)
    vm.reg_write(x.UC_X86_REG_RBP, STACK)

    def code(uc, address, size, _):
        assert bytes(uc.mem_read(address, size)) == image[address:address + size]

    vm.hook_add(u.UC_HOOK_CODE, code)
    vm.emu_start(start, call, count=8)
    assert vm.reg_read(x.UC_X86_REG_RIP) == call
    assert vm.reg_read(x.UC_X86_REG_RCX) == STACK + handle_offset
    assert vm.reg_read(x.UC_X86_REG_RDX) == guid and vm.reg_read(x.UC_X86_REG_R8) == 0
    assert vm.reg_read(x.UC_X86_REG_R9) == table and image[guid:guid + 16] == PROTOCOL.bytes_le
    assert struct.unpack_from('<Q', image, table + 8) == (profile.entry,)
    return dict(table=hex(table), member_rva=hex(profile.entry), installer_called=False)


def topology_record(ids, core_ids, stride, key):
    record = TOPOLOGY['records'](ids, (5, 3), core_ids, (1, 1))
    record[0x33:0x35] = bytes((1, stride - 1))
    struct.pack_into('<4I', record, 0, 3, 3, key, len(record))
    return record


class Replay:
    def __init__(self, image, profile):
        self.image, self.profile = image, profile
        self.instructions = set()
        self.lookup_returns = dict(profile.lookup_returns)
        self.record_lookups = 0

    def run(self, record, *, socket, bus, group, subgroup, core, thread, signature, prior):
        profile, image = self.profile, self.image
        pci = 0xe0000000 + (bus << 20)
        vm = load_image(image)
        for address, size in ((DATA, 0x10000), (CALLBACKS, 0x1000), (pci, 0x1000)):
            vm.mem_map(address, size)

        def put(address, value, fmt='<Q'):
            vm.mem_write(address, struct.pack(fmt, value))

        def get(address, fmt='<Q'):
            return struct.unpack(fmt, vm.mem_read(address, struct.calcsize(fmt)))[0]

        put(profile.boot_pointer, BOOT)
        put(profile.hob_pointer, HOB)
        put(profile.diagnostic_gate, 0, '<B')
        put(BOOT + 0x140, LOCATE)
        put(SERVICE, METADATA)
        for ident in range(2):
            descriptor = META + 0x18 + ident * 0x18
            put(descriptor, 0x22000000 if ident else 0x02000000, '<I')
            put(descriptor + 6, 0x18, '<H')
            put(descriptor + 0xa, ident, '<B')
            put(descriptor + 0xe, (bus if ident == socket else (bus ^ 0x40)) << 20, '<I')

        # An otherwise usable decoy carries a different socket key and stride.
        key = socket << 8
        decoy = topology_record((33, 34), tuple(range(8)), 1, key ^ 0x100)
        records = bytes(decoy + record)
        record_address = APOB + 16 + len(decoy)
        hob = bytearray(0x1020)
        struct.pack_into('<HHI', hob, 0, 4, 0x1018, 0)
        hob[8:24] = HOB_GUID.bytes_le
        struct.pack_into('<B3xIQ', hob, 24, 1, len(records) + 16, APOB)
        struct.pack_into('<HHI', hob, 0x1018, 0xffff, 8, 0)
        vm.mem_write(HOB, bytes(hob))
        vm.mem_write(APOB, struct.pack('<4I', 0x424f5041, 5, len(records) + 16, 16) + records)

        put(STACK, STOP)
        vm.reg_write(x.UC_X86_REG_RSP, STACK)
        for register, value in zip((x.UC_X86_REG_RCX, x.UC_X86_REG_RDX, x.UC_X86_REG_R8, x.UC_X86_REG_R9),
                                   (profile.publication[3], socket, 0, group)):
            vm.reg_write(register, value)
        vm.mem_write(STACK + 40, struct.pack('<3Q', subgroup, core, thread))
        selected = OLD_INDEX
        put(pci + 0xb8, selected, '<I')
        reads, index_writes, queries, returned_records = [], [], [], []
        proposed, cpuid_calls = None, 0

        def return_fixture(value):
            sp = vm.reg_read(x.UC_X86_REG_RSP)
            vm.reg_write(x.UC_X86_REG_RAX, value)
            vm.reg_write(x.UC_X86_REG_RIP, get(sp))
            vm.reg_write(x.UC_X86_REG_RSP, sp + 8)

        def code(uc, address, size, _):
            nonlocal proposed, cpuid_calls
            if address == LOCATE:
                request = bytes(uc.mem_read(uc.reg_read(x.UC_X86_REG_RCX), 16))
                assert request == METADATA_PROTOCOL.bytes_le
                put(uc.reg_read(x.UC_X86_REG_R8), SERVICE)
                return_fixture(0)
                return
            if address == METADATA:
                assert uc.reg_read(x.UC_X86_REG_RCX) == SERVICE
                put(uc.reg_read(x.UC_X86_REG_RDX), META)
                return_fixture(0)
                return
            assert any(lo <= address < hi for lo, hi in profile.ranges), hex(address)
            instruction = bytes(uc.mem_read(address, size))
            assert instruction == image[address:address + size]
            self.instructions.add(address)
            if address == profile.update_call:
                proposed = (uc.reg_read(x.UC_X86_REG_ECX), uc.reg_read(x.UC_X86_REG_EDX),
                            uc.reg_read(x.UC_X86_REG_R8D), get(uc.reg_read(x.UC_X86_REG_R9), '<I'))
                uc.emu_stop()
            if instruction == b'\x0f\xa2':
                assert profile is REFERENCE and uc.reg_read(x.UC_X86_REG_EAX) == 0x80000001
                for register, value in zip((x.UC_X86_REG_EAX, x.UC_X86_REG_EBX, x.UC_X86_REG_ECX, x.UC_X86_REG_EDX),
                                           (signature, 0, 0, 0)):
                    uc.reg_write(register, value)
                uc.reg_write(x.UC_X86_REG_RIP, address + size)
                cpuid_calls += 1
            if address == profile.lookup:
                queries.append(uc.reg_read(x.UC_X86_REG_R8D))
            if address in self.lookup_returns:
                sp = uc.reg_read(x.UC_X86_REG_RSP)
                returned_records.append(get(sp + self.lookup_returns[address]))

        def write(_, access, address, size, value, __):
            nonlocal selected
            if address == pci + 0xb8:
                assert size == 4
                selected = value
                index_writes.append(value)
                return
            # No PCI data writes, firmware globals, or host I/O are allowed.
            assert 0x100000 <= address and address + size <= 0x130000, hex(address)

        def read(_, access, address, size, value, __):
            if address == pci + 0xbc:
                assert size == 4
                reads.append(selected)
                put(address, prior, '<I')

        vm.hook_add(u.UC_HOOK_CODE, code)
        vm.hook_add(u.UC_HOOK_MEM_WRITE, write)
        vm.hook_add(u.UC_HOOK_MEM_READ, read)
        vm.emu_start(profile.entry, STOP, count=12000)
        assert vm.reg_read(x.UC_X86_REG_RIP) == (profile.update_call if proposed else STOP)
        assert selected == get(pci + 0xb8, '<I') == OLD_INDEX
        assert index_writes == ([reads[0], OLD_INDEX] if reads else [])
        assert returned_records == [record_address] * len(queries)
        self.record_lookups += len(queries)
        return reads, proposed, None if proposed else vm.reg_read(x.UC_X86_REG_RAX), queries, cpuid_calls


def check(replay):
    trace = hashlib.sha256()
    counts = dict(routed_cases=0, present_bit_cases=0, truncated_mask_cases=0, rejected_cases=0)
    examples = {}
    reference = replay.profile is REFERENCE
    for stored, stride, group, subgroup, core, thread, signature, reversed_ids in itertools.product(
            (0, 1, 64, 65), (1, 2), (0, 1), range(2), range(8), range(2),
            (GRANITE_SIGNATURE, OTHER_SIGNATURE), (False, True)):
        socket = stored & 1
        bus = 0x42 + socket
        ids = tuple(reversed(range(8))) if reversed_ids else tuple(range(8))
        record = topology_record((19, stored) if group else (stored, 19), ids, stride, socket << 8)
        bit = stride * core + 8 * subgroup + thread
        mask = (1 << bit) & 0xffff
        rejected = (group and not reference) or (not group and not subgroup and not core and thread >= stride)
        if reference:
            coordinate = (0x203c0020 + (stored << 23) if signature == GRANITE_SIGNATURE else
                          0x30081018 + (stored << 25)) & 0xffffffff
        else:
            coordinate = 0x5a818
        # The selected bit starts clear. Other low and high bits have to survive.
        base = 0xa5a55555 & ~mask
        for prior in (base, base | mask) if mask and not rejected else (base,):
            result = replay.run(record, socket=socket, bus=bus, group=group, subgroup=subgroup,
                                core=core, thread=thread, signature=signature, prior=prior)
            reads, proposed, status, queries, cpuid = result
            if rejected:
                assert (reads, proposed, status, queries, cpuid) == ([], None, INVALID_PARAMETER, [socket << 8], 0)
                counts['rejected_cases'] += 1
            else:
                assert reads == [coordinate] and queries == [socket << 8] * 2 and cpuid == int(reference)
                if prior & mask:
                    assert proposed is None and status == DEVICE_ERROR
                    counts['present_bit_cases'] += 1
                else:
                    assert proposed == ((bus << 20) | 0xb8, coordinate, 3, prior | mask) and status is None
                    counts['routed_cases'] += 1
                    counts['truncated_mask_cases'] += not mask
                if not group and subgroup == 0 and core == 0 and thread == 0 and signature == GRANITE_SIGNATURE:
                    examples[stored] = f'{reads[0]:#010x}'
            case = (stored, stride, group, subgroup, core, thread, signature, reversed_ids, prior, result)
            trace.update(json.dumps(case, separators=(',', ':')).encode())
    return dict(**counts, total_cases=sum(counts[k] for k in ('routed_cases', 'present_bit_cases', 'rejected_cases')),
                instructions=len(replay.instructions), verified_apob_record_lookups=replay.record_lookups,
                granite_address_by_stored_group=examples, trace_sha256=trace.hexdigest())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('reference', 'reference-depex', 'alternate', 'alternate-depex', 'output'):
        parser.add_argument('--' + name, type=Path, required=True)
    args = parser.parse_args()
    assert u.__version__ == '2.1.4'
    reference_prereqs = pinned_prerequisites(args.reference_depex, REFERENCE)
    alternate_prereqs = pinned_prerequisites(args.alternate_depex, ALTERNATE)
    results = {}
    for name, profile in (('reference', REFERENCE), ('alternate', ALTERNATE)):
        image = pinned_image(getattr(args, name), profile)
        results[name] = dict(sha256=profile.sha256, depex_sha256=profile.depex_sha256,
                             publication=publication(image, profile), **check(Replay(image, profile)))
    report = dict(schema=1, protocol_guid=str(PROTOCOL), profiles=results, hardware_execution=False,
                  register_data_writes=0, active_service_verified=False, physical_mapping_verified=False,
                  static_dispatch=dispatch_eligibility(reference_prereqs, alternate_prereqs),
                  synthetic_inputs=['UEFI protocol lookup and metadata', 'HOB and APOB records',
                                    'PCI data replies', 'CPUID signature for the reference service'])
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')
    print('Checked ' + ', '.join(f'{k}: {v["total_cases"]} cases' for k, v in results.items()))


if __name__ == '__main__':
    main()

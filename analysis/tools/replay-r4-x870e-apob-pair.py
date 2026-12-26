#!/usr/bin/env python3
"""Replay two BIOS 2503 providers with bounded synthetic descriptor/container pairs."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import struct

from capstone import Cs, CS_ARCH_X86, CS_MODE_64

HANDOFF = runpy.run_path(str(Path(__file__).with_name('firmware-granite-apob-handoff.py')))
H = HANDOFF['HELPERS']
u, x = HANDOFF['u'], HANDOFF['x']
GUID = HANDOFF['GUID']
END = struct.pack('<HHI', 0xffff, 8, 0)
NON_GUID = struct.pack('<HHI', 2, 8, 0)
LOW, HIGH = 0x310000, 0x100310000
INSTANCE = 0x102
QUIRK = 'x870e_apob_descriptor_size_ignored'


def sha(data):
    return hashlib.sha256(data).hexdigest()


def descriptor(pointer, declared, supported=1, size=40, guid=GUID, fill=0):
    assert 40 <= size <= 0xffff and size % 8 == 0
    fields = bytes([supported]) + bytes([fill]) * 3 + struct.pack('<IQ', declared, pointer)
    return struct.pack('<HHI', 4, size, 0) + guid + fields + bytes([fill]) * (size - 40)


def native(image, role, hob, containers, instance):
    """Only stack/output may be written; the containers are separate emulated buffers."""
    p = HANDOFF['PROFILES'][role]
    haddr, out, stack, stop = (HANDOFF[k] for k in ('HOB', 'OUT', 'STACK', 'STOP'))
    vm = u.Uc(u.UC_ARCH_X86, u.UC_MODE_64)
    for address, limit in ((0, 0x10000), (0x100000, 0x20000), (haddr, 0x10000), (out, 0x1000)):
        vm.mem_map(address, limit)
    vm.mem_write(0, image)
    vm.mem_write(p['cache'], struct.pack('<Q', haddr))
    vm.mem_write(p['diagnostic'], bytes(8))
    vm.mem_write(p['assertion'], bytes(1))
    vm.mem_write(haddr, hob)
    for address, data in containers.items():
        assert 0 < len(data) <= 0x10000 and 0x10000 <= address < 1 << 47
        base = address & ~0xfff
        vm.mem_map(base, (address + len(data) - base + 0xfff) & ~0xfff)
        vm.mem_write(address, data)
    vm.mem_write(stack, struct.pack('<Q', stop))
    vm.mem_write(stack + 0x28, struct.pack('<Q', out))
    vm.reg_write(x.UC_X86_REG_R8, instance)
    vm.reg_write(x.UC_X86_REG_RSP, stack)
    seen = set()
    selected = []
    reads = []
    support_pc = 0x2c11 if role == 'a' else 0x2b81
    for address, size in ((0, 0x10000), (haddr, 0x10000)):
        vm.mem_protect(address, size, u.UC_PROT_READ | (u.UC_PROT_EXEC if address == 0 else 0))

    def code(cpu, address, size, _):
        if address == stop:
            cpu.emu_stop()
            return
        assert any(start <= address < end for start, end in p['ranges']), hex(address)
        raw = bytes(cpu.mem_read(address, size))
        assert raw == image[address:address + size]
        assert raw[0] not in (0xe4, 0xe5, 0xe6, 0xe7, 0xec, 0xed, 0xee, 0xef)
        assert raw[:2] != b'\x66\xef'
        seen.add(address)
        if address == support_pc:
            selected.append(cpu.reg_read(x.UC_X86_REG_RDI) - haddr - 24)

    def memory_read(_cpu, _access, address, size, _value, _user):
        if haddr <= address < haddr + 0x10000:
            assert address + size <= haddr + len(hob)
            reads.append((address - haddr, size))

    def memory_write(_cpu, _access, address, size, _value, _user):
        assert (0x100000 <= address and address + size <= 0x120000 or
                out <= address and address + size <= out + 8)

    vm.hook_add(u.UC_HOOK_CODE, code)
    vm.hook_add(u.UC_HOOK_MEM_READ, memory_read)
    vm.hook_add(u.UC_HOOK_MEM_WRITE, memory_write)
    vm.emu_start(p['entry'], stop + 1, count=16000)
    assert vm.reg_read(x.UC_X86_REG_RIP) == stop
    status = vm.reg_read(x.UC_X86_REG_RAX)
    pointer, = struct.unpack('<Q', vm.mem_read(out, 8))
    assert len(selected) <= 1
    pos = selected[0] if selected else None
    supported = declared = address = None
    if pos is not None:
        supported, declared, address = struct.unpack_from('<B3xIQ', hob, pos + 24)
        assert (pos + 24, 1) in reads
        assert bool(supported) == ((pos + 32, 8) in reads)
        assert all(off + count <= pos + 28 or off >= pos + 32 for off, count in reads)
    record = None
    record_hash = None
    if pointer:
        assert address in containers
        data = containers[address]
        record = pointer - address
        assert 0 <= record <= len(data) - 48
        assert struct.unpack_from('<III', data, record) == (3, 3, instance)
        record_size, = struct.unpack_from('<I', data, record + 12)
        assert 48 <= record_size <= len(data) - record
        record_hash = sha(data[record:record + record_size])
    return dict(efi_status=hex(status), first_descriptor_offset=pos, supported=supported,
                descriptor_size=declared, descriptor_address=hex(address) if address is not None else None,
                selected_record_offset=record, selected_record_sha256=record_hash,
                descriptor_size_read=False), seen


def cases():
    target = HANDOFF['record'](INSTANCE)
    altered = bytearray(target)
    altered[0x30] = 4  # Distinct stored group ID, independent of the selector's header.
    first = HANDOFF['container']([target])
    second = HANDOFF['container']([bytes(altered)])
    later = HANDOFF['container']([HANDOFF['record'](0, 1, 7, 48), target])
    desc = lambda address, **kw: descriptor(address, len(first), **kw)
    one, two = desc(LOW), desc(HIGH)
    for flag in (0, 1, 2, 0x80, 0xff):
        for length in (0, len(first)-1, len(first), len(first)+1, 0xffffffff):
            yield (f'support-{flag:02x}-size-{length}', descriptor(LOW, length, flag)+END,
                   {LOW:first}, 0, 32 if flag else None)
    wrong_first = bytes([GUID[0]^1])+GUID[1:]
    wrong_last = GUID[:-1]+bytes([GUID[-1]^1])
    for tag, records, inputs, chosen, offset in (
            ('same-low-dword-first', one+two+END, {LOW:first, HIGH:later}, 0, 32),
            ('same-low-dword-reversed', two+one+END, {LOW:first, HIGH:later}, 0, 80),
            ('first-disabled', desc(LOW,supported=0)+two+END, {LOW:first,HIGH:later}, 0, None),
            ('second-disabled', one+desc(HIGH,supported=0)+END, {LOW:first,HIGH:later}, 0, 32),
            ('first-misses-instance', one+two+END, {LOW:HANDOFF['container']([HANDOFF['record'](7)]),HIGH:later}, 0, None),
            ('foreign-guid-first-half', desc(LOW,guid=wrong_first)+two+END, {HIGH:later}, 40, 80),
            ('foreign-guid-last-half', desc(LOW,guid=wrong_last)+two+END, {HIGH:later}, 40, 80),
            ('end-before-descriptor', NON_GUID+END+one, {LOW:first}, None, None),
            ('unrelated-and-end', NON_GUID+END, {}, None, None),
            ('same-hob-capture-a', two+END, {HIGH:first}, 0, 32),
            ('same-hob-capture-b', two+END, {HIGH:second}, 0, 32),
            ('pei-allocation-size', NON_GUID+desc(HIGH,size=0x1018,fill=0xa5)+END, {HIGH:first}, 8, 32),
            ('unrelated-after-selected', two+NON_GUID+END, {HIGH:first}, 0, 32)):
        yield tag, records, inputs, chosen, offset


def observed_instructions(image, role, seen):
    decoder = Cs(CS_ARCH_X86, CS_MODE_64)
    anchors = ([0x9b8,0x9bf,0x9cf,0x9d8,0x2bf1,0x2c11,0x2c1a,0x2c2a,0x2c43] if role == 'a'
               else [0xa00,0xa07,0xa17,0xa20,0x2b61,0x2b81,0x2b8a,0x2b9a,0x2bb3])
    result = []
    for pc in anchors:
        assert pc in seen
        ins = next(decoder.disasm(image[pc:pc+16], pc, count=1))
        result.append(dict(rva=hex(pc), bytes=ins.bytes.hex(), text=ins.mnemonic+' '+ins.op_str))
    return result


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--provider-a', type=Path, required=True)
    p.add_argument('--provider-b', type=Path, required=True)
    p.add_argument('--fixtures', type=Path, help='include the committed descriptor HOB list and APOB sample')
    group = p.add_mutually_exclusive_group(required=True)
    group.add_argument('--output', type=Path)
    group.add_argument('--check', type=Path)
    args = p.parse_args()
    if not __debug__:
        p.error('original-byte replay requires assertions')
    runs = list(cases())
    fixture = None
    if args.fixtures:
        hob = (args.fixtures/'granite-apob-pair-r4.hoblist').read_bytes()
        apob = (args.fixtures/'granite-apob-pair-r4.apob').read_bytes()
        # This is a test fixture with known layout. Hash both files and check
        # the outcome against the explicit instance and its actual record header.
        at = 0
        while True:
            kind, size = struct.unpack_from('<HH', hob, at)
            assert size >= 8 and at+size <= len(hob) and kind != 0xffff
            if kind == 4 and hob[at+8:at+24] == GUID:
                break
            at += size
        assert size >= 40 and hob[at+24] != 0
        pointer, = struct.unpack_from('<Q', hob, at+32)
        record_at, = struct.unpack_from('<I', apob, 12)
        while struct.unpack_from('<III', apob, record_at) != (3,3,INSTANCE):
            size, = struct.unpack_from('<I', apob, record_at+12)
            assert size >= 48 and record_at+size <= len(apob)
            record_at += size
        runs.append(('committed-import',hob,{pointer:apob},at,record_at))
        fixture = {'hoblist_sha256':sha(hob),'apob_sha256':sha(apob)}
    providers, oracle = {}, None
    for role in ('a','b'):
        path = getattr(args, 'provider_'+role)
        expected_sha = H['PROVIDERS'][role][0]
        image = H['image'](path, expected_sha)
        observations, seen = [], set()
        for name, hob, containers, chosen, record_at in runs:
            actual, executed = native(image, role, hob, containers, INSTANCE)
            assert actual['first_descriptor_offset'] == chosen and actual['selected_record_offset'] == record_at, name
            assert actual['efi_status'] == hex(0 if record_at is not None else HANDOFF['NOT_FOUND']), name
            seen.update(executed)
            observations.append(dict(name=name, hob_sha256=sha(hob), **actual))
        if oracle is not None:
            assert observations == oracle
        oracle = observations
        providers[role] = dict(sha256=expected_sha, record_selector_rva=hex(HANDOFF['PROFILES'][role]['entry']),
                               executed_cases=len(observations), visited_instruction_addresses=len(seen),
                               instruction_anchors=observed_instructions(image, role, seen))
    pairs = [r for r in oracle if r['name'].startswith('same-hob-capture-')]
    assert pairs[0]['hob_sha256'] == pairs[1]['hob_sha256']
    assert pairs[0]['selected_record_sha256'] != pairs[1]['selected_record_sha256']
    result = dict(schema=1, platform='ASUS ProArt X870E-CREATOR WIFI BIOS 2503', track='B',
                  experiment='Bounded DXE descriptor selection on independently supplied synthetic APOB containers',
                  hardware_accessed=False, same_boot_verified=False, physical_mapping_verified=False,
                  reference_provider_selected_on_hardware=False, fixture=fixture, providers=providers,
                  original_instruction_replays=2*len(runs), paired_provider_comparisons=len(runs),
                  legacy_quirk=[QUIRK], cases=oracle,
                  limitations=['UEFI cached HOB list, independent APOB data and service state are synthetic.',
                               'Only complete, initialized original-provider inputs are executed. Missing capture bytes are an offline import condition.'])
    if args.check:
        assert json.loads(args.check.read_bytes()) == result, 'pinned evidence differs from fresh replay'
    else:
        args.output.write_bytes((json.dumps(result,indent=2)+'\n').encode())
    print(f"{result['original_instruction_replays']} provider calls, {len(runs)} paired outcomes")


if __name__ == '__main__':
    main()

#!/usr/bin/env python3
"""Replay the two BIOS 2503 setup encoders and host configuration initializers."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import struct

from unicorn import Uc, UC_ARCH_X86, UC_HOOK_CODE, UC_HOOK_MEM_WRITE, UC_MODE_32, UC_MODE_64
from unicorn.x86_const import (UC_X86_REG_EAX, UC_X86_REG_ECX, UC_X86_REG_EDX,
                               UC_X86_REG_EIP, UC_X86_REG_ESI, UC_X86_REG_ESP,
                               UC_X86_REG_R8, UC_X86_REG_RAX, UC_X86_REG_RCX, UC_X86_REG_RDX,
                               UC_X86_REG_RIP, UC_X86_REG_RSP)


SAMPLES = {
    'pcd_names': ('Freeform_subtype_GUID_B81C4AA7', '9cf8abc82e1744b1e2b2e7414c5c2b8c4ab43a44638b8e735f7e62b21b24ba67'),
    'producer': ('TE_image_C8F6D366', 'c76d2ac61c511c113406297113d999f9cf7f1827c3b4413029907d5f7966ecb6'),
    'dxe': ('PE32_image_AC991242', '61a6f2850ea3cd207264d4c831dbaff253a53137eefcc5a3890e254698c10963'),
    'STX': ('Raw_D28F233A', '61390e853fd4b1d86dee51125ed2827babb7c86eba911a4b09ebe7bf9d48de69'),
    'RPL': ('Raw_467649FB', '18e3acb65954fad4870cf07b67839b87100b42faf701e1d3f3aafb6a8611bff7')}

# Both original modules use relative x86 calls. Code, stack, records, PCD
# tables and scripted procedure addresses occupy separate synthetic pages.
CODE, RAM, STOP = 0x1000000, 0x2000000, 0x2020000
STACK, PCD, RECORD, OUTPUT, SOURCE = (RAM + x for x in (0xf000, 0x11000, 0x12000, 0x14000, 0x16000))
LAYOUTS = {'STX': (0x103a, 0x1ca), 'RPL': (0x182c, 0x1d9)}
HOST = {0x30a0: (0x8830, 0x598), 0x36bc: (0x8290, 0x59c)}


def pinned(dump, name):
    prefix, digest = SAMPLES[name]
    for candidate in sorted(dump.glob('Section_' + prefix + '*_body.bin')):
        data = candidate.read_bytes()
        if hashlib.sha256(data).hexdigest() == digest:
            return data
    raise ValueError(f'Missing or changed BIOS 2503 component {prefix} ({digest})')


def layout(blob, kind):
    sizes = {f'UINT{bits}': bits // 8 for bits in (8, 16, 32, 64)}
    names = {}
    for body, typename in re.findall(r'typedef struct \{([^}]+)\} (\w+);', blob.decode('ascii')):
        pos = 0
        fields = {}
        for line in body.splitlines():
            if not line.strip():
                continue
            typ, field, count = re.fullmatch(r'\s*(\w+) (\w+)(?:\[(\d+)\])?;\s*', line).groups()
            fields[field] = pos
            pos += sizes[typ] * int(count or 1)
        sizes[typename] = pos
        names[typename] = fields
    config = 'AOD_CONFIG_' + kind
    start = LAYOUTS[kind][1]
    for index, (freq, temp) in enumerate((f, t) for f in ('Min', 'Low', 'Med', 'High', 'Max')
                                        for t in ('Low', 'Med', 'High')):
        base = f'AodCurveShaper{freq}Frq{temp}Temp'
        assert [names[config][base + k] for k in ('', 'Sign', 'Magnitude')] == [start + 3*index + j for j in range(3)]
    return sizes[config]


def machine(data, bits):
    cpu = Uc(UC_ARCH_X86, UC_MODE_32 if bits == 32 else UC_MODE_64)
    cpu.mem_map(CODE, (len(data) + 0xfff) & ~0xfff)
    cpu.mem_write(CODE, data)
    cpu.mem_map(RAM, 0x21000)
    cpu.reg_write(UC_X86_REG_ESP if bits == 32 else UC_X86_REG_RSP, STACK)
    cpu.mem_write(STACK, STOP.to_bytes(bits // 8, 'little'))
    return cpu


def returned(cpu, bits, value):
    sp, pc, result = ((UC_X86_REG_ESP, UC_X86_REG_EIP, UC_X86_REG_EAX) if bits == 32 else
                      (UC_X86_REG_RSP, UC_X86_REG_RIP, UC_X86_REG_RAX))
    addr = cpu.reg_read(sp)
    cpu.reg_write(result, value)
    cpu.reg_write(pc, int.from_bytes(cpu.mem_read(addr, bits // 8), 'little'))
    cpu.reg_write(sp, addr + bits // 8)


def encode(body, kind, size, triples, failure=None):
    entry, start = LAYOUTS[kind]
    cpu = machine(body, 32)
    record = bytearray([0xcc] * size)
    record[start:start + 45] = bytes(byte for cell in triples for byte in cell)
    cpu.mem_write(RECORD, bytes(record))
    cpu.mem_write(OUTPUT, b'\xa5' * 17)
    setter = RAM + 0x17010
    cpu.mem_write(PCD + 0x48, struct.pack('<I', setter))
    submissions = []

    def hook(vm, address, _, __):
        offset = address - CODE
        if offset == 0x40da:
            returned(vm, 32, 0 if failure == 'allocation' else OUTPUT + 1)
        elif offset == 0x340:
            vm.mem_write(vm.reg_read(UC_X86_REG_EDX), struct.pack('<I', RECORD))
            returned(vm, 32, 0x8000000e if failure == 'locate' else 0)
        elif offset == 0x187b and kind == 'RPL':
            # The local firmware services vector and optional input notification
            # are fixtures. The original input pointer and all 15 branches run.
            sp = vm.reg_read(UC_X86_REG_ESP)
            saved = struct.unpack('<I', vm.mem_read(sp + 0x10, 4))[0]
            assert saved == RECORD
            vm.reg_write(UC_X86_REG_ESI, saved)
            vm.reg_write(UC_X86_REG_EIP, CODE + 0x18cb)
        elif offset == 0x4215:
            returned(vm, 32, PCD)
        elif address == setter:
            token, low, high = struct.unpack('<III', vm.mem_read(vm.reg_read(UC_X86_REG_ESP) + 4, 12))
            assert (token, low, high) == (0x520, OUTPUT + 1, 0)
            submissions.append(bytes(vm.mem_read(low, 15)))
            returned(vm, 32, 0)

    cpu.hook_add(UC_HOOK_CODE, hook)
    cpu.emu_start(CODE + entry, STOP, count=3000)
    assert cpu.reg_read(UC_X86_REG_EIP) == STOP
    assert cpu.reg_read(UC_X86_REG_EAX) == {None: 0, 'allocation': 0x80000009, 'locate': 0x8000000e}[failure]
    assert bytes(cpu.mem_read(OUTPUT, 17))[::16] == b'\xa5\xa5'
    expected = bytes(((-mag if sign else mag) & 255) if mode == 1 else 0 for mode, sign, mag in triples)
    assert submissions == ([] if failure else [expected])
    return submissions[0] if submissions else None


def build_host(body, entry, settings, replies, template_markers=False):
    template, size = HOST[entry]
    cpu = machine(body, 64)
    cpu.reg_write(UC_X86_REG_RCX, OUTPUT)
    cpu.mem_write(OUTPUT - 1, b'\xa5' * (size + 2))
    cpu.mem_write(SOURCE, settings)
    marker = bytes(range(0x91, 0xa0))
    if template_markers:
        # This controlled data substitution tests copy provenance. Executable
        # bytes are identical, and the pinned original template is separately tested.
        cpu.mem_write(CODE + template + 0x4c0, marker)
    for displacement in (8, 0x10, 0x18, 0x20, 0x30):
        cpu.mem_write(PCD + displacement, struct.pack('<Q', RAM + 0x18000 + displacement))
    results = iter(replies)
    checked = []

    def hook(vm, address, _, __):
        if address == CODE + 0x5038:
            returned(vm, 64, PCD)
        elif RAM + 0x18000 <= address < RAM + 0x18100:
            value = 0
            if address == RAM + 0x18020:
                assert vm.reg_read(UC_X86_REG_RCX) == 0x520
                value = next(results)
                checked.append(value)
            returned(vm, 64, value)

    cpu.hook_add(UC_HOOK_CODE, hook)
    cpu.emu_start(CODE + entry, STOP, count=8000)
    assert cpu.reg_read(UC_X86_REG_RIP) == STOP and checked == list(replies)
    captured = bytes(cpu.mem_read(OUTPUT - 1, size + 2))
    assert captured[0] == captured[-1] == 0xa5
    first, second = captured[0x4c1:0x4d0], captured[0x4d0:0x4df]
    assert first == (marker if template_markers else bytes(15))
    assert second == (settings if replies[-1] == SOURCE else body[template + 0x4cf:template + 0x4de])
    return [first.hex(), second.hex()]


def apply_platform_settings(body, match_bits, pcd_reply):
    """Run the four concrete setup branches before the external IDS callback."""
    cpu = machine(body, 64)
    cpu.reg_write(UC_X86_REG_RDX, OUTPUT)
    initial = bytes((53 * i + 9) & 255 for i in range(0x59c))
    cpu.mem_write(OUTPUT, initial)
    for displacement in (8, 0x10, 0x18, 0x78, 0xa0):
        cpu.mem_write(PCD + displacement, struct.pack('<Q', RAM + 0x18000 + displacement))
    selectors = [(0xa60f00, 0), (0xa60f00, 1), (0xb40f00, 0), (0xb40f00, 1)]
    entries = [0x21a8, 0x2aa4, 0x2474, 0x2784]
    seen, branches, writes = [], [], []

    def hook(vm, address, _, __):
        offset = address - CODE
        if offset == 0x6368:
            key = tuple(struct.unpack('<IB', vm.mem_read(vm.reg_read(UC_X86_REG_RCX), 5)))
            assert key == selectors[len(seen)]
            seen.append(key)
            returned(vm, 64, (match_bits >> (len(seen) - 1)) & 1)
        elif offset in entries:
            branches.append(offset)
        elif offset == 0x5038:
            returned(vm, 64, PCD)
        elif RAM + 0x18000 <= address < RAM + 0x18100:
            returned(vm, 64, pcd_reply)
        elif offset in (0x2e0, 0x5074, 0x3ce0, 0x6ce8, 0x6d10, 0x6dd8, 0x52cc):
            # CPUID, PCD set, topology, mailbox and register service calls.
            # Their buffers are local stack temporaries on this path.
            returned(vm, 64, 0)

    def write(_, __, address, n, ___, ____):
        if OUTPUT <= address < OUTPUT + len(initial):
            writes.append((address - OUTPUT, n))

    cpu.hook_add(UC_HOOK_CODE, hook)
    cpu.hook_add(UC_HOOK_MEM_WRITE, write)
    cpu.emu_start(CODE + 0x2d20, STOP, count=12000)
    assert cpu.reg_read(UC_X86_REG_RIP) == STOP and seen == selectors
    assert branches == [e for i,e in enumerate(entries) if (match_bits >> i) & 1]
    assert all(offset + n <= 0x4c0 or offset >= 0x4de for offset,n in writes)
    assert bytes(cpu.mem_read(OUTPUT + 0x4c0, 30)) == initial[0x4c0:0x4de]
    if match_bits:
        assert (0x4b9, 1) in writes
        if pcd_reply == 1:
            assert (0x4be, 2) in writes
    return len(writes)


def ids_override(body, inputs, table_present, external_found):
    cpu = machine(body, 64)
    initial = bytes(range(0x30, 0x4e))
    cpu.mem_write(OUTPUT + 0x4c0, initial)
    cpu.reg_write(UC_X86_REG_R8, OUTPUT)
    cpu.reg_write(UC_X86_REG_RDX, RECORD)
    # At the BIOS module's preferred image base zero these are genuine RVAs.
    # Rebase the two PE DIR64 fixups that this dispatch actually dereferences.
    page, length = struct.unpack_from('<II', body, 0x9700)
    relocations = set()
    pos = 0x9700
    while length >= 8:
        entries = struct.unpack_from('<' + 'H' * ((length - 8)//2), body, pos + 8)
        relocations.update(page + (entry & 0xfff) for entry in entries if entry >> 12 == 10)
        pos += length
        page, length = struct.unpack_from('<II', body, pos)
    assert {0x8e60, 0x8e28} <= relocations
    assert struct.unpack_from('<II', body, 0x8e40) == (0x53444924, 1)
    assert struct.unpack_from('<QQ', body, 0x8e20) == (0xb0000012, 0x73d4)
    assert struct.unpack_from('<Q', body, 0x8e60) == (0x8e00,)
    for off in (0x8e60, 0x8e28):
        cpu.mem_write(CODE + off, struct.pack('<Q', CODE + struct.unpack_from('<Q', body, off)[0]))
    if not table_present:
        cpu.mem_write(CODE + 0x8e40, bytes(4))
    services, api = PCD + 0x300, PCD + 0x600
    cpu.mem_write(CODE + 0x8f10, struct.pack('<Q', services))
    cpu.mem_write(services + 0x140, struct.pack('<Q', RAM + 0x19100))
    cpu.mem_write(api, struct.pack('<Q', RAM + 0x19110))
    for disp in (0x10, 0x18, 0x78):
        cpu.mem_write(PCD + disp, struct.pack('<Q', RAM + 0x18000 + disp))
    events, writes = [], []

    def hook(vm, address, _, __):
        off = address - CODE
        if off == 0x73d4:
            assert vm.reg_read(UC_X86_REG_RCX) == 0xb0000012 and vm.reg_read(UC_X86_REG_R8) == OUTPUT
            events.append('builtin')
        elif off == 0x70f8:
            if inputs is not None:
                vm.mem_write(vm.reg_read(UC_X86_REG_RDX), struct.pack('<Q', inputs))
            returned(vm, 64, int(inputs is None))
        elif off == 0x5038:
            returned(vm, 64, PCD)
        elif off in (0x5074, 0x6368, 0x4e34) or RAM + 0x18000 <= address < RAM + 0x18100:
            returned(vm, 64, 0)
        elif address == RAM + 0x19100:
            assert vm.reg_read(UC_X86_REG_RCX) == CODE + 0x8010
            events.append('locate_external')
            vm.mem_write(vm.reg_read(UC_X86_REG_R8), struct.pack('<Q', api))
            returned(vm, 64, 0 if external_found else (1 << 63) | 14)
        elif address == RAM + 0x19110:
            assert vm.reg_read(UC_X86_REG_R8) == 0xb0000012
            context = struct.unpack('<QQ', vm.mem_read(vm.reg_read(UC_X86_REG_RDX), 16))
            assert context == (RECORD, OUTPUT)
            events.append('external')
            vm.mem_write(context[1] + 0x4c0, b'\xee' * 15)
            returned(vm, 64, 0)

    def write(_, __, address, n, ___, ____):
        if OUTPUT <= address < OUTPUT + 0x59c:
            writes.append((address - OUTPUT, n))

    cpu.hook_add(UC_HOOK_CODE, hook)
    cpu.hook_add(UC_HOOK_MEM_WRITE, write)
    cpu.emu_start(CODE + 0x7004, STOP, count=10000)
    assert cpu.reg_read(UC_X86_REG_RIP) == STOP
    assert events == (['builtin'] if table_present else ['locate_external'] + (['external'] if external_found else []))
    assert all(off + n <= 0x4c0 or off >= 0x4de for off,n in writes)
    assert bytes(cpu.mem_read(OUTPUT + 0x4c0, 30)) == (b'\xee' * 15 + initial[15:] if 'external' in events else initial)
    return dict(input=inputs, original_table=table_present, external_available=external_found,
                events=events, direct_object_writes=len(writes), return_status=cpu.reg_read(UC_X86_REG_RAX))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--dump', type=Path, required=True, help='UEFIExtract flattened section bodies')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    if not __debug__:
        parser.error('instruction replay requires enabled assertions')
    samples = {name:pinned(args.dump, name) for name in SAMPLES}
    table = samples['pcd_names']
    name = b'PcdCurveShaperPsmArray\0'
    pos = table.index(name)
    assert table.count(name) == 1 and table[pos-2:pos] == b'\x20\x05'
    assert table[pos+0x30:pos+0x30+29] == b'gEfiAmdAgesaPkgTokenSpaceGuid'
    sizes = {kind: layout(samples[kind], kind) for kind in LAYOUTS}
    digest = hashlib.sha256()
    cases = 0
    host_cases = []
    for kind in LAYOUTS:
        for seed in range(256):
            for sign in (0, 255):
                triples = [(1, sign, (seed + i * 17) & 255) for i in range(15)]
                digest.update(encode(samples['producer'], kind, sizes[kind], triples))
                cases += 1
        for seed in range(16):
            triples = [((0, 1, 2, 255)[(seed + i) % 4], (0, 1, 255)[(seed + i//4) % 3],
                        (seed * 8 + i*17) & 255) for i in range(15)]
            digest.update(encode(samples['producer'], kind, sizes[kind], triples))
            cases += 1
        for status in ('allocation', 'locate'):
            assert encode(samples['producer'], kind, sizes[kind], triples, status) is None
    counts = {'setup_encodings': cases, 'setup_failures': 4}
    triples = [(1, i % 3, i * 9 + 1) for i in range(15)]
    settings = encode(samples['producer'], 'RPL', sizes['RPL'], triples)
    for entry in HOST:
        for replies in ([SOURCE, SOURCE], [0], [SOURCE, 0], [SOURCE, OUTPUT + 0x4cf]):
            for markers in (False, True):
                first, second = build_host(samples['dxe'], entry, settings, replies, markers)
                host_cases.append([hex(entry), [hex(r) for r in replies], markers, first, second])
    counts['host_initializations'] = len(host_cases)
    setup_writes = [apply_platform_settings(samples['dxe'], bits, reply)
                    for bits in range(16) for reply in (0, 1, 2)]
    counts['platform_overrides'] = len(setup_writes)
    ids = [ids_override(samples['dxe'], value, True, True) for value in (None, 0, 1, 2, 0xff)]
    ids.extend(ids_override(samples['dxe'], None, False, found) for found in (False, True))
    counts['ids_dispatch'] = len(ids)
    report = dict(
        board='ASUS ProArt X870E-CREATOR WIFI', bios='2503', hardware_execution=False,
        sources={name: dict(section_prefix=prefix, sha256=sha) for name, (prefix,sha) in SAMPLES.items()},
        named_pcd=dict(offset=hex(pos), token='0x520', name=name[:-1].decode(), namespace='gEfiAmdAgesaPkgTokenSpaceGuid'),
        setup={kind: dict(raw_te_file_entry=hex(v[0]), first_triplet=hex(v[1]), record_bytes=sizes[kind])
               for kind,v in LAYOUTS.items()},
        dxe={hex(entry): dict(template_rva=hex(off), size=hex(size), template_sha256=hashlib.sha256(
            samples['dxe'][off:off+size]).hexdigest()) for entry,(off,size) in HOST.items()},
        pcd_read_offsets=['0x3658,0x3667','0x3bf0,0x3bff'], pcd_copy_offsets=['0x3684','0x3c1c'],
        source_address_of_encoded_data='PEI setter at file offset 0x4231 calls the PPI at +0x48 with token, low and high',
        named_positions='Min/Low/Med/High/Max frequency, each at Low/Med/High temperature',
        counts=counts, encoder_output_digest=digest.hexdigest(), host_cases=host_cases,
        platform_override={'entry':'0x2d20', 'helpers':['0x21a8','0x2aa4','0x2474','0x2784'],
                           'selector_values':['0xa60f00/0','0xa60f00/1','0xb40f00/0','0xb40f00/1'],
                           'pcd_reply_fixtures':[0,1,2], 'data_writes_observed':sum(setup_writes),
                           'writes_overlapping_0x4c0_through_0x4dd':0,
                           'highest_adjacent_write':'0x4be (2 bytes)'},
        ids={'dispatcher':'0x7004', 'stock_header':'0x8e40', 'original_hook_record':'0x8e20',
             'original_handler':'0x73d4', 'original_handler_return':'0x7a4d clears eax',
             'external_protocol_guid':'0ecad4a0-75e9-46d7-a3a6-81fe173f2eca',
             'external_protocol_call':'0x70d3', 'cases':ids},
        boundaries=['raw TE file offsets differ from original TE RVAs; DXE file offsets here equal RVAs',
                    'allocation, setup protocol location, RPL input dispatch, CPU matching, PCD and IDS option replies are scripted',
                    'IDS mutation counterexample substitutes the table signature and an external protocol; it is not a stock host trace',
                    'selecting one of the two layouts at boot, other upload sources, captured runtime state and hardware are outside these slices',
                    'UEFI templates initially zero +0x4c0..0x4ce; the PCD pointer supplies only +0x4cf..0x4dd',
                    'the 0x598/0x59c host objects do not by length alone identify the 0x594 SMU receive object'])
    args.output.write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')
    print(f'Passed {counts}')


if __name__ == '__main__':
    main()

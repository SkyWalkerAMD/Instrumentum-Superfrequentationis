#!/usr/bin/env python3
"""Replay the ASUS 2503 DXE table pointer through the Granite 98.84.0 SMU upload."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import struct

import unicorn as uc
from unicorn import x86_const as x


TOOLS = Path(__file__).resolve().parent
HOST = runpy.run_path(str(TOOLS / 'firmware-granite-register-core-selection.py'))
SAVE = runpy.run_path(str(TOOLS / 'firmware-granite-shaper-save-area.py'))
CONFIG, LENGTH, STATE = SAVE['CONFIG'], SAVE['SIZE'], 0x7fd0
WINDOW = 0x4000000


def host_upload(image, address, enabled):
    """Run the DXE's decision, argument packing and mailbox writes on synthetic registers."""
    vm = HOST['load_image'](image)
    frame, stack = 0x110000, 0x120000
    vm.reg_write(x.UC_X86_REG_RBP, frame)
    vm.reg_write(x.UC_X86_REG_RSP, stack)
    vm.reg_write(x.UC_X86_REG_R14, 0x106000)
    vm.reg_write(x.UC_X86_REG_RBX, 0 if enabled else 0x8000)
    vm.mem_write(frame + 0x67, struct.pack('<Q', address))
    packets, writes = [], []
    transport_context = None
    trace = hashlib.sha256()

    def returned(value=0):
        rsp = vm.reg_read(x.UC_X86_REG_RSP)
        vm.reg_write(x.UC_X86_REG_RIP, struct.unpack('<Q', vm.mem_read(rsp, 8))[0])
        vm.reg_write(x.UC_X86_REG_RSP, rsp + 8)
        vm.reg_write(x.UC_X86_REG_RAX, value)

    def step(_, pc, size, data):
        nonlocal transport_context
        trace.update(struct.pack('<I', pc))
        if pc in (0xee4, 0x12c3):
            vm.emu_stop()
        elif pc == 0x6d10:  # Target descriptor's bus address is a fixture.
            returned(0x12300000)
        elif pc == 0x4de0:  # Diagnostic output.
            returned()
        elif pc == 0x52cc:
            assert vm.reg_read(x.UC_X86_REG_EDX) == 0x3b1057c
            vm.mem_write(vm.reg_read(x.UC_X86_REG_R9), struct.pack('<I', 1))
            returned()
        elif pc == 0x533c:
            register = vm.reg_read(x.UC_X86_REG_EDX)
            value = struct.unpack('<I', vm.mem_read(vm.reg_read(x.UC_X86_REG_R9), 4))[0]
            writes.append((register, value))
            returned()
        elif pc == 0x6dd8:
            transport_context = vm.context_save()
        elif pc == 0x6ee6:  # The command was posted. Later completion and readback are fixtures.
            assert [reg for reg, _ in writes] == [0x3b1057c, *range(0x3b109c4, 0x3b109dc, 4), 0x3b10530]
            assert writes[0][1] == 0
            packets.append((writes[-1][1], [v for _, v in writes[1:-1]]))
            writes.clear()
            vm.context_restore(transport_context)
            returned(1)

    vm.hook_add(uc.UC_HOOK_CODE, step)
    vm.emu_start(0xe91, 0, count=18000)
    assert vm.reg_read(x.UC_X86_REG_RIP) == (0xee4 if enabled else 0x12c3)
    assert packets == ([(5, [address & 0xffffffff, address >> 32, 0, 0, 0, 0]), (16, [0] * 6)] if enabled else [])
    return packets, trace.hexdigest()


def smu_upload(body, code, packets, host_base, host_data, initial_ready=0, *, vm=None):
    if vm is None:
        vm = SAVE['Slice'](body, code)
    put, read = SAVE['put_bytes'], SAVE['read_bytes']
    mailbox = struct.unpack_from('<I', body, 0x6abc)[0]
    put(vm, 0x6abc, body[0x6abc:0x6abc + 12])
    put(vm, STATE, bytes(16))
    vm.put(STATE + 11, initial_ready, 1)
    put(vm, CONFIG - 1, bytes([0xa5]) * (LENGTH + 2))
    windows, transfers, acks = [], [], []

    def native(parent, addr, hooks=None):
        # CALL8 overlaps the caller's a10..a15 with the callee's a2..a7.
        registers = {f'a{i}': parent.r[f'a{i + 8}'] for i in range(2, 8)}
        child = SAVE['child_of'](parent, parent.r['a1'] - 0x100, **registers)
        child.run(addr, None, hooks=hooks or {})
        parent.trace.extend(child.trace)
        parent.r['a10'] = child.r['a2']

    def copy_words(parent):
        # The original Xtensa LOOPNEZ copies both 32-bit mailbox arguments.
        assert parent.r['a10'] == mailbox and parent.r['a12'] == 8
        copy = SAVE['child_of'](parent, 0x4f000, a2=mailbox, a3=parent.r['a11'], a4=8)
        copy.run(0x1cca8, 0x1ccc1)
        loop = code[0x1ccc1]
        assert loop['text'] == 'loopnez a8,0x0001cccc' and copy.r['a8'] == 2
        assert bytes.fromhex(loop['bytes']) == body[0x1ccc1:0x1ccc4]
        copy.trace.append(0x1ccc1)
        for _ in range(copy.r['a8']):
            copy.run(0x1ccc4, 0x1cccc)
        copy.run(0x1cccc, None, hooks={})
        parent.trace.extend(copy.trace)
        parent.r['a10'] = copy.r['a2']

    def window(regs):
        index, high, low = (regs.r[f'a{i}'] for i in (10, 11, 12))
        assert index == 3 + len(windows)
        windows.append((high << 32) | low)

    def dma(regs):
        kind, flags, length, source, dest = struct.unpack('<BBHII', read(regs, regs.r['a10'], 12))
        assert kind == 2 and flags == 8 and length == LENGTH and dest == CONFIG
        assert len(host_data) >= length
        assert windows == [host_base, host_base + WINDOW]
        # Window 3 is at 0x0c000000 for the selected mode. The original mapper
        # selects the address within it. Model a contiguous pair of DMA windows.
        offset = source - 3 * WINDOW
        chunks = bytearray()
        first_address = None
        while len(chunks) < length:
            index, within = divmod(offset + len(chunks), WINDOW)
            physical = (windows[index] & -WINDOW) + within
            if first_address is None:
                first_address = physical
            assert physical == host_base + len(chunks)
            take = min(length - len(chunks), WINDOW - within)
            chunks.extend(host_data[physical - host_base:physical - host_base + take])
        put(regs, dest, chunks)
        transfers.append((first_address, dest, length))

    def transfer(parent):
        native(parent, 0x3b418, {
            0x3b3c8: lambda r: r.r.update(a10=3), 0x3bb64: lambda _: None,
            0x3b5f8: lambda r: native(r, 0x3b5f8, {0x3b534: window}),
            0x3b248: dma, 0x1ce8: lambda _: None, 0x3b67c: lambda _: None, 0x3bc38: lambda _: None})

    for selector, args in packets:
        put(vm, mailbox, struct.pack('<6I', *args))
        vm.r.update(a1=0x50000, a2=0)
        entry = struct.unpack_from('<I', body, 0x6c0c + 8 * selector)[0]
        if selector == 5:
            assert entry == 0x1f8c4
            vm.run(entry, None, hooks={
                0x1608: lambda r: native(r, 0x1608), 0x1cca8: copy_words,
                0x3b698: lambda r: native(r, 0x3b698), 0x3b684: lambda r: native(r, 0x3b684),
                0x14ec: lambda r: acks.append(r.r['a11'])})
            assert (vm.get(STATE) << 32 | vm.get(STATE + 4)) == host_base
        else:
            assert selector == 16 and entry == 0x1f9a4
            ready = vm.get(STATE + 11, 1) == 3
            vm.run(entry, 0x1f9c6 if ready else None, hooks={
                0x3b6ac: lambda r: native(r, 0x3b6ac),
                0x3b418: transfer, 0x14ec: lambda r: acks.append(r.r['a11'])})
    assert vm.get(CONFIG - 1, 1) == vm.get(CONFIG + LENGTH, 1) == 0xa5
    data = read(vm, CONFIG, LENGTH)
    return data, transfers, acks, hashlib.sha256(b''.join(struct.pack('<I', pc) for pc in vm.trace)).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('dxe', 'smu', 'study', 'output'):
        parser.add_argument('--' + name, required=True, type=Path)
    args = parser.parse_args()
    if not __debug__:
        parser.error('instruction replay requires enabled assertions')
    image = HOST['pinned_image'](args.dxe, HOST['REFERENCE'])
    body = args.smu.read_bytes()
    smu = SAVE['SHAPER']['T']
    code = smu['instructions'](args.study, body, smu['SMU_SHA'])
    rows = []
    for template, length in ((0x8830, 0x598), (0x8290, 0x59c)):
        original = image[template:template + length]
        assert len(original) == length and original[0x4c0:0x4cf] == bytes(15)
        for markers in (False, True):
            host_data = bytearray(original)
            if markers:
                host_data[0x4b8:0x4e0] = bytes((17 * i + 49) & 255 for i in range(40))
                host_data[LENGTH:] = bytes([0xc3]) * (length - LENGTH)
            for address in (0x100123, 0x2fc012340, 0x7ffffff20):
                packets, host_trace = host_upload(image, address, True)
                data, moves, acks, trace = smu_upload(body, code, packets, address, host_data)
                assert moves == [(address, CONFIG, LENGTH)] and acks == [1] and data == host_data[:LENGTH]
                rows.append(dict(template=hex(template), length=length, markers=markers, address=hex(address),
                                 baseline=data[0x4c0:0x4cf].hex(), saved=data[0x4cf:0x4de].hex(),
                                 dxe_trace_sha256=host_trace, smu_trace_sha256=trace))
    address = 0x100123
    disabled, host_trace = host_upload(image, address, False)
    data, moves, acks, _ = smu_upload(body, code, disabled, address, bytes(LENGTH))
    assert not disabled and not moves and not acks and data == bytes([0xa5]) * LENGTH
    rejected = [{'input': 'DXE bit 15 set', 'packets': disabled, 'transfers': moves,
                 'replies': acks, 'dxe_trace_sha256': host_trace}]
    for flags in (0, 1, 2):
        data, moves, acks, _ = smu_upload(body, code, [(16, [0]*6)], address, bytes(LENGTH), flags)
        assert not moves and acks == [0xff] and data == bytes([0xa5]) * LENGTH
        rejected.append({'input': 'SMU 0x10 without full registration', 'registration_flags': flags,
                         'transfers': moves, 'replies': acks})
    report = dict(schema=1, board='ASUS ProArt X870E-CREATOR WIFI', bios='2503', smu='98.84.0', hardware_execution=False,
                  dxe_module='AC991242-FBB0-42FA-AEF4-AA9746FD68E1', smu_module='smu-62-54-body.bin',
                  dxe_sha256=HOST['REFERENCE'].sha256, smu_sha256=smu['SMU_SHA'], cases=rows, rejections=rejected,
                  disabled_dxe_cases=1, incomplete_registration_cases=3,
                  host_registration='0xeb0', host_upload='0xedf', mailbox_writer='0x6dd8',
                  host_pointer_split=['0xe99', '0xea0', '0xea7'],
                  smu_registration='0x1f8c4', smu_upload='0x1f9a4', smu_address_mapper='0x3b5f8',
                  smu_descriptor='0x3b418', payload_bytes=LENGTH, payload_start_offset=0,
                  baseline_host_offset='0x4c0', baseline_smu_local='0x13984',
                  boundaries=['synthetic target and register backend, mailbox forwarding and completion',
                              'SMU window selector and register programming, DMA data movement, waits and locks',
                              'DXE buffer supplied after policy processing and the 0x7004 IDS hook',
                              'template defaults and synthetic markers do not identify installed hardware values'])
    args.output.write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')
    print(f'{len(rows)} DXE/SMU uploads, one disabled DXE path and three incomplete registrations passed')


if __name__ == '__main__':
    main()

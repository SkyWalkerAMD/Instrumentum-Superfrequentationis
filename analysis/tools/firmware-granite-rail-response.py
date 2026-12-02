#!/usr/bin/env python3
"""Compose the original Granite SVI register wrappers and argument response paths."""
import argparse
import hashlib
import itertools
import json
from pathlib import Path
import runpy
import struct


HERE = Path(__file__).parent
REGISTERS = runpy.run_path(str(HERE / 'firmware-granite-registers.py'))
TOPOLOGY = runpy.run_path(str(HERE / 'firmware-granite-topology.py'))
Slice = REGISTERS['Slice']


def wrapper(body, code, slot, command, request, reply, delay):
    parent = Slice(body, code)
    parent.r.update(a1=0x50000, a2=slot)
    argument, status, _ = struct.unpack_from('<3I', body, 0x6abc + 12 * slot)
    for idx, byte in enumerate(body[0x6abc:0x6abc + 36], 0x6abc):
        parent.put(idx, byte, 1)
    parent.put(argument, request)
    events = []

    def argument_io(vm, start, value=None):
        child = Slice(body, code)
        child.r.update(a2=slot, a3=0 if value is None else value)
        child.ram = vm.ram
        child.run(start, 0x153a if start == 0x14ec else None, hooks={})
        return child.r['a2']

    def receive(vm):
        assert vm.r['a10'] == slot
        vm.r['a10'] = argument_io(vm, 0x15dc)

    def transport(vm):
        channel, register, data = (request >> shift & 255 for shift in (0, 8, 16))
        assert (vm.r['a10'], vm.r['a11']) == (channel, register)
        write = command == 0x91
        if write:
            assert vm.r['a12'] == data
        peripheral = REGISTERS['RegisterSlice'](body, code, channel, register, data if write else reply, delay, write)
        start, stop = (0x32cbc, 0x32d34) if write else (0x32bf8, 0x32cb9)
        peripheral.run(start, stop)
        assert peripheral.writes == peripheral.expected_writes and not peripheral.responses
        vm.r['a10'] = peripheral.r['a2']
        events.append('transport')

    def publish(vm):
        assert vm.r['a10'] == slot
        argument_io(vm, 0x1580, vm.r['a11'])
        events.append('argument')

    def complete(vm):
        assert vm.r['a10'] == slot
        argument_io(vm, 0x14ec, vm.r['a11'])
        events.append('status')

    parent.run(0x33084 if command == 0x91 else 0x33054, None,
               hooks={0x15dc: receive, 0x32bf8: transport, 0x32cbc: transport,
                      0x3bb64: lambda v: events.append(('lock', v.r['a10'])),
                      0x3bc38: lambda v: events.append(('unlock', v.r['a10'])),
                      0x1580: publish, 0x14ec: complete})
    assert parent.get(status) == 1
    return parent.get(argument), events


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('smu', 'study', 'output'):
        parser.add_argument('--' + name, type=Path, required=True)
    args = parser.parse_args()
    body = args.smu.read_bytes()
    code = TOPOLOGY['instructions'](args.study, body, REGISTERS['SHA'])
    assert struct.unpack_from('<2I', body, 0x7ef0) == (0x6fa4, 0x6fa4)
    assert struct.unpack_from('<I', body, 0x6fa4 + 8 * 0x90)[0] == 0x33054
    assert struct.unpack_from('<I', body, 0x6fa4 + 8 * 0x91)[0] == 0x33084
    pairs = different = 0
    trace = hashlib.sha256()
    for slot, ch, reg, data, reply, delay in itertools.product((1, 2), range(3), (2, 0x20, 0x25, 0x2c),
            (0, 1, 128, 255), (0, 1, 2, 127, 128, 255), (0, 1)):
        request = 0xcd000000 | data << 16 | reg << 8 | ch
        written, write_events = wrapper(body, code, slot, 0x91, request, reply, delay)
        returned, read_events = wrapper(body, code, slot, 0x90, request, reply, delay)
        assert write_events == [('lock', 0x2000), 'transport', ('unlock', 0x2000), 'status']
        assert read_events == [('lock', 0x2000), 'transport', 'argument', ('unlock', 0x2000), 'status']
        assert written == request and returned == reply
        different += data != returned
        pairs += 1
        trace.update(struct.pack('<5I', slot, request, delay, written, returned))
    report = dict(schema=1, source_sha256=REGISTERS['SHA'], hardware_execution=False,
                  paired_cases=pairs, cases_with_different_reply_byte=different,
                  read_copies_response_bits_15_8_to_argument0=True,
                  write_updates_argument0=False, status_1_for_both_composed_paths=True,
                  lock_and_mmio_replies_are_fixtures=True, completion_suffix_after_status_store_executed=False,
                  physical_rail_identity_verified=False, device_register_contract_verified=False,
                  independent_setting_readback_verified=False, trace_sha256=trace.hexdigest())
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')
    print(f'Checked {pairs} pairs of synthetic Granite register operations')


if __name__ == '__main__':
    main()

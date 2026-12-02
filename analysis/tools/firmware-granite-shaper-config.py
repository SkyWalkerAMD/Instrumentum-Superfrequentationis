#!/usr/bin/env python3
"""Replay Granite 98.84.0 Curve Shaper with a caller-supplied configuration image."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import struct


SHAPER = runpy.run_path(str(Path(__file__).with_name('firmware-granite-curve-shaper.py')))
CONFIG_START, CONFIG_BYTES = 0x134c4, 0x594
BASELINE_OFFSET, SAVED_OFFSET = 0x4c0, 0x4cf
CONFIG_SHA = '508ead55e0354ff74866dbc197c1a8860400bd24949953c8dc3663107e393ace'


def prepare_payload(vm, payload, ready):
    """Run the original handler through descriptor submission on fixture RAM."""
    service_state = 0x7fd0
    mapped_buffer = 0x80000
    storage = range(CONFIG_START, CONFIG_START + CONFIG_BYTES)
    for address in storage:
        vm.put(address, 0xa5, 1)
    vm.r.update(a1=0x50000, a2=0)
    responses = []

    def check_ready(parent):
        assert parent.r['a10'] == service_state
        parent.r['a10'] = int(ready)

    def submit(parent):
        assert tuple(parent.r[f'a{i}'] for i in (10, 11, 12)) == (service_state, CONFIG_START, CONFIG_BYTES)
        child = SHAPER['H']['Slice'](parent.body, parent.code)
        child.r.update(a1=0x4ff00, a2=service_state, a3=CONFIG_START, a4=CONFIG_BYTES)

        def map_buffer(caller):
            assert caller.r['a11'] == service_state
            caller.r['a10'] = mapped_buffer

        def copy_descriptor(caller):
            descriptor = caller.r['a10']
            assert caller.get(descriptor, 1) == 2
            assert caller.get(descriptor + 1, 1) == 8
            assert caller.get(descriptor + 2, 2) == CONFIG_BYTES
            assert caller.get(descriptor + 4) == mapped_buffer
            assert caller.get(descriptor + 8) == CONFIG_START
            for address, byte in zip(storage, payload):
                parent.put(address, byte, 1)

        child.run(0x3b418, None, hooks={0x3b3c8: lambda v: None, 0x3bb64: lambda v: None,
            0x3b5f8: map_buffer, 0x3b248: copy_descriptor, 0x01ce8: lambda v: None,
            0x3b67c: lambda v: None, 0x3bc38: lambda v: None})
        parent.trace.extend(child.trace)

    vm.run(0x1f9a4, 0x1f9c6 if ready else None,
           hooks={0x3b6ac: check_ready, 0x3b418: submit, 0x14ec: lambda v: responses.append(v.r['a11'])})
    assert responses == ([] if ready else [0xff])
    assert bytes(vm.get(address, 1) for address in storage) == (payload if ready else b'\xa5' * CONFIG_BYTES)


def check_payloads(body, code, configuration):
    trace = hashlib.sha256()
    cases = 0
    pairs = ((-128, -128), (-128, -51), (-128, -50), (-128, 127),
             (127, -128), (127, 30), (127, 31), (127, 127), (-1, -1), (0, 0))
    for cell in range(15):
        for baseline, saved in pairs:
            payload = bytearray(configuration)
            payload[BASELINE_OFFSET:BASELINE_OFFSET + 15] = bytes(range(15))
            payload[SAVED_OFFSET:SAVED_OFFSET + 15] = bytes(range(15, 30))
            struct.pack_into('<b', payload, BASELINE_OFFSET + cell, baseline)
            struct.pack_into('<b', payload, SAVED_OFFSET + cell, saved)
            vm = SHAPER['H']['Slice'](body, code)
            prepare_payload(vm, payload, True)
            vm.r['a1'] = 0x50000

            packets = []

            def capture(vm):
                packets.append((vm.r['a10'], vm.r['a11']))

            vm.run(0x2ab74, None, hooks={0x1d760: capture})
            updated = bytearray(payload)
            clamped = max(-50, min(30, saved))
            struct.pack_into('<b', updated, SAVED_OFFSET + cell, clamped)
            actual = bytes(vm.get(CONFIG_START + index, 1) for index in range(CONFIG_BYTES))
            assert actual == updated
            expected = []
            for tier in range(5):
                start = tier * 3
                combined = [payload[BASELINE_OFFSET + start + point] + updated[SAVED_OFFSET + start + point]
                            for point in range(3)]
                word = tier | sum((value % 256) << (8 * (point + 1))
                                  for point, value in enumerate(combined))
                expected.append((0x47, word))
            assert packets == expected + [(0x47, 0x80)]
            trace.update(struct.pack('<Bbb6I', cell, baseline, saved, *(word for _, word in packets)))
            cases += 1
    prepare_payload(SHAPER['H']['Slice'](body, code), configuration, False)
    return dict(cases=cases, all_cells_exercised=True, payload_other_bytes_preserved=True,
                configuration_handler='0x1f9a4', descriptor_builder='0x3b418',
                descriptor_submission_boundary='0x3b248', unavailable_buffer_cases=1,
                buffer_mapping_dma_readiness_and_completion_are_fixtures=True,
                post_transfer_initialization_executed=False, rebuild_entry='0x2ab74',
                packet_service_is_fixture=True, trace_sha256=trace.hexdigest())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('smu', 'study', 'output'):
        parser.add_argument('--' + name, type=Path, required=True)
    parser.add_argument('--example-config', type=Path)
    args = parser.parse_args()
    body = args.smu.read_bytes()
    source = SHAPER['T']
    code = source['instructions'](args.study, body, source['SMU_SHA'])
    assert struct.unpack_from('<I', body, 0x7eec)[0] == 0x6c0c
    assert struct.unpack_from('<I', body, 0x6c0c + 8 * 0x10)[0] == 0x1f9a4
    configuration = body[CONFIG_START:CONFIG_START + CONFIG_BYTES]
    assert hashlib.sha256(configuration).hexdigest() == CONFIG_SHA
    assert configuration[BASELINE_OFFSET:SAVED_OFFSET + 15] == bytes(30)
    assert CONFIG_START + BASELINE_OFFSET == SHAPER['BASELINE']
    assert CONFIG_START + SAVED_OFFSET == SHAPER['STORED']
    report = dict(schema=1, source_sha256=source['SMU_SHA'], hardware_execution=False,
                  reference_configuration_sha256=CONFIG_SHA, configuration_bytes=CONFIG_BYTES,
                  baseline_offset=hex(BASELINE_OFFSET), saved_offset=hex(SAVED_OFFSET),
                  static_image_shaper_bytes_are_zero=True, runtime_baseline_verified=False,
                  device_application_verified=False, payload_replay=check_payloads(body, code, configuration))
    if args.example_config:
        args.example_config.parent.mkdir(parents=True, exist_ok=True)
        args.example_config.write_bytes(configuration)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')
    print(f"Checked {report['payload_replay']['cases']} Granite Shaper configuration cases")


if __name__ == '__main__':
    main()

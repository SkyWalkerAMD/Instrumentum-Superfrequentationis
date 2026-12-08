#!/usr/bin/env python3
"""Compare WRX90E TMC input aliases, torn stores and raw grid replies with the original ELF."""
import argparse
import json
from pathlib import Path
import runpy
import subprocess


CAPTURE = Path(__file__).resolve().parents[1] / 'tools/replay-wrx90-tmc.py'


def check_case(tmc, source, grid, text, requested, accept=(True, True), replies=None):
    require, pair = tmc['require'], tmc['PAIR']
    machine = tmc['TmcApply'](source, text, accept, grid)
    result = machine.replay()
    writes = [] if requested is None else [
        [pair[0], requested >> 8, accept[0]], [pair[1], requested & 0xff, accept[1]]]
    require(machine.writes == writes, f'write order/bytes differ for {text!r}')
    stored = [machine.memory[3, r] for r in pair]
    expected = [0xa5, 0x5a]
    for reg, value, accepted in writes:
        if accepted:
            expected[pair.index(reg)] = value
    require(stored == expected, f'torn-store result differs for {text!r}')
    # legacy_quirk: refresh loads a literal and the notification ignores byte acceptance.
    require(result['all_rail_displays'][7] == 2400, 'TMC label must receive decimal 2400')
    require(result['notice'] == ['Write', 'Applied!'], 'Apply notice differs')
    require(all(bank != 3 or reg not in pair for bank, reg in machine.refresh_reads),
            'the TR5 panel unexpectedly read the TMC register pair')
    # Simulate an independent device response after the panel refresh, keeping its store intact.
    grid_memory = machine.memory.copy()
    if replies is not None:
        grid_memory.update({(3, reg): value for reg, value in zip(pair, replies, strict=True)})
    scan = grid.scan(grid_memory, '3', 0, 2)
    expected_cells = [f'0x{value:02X}' for value in (stored if replies is None else replies)]
    require(scan['published'] and scan['grid_tmc_cells'] == expected_cells, 'published grid cells differ')
    return dict(edit=text, write_bank=3, ordered_writes=machine.writes,
                stored_bytes=stored, independent_grid=scan['grid_tmc_cells'],
                panel_label_35=result['all_rail_displays'][7], notice=result['notice'][1])


def replay(elf, core_test):
    tmc = runpy.run_path(str(CAPTURE))
    require = tmc['require']
    source = tmc['FIELDS']['load'](elf)
    grid = tmc['Grid'](elf, tmc['native_hex_cells'](elf))
    cases = [check_case(tmc, source, grid, text, word) for text, word in (
        ('2399', 0x017f), ('2400', 0x0180), ('2406', 0x0180), ('2407', 0x0181),
        ('409599', 0xffff), ('409600', 0), ('412000', 0x0180), ('0', 0),
        ('invalid', 0), ('4294967296', 0), ('', None))]
    for accept in ((False, True), (True, False), (False, False)):
        cases.append(check_case(tmc, source, grid, '412000', 0x0180, accept, (0x80, 0x01)))
    check = subprocess.run([str(core_test.resolve())], check=True, capture_output=True, text=True)
    core_lines = check.stdout.splitlines()
    firmware_cases = 36
    require(core_lines == [f'WRX90E TMC host cases passed: {len(cases)}',
                           f'WRX90E TMC firmware cases passed: {firmware_cases}'],
            'unexpected shared-core test result')
    return dict(
        platform='WRX90E', track='A', hardware_accessed=False,
        original_elf_sha256=tmc['FIELDS']['base'].SOURCE_SHA,
        instruction_evidence='docs/validation/r3-wrx90-tmc-rea.json',
        original_entries={'Apply': '0x9ce3e0', 'refresh': '0x9cd670', 'RW ECRAM grid': '0x698c20'},
        write_encoding='QString::toUInt(base 10), divide by 6.25, truncate, write BH then BL',
        interpretation=dict(grid='two independent raw EC cells', physical_scale=None,
                            firmware_consumer='WRX90E 1405 MBEC-X690-0139 8051, slot 5',
                            firmware_product='Pro WS WRX90E-SAGE SE (exact DMI product)',
                            host_route_boundary_pairs=4,
                            firmware_evidence='docs/validation/r4-wrx90-a-rea.json',
                            firmware_write='0x8857, odd offset 0x6f checks both unsigned bounds inclusively',
                            firmware_queue='0xa722, pending slot 5 target XRAM[0xfded:0xfdee]',
                            firmware_service='0x2033, at most eight raw counts per explicit call',
                            service_period=None,
                            service_inputs='Explicit slot5_service_calls requires an isolated slot 5 queue. '
                                           'Without service calls, peer pending flags are preserved.',
                            scope='Host case traces use the original Linux ELF and a simulated raw EC. '
                                  'The firmware model is opt-in and uses explicitly supplied XRAM state.'),
        legacy_quirk=['label_35 takes the immediate 0x960 even after the stored bytes change',
                      'Applied! appears even when the simulated device rejects both TMC writes',
                      'wrx90e_tmc_equal_active_keeps_pending_target: An in-range request equal to the active word '
                      'leaves a previously queued different target pending.'],
        original_instruction_cases=len(cases), simulated_core_cases=len(cases) + firmware_cases,
        simulated_host_cases=len(cases), simulated_firmware_cases=firmware_cases,
        core_test='gui/tests/r4_wrx90_a_core_test.cpp', core_result=core_lines, cases=cases)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--elf', required=True, type=Path)
    parser.add_argument('--core-test', required=True, type=Path)
    parser.add_argument('--output', type=Path)
    args = parser.parse_args()
    report = json.dumps(replay(args.elf, args.core_test), indent=2) + '\n'
    if args.output:
        args.output.write_bytes(report.encode())
    else:
        print(report, end='')

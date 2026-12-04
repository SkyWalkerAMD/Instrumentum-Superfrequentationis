#!/usr/bin/env python3
"""Bounded SVI3 VID/reference-identity research, never a hardware reader.

The only peripheral responses are explicit fixtures. A matching three-byte
reference fingerprint is neither authenticated controller identity nor board
rail binding. Separate register reads do not form an atomic VID snapshot.
"""
import argparse
import hashlib
import itertools
import json
from pathlib import Path
import runpy
import struct


HERE = Path(__file__).parent
RESPONSE = runpy.run_path(str(HERE / 'firmware-granite-rail-response.py'))
ROUTING = runpy.run_path(str(HERE / 'firmware-granite-host-routing.py'))
REGISTERS = RESPONSE['REGISTERS']
TOPOLOGY = RESPONSE['TOPOLOGY']
Slice = RESPONSE['Slice']
PDF_SHA = '3c3f9361f0d741e63d65ac674dcdeb7fc322ec924731aeec20e7b8f881ef986b'
PDF_URL = 'https://www.richtek.com/assets/product_file/RT3674FE/RT3674FE_DS-00.pdf'
PROFILE = (1, 4, 1)  # Revision, raw TYPE_ID/MGF_ID byte, model; Table 97.
READ_REGISTERS = (1, 2, 3, 6, 7)


def byte(value):
    if type(value) is not int or not 0 <= value <= 255:
        raise ValueError('The reference decoder requires an explicit uint8')
    return value


def reference_sample(identity, first_high, low, last_high):
    """Interpret synthetic replies under one documented reference profile.

    This research-only decoder has no I/O. A candidate assembled from matching
    MSBs remains non-atomic; the counterexample tests preserve that distinction.
    """
    if len(identity) != 3:
        raise ValueError('Exactly three identity register bytes are required')
    revision, type_vendor, model = map(byte, identity)
    first_high, low, last_high = map(byte, (first_high, low, last_high))
    compatible = (revision, type_vendor, model) == PROFILE
    msb_equal = first_high & 1 == last_high & 1
    candidate = ((first_high & 1) << 8) | low if compatible and msb_equal else None
    return dict(reference_profile_fields_equal=compatible,
                raw_identity=[revision, type_vendor, model],
                type_id_encoding=type_vendor >> 5, manufacturer_code=type_vendor & 31,
                model_code=model, raw_sample=[first_high, low, last_high],
                sampled_high_bytes_equal=first_high == last_high,
                sampled_vid_msb_equal=msb_equal,
                candidate_vid_code=candidate,
                reference_off_code=candidate == 0 if candidate is not None else None,
                reference_vid_millivolts=245 + 5*candidate if candidate else None,
                controller_identity_verified=False, physical_rail_identity_verified=False,
                atomic_snapshot_verified=False, voltage_measurement=False,
                independent_setting_readback_verified=False)


class Experiment:
    def __init__(self, body, code):
        self.body, self.code = body, code
        self.transcript = hashlib.sha256()
        self.register_reads = 0

    def read(self, slot, channel, register, reply, delay=0):
        assert slot in (1, 2) and channel in (0, 1, 2)
        assert register in READ_REGISTERS
        byte(reply)
        # Upper request bytes deliberately differ from every identity sample.
        # The original read wrapper uses only the two low request bytes.
        request = 0xcdad0000 | register << 8 | channel
        value, events = RESPONSE['wrapper'](self.body, self.code, slot, 0x90,
                                             request, reply, delay)
        assert events == [('lock', 0x2000), 'transport', 'argument',
                          ('unlock', 0x2000), 'status']
        assert value == reply
        self.register_reads += 1
        self.transcript.update(struct.pack('<5I', slot, channel, register, reply, delay))
        return value

    def snapshot(self, slot, channel, identity, sample, delay=0):
        received = [self.read(slot, channel, reg, value, delay)
                    for reg, value in zip((1, 2, 3, 6, 7, 6), (*identity, *sample))]
        return reference_sample(received[:3], *received[3:])


def route_cases(body, code):
    for slot in (1, 2):
        vm = ROUTING['initialized'](body, code, slot)
        def message(v):
            assert v.r['a10'] == slot
            v.r['a10'] = 0x90
        vm.run(0x136c, 0x13f9, hooks={0x14b8: message})
        assert vm.r['a3'] == 0x6fa4 + 8*0x90
        assert vm.get(vm.r['a3']) == 0x33054
        assert struct.unpack_from('<II', body, vm.r['a3']) == (0x33054, 0x206)
    return dict(cases=2, mailboxes=[1, 2], command='0x90', handler='0x33054',
                descriptor_flags='0x206',
                descriptors_are_initial_image_fixture=True,
                dispatcher_access_gate_executed=False,
                dispatcher_queue_and_scheduling_executed=False,
                host_os_access_or_runtime_permission_verified=False)


def identity_cases(experiment):
    # Prove the old mode helper takes the same returned register-02 bits, not
    # an inferred physical-channel number or a controller-model enum.
    modes = 0
    for channel, reply in itertools.product(range(3), range(256)):
        transported = experiment.read(1, channel, 2, reply, reply & 1)
        child = Slice(experiment.body, experiment.code)
        child.r.update(a1=0x51000, a2=channel)
        def register_read(v):
            assert (v.r['a10'], v.r['a11']) == (channel, 2)
            peer = REGISTERS['RegisterSlice'](experiment.body, experiment.code,
                                              channel, 2, reply, reply & 1)
            peer.run(0x32bf8, 0x32cb9)
            assert not peer.responses and peer.writes == peer.expected_writes
            v.r['a10'] = peer.r['a2']
        child.run(0x32f10, None, hooks={0x32bf8: register_read})
        assert child.r['a2'] == transported >> 5
        modes += 1
    profiles = matches = 0
    for position, value in itertools.product(range(3), range(256)):
        identity = list(PROFILE)
        identity[position] = value
        sample = experiment.snapshot(2, position, identity, (0x80, 1, 0x80))
        compatible = tuple(identity) == PROFILE
        assert sample['reference_profile_fields_equal'] == compatible
        assert sample['candidate_vid_code'] == (1 if compatible else None)
        assert sample['reference_vid_millivolts'] == (250 if compatible else None)
        assert not sample['controller_identity_verified']
        profiles += 1
        matches += compatible
    return dict(cases=modes + profiles, original_mode_helper_cases=modes,
                identity_field_cases=profiles, matching_fixture_cases=matches,
                original_mode_helper='0x32f10', mode_source='register 02h bits 7:5',
                reference_type_id_encoding=0, reference_type_name='Type 1',
                reference_fingerprint=list(PROFILE), fingerprint_is_not_unique_authentication=True)


def vid_cases(experiment):
    cases = off = 0
    # These literal anchors are read from Table 98, not from the conversion
    # function under test. Other codes exercise the original response path.
    anchors = {0: None, 1: 250, 31: 400, 128: 885, 255: 1520, 256: 1525, 511: 2800}
    for slot, channel, code, other_bits in itertools.product((1, 2), range(3),
                                                            range(512), (0, 0xfe)):
        high = other_bits | (code >> 8)
        sample = experiment.snapshot(slot, channel, PROFILE,
                                     (high, code & 255, high), code & 1)
        assert sample['candidate_vid_code'] == code
        assert sample['reference_off_code'] == (code == 0)
        if code in anchors:
            assert sample['reference_vid_millivolts'] == anchors[code]
        assert not sample['atomic_snapshot_verified']
        assert not sample['voltage_measurement']
        cases += 1
        off += code == 0
    return dict(cases=cases, nine_bit_codes=512, reference_off_samples=off,
                registers=['0x06 bit0', '0x07 bits7:0'],
                excluded_high_bits=[1, 2, 3, 4, 5, 6, 7],
                reference_units='requested VID code under Table 98; not measured voltage',
                zero_is_reference_off_not_245mV=True,
                static_reference_anchors={str(k): v for k, v in anchors.items()},
                physical_readback_or_electrical_limits_verified=False)


def decoder_domain_cases():
    # Orthogonal byte oracle verifies that unrelated bits in register 06 never
    # become VID bits. This does not add 65,536 original-firmware transactions.
    count = invalid = 0
    for high, low in itertools.product(range(256), repeat=2):
        value = reference_sample(PROFILE, high, low, high)
        expected = int.from_bytes(bytes((low, high % 2)), 'little')
        assert value['candidate_vid_code'] == expected
        count += 1
    for bad in (-1, 256, True, None, '0', 1.5):
        for position in range(6):
            fields = [*PROFILE, 0x80, 1, 0x80]
            fields[position] = bad
            try:
                reference_sample(fields[:3], *fields[3:])
            except ValueError:
                invalid += 1
            else:
                raise AssertionError('Non-byte reference input was accepted')
    for identity in ((), (1,), (1, 4), (1, 4, 1, 0)):
        try:
            reference_sample(identity, 0x80, 1, 0x80)
        except ValueError:
            invalid += 1
        else:
            raise AssertionError('Partial/extra identity was accepted')
    return dict(cases=count + invalid, pure_host_decoder_cases=count,
                invalid_input_rejections=invalid, original_firmware_transactions=False)


def coherence_cases(experiment):
    cases = examples = 0
    records = []
    # Each tuple names a synthetic whole-register-device VID at the three
    # separate read instants. They are not observations of real voltage ramps.
    vectors = ((0, 0, 0), (1, 1, 1), (255, 255, 255), (256, 256, 256),
               (511, 511, 511), (255, 256, 256), (256, 255, 255),
               (1, 2, 3), (1, 258, 3), (511, 1, 511))
    for slot, channel, states in itertools.product((1, 2), range(3), vectors):
        raw = (0x80 | states[0] >> 8, states[1] & 255, 0x80 | states[2] >> 8)
        sample = experiment.snapshot(slot, channel, PROFILE, raw)
        equal = states[0] // 256 == states[2] // 256
        assert sample['sampled_vid_msb_equal'] == equal
        assert (sample['candidate_vid_code'] is not None) == equal
        assert not sample['atomic_snapshot_verified']
        torn = equal and sample['candidate_vid_code'] not in states
        examples += torn
        if slot == 1 and channel == 2:
            records.append(dict(synthetic_vid_at_each_read=list(states),
                                sampled_bytes=list(raw), candidate_vid_code=sample['candidate_vid_code'],
                                candidate_absent_from_all_three_sample_instants=torn,
                                atomic_snapshot_verified=False))
        cases += 1
    # Repeating the entire three-read result also cannot rule out an ABA
    # transition. Candidate 2 never appears in these synthetic whole VID states.
    for slot, channel in itertools.product((1, 2), range(3)):
        states = (1, 258, 1)
        one = experiment.snapshot(slot, channel, PROFILE, (0x80, 2, 0x80))
        two = experiment.snapshot(slot, channel, PROFILE, (0x80, 2, 0x80))
        assert one == two and one['candidate_vid_code'] == 2
        assert 2 not in states and not one['atomic_snapshot_verified']
        cases += 1
    return dict(cases=cases, upper_byte_consistency_counterexamples=examples,
                repeated_equal_tuple_counterexamples=6, examples=records,
                equal_sample_bytes_prove_only_observed_equality=True,
                hardware_transition_timing_or_latching_verified=False)


def read_call_inventory(study):
    rows = []
    for function in study['functions']:
        instructions = function['instructions']
        for index, ins in enumerate(instructions):
            if ins['text'] != 'call8 0x00032bf8':
                continue
            # Retain context without inferring a complete interprocedural
            # constant-propagation or firmware-wide absence result.
            rows.append(dict(function=function['entry'], address=ins['address'],
                             preceding=[i['text'] for i in instructions[max(0, index-6):index]]))
    return dict(exported_functions=len(study['functions']), direct_calls=rows,
                current_vid_register_pair_helper_recovered=False,
                source_inventory_exhaustive=False)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('smu', 'study', 'datasheet', 'output'):
        parser.add_argument('--' + name, type=Path, required=True)
    args = parser.parse_args()
    pdf = args.datasheet.read_bytes()
    assert hashlib.sha256(pdf).hexdigest() == PDF_SHA, 'Unexpected reference datasheet'
    body = args.smu.read_bytes()
    code = TOPOLOGY['instructions'](args.study, body, REGISTERS['SHA'])
    study = json.loads(args.study.read_text(encoding='utf-8'))
    experiment = Experiment(body, code)
    groups = dict(route=route_cases(body, code), identity=identity_cases(experiment),
                  vid=vid_cases(experiment), decoder_domain=decoder_domain_cases(),
                  coherence=coherence_cases(experiment))
    report = dict(schema=1, source_sha256=REGISTERS['SHA'],
                  source_study_sha256=hashlib.sha256(args.study.read_bytes()).hexdigest(),
                  hardware_execution=False, original_firmware_native_execution=False,
                  local_rea_session_executed=False,
                  reference=dict(url=PDF_URL, sha256=PDF_SHA, bytes=len(pdf),
                                 identity_and_registers_page=111, vid_table_pages=[113, 114, 115, 116],
                                 reference_model='RT3674FE', installed_controller_identified=False),
                  groups=groups, total_cases=sum(v['cases'] for v in groups.values()),
                  composed_register_reads=experiment.register_reads,
                  transcript_sha256=experiment.transcript.hexdigest(),
                  bounded_read_call_inventory=read_call_inventory(study),
                  initial_descriptor_and_register_window_contexts_are_fixtures=True,
                  locks_and_mmio_responses_are_fixtures=True,
                  status_suffix_after_store_executed=False,
                  snapshot_consistency_is_not_atomicity=True,
                  type_id_is_not_firmware_channel_or_physical_rail=True,
                  physical_rail_binding_verified=False, actual_controller_register_contract_verified=False,
                  independent_setting_readback_verified=False, runtime_access_enabled=False)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    with args.output.open('w', encoding='utf-8', newline='\n') as stream:
        stream.write(json.dumps(report, indent=2) + '\n')
    print('Verified', report['total_cases'], 'bounded/reference cases and',
          experiment.register_reads, 'synthetic register reads')


if __name__ == '__main__':
    main()

#!/usr/bin/env python3
"""Replay BIOS 2503 SMU packet selection and MP5 target-row accumulation on simulated RAM."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import struct


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
TOPOLOGY = runpy.run_path(str(HERE / "firmware-granite-topology.py"))
MP5 = runpy.run_path(str(HERE / "firmware-granite-semantics.py"))
ACC = MP5["ACC"]
f32 = MP5["f32"]
COMMON = 0x4b4
# Direct accumulator inputs in local MP5 RAM, load PCs, accumulator store PCs.
ROWS = (
    (0x12804, 0x2f4ad, 0x2f4f4), (0x12848, 0x2f4a7, 0x2f4f1),
    (0x8030, 0x2f4ee, 0x2f52d), (0x1280c, 0x2f4b3, 0x2f4fa),
    (0x12810, 0x2f4b0, 0x2f4fd), (0x1287c, 0x2f4aa, 0x2f4f7),
    (0x128a8, 0x2f509, 0x2f524), (0x12f30, 0x2f4a5, 0x2f527),
    (0x12888, 0x2f4d6, 0x2f52a), (0x12894, 0x2f4d3, 0x2f515),
    (0x11440, 0x2f500, 0x2f533), (0x19cfc, 0x2f4e8, 0x2f530),
)
RETAINED = "granite_mp5_target_row4_retains_disabled_sensor"


def digest(data):
    return hashlib.sha256(data).hexdigest()


def bits(value):
    return struct.unpack("<I", struct.pack("<f", value))[0]


def row_offset(row, width, slot):
    return COMMON + 4 * ((144 + row) * width + slot)


def word(data, offset):
    return struct.unpack_from("<I", data, offset)[0]


def native(code, address):
    instruction = code[address]
    return dict(rva=hex(address), bytes=instruction["bytes"], instruction=instruction["text"])


def temperatures(vm, enabled):
    # legacy_quirk granite_mp5_target_row4_retains_disabled_sensor. The second
    # MAX store is gated; collection still includes its previous RAM value.
    for i in range(64):
        vm.put(0x12b44 + 4*i, ((392 + i) << 11) | (1 << 10))
        vm.putf(0x12c44 + 4*i, -100.0)
    for c in range(8):
        for j in range(3):
            vm.put(MP5["CORE"] + c*0x1bc + 0x84 + j, 3*c + j, 1)
    for i in range(8):
        vm.put(0x12864 + i, i, 1)
    vm.putf(0x12810, 321.25)
    vm.put(0x7829, int(enabled), 1)
    vm.run(0x2c0e3, 0x2c19d)
    assert vm.getf(0x1280c) == 7/8
    assert vm.getf(0x12810) == (52/8 if enabled else 321.25)


def collect(vm, target, sample, changed, gate):
    expected = []
    for row, (source, _, _) in enumerate(ROWS):
        value = 3 + row + target*21 + sample
        if changed == row and sample == 1:
            value += 8
        if row == 7:
            low_half = 0x1357 if changed != "low_half" else 0xeca8
            vm.put(source, (value << 16) | low_half)
        else:
            vm.putf(source, value)
        expected.append(float(value))
    factor = 4 if changed == "factor" and sample == 1 else 2
    vm.putf(0x1302c, factor)
    expected[8] = f32(f32(expected[8] * factor) / 65536)
    if gate is not None:
        temperatures(vm, gate)
        expected[3:5] = [7/8, 52/8 if gate else 321.25]
    vm.run(0x2f370, 0x2f536)
    return expected


def export(vm, packet, samples):
    # Use the actual startup packet including its window and ranked target.
    width, slot = packet[0x11], packet[0x18]
    for off, value in enumerate(packet):
        vm.put(0x19d20 + off, value, 1)
    assert vm.get(ACC + 0x270) == samples
    vm.r["a1"] = 0x50000
    if samples:
        vm.run(0x2f54c, 0x2f565)
        assert vm.f["f0"] == samples
        vm.f["f0"] = 1 / samples  # exact reciprocal for the two-sample fixture
        vm.run(0x2f568, 0x2f657)
    else:
        vm.run(0x2f54c, 0x2f657)
    dest = 0x1300000 + (word(packet, 0x3c) & word(vm.body, 0x18d58))
    assert dest == 0x1315660
    offsets = [COMMON + 4*(r*width*8 + slot*8 + c) for r in range(18) for c in range(8)]
    offsets += [row_offset(r, width, slot) for r in range(12)]
    output = {off: vm.get(dest + off - COMMON) for off in offsets}
    expected_written = {dest + off - COMMON + j for off in offsets for j in range(4)}
    assert {addr for addr in vm.ram if addr >= dest} == expected_written
    return output


def capture(mp5, code, packet, changed=None, gate=None):
    target, width, slot = packet[0], packet[0x11], packet[0x18]
    vm = MP5["Slice"](mp5, code)
    MP5["seed_accumulation"](vm)
    samples = [collect(vm, target, sample, changed, gate) for sample in range(2)]
    assert vm.get(ACC + 0x270) == 2
    sums = [f32(a+b) for a,b in zip(*samples)]
    assert [vm.getf(ACC + 0x240 + 4*r) for r in range(12)] == sums
    output = export(vm, packet, 2)
    for row, value in enumerate(sums):
        expected = f32(value/2) * (100 if row == 11 else 1)
        assert output[row_offset(row, width, slot)] == bits(expected)
    return output, vm


def clear_and_export_again(vm, packet):
    # The real handler calls the reset helper before the final acknowledgement.
    assert vm.code[0x2f657]["text"] == "call8 0x0002f538"
    for sentinel in (ACC - 4, ACC + 0x274):
        vm.put(sentinel, 0x5aa5c33c)
    vm.run(0x2f538, 0x2f54a)
    assert all(vm.get(ACC + i*4) == 0 for i in range(157))
    assert vm.get(ACC - 4) == vm.get(ACC + 0x274) == 0x5aa5c33c
    assert all(value == 0 for value in export(vm, packet, 0).values())


def checked_listing_ranges(images):
    verified = []
    ranges = {"smu": ((0x1d8aa, 0x1d8ce), (0x1d8e7, 0x1d8f9)),
              "mp5": ((0x2c17b, 0x2c19d), (0x2f484, 0x2f536),
                      (0x2f538, 0x2f54a), (0x2f54c, 0x2f56b), (0x2f56c, 0x2f581),
                      (0x2f5cc, 0x2f5db), (0x2f604, 0x2f65d))}
    for role, spans in ranges.items():
        body, code = images[role]
        for start, end in spans:
            pc, reconstructed = start, bytearray()
            while pc < end:
                raw = bytes.fromhex(code[pc]["bytes"])
                reconstructed.extend(raw)
                pc += len(raw)
            assert pc == end and reconstructed == body[start:end]
            verified.append(dict(image=role, start=hex(start), end_exclusive=hex(end),
                                 bytes=end-start, sha256=digest(reconstructed)))
    return verified


def report(args):
    images = {}
    samples = {}
    for role, expected in (("smu", TOPOLOGY["SMU_SHA"]), ("mp5", TOPOLOGY["MP5_SHA"])):
        source = args.input_dir / (role + "-62-54-body.bin")
        listing = args.study_dir / role / "smu-study.json"
        body = source.read_bytes()
        images[role] = (body, TOPOLOGY["instructions"](listing, body, expected))
        samples[role] = dict(file=source.name, bytes=len(body), sha256=digest(body),
                             listing_sha256=digest(listing.read_bytes()))
    capsule = args.input_dir / "ProArt-X870E-CREATOR-WIFI-ASUS-2503.CAP"
    samples["capsule_sha256"] = digest(capsule.read_bytes())
    assert samples["capsule_sha256"] == "f34be92fa4577c976b299495d29f66e437839165cfecf2856d030487880b20a9"
    smu, sc = images["smu"]
    mp5, mc = images["mp5"]
    assert word(mp5, 0x1977c) == bits(1/65536)
    assert word(mp5, 0x191b8) == 0x12f2c and word(mp5, 0x19774) == ACC
    layouts, fixture_words, differential = [], [], hashlib.sha256()
    packet_count = changed_cases = gated_controls = 0
    for presence in range(4):
        # Target 1 has no enabled cores in this capture, including when it is
        # the only present target. Its twelve target rows are still exported.
        packets = TOPOLOGY["startup_packets"](smu, sc, presence, presence & 1, (0x81, 0), MP5["Slice"])
        targets = [t for t in range(2) if presence & (1 << t)]
        locations = [(pkt[0], pkt[0x18], pkt[0x11]) for pkt in packets]
        assert locations == [(t, slot, len(targets)) for slot, t in enumerate(targets)]
        layouts.append(dict(presence=presence, packets=[dict(target=t, slot=s, width=w) for t,s,w in locations]))
        for pkt in packets:
            packet_count += 1
            _, slot, width = pkt[0], pkt[0x18], pkt[0x11]
            baseline, vm = capture(mp5, mc, pkt)
            clear_and_export_again(vm, pkt)
            for changed in list(range(12)) + ["factor", "low_half"]:
                output, _ = capture(mp5, mc, pkt, changed)
                mismatches = [off for off in baseline if baseline[off] != output[off]]
                row = 8 if changed == "factor" else changed
                assert mismatches == ([] if changed == "low_half" else [row_offset(row, width, slot)])
                differential.update(struct.pack("<156I", *output.values()))
                changed_cases += 1
            gated = [capture(mp5, mc, pkt, gate=g)[0] for g in (False, True)]
            assert [off for off in baseline if gated[0][off] != gated[1][off]] == [row_offset(4, width, slot)]
            gated_controls += 2
    # Independently read the committed R3 files at all 36 target-row offsets.
    for name, targets in (("target1", (1,)), ("dual", (0, 1))):
        pm = (args.fixtures / f"granite-hob-pm-{name}.pm").read_bytes()
        assert len(pm) == COMMON + 4*156*len(targets)
        direct = (.5, .5, 1.25, 61.25, 72.5, .5, .5, 4, .5/65536, .5, 64, .25)
        for slot, target in enumerate(targets):
            values = []
            for row, sample in enumerate(direct):
                previous = 80 + target*128 + (144+row)/8
                expected = f32(f32(previous+sample)/2) * (100 if row == 11 else 1)
                offset = row_offset(row, len(targets), slot)
                raw = word(pm, offset)
                assert raw == bits(expected)
                values.append(dict(row=row, offset=hex(offset), word=f"0x{raw:08x}"))
            fixture_words.append(dict(fixture=name, sha256=digest(pm), target=target, slot=slot, rows=values))
    assert packet_count == 4 and changed_cases == 56 and gated_controls == 8
    transformations = {7: "float32(source_u32 >> 16)",
                       8: "float32(source_f32 * f32[0x1302c]) times 1/65536 added to accumulator",
                       11: "source_f32, normalized accumulator multiplied by 100 before scatter"}
    row_sources = [dict(row=i, source=hex(a), accumulator_offset=hex(0x240 + 4*i),
                        input=transformations.get(i, "source_f32"), load=native(mc, load),
                        accumulate_store=native(mc, store))
                   for i,(a,load,store) in enumerate(ROWS)]
    result = dict(schema=1, board="ASUS ProArt X870E-CREATOR WIFI", bios="2503", smu_version="98.84.0",
        sources=samples, flat_image_base="0x0", address_convention="RVA equals file offset within the uncompressed SMU or MP5 image. Source values are addresses in each MP5 target's local RAM.",
        verified_ghidra_listing_ranges=checked_listing_ranges(images),
        r4_analysis_provenance=dict(method="Byte-checked local replay of the original firmware using the existing Ghidra instruction listings and synthetic target RAM.",
            optional_rea_compare_artifacts=dict(status="not_executed", requests_declined=2,
                reason="Automatic approval review declined transferring the firmware-derived ZIP payloads to an unverified REA destination without specific authorization. All comparisons in this report ran locally.")),
        hardware_accessed=False, same_boot_verified=False, physical_core_binding_verified=False,
        target_row_sources=row_sources, layout=dict(common_bytes=COMMON, core_words_per_target=144,
            target_rows=12, offset_formula="0x4b4 + 4*((144 + row)*width + slot)", configurations=layouts),
        evidence=dict(smu_packet=[native(sc,pc) for pc in (0x1d8aa,0x1d8cb,0x1d8f6,0x1d92f)],
            mp5=[native(mc,pc) for pc in (0x2c184,0x2c187,0x2c19a,0x2f4a2,0x2f4d9,0x2f4df,0x2f51b,
                      0x2f560,0x2f56c,0x2f575,0x2f5cf,0x2f5d8,0x2f621,0x2f62f,0x2f642,0x2f650,0x2f657,0x2f543,0x2f546)]),
        legacy_quirk=[dict(id=RETAINED, effect="MP5 skips the row-4 sensor store when byte[0x7829] is zero. The accumulator and PM export still include the retained value.")],
        replay_case_counts=dict(smu_presence=4, mp5_baselines=packet_count, mp5_source_perturbations=changed_cases,
            mp5_sensor_gate=gated_controls, mp5_clear_then_no_sample=packet_count, total=4+packet_count+changed_cases+gated_controls+packet_count),
        offline_comparisons=dict(existing_fixture_words=36, source_perturbation_digest=differential.hexdigest(), fixtures=fixture_words),
        limits=["Target rows are stored once per present target, including a target with no enabled core.",
                "Reciprocal accuracy is outside this replay; the fixture uses the exactly representable reciprocal of two. The final completion helper is outside the replay.",
                "Counter identity, new physical units and physical/OS core assignment are unverified."])
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input-dir", type=Path, default=ROOT / "build/firmware-input")
    parser.add_argument("--study-dir", type=Path, default=ROOT / "build/firmware-evidence")
    parser.add_argument("--fixtures", type=Path, default=ROOT / "analysis/fixtures")
    choice = parser.add_mutually_exclusive_group(required=True)
    choice.add_argument("--output", type=Path)
    choice.add_argument("--check", type=Path)
    args = parser.parse_args()
    data = (json.dumps(report(args), indent=2) + "\n").encode("utf-8")
    if args.output:
        args.output.write_bytes(data)
    else:
        assert json.loads(args.check.read_bytes()) == json.loads(data), "R4 target-row report mismatch"
    print("76 firmware replay cases and 36 independent PM fixture words passed")


if __name__ == "__main__":
    main()

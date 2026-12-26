#!/usr/bin/env python3
"""Check Granite 98.84.0 target row 8 and common word 295 on synthetic RAM."""

import argparse
import hashlib
import itertools
import json
from pathlib import Path
import runpy
import struct


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
R4 = runpy.run_path(str(HERE / "firmware-granite-r4-target-rows.py"))
TOPOLOGY = R4["TOPOLOGY"]
MP5 = R4["MP5"]
Slice, f32 = MP5["Slice"], MP5["f32"]
RawCopy = runpy.run_path(str(HERE / "firmware-granite-common-config.py"))["RawCopySlice"]
MASK = 0xffffffff
SOURCE, BASELINE, FACTOR, MIRROR = 0x12888, 0x12884, 0x1302c, 0x13160
PM_COMMON, PM_OUTPUT, CONFIG_FLAG = 295, 0x15b40, 0x82d8
QUIRK = "granite_mp5_target_row8_retains_gated_counter"


def word(data, at):
    return struct.unpack_from("<I", data, at)[0]


def sha(data):
    return hashlib.sha256(data).hexdigest()


def float_bits(value):
    return struct.unpack("<I", struct.pack("<f", value))[0]


def coefficient(vm, value, shift):
    # Both calls pass config index 0. Inject a different indexed value so an
    # accidental second-config read cannot produce the same factor.
    vm.putf(0x7cac, value)
    vm.putf(0x7cac + 0x4c10, -value)
    vm.putf(FACTOR, 19.0)
    vm.putf(MIRROR, -17.0)
    arguments = []

    def initialize(caller):
        arg, dest = caller.r["a10"], caller.r["a11"]
        arguments.append((arg, dest))
        child = Slice(caller.body, caller.code)
        child.ram = caller.ram
        child.r.update(a2=arg, a3=dest)
        child.run(0x2d818, None, hooks={})
        caller.trace.extend(child.trace)

    vm.run(0x2d8b1, 0x2d8c1, hooks={0x2d818: initialize})
    assert arguments == [(0, 0x12f6c), (0, 0x130a0)]
    factor = f32(value * f32(0.05))
    assert vm.getf(FACTOR) == vm.getf(MIRROR) == factor
    vm.r.update(a4=0x12d84, a7=1)
    vm.put(0x19d20 + 0x38, 0)
    vm.put(0x12e3b, shift, 1)

    def exact_reciprocal(caller):
        assert caller.f["f0"] == value and value in (4.0, 16.0, 1024.0)
        caller.f["f0"] = 1.0 / value

    vm.run(0x2d1c7, 0x2d207, hooks={0x327b0: exact_reciprocal})
    power = 1 << (shift & 31)
    signed_power = power if power < 0x80000000 else power - (1 << 32)
    scale = f32(signed_power / value)
    assert vm.getf(0x12e18) == scale
    return scale, factor


def updated_count(shift, low, high, tag_word):
    bit = (((tag_word >> 4) & 63) - shift - 1) & MASK
    bit = bit if bit < 32 else 0
    return ((low >> (shift & 31)) + (high << ((32 - shift) & 31)) + (1 << bit)) & MASK


def advance(vm, enabled, elapsed, shift, scale, low, high, tag_word):
    old_timer, old_count = vm.get(0x1289c), vm.get(BASELINE)
    old_source = vm.getf(SOURCE)
    current = (old_timer + elapsed) & MASK
    vm.put(0x7820, enabled, 1)
    vm.put(0x12898, current)
    for offset, value in ((0x3d4, low), (0x3d8, high), (0x3e0, tag_word),
                          (0x388, 32), (0x38c, 5), (0x3c4, 0), (0x3c8, 0), (0x3d0, 0)):
        vm.put(0x12518 + offset, value)
    if enabled and elapsed:
        vm.run(0x2cae8, 0x2cb33)
        assert vm.code[0x2cb33]["text"] == "recip0.s f2,f9"
        assert vm.f["f9"] == elapsed and elapsed in (8, 16)
        vm.f["f2"] = 1.0 / elapsed
        vm.run(0x2cb36, 0x2cba8)
        count = updated_count(shift, low, high, tag_word)
        delta = (count - old_count) & MASK
        source = f32(f32(delta) * f32(f32(scale * 100) / elapsed))
        assert vm.get(BASELINE) == count and vm.getf(SOURCE) == source
    else:
        # legacy_quirk granite_mp5_target_row8_retains_gated_counter
        # Both paths return before the two row-8 stores. The independent
        # collection callback below still consumes the previous source.
        vm.run(0x2cae8, None, hooks={})
        source = old_source
        assert vm.get(BASELINE) == old_count and vm.getf(SOURCE) == old_source
    assert vm.get(0x1289c) == (current if enabled else old_timer)
    return source


def target_rows(smu, sc, mp5, mc):
    # Each scenario executes the two producer initializers, two collection
    # windows and the final normalization/scatter in the target's own RAM.
    scenarios = (
        ("update", 1, 8, 1, 3, 0, 0x20, 0, 4),
        ("configuration_disabled", 0, 16, 8, 0x87654321, 1, 0x0321, 0, 16),
        ("zero_elapsed", 0x80, 0, 1, 0xffffffff, 1, 0x789, 42, 4),
        ("wrap_previous", 0xff, 16, 8, 0x30, 0, 0x135, 0xfffffff0, 1024),
        ("tag_underflow", 1, 8, 16, 0x12345678, 1, 0x00f, 0, 4),
        ("tag_above_31", 1, 16, 1, 0x12345678, 2, 0x3f0, 13, 4),
        ("tag_bit31", 1, 8, 2, 0x12345678, 1, 0x220, 7, 16),
        ("signed_shift31", 1, 8, 31, 0xffffffff, 1, 0x200, 0x12345, 1024),
        ("shift32", 1, 8, 32, 0x12345678, 1, 0x1f0, 2, 16),
        ("ignored_tag_neighbours", 1, 8, 1, 3, 0, 0xfffffc2f, 0, 4),
    )
    trace = hashlib.sha256()
    cases, examples, layouts = 0, [], []
    for presence in range(4):
        packets = TOPOLOGY["startup_packets"](smu, sc, presence, 0, (0, 0), Slice)
        targets = [i for i in range(2) if presence & (1 << i)]
        assert [(p[0], p[0x18], p[0x11]) for p in packets] == [
            (target, slot, len(targets)) for slot, target in enumerate(targets)]
        layouts.append(dict(presence_mask=presence, targets=targets))
        for packet in packets:
            target, width, slot = packet[0], packet[0x11], packet[0x18]
            for label, enabled, elapsed, shift, low, high, tag, previous, key in scenarios:
                vm = Slice(mp5, mc)
                MP5["seed_accumulation"](vm)
                vm.put(0x1289c, 0xfffffffc)
                vm.put(BASELINE, previous)
                vm.putf(SOURCE, 12.5 + target)
                vm.putf(0x12894, 1)
                scale, factor = coefficient(vm, key, shift)
                source = advance(vm, enabled, elapsed, shift, scale, low, high, tag)
                # Poison the second state block's mirror after initialization.
                # Target 1 still uses its own first state block.
                vm.putf(MIRROR, -4096.0)
                sample = f32(f32(source * factor) / 65536)
                vm.run(0x2f370, 0x2f536)
                assert vm.getf(MP5["ACC"] + 0x260) == sample
                current = vm.get(BASELINE)
                # With no elapsed time, changing the raw counters does not
                # refresh source or history, even after a successful first
                # window. Change K to disprove scaling the mean source once.
                key2 = 4 if key == 16 else 16
                scale2, factor2 = coefficient(vm, key2, shift)
                retained = advance(vm, 1, 0, shift, scale2, ~low & MASK, ~high & MASK, tag ^ 0x3ff)
                assert retained == source and vm.get(BASELINE) == current
                vm.putf(MIRROR, 8192.0)
                vm.run(0x2f370, 0x2f536)
                total = f32(sample + f32(f32(source * factor2) / 65536))
                assert vm.getf(MP5["ACC"] + 0x260) == total
                words = R4["export"](vm, packet, 2)
                offset = R4["row_offset"](8, width, slot)
                assert words[offset] == float_bits(f32(total / 2))
                trace.update(struct.pack("<8I", presence, target, enabled, elapsed, shift,
                                         current, float_bits(source), words[offset]))
                if presence == 2:
                    examples.append(dict(scenario=label, target=target, slot=slot,
                                         count_after=hex(current), source_bits=hex(float_bits(source)),
                                         pm_offset=hex(offset), pm_word=hex(words[offset])))
                cases += 1
    return dict(cases=cases, smu_presence_executions=len(layouts), scenarios_per_target=len(scenarios),
                windows_per_case=2, layouts=layouts, only_target_1_examples=examples,
                trace_sha256=trace.hexdigest())


def common_word(body, code):
    # Generic LSI/SSI copies preserve every bit through the float registers.
    # Use an opaque register object for these unrelated PM words as in R4.
    refs = [word(body, 0xb340 + 4*i) for i in range(301)]
    target = PM_OUTPUT + 4*PM_COMMON
    assert target == 0x15fdc and word(body, 0x122c8) + 0x7c == target
    assert word(body, 0x122b0) == PM_OUTPUT and word(body, 0x122cc) == 0xb340
    assert refs[294:297] == [0, 0, 0xd100]
    template = RawCopy(body, code)
    for i, source in enumerate(refs):
        template.put(0xb340 + 4*i, source)
        if source:
            template.put(source, (0x7f800001 + 17 * i) & MASK)
    template.put(target - 4, 0x7fa13579)
    template.put(target + 4, 0x80000000)
    expected_next = template.get(refs[296])
    trace = hashlib.sha256()

    def publish(flag):
        vm = Slice(body, code)
        vm.ram = template.ram.copy()
        vm.put(CONFIG_FLAG, flag, 1)
        vm.put(target, 0xa5c97f81)
        vm.run(0x2d113, 0x2d13a)
        after_format = vm.get(target)
        raw = RawCopy(body, code)
        raw.ram, raw.r = vm.ram, vm.r
        raw.run(0x2d13a, 0x2d14e)
        label = b"DC  " if flag else b"AC  "
        assert after_format == raw.get(target) == int.from_bytes(label, "little")
        assert raw.get(target - 4) == 0x7fa13579 and raw.get(target + 4) == expected_next
        trace.update(bytes((flag,)) + label)
        return label.decode("ascii")

    for flag in range(256):
        publish(flag)
    setter_count = 0
    rejection_count = 0
    for which, permit, initial in itertools.product(range(2), (0, 1, 2, 255), (0, 1, 128)):
        vm = Slice(body, code)
        entry = (0x1e30c, 0x1e364)[which]
        assert word(body, 0x6c0c + 8*(0x68 + which)) == entry
        vm.put(0x8170, permit, 1)
        vm.put(CONFIG_FLAG, initial, 1)
        vm.put(0x9d20 + 0x2e, 0x55, 1)
        vm.put(0x9720 + 0x83, 0x66, 1)
        vm.r["a2"] = 0x4400
        calls = []
        def observe(address):
            return lambda caller: calls.append((address, caller.r["a10"], caller.r["a11"]))
        # Observe the callback arguments and preserve core registers. Their
        # effects on devices, power sources, timing and acknowledgements are
        # outside the firmware-local store -> export replay.
        helpers = (0x14ec, 0x1f14c, 0x2f68, 0x3bb64, 0x3803c, 0x3bc38, 0x1f520)
        vm.run(entry, None, hooks={addr: observe(addr) for addr in helpers})
        accepted = permit == 1
        assert [args for args in calls if args[0] == 0x14ec] == [
            (0x14ec, 0x4400, 1 if accepted else 0xff)]
        assert vm.get(CONFIG_FLAG, 1) == (which if accepted else initial)
        if accepted:
            assert [args[1] for args in calls if args[0] == 0x2f68] == [4 - which]
        else:
            assert len(calls) == 1
            rejection_count += 1
        output = publish(vm.get(CONFIG_FLAG, 1))
        trace.update(struct.pack("<4B", which, permit, initial, int(accepted)) + output.encode("ascii"))
        setter_count += 1
    return dict(all_flag_values=256, setter_to_export_cases=setter_count,
                rejected_setter_cases=rejection_count, trace_sha256=trace.hexdigest())


def report(input_dir, study_dir):
    images, sources = {}, {}
    for role in ("mp5", "smu"):
        name = role + "-62-54-body.bin"
        body = (input_dir / name).read_bytes()
        listing = study_dir / role / "smu-study.json"
        code = TOPOLOGY["instructions"](listing, body, TOPOLOGY[role.upper() + "_SHA"])
        images[role] = (body, code)
        sources[role] = dict(file=name, bytes=len(body), sha256=sha(body),
                             ghidra_listing_sha256=sha(listing.read_bytes()))
    capsule = input_dir / "ProArt-X870E-CREATOR-WIFI-ASUS-2503.CAP"
    capsule_sha = sha(capsule.read_bytes())
    assert capsule_sha == "f34be92fa4577c976b299495d29f66e437839165cfecf2856d030487880b20a9"
    ranges = {"smu": ((0x1e30c, 0x1e32a), (0x1e364, 0x1e382), (0x2d113, 0x2d14e)),
              "mp5": ((0x2cae8, 0x2cb36), (0x2cb36, 0x2cba8), (0x2cc61, 0x2cc63),
                      (0x2d1c7, 0x2d207), (0x2d818, 0x2d837), (0x2d8b1, 0x2d8c1),
                      (0x2f4d6, 0x2f4e2), (0x2f515, 0x2f52d), (0x2f621, 0x2f62f))}
    windows = []
    for role, spans in ranges.items():
        body, code = images[role]
        for begin, end in spans:
            at = begin
            while at < end:
                raw = bytes.fromhex(code[at]["bytes"])
                assert raw == body[at:at+len(raw)]
                at += len(raw)
            assert at == end
            windows.append(dict(image=role, rva=hex(begin), end_exclusive=hex(end),
                                bytes=body[begin:end].hex(), sha256=sha(body[begin:end])))
    smu, sc = images["smu"]
    mp5, mc = images["mp5"]
    assert struct.unpack_from("<4I", mp5, 0x15f20) == (0x08500000, 16, 0x187f170, 0x128ec)
    assert word(mp5, 0x7cac) == 0x4e39e83a
    rows = target_rows(smu, sc, mp5, mc)
    tag = common_word(smu, sc)
    total = rows["cases"] + rows["smu_presence_executions"] + tag["all_flag_values"] + tag["setter_to_export_cases"]
    return dict(schema=1, platform="ASUS ProArt X870E-CREATOR WIFI", track="R5 A",
                bios="2503", firmware="98.84.0", capsule_sha256=capsule_sha, sources=sources,
                rva_convention="Offsets within pinned flat firmware images. RAM and descriptor addresses are firmware-local.",
                verified_instruction_windows=windows, hardware_accessed=False, same_boot_verified=False,
                row8=dict(source="0x12888", previous_count="0x12884", common_parameter="0x7cac",
                          parameter_image_bits="0x4e39e83a", inverse_scale="0x12e18",
                          direct_factor="0x1302c", second_initializer_destination="0x13160",
                          descriptor_rva="0x15f20", descriptor_bytes=mp5[0x15f20:0x15f30].hex(),
                          acquisition_coordinates=["0x187f170", "0x187f174", "0x187f17c"],
                          active_gate="u8[0x7820] != 0", elapsed_gate="u32(word[0x12898] - word[0x1289c]) != 0",
                          result_offset="0x4b4 + 4 * ((144 + 8) * present_target_count + target_rank)",
                          accumulation="The producer computes a wrapping delta of the reconstructed word. Each independently collected source is multiplied by that target's 0x1302c before accumulation with 1/65536.",
                          config_selection="Both calls in 0x2d838 use configuration index 0 and store into two local state blocks. Target rank never selects the second block.",
                          physical_unit_verified=False, event_identity_verified=False, timer_hz_verified=False,
                          results=rows),
                common_295=dict(offset="0x49c", bytes=4, firmware_destination="0x15fdc",
                                firmware_flag="0x82d8", set_ac_dc_rvas=["0x1e30c", "0x1e364"],
                                setter_gate="Byte[0x8170] must equal 1. Rejected calls pass 0xff to the response helper and retain the flag.",
                                ascii_bytes_in_memory={"zero": "41432020", "nonzero": "44432020"},
                                final_pointer_table_base="0xb340", final_pointer_entry="0xb7dc",
                                final_pointer_value=word(smu, 0xb7dc), fixed_for_both_widths=True,
                                physical_power_source_verified=False, results=tag),
                legacy_quirk=[dict(id=QUIRK, effect="An inactive or zero-elapsed MP5 producer retains its previous count and raw row-8 value. Independent PM sampling can still publish the retained input multiplied by the current first-block coefficient.")],
                replay_case_counts=dict(smu_presence=rows["smu_presence_executions"], mp5_target_sequences=rows["cases"],
                                        smu_flag_to_common_word=tag["all_flag_values"],
                                        smu_setter_to_common_word=tag["setter_to_export_cases"], total=total),
                limitations=["Counter replies, packet state and RAM are synthetic. Peripheral transfers and setter helper side effects are outside this replay.",
                             "Power-of-two reciprocal inputs use exact fixtures. Approximate reciprocal accuracy, counter event units, timer frequency, source freshness and physical target identities remain open.",
                             "The firmware image contains the default K bits. Its runtime value may differ. The common AC/DC text records a software flag, with no independent electrical state evidence."],
                r6="Trace the producer of the runtime K at MP5-local 0x7cac and identify the upstream source of the index-selected configuration record. Correlate the common AC/DC flag with other SMU consumers without promoting it to a physical measurement.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input-dir", type=Path, default=ROOT / "build/firmware-input")
    parser.add_argument("--study-dir", type=Path, default=ROOT / "build/firmware-evidence")
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    args = parser.parse_args()
    result = report(args.input_dir, args.study_dir)
    output = (json.dumps(result, indent=2) + "\n").encode("utf-8")
    if args.output:
        args.output.write_bytes(output)
    else:
        assert args.check.read_bytes() == output, "R5 original firmware evidence differs"
    print(f'{result["replay_case_counts"]["total"]} X870E R5 A original firmware cases passed')


if __name__ == "__main__":
    main()

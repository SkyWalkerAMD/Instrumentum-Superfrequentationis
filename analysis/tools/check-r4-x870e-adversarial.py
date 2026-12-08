#!/usr/bin/env python3
"""Compare independent transient MP5 and multi-descriptor DXE inputs with the R4 core."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import struct
import subprocess
import tempfile


TOOLS = Path(__file__).resolve().parent
ROOT = TOOLS.parents[1]
A = runpy.run_path(str(TOOLS / "firmware-granite-r4-target-rows.py"))
B = runpy.run_path(str(TOOLS / "replay-r4-x870e-apob-pair.py"))
MP5, SMU = A["MP5"], A["TOPOLOGY"]


def sha(data):
    return hashlib.sha256(data).hexdigest()


def fword(value):
    return struct.unpack("<I", struct.pack("<f", value))[0]


def core(probe, folder, operation, hob, data, *args):
    a, b = folder / "in.hob", folder / "in.data"
    a.write_bytes(hob)
    b.write_bytes(data)
    return json.loads(subprocess.check_output([str(probe), operation, str(a), str(b), *map(str, args)]))


def sensor(vm, delta, enabled):
    # The first enabled sweep supplies the old sensor. The next disabled sweep
    # replaces every source without overwriting the previous maximum in RAM.
    for i in range(64):
        vm.put(0x12b44 + 4*i, ((392 + i + delta) << 11) | (1 << 10))
        vm.putf(0x12c44 + 4*i, -100)
    for c in range(8):
        for j in range(3):
            vm.put(MP5["CORE"] + c*0x1bc + 0x84 + j, 3*c+j, 1)
        vm.put(0x12864+c, c, 1)
    vm.put(0x7829, enabled, 1)
    vm.run(0x2c0e3, 0x2c19d)


def collect(packet, mp5, listing):
    vm = MP5["Slice"](mp5, listing)
    MP5["seed_accumulation"](vm)
    target = packet[0]
    samples = []
    for i in range(2):
        values = []
        for row, (address, _, _) in enumerate(A["ROWS"]):
            value = 3.5 + row + 16*target + i
            if row == 7:
                value = 0x80ff + 2*target + i
                vm.put(address, value << 16 | (0xffff if i else 0))
            elif row == 8:
                vm.putf(address, value)
                factor = 3 if i else -2
                vm.putf(0x1302c, factor)
                value = value * factor / 65536
            elif row == 11:
                value = -3.5 + i + target
                vm.putf(address, value)
            elif row not in (3, 4):
                vm.putf(address, value)
            values.append(value)
        delta = 16*target + 64*i
        sensor(vm, delta, i == 0)
        values[3:5] = [(7+delta)/8, (52+16*target)/8]
        assert [vm.getf(0x1280c), vm.getf(0x12810)] == values[3:5]
        vm.run(0x2f370, 0x2f536)
        samples.append(values)

    # Observe the address and word at every actual scatter store. Offsets are
    # derived from the store address, independently of the C++ indexing formula.
    for i, byte in enumerate(packet):
        vm.put(0x19d20+i, byte, 1)
    vm.r["a1"] = 0x50000
    vm.run(0x2f54c, 0x2f565)
    assert vm.f["f0"] == 2
    vm.f["f0"] = .5
    writes = []
    put = vm.put

    def observe(address, value, size=4):
        if address >= 0x1315660:
            assert size == 4
            writes.append((0x4b4 + address - 0x1315660, value))
        put(address, value, size)

    vm.put = observe
    vm.run(0x2f568, 0x2f657)
    assert len(writes) == 156 and len({at for at, _ in writes}) == 156
    rows = writes[-12:]
    for row, (_, bits) in enumerate(rows):
        mean = sum(s[row] for s in samples) / 2
        assert bits == fword(mean * (100 if row == 11 else 1)), (target, row, bits)
    return rows


def status_hob(presence):
    raw = bytearray((ROOT / "analysis/fixtures/granite-hob-pm-dual.hob").read_bytes())
    struct.pack_into("<I", raw, 24+12, presence)
    for target in range(2):
        present = bool(presence & (1 << target))
        struct.pack_into("<I", raw, 24+0x10+4*target, 0 if present else 255)
        struct.pack_into("<I", raw, 24+0x40+4*target, 0)
        struct.pack_into("<8I", raw, 24+0x74+32*target, *([2 if present else 0]*8))
    return raw


def target_rows(probe, folder, images):
    groups = []
    for presence in (1, 2, 3):
        hob = status_hob(presence)
        smu, sc = images["smu"]
        packets = SMU["startup_packets"](smu, sc, presence, 0, (0, 0), MP5["Slice"])
        targets = [t for t in range(2) if presence >> t & 1]
        assert [(p[0], p[0x18], p[0x11]) for p in packets] == [
            (t, slot, len(targets)) for slot, t in enumerate(targets)]
        actual = {p[0]: collect(p, *images["mp5"]) for p in packets}
        pm = bytearray([0xa5] * (1828 if len(targets) == 1 else 2452))
        version = 0x620105 if len(targets) == 1 else 0x620205
        for rows in actual.values():
            for at, word in rows:
                struct.pack_into("<I", pm, at, word)
        for row in range(12):
            view = core(probe, folder, "pm", hob, pm, version, row)
            assert view["outcome"] == "ok"
            assert view["quirk"] == (A["RETAINED"] if row == 4 else "")
            for target, cell in enumerate(view["cells"]):
                expected = [targets.index(target), *actual[target][row]] if target in actual else [-1, 0, 0]
                assert cell == expected, (presence, row, target, expected, cell)
        controls = [(version, 12, pm, "invalid"), (version, 11, pm[:-1], "size"),
                    (version, 11, pm+b"x", "size"), (version ^ 0x300, 11, pm, "invalid")]
        for ver, row, data, outcome in controls:
            view = core(probe, folder, "pm", hob, data, ver, row)
            assert view["outcome"] == outcome and view["cells"] == [[-1,0,0],[-1,0,0]]
        groups.append(dict(presence=presence, active=0, hob_sha256=sha(hob), pm_sha256=sha(pm),
                           slots=[p[0x18] for p in packets], exported_target_words={
                               str(t):[[hex(at), hex(n)] for at,n in words] for t,words in actual.items()}))
    return groups


def apob_pairs(probe, folder, input_dir):
    helper = B["HANDOFF"]
    low, high, guid, end = B["LOW"], B["HIGH"], B["GUID"], B["END"]
    instance = B["INSTANCE"]

    def record(group):
        raw = bytearray(helper["record"](instance))
        raw[0x30] = group
        return bytes(raw)

    container, descriptor = helper["container"], B["descriptor"]
    first, second = record(5), record(9)
    one = container([first])
    two = container([helper["record"](0, 2, 1, 48), second])
    double = container([first, second])
    short = descriptor(low, 0, 0x80)
    long = descriptor(high, len(two), 0xfe, size=64, fill=0xa5)
    other = descriptor(low, len(one), guid=guid[:-1]+bytes([guid[-1]^0x80]))
    unsupported, missing = helper["UNSUPPORTED"], helper["NOT_FOUND"]
    # supplied file, selected position, expected original EFI status, record
    # offset/group, and bounded core outcome (errno and EFI use distinct domains).
    cases = [
        ("short-first", short+long+end, {low:one, high:two}, one, 0, 0, 32, 5, "ok"),
        ("long-first", long+short+end, {low:one, high:two}, two, 0, 0, 80, 9, "ok"),
        ("foreign-first", other+long+short+end, {low:one, high:two}, two, 40, 0, 80, 9, "ok"),
        ("first-disabled", descriptor(low, len(one), 0)+long+end, {high:two}, two, 0, missing, None, -1, "missing"),
        ("end-first", end+long+end, {high:two}, two, None, missing, None, -1, "missing"),
        ("duplicate-instance", long+end, {high:double}, double, 0, unsupported, None, -1, "ambiguous"),
        ("absent-instance", long+end, {high:container([helper["record"](7)])},
         container([helper["record"](7)]), 0, missing, None, -1, "missing"),
        ("same-hob-file-a", long+end, {high:one}, one, 0, 0, 32, 5, "ok"),
        ("same-hob-file-b", long+end, {high:container([second])}, container([second]), 0, 0, 32, 9, "ok"),
    ]
    h = B["H"]
    providers = {s:h["image"](input_dir / f"uefi-granite-topology-provider-{s}.bin",
                              h["PROVIDERS"][s][0]) for s in ("a", "b")}
    output = []
    for label, hob, containers, supplied, pos, efi, offset, group, outcome in cases:
        native = []
        for role, image in providers.items():
            observed, _ = B["native"](image, role, hob, containers, instance)
            assert (observed["first_descriptor_offset"], int(observed["efi_status"],16),
                    observed["selected_record_offset"]) == (pos, efi, offset)
            native.append(observed)
        assert native[0] == native[1]
        product = core(probe, folder, "apob", hob, supplied, instance)
        pair = product["pair"]
        assert product["outcome"] == outcome and product["group"] == group, (label, product)
        assert not pair["same_boot_verified"] and not pair["pointer_dereferenced"]
        assert pair["captured_bytes"] == len(supplied)
        assert pair["descriptor_found"] == (pos is not None)
        if pos is not None:
            supported, declared, pointer = struct.unpack_from("<B3xIQ", hob, pos+24)
            assert (pair["descriptor_offset"], pair["support_byte"], pair["declared_bytes"],
                    int(pair["pointer"],16)) == (pos, supported, declared, pointer)
            assert pair["size_matches"] == (declared == len(supplied))
        if offset is not None:
            assert product["offset"] == offset
        output.append(dict(case=label, hob_sha256=sha(hob), container_sha256=sha(supplied),
                           source_pointer=native[0]["descriptor_address"], efi_status=hex(efi),
                           selected_record_offset=offset, first_group=group, import_outcome=outcome))
    assert output[-1]["hob_sha256"] == output[-2]["hob_sha256"]
    for cut in (0, 23, 24, 39, 40, 63):
        result = core(probe, folder, "apob", long[:cut], one, instance)
        assert result["outcome"] == "invalid" and not result["pair"]["descriptor_found"]
    for cut in (0, 4, 31, 48, len(one)-1):
        result = core(probe, folder, "apob", short+end, one[:cut], instance)
        assert result["outcome"] == "invalid" and result["pair"]["descriptor_found"]
    return output


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--probe", type=Path, required=True)
    p.add_argument("--scratch", type=Path, required=True)
    p.add_argument("--input-dir", type=Path, default=ROOT / "build/firmware-input")
    p.add_argument("--study-dir", type=Path, default=ROOT / "build/firmware-evidence")
    g = p.add_mutually_exclusive_group(required=True)
    g.add_argument("--check", type=Path)
    g.add_argument("--output", type=Path)
    args = p.parse_args()
    if not __debug__:
        p.error("Assertions must be enabled")
    images, hashes = {}, {}
    for role in ("mp5", "smu"):
        body = (args.input_dir/(role+"-62-54-body.bin")).read_bytes()
        listing = SMU["instructions"](args.study_dir/role/"smu-study.json", body, SMU[role.upper()+"_SHA"])
        hashes[role] = sha(body)
        images[role] = body, listing
    hashes["capsule"] = sha((args.input_dir/"ProArt-X870E-CREATOR-WIFI-ASUS-2503.CAP").read_bytes())
    assert hashes["capsule"] == "f34be92fa4577c976b299495d29f66e437839165cfecf2856d030487880b20a9"
    for role in ("a", "b"):
        hashes["dxe_"+role] = B["H"]["PROVIDERS"][role][0]
    with tempfile.TemporaryDirectory(dir=args.scratch) as scratch:
        folder = Path(scratch)
        rows = target_rows(args.probe.resolve(), folder, images)
        pairs = apob_pairs(args.probe.resolve(), folder, args.input_dir)
    data = dict(schema=1, board="ASUS ProArt X870E-CREATOR WIFI", bios="2503", smu="98.84.0",
                hardware_accessed=False, same_boot_verified=False, samples_sha256=hashes,
                firmware_rvas={"smu_startup":"0x1d827", "mp5_sensor":"0x2c0e3",
                               "mp5_accumulate":"0x2f370", "mp5_scatter":"0x2f54c",
                               "dxe_a_select":"0x2bb0", "dxe_b_select":"0x2b20"},
                command="python -B analysis/tools/check-r4-x870e-adversarial.py --probe NATIVE_PROBE --scratch PROJECT_SCRATCH --check docs/validation/r4-x870e-adversarial.json",
                probe_source="analysis/tools/r4-x870e-adversarial-probe.cpp",
                probe_link="c++ -std=c++11 -Igui/core analysis/tools/r4-x870e-adversarial-probe.cpp PATH_TO_CURRENT_LIBOCTOOL_CORE -o NATIVE_PROBE",
                counts={"firmware_smu_layouts":len(rows), "firmware_mp5_two_sample_sessions":sum(len(row["slots"]) for row in rows),
                        "firmware_dxe_invocations":2*len(pairs), "core_pm_row_calls":12*len(rows),
                        "core_pm_invalid_inputs":4*len(rows), "core_pair_provider_comparisons":len(pairs),
                        "core_pair_truncations":11},
                legacy_quirk=[A["RETAINED"], B["QUIRK"]], layouts=rows, paired_providers=pairs,
                limits=["MP5 input changes are synthetic. The exact two-sample reciprocal is supplied.",
                        "Missing capture bytes are only exercised through the bounded offline importer."],
                next="Trace target row 8 input 0x12888 and its 0x1302c factor back to their producers.")
    if args.output:
        args.output.write_bytes((json.dumps(data,indent=2)+"\n").encode())
    elif json.loads(args.check.read_bytes()) != data:
        raise ValueError("Adversarial evidence differs")
    print(data["counts"])


if __name__ == "__main__":
    main()

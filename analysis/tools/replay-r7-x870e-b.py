#!/usr/bin/env python3
"""Replay the Granite common policy records, companion samples and peak publication in RAM."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import struct
from zipfile import ZipFile


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
R4 = runpy.run_path(str(HERE / "check-r4-evidence.py"))
R6 = runpy.run_path(str(HERE / "replay-r6-x870e-b.py"))
PBO = runpy.run_path(str(HERE / "firmware-granite-pbo-limits.py"))
SVI = runpy.run_path(str(HERE / "firmware-granite-telemetry.py"))
Machine, BitCopy, bits, word = (R6[key] for key in ("Machine", "BitCopy", "bits", "word"))
f32 = PBO["f32"]
ACC, PUBLIC = 0x15320, 0x15b40
STACK, CONTEXT = 0x50000, 0x1234

# (public word, application symbol suffix, route-0 id, RSMU id, wrapper, helper, direct source).
POLICIES = (
    (2, "SetPPTLimit", 0x3e, 0x56, 0x26614, 0x26578, 0x9e58),
    (4, "SetSlowPPTLimit", 0x5f, 0xcb, 0x266b4, 0x26578, 0x9e98),
    (6, "SetSlowPPTLimitApuOnly", 0x60, 0xcc, 0x266d8, 0x26578, 0x9ed8),
    (8, "SetTDCLimit", 0x3c, 0x57, 0x26928, 0x268cc, 0x9f20),
    (10, "SetTjMax", 0x3f, 0x59, 0x26c7c, 0x26c60, 0x9f84),
    (63, "SetEDCLimit", 0x3d, 0x58, 0x27158, 0x270e8, 0xa13c),
)
LABELS = ("PPT", "Slow PPT", "Slow PPT APU-only", "TDC", "TjMax", "EDC")
PE_NAMES = (0x51d14, 0x51fa8, 0x51fbc, 0x51cec, 0x51d28, 0x51d00)
PEAKS = {270: 0xa3b4, 271: 0x8c34, 272: 0xaedc, 64: 0xa628}
MEAN_CONTROL = {19: 0x8c34, 50: 0xa628}
DIRECT = {row[0]: row[6] for row in POLICIES}
COMPANIONS = {row[0]+1: row[6]+12 for row in POLICIES[:-1]}
INDICES = sorted({*DIRECT, *COMPANIONS, *PEAKS, *MEAN_CONTROL})
LISTING_SHA = "b9e0f8988b389633b4591f2bf30192a367df9b90c9121e9dcc45b8f719b5a7f1"

# Baselines, optional PPT caps, previous consumer subrecords, and finite input arguments.
BASELINES = (84, 70, 92)
PPT_CAPS = (40, 48, 56)
PRIOR = (74, 55, 101, 59, 88)
FRAMES = (
    (32000, 36500, 48000, 46000, 67, 85000),
    (96000, 80000, 103000, 94000, 95, 110000),
    (56000, 51500, 68000, 72000, 79, 91500),
    (72000, 62125, 70125, 84500, 83, 100000),
)
PROFILES = (
    # name, PPT cap gate, comparison word equals sentinel, override, output coefficient
    ("base", 0, 0, 0, 1.0),
    ("capped_half", 1, 0, 0, 0.5),
    ("sentinel", 1, 1, 0, 1.0),
    ("override_double", 1, 0, 1, 2.0),
)
SEQUENCES = (
    ("one", (0,), None), ("rise", (0, 1), None), ("fall", (1, 0), None),
    ("constant", (2, 2), None), ("four", (1, 0, 3, 2), None),
    ("late_rise", (0, 0), 1), ("late_fall", (1, 1), 0),
)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def require(condition, message):
    if not condition:
        raise ValueError(message)


def hexword(value):
    return f"0x{value:08x}"


def encode(data):
    return (json.dumps(data, indent=2, ensure_ascii=True) + "\n").encode("utf-8")


def elf_objects(source, wanted):
    """Read the actual named ELF objects and their initialized values from file-backed segments."""
    data = source.data
    off = struct.unpack_from("<Q", data, 40)[0]
    stride, count = struct.unpack_from("<HH", data, 58)
    sections = [struct.unpack_from("<IIQQQQIIQQ", data, off + i*stride) for i in range(count)]
    found = {}
    for section in sections:
        if section[1] != 2:  # SHT_SYMTAB
            continue
        strings = sections[section[6]]
        names = data[strings[4]:strings[4]+strings[5]]
        for pos in range(section[4], section[4]+section[5], section[9]):
            name, info, _, _, address, size = struct.unpack_from("<IBBHQQ", data, pos)
            if info & 15 != 1 or size != 8 or not address:
                continue
            symbol = names[name:names.index(b"\0", name)].decode("ascii", "replace")
            if symbol in wanted:
                found[symbol] = (address, int.from_bytes(source.read(address, 8), "little"))
    require(set(found) == wanted, "original ELF command object lookup")
    return found


def applications(linux_zip, windows):
    with ZipFile(linux_zip) as archive:
        elf = R4["Source"]("elf", archive.read("octool-linux/octool"))
    pe = R4["Source"]("windows", windows.read_bytes())
    names = ["BIOSSMC_MSG_" + row[1] for row in POLICIES]
    objects = elf_objects(elf, set(names))
    require(pe.read(0x4f36b, 15).hex() == "488dac2440f2ffff4881ecc00e0000", "PE stack frame")
    require(pe.read(0x52138, 5).hex() == "488d442470", "PE label array first element")
    records = []
    for row, name, lea in zip(POLICIES, names, PE_NAMES):
        _, _, cmd, _, _, _, _ = row
        rva, value = objects[name]
        require(value == cmd, "ELF initial command id " + name)
        pair = pe.read(lea, 14)
        require(pair[:3] == b"\x48\x8d\x15" and pair[7:10] == b"\x48\x8d\x8d",
                "PE RIP-relative string and stack slot")
        string = lea + 7 + struct.unpack_from("<i", pair, 3)[0]
        require(pe.read(string, len(name)+1) == name.encode() + b"\0", "PE " + name)
        # RBP is current RSP+0x100. The list passed to the constructor starts at RSP+0x70.
        offset = struct.unpack_from("<i", pair, 10)[0] + 0x100 - 0x70
        require(offset == 32*(cmd-1), "PE ordered label index")
        records.append(dict(symbol=name, elf_rva=hex(rva), elf_initial_value=hex(value),
                            pe_lea_rva=hex(lea), pe_string_rva=hex(string), pe_lea_pair=pair.hex(),
                            pe_zero_based_list_index=offset//32))
    return dict(elf_sha256=sha(elf.data), windows_sha256=sha(pe.data), records=records,
                extent="ELF initialized command objects and a Windows 32-byte-stride command-name list. Runtime profiles can replace host assignments. Neither application evidence source specifies Granite PM offsets.")


def fields(body):
    result = {}
    for n, (index, name, route, rsmu, wrapper, helper, source) in enumerate(POLICIES):
        slots = []
        for base, msg, flags in ((0x6c0c, route, 6), (0x6fa4, rsmu, 6 if rsmu in (0xcb, 0xcc) else 5)):
            at = base + 8*msg
            require(struct.unpack_from("<II", body, at) == (wrapper, flags), "SMU dispatch slot")
            slots.append(dict(table=hex(base), selector=hex(msg), slot=hex(at), flags=flags))
        require(word(body, 0xb340 + 4*index) == source, "policy publication pointer")
        result[index] = dict(name=LABELS[n]+(" scaled consumer limit" if n < 3 else " stored policy limit"),
                             storage="direct binary32", byte_offset=4*index, unit="unverified",
                             source=hex(source), wrapper=hex(wrapper), helper=hex(helper),
                             command_symbol="BIOSSMC_MSG_"+name, dispatch=slots)
        if n < 3:
            result[index].update(internal_selector=n, selected_before_coefficient=hex(0x9e30+4*n),
                                 common_coefficient="0x8b20")
        if index in (2, 4, 6, 8, 10):
            public = index+1
            accumulator = word(body, 0xb340+4*public)
            sample_pointer = 0xb100+accumulator-ACC
            require(sample_pointer < 0xb330 and word(body, sample_pointer) == source+12,
                    "policy companion sampling pointer")
            result[public] = dict(name=LABELS[n]+" consumer subrecord (sample mean)",
                                  storage="binary32 mean", byte_offset=4*public, unit="unverified",
                                  source=hex(source+12), accumulator=hex(accumulator),
                                  sample_pointer_entry=hex(sample_pointer),
                                  meaning="A normal call to 0x1c928 stores the lesser of the previous record+12 value and its new input. Other producers can change the sampled subrecord.")
    peak_names = {270: "SMU 0xa3b4 sample maximum", 271: "Shared voltage request mirror (sample maximum)",
                  272: "SMU 0xaedc sample maximum", 64: "SVI channel 0 current (sample maximum)"}
    for index, source in PEAKS.items():
        accumulator = word(body, 0xb340+4*index)
        entry = 0xb330+accumulator-(ACC+0x230)
        require(0xb330 <= entry < 0xb340 and word(body, entry) == source, "peak sampling pointer")
        result[index] = dict(name=peak_names[index], storage="binary32 maximum from zeroed accumulator",
                             byte_offset=4*index, unit={64:"A", 271:"V"}.get(index, "unverified"),
                             source=hex(source), accumulator=hex(accumulator), sample_pointer_entry=hex(entry))
    for index, src in MEAN_CONTROL.items():
        accumulator = word(body, 0xb340+4*index)
        require(word(body, 0xb100+accumulator-ACC) == src, "existing mean source")
    return {str(i):result[i] for i in sorted(result)}


def reset(vm, seen):
    child = Machine(vm.body, vm.code)
    child.ram = vm.ram
    child.run(0x2ce18, None, hooks={})
    require(child.trace.count(0x2ce26) == 208, "whole sampling-window reset")
    seen.update(child.trace)


def setup(images, mask, profile, seen):
    vm = Machine(*images)
    # Supply finite values to every sampling-table input, while keeping both original pointer tables.
    for entry in range(0xb100, 0xb340, 4):
        vm.put(word(vm.body, entry), 0)
    vm.put(0x6814, mask, 2)
    vm.put(0x818e, mask.bit_count(), 2)
    vm.put(0x8170, 0, 1)  # Standard 0x620105/0x620205 version branch.
    name, gate, sentinel, override, coefficient = profile
    vm.put(0x8197, gate, 1)
    vm.put(0x03210064, 0x80000000 if sentinel else 0)
    vm.put(0x139b7, override, 1)
    vm.putf(0x8b20, coefficient)
    vm.putf(0xd188, 0)
    for n in range(3):
        vm.putf(0x9e18+4*n, BASELINES[n])
        vm.putf(0x9e24+4*n, PPT_CAPS[n])
    for addr, cap in ((0x9f0c, 81), (0xa140, 99), (0x9f58, 90)):
        vm.putf(addr, cap)
    for row, previous in zip(POLICIES, PRIOR):
        vm.putf(row[6]+12, previous)
    vm.r.update(a1=STACK, a2=CONTEXT)
    metadata = []
    vm.run(0x2d1a0, None, hooks={0x15ac: lambda m: metadata.append((m.r["a11"], m.r["a12"])),
                                 0x14ec: lambda m: require(m.r["a11"] == 1, "metadata answer")})
    version, size = ((0x620105, 1828), (0x620205, 2452))[mask.bit_count()-1]
    require(metadata == [(0, version), (1, size)], "standard metadata")
    reset(vm, seen)
    return vm, version, size


def apply_frame(vm, profile, frame, direct, subs, seen):
    _, gate, sentinel, override, coefficient = profile
    for n, (row, argument) in enumerate(zip(POLICIES, FRAMES[frame])):
        index, _, _, _, wrapper, helper, source = row
        other_addresses = [r[6] for r in POLICIES if r[0] != index]
        other_addresses += [addr for i, addr in COMPANIONS.items() if i != index+1]
        if n != 0:
            other_addresses.append(0xd188)
        untouched = {addr:vm.get(addr) for addr in other_addresses}
        work = Machine(vm.body, vm.code)
        work.ram = vm.ram
        work.r.update(a1=STACK, a2=CONTEXT)
        events, visited = PBO["execute"](vm.body, vm.code, work, wrapper, helper, argument)
        require(all(vm.get(addr) == old for addr, old in untouched.items()), "independent producer records")
        seen.update(visited)
        value = f32(argument) if index == 10 else f32(f32(argument)*f32(.001))
        if n < 3:
            pre = min(value, PPT_CAPS[n]) if gate and not sentinel and not override else value
            selected = min(pre, BASELINES[n])
            value = f32(selected*coefficient)
            require(vm.getf(0x9e30+4*n) == selected, "PPT pre-coefficient policy")
            if n == 0:
                require(vm.getf(0xd188) == pre, "selector-zero intermediate")
        else:
            value = min(value, {8:81, 10:90, 63:99}[index])
        direct[index] = value
        require(vm.getf(source) == value, "direct software state")
        if n < 5:
            require(("consume", source, value) in events, "observed common consumer")
            subs[index+1] = min(subs[index+1], value)
            require(vm.getf(source+12) == subs[index+1], "companion consumer state")


def sample(vm, frame, ordinal):
    # The converted SVI current and the shared mirror each take their original producer path.
    code = (136, 376, 240, 192)[frame]
    rows = SVI["convert"](vm, 0, [(code, 170, 78), (80, 190, 73), (95, 140, 70)], [.25, .125, .5])
    voltage = (1.125, 1.375, 1.25, 1.1875)[frame]
    vm.putf(0x8c30, voltage)
    vm.run(0x210c4, None, hooks={0x2100c: lambda m: None})
    peaks = {64:rows[0][1], 271:voltage, 270:(9, 4, 7, 6)[frame], 272:(17, 23, 38, 26)[frame]}
    vm.putf(PEAKS[270], peaks[270])
    vm.putf(PEAKS[272], peaks[272])
    require(all(vm.getf(PEAKS[i]) == value for i, value in peaks.items()), "source samples")
    vm.run(0x2cc68, None, hooks={0x33fcc: lambda m: None})
    require(vm.get(ACC+0x33c) == ordinal, "original sample count")
    return peaks


def publish(vm, samples, seen):
    answers, transfers = [], []
    vm.r.update(a1=STACK, a2=CONTEXT)
    def ack(m):
        require(m.r["a10"] == CONTEXT, "response context")
        answers.append(m.r["a11"])
    def copy(m):
        transfers.append(tuple(m.r[x] for x in ("a10", "a11", "a12")))
    def reciprocal(m):
        require(m.f["f0"] == samples and samples in (1, 2, 4), "dyadic normalization fixture")
        m.f["f0"] = 1/samples
    def other_record(m):
        require(m.r["a12"] in (STACK+8, STACK+12), "unrelated formatted reply")
        m.put(m.r["a12"], 0)
    def clear(m):
        require((m.r["a10"], m.r["a11"]) == (0x15660, 0x4e0), "separate MP5 buffer")
    hooks = {0x14ec:ack, 0x2ce18:lambda m:reset(m, seen), 0x1dd8c:lambda m:None,
             0x1d62c:lambda m:None, 0x2960c:lambda m:None, 0x3bb64:lambda m:None,
             0x3534:clear, 0x1d524:lambda m:None, 0x3f870:reciprocal,
             0x2b70:lambda m:m.r.update(a10=0), 0x1dbd8:other_record,
             0x1d56c:lambda m:None, 0x3bc38:lambda m:None, 0x3b6ac:lambda m:m.r.update(a10=1),
             0x3b3d8:copy, 0x3b6c0:lambda m:None, 0x2b4e8:lambda m:None}
    if samples:
        vm.run(0x2ce2c, 0x2d13a, hooks=hooks)
        require((vm.r["a12"], vm.r["a13"]) == (PUBLIC, 301), "copy parameters")
        copier = BitCopy(vm.body, vm.code)
        copier.r.update(vm.r)
        copier.ram = vm.ram
        copier.run(0x2d13a, 0x2d14e)
        require(copier.trace.count(0x2d144) == 301, "complete public pointer loop")
        seen.update(copier.trace)
        vm.r.update(copier.r)
        vm.run(0x2d14e, None, hooks=hooks)
        require(answers == [1] and transfers == [(0x7fe0, PUBLIC, 0x4b4), (STACK+0x10, 0x15660, 0x4e0)],
                "public buffer transfer arguments")
    else:
        vm.run(0x2ce2c, None, hooks=hooks)
        require(answers == [0xfd] and not transfers, "zero-sample result")
    require(vm.get(ACC+0x33c) == 0 and all(vm.get(p) == 0 for p in range(ACC, ACC+208*4, 4)),
            "sampling accumulators reset")
    return {i:vm.get(PUBLIC+4*i) for i in INDICES}


def scenario(images, mask, profile, sequence, seen):
    vm, version, size = setup(images, mask, profile, seen)
    name, frames, late = sequence
    direct, subs = {}, dict(zip(COMPANIONS, PRIOR))
    totals = dict.fromkeys((*COMPANIONS, *MEAN_CONTROL), 0.)
    peaks = dict.fromkeys(PEAKS, 0.)
    observations = []
    for ordinal, frame in enumerate(frames, 1):
        apply_frame(vm, profile, frame, direct, subs, seen)
        current = sample(vm, frame, ordinal)
        for i, value in {**subs, 19:current[271], 50:current[64]}.items():
            totals[i] = f32(totals[i]+value)
        for i, value in current.items():
            peaks[i] = max(peaks[i], value)
        observations.append({"consumer_samples":list(subs.values()), "current":current[64],
                             "shared_request":current[271]})
    if late is not None:
        apply_frame(vm, profile, late, direct, subs, seen)
    output = publish(vm, len(frames), seen)
    predicted = {**direct, **peaks, **{i:f32(v/len(frames)) for i, v in totals.items()}}
    require(output == {i:bits(v) for i,v in predicted.items()}, "original public words vs finite-input model")
    prefix = bytes(vm.get(PUBLIC+i, 1) for i in range(0x4b4))
    # The preceding export cleared its sample counters. The zero-count request leaves the public buffer intact.
    require(publish(vm, 0, seen) == output, "old public buffer after empty sampling window")
    require(all(vm.get(PUBLIC+i, 1) == value for i, value in enumerate(prefix)), "whole retained public prefix")
    seen.update(vm.trace)
    row = dict(mask=mask, version=hex(version), table_bytes=size, profile=profile[0], sequence=name,
               frames=list(frames), update_after_last_sample=late, samples=observations,
               public_bits={str(i):hexword(output[i]) for i in INDICES}, common_prefix_sha256=sha(prefix),
               next_empty_response="0xfd")
    return row, prefix


def ranges(body, code, seen):
    spans = []
    for pc in sorted(seen):
        ins = bytes.fromhex(code[pc]["bytes"])
        require(body[pc:pc+len(ins)] == ins, "executed bytes")
        if spans and spans[-1][1] == pc:
            spans[-1][1] += len(ins)
        else:
            spans.append([pc, pc+len(ins)])
    return [dict(rva=hex(start), end_exclusive=hex(end), sha256=sha(body[start:end]))
            for start, end in spans]


def report(input_dir, study_dir, linux_zip, windows):
    capsule = (input_dir/"ProArt-X870E-CREATOR-WIFI-ASUS-2503.CAP").read_bytes()
    body = (input_dir/"smu-62-54-body.bin").read_bytes()
    listing = study_dir/"smu/smu-study.json"
    require(sha(capsule) == R4["ORIGINALS"]["x870e_cap"] and
            sha(body) == R4["ORIGINALS"]["smu"] and sha(listing.read_bytes()) == LISTING_SHA, "fixed sources")
    original, container = runpy.run_path(str(HERE/"firmware-granite-input.py"))["extract"](capsule, "smu")
    require(original == body, "decompressed capsule body match")
    code = R6["TOPOLOGY"]["instructions"](listing, body, R4["ORIGINALS"]["smu"])
    app = applications(linux_zip, windows)
    mapping = fields(body)
    seen, cases, captures = set(), [], {}
    for mask in (1, 2, 3):
        for profile in PROFILES:
            for sequence in SEQUENCES:
                row, prefix = scenario((body, code), mask, profile, sequence, seen)
                cases.append(row)
                if mask in (1, 3) and (profile[0], sequence[0]) in (("base", "rise"), ("capped_half", "late_rise")):
                    name = f"x870e-{row['version'][2:]}-{profile[0]}-{sequence[0]}.bin"
                    captures[name] = prefix + bytes(row["table_bytes"]-len(prefix))
    witness = next(r for r in cases if r["mask"] == 1 and r["profile"] == "capped_half" and r["sequence"] == "late_rise")
    require(witness["public_bits"]["2"] != witness["public_bits"]["3"], "late policy/interval witness")
    sums = sum(len(case["frames"]) for case in cases)
    updates = sums + sum(case["update_after_last_sample"] is not None for case in cases)
    return dict(schema=1, platform="ASUS ProArt X870E-CREATOR WIFI", bios="2503", smu="98.84.0",
                track="R7 B", baseline="ef0846966ca380b03d87546c1da618b506dde429",
                hardware_accessed=False, same_boot_verified=False, mp5_commit_verified=False,
                independent_applied_setting_readback_verified=False, physical_rail_identity_verified=False,
                capsule_sha256=sha(capsule), applications=app, fields=mapping,
                sources={"smu":dict(sha256=sha(body), ghidra_listing_sha256=LISTING_SHA,
                                    capsule_offsets=[hex(i) for i in container["capsule_offsets"]],
                                    packed_sha256=container["packed_sha256"], windows=ranges(body, code, seen))},
                controls={"19":"Mean of the 0x8c34 shared request also used for word 271.",
                          "50":"Mean of the 0xa628 converted channel-0 current also used for word 64."},
                unit_evidence={"64":"The same converted source and binary32 scale used for word 50. See docs/amd-granite-svi-telemetry.md.",
                               "271":"The same software request mirror and encoding used for word 19. See docs/amd-granite-shared-request.md.",
                               "policy":"Keep exported policy/consumer units unverified. Host argument scaling establishes the input protocol. The PPT consumer applies an additional firmware coefficient."},
                producer_chain=["Named ELF default values match the route-0 ids. Both route tables point to the same six wrappers.",
                                "PPT selectors 0, 1 and 2 use 0x26578. Each policy has its own caps, selected pre-coefficient value, direct consumer record and sampled record+12 field. Selector 0 alone updates the intermediate mirror at 0xd188.",
                                "0x1c928 stores its input directly and writes min(previous record+12,input) to record+12. TDC and TjMax use the same consumer. EDC writes its policy directly and has a separate neighboring source.",
                                "0x2cc68 accumulates 140 sources and tracks four maxima. 0x2ce2c normalizes the 140 sums using the sample count. The 301-entry public copy then picks direct records, means and maxima. 0x2ce18 clears all 208 sampling words.",
                                "A subsequent empty-window request returns 0xfd, with no output copy or transfer and the previously published bytes still present."],
                legacy_quirk=[dict(id="granite_pm_policy_direct_word_can_postdate_companion_samples",
                                   rva="0x2d13a", witness=witness,
                                   effect="An update between the final sampling call and publication changes the direct policy word. Its adjacent mean still covers the preceding sampled consumer subrecords.")],
                replay_case_counts=dict(total=len(cases), successful_publications=len(cases),
                                        following_empty_publications=len(cases), sample_calls=sums,
                                        selector_wrapper_calls=updates*len(POLICIES),
                                        public_word_comparisons=len(cases)*len(INDICES),
                                        distinct_executed_instruction_offsets=len(seen)),
                case_set_sha256=sha(encode(cases)),
                file_witnesses=dict(source="Original 1204-byte public buffer from this replay plus an explicitly zero-filled MP5 tail to fit the standard offline file layout.",
                                    files={name:dict(bytes=len(raw), sha256=sha(raw),
                                                     common_prefix_sha256=sha(raw[:0x4b4]))
                                           for name, raw in sorted(captures.items())}),
                witnesses=[r for r in cases if r["mask"] in (1,3) and r["profile"] == "base" and
                           r["sequence"] in ("rise","late_fall")],
                scope=["Normal, finite input frames and explicit synthetic RAM. Three nonempty presence masks use the two supported standard PM versions. The actual Xtensa instructions run on a bounded data-path interpreter.",
                       "The 208-word reset, sampling, count handling, formatter, all 301 pointer visits and selected RSMU wrappers execute. Controller, transport, locks, callback results, unrelated per-target records and reciprocal results are explicit fixtures. Transfer calls are observed at their arguments.",
                       "Each policy label describes one demonstrated software producer. Other firmware services may update the same records. Previous contents and sampled histories are independent of a captured host submission.",
                       "The physical sources and units of maxima 270 and 272, participant identity, sample age, installed firmware, target readback and cross-file boot provenance remain unverified. Elapsed hardware time and electrical effect were not measured."]), cases, captures


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input-dir", type=Path, default=ROOT/"build/firmware-input")
    parser.add_argument("--study-dir", type=Path, default=ROOT/"build/firmware-evidence")
    parser.add_argument("--linux-zip", type=Path, default=ROOT/"dist/octool-linux.zip")
    parser.add_argument("--windows", type=Path, default=ROOT.parent/"octool-windows/Tool.exe")
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    parser.add_argument("--cases-output", type=Path)
    parser.add_argument("--captures-dir", type=Path, help="write the four finite host-file witnesses")
    args = parser.parse_args()
    result, cases, captures = report(args.input_dir, args.study_dir, args.linux_zip, args.windows)
    data = encode(result)
    if args.output:
        args.output.write_bytes(data)
    else:
        require(args.check.read_bytes() == data, "R7 X870E B report differs")
    if args.cases_output:
        args.cases_output.write_bytes(encode(cases))
    if args.captures_dir:
        args.captures_dir.mkdir(parents=True, exist_ok=True)
        for name, raw in captures.items():
            (args.captures_dir/name).write_bytes(raw)
    print(json.dumps(result["replay_case_counts"], sort_keys=True))


if __name__ == "__main__":
    main()

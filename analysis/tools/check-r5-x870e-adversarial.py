#!/usr/bin/env python3
"""Compare BIOS 2503 read prefixes and independently supplied X870E captures."""

import argparse
import hashlib
import json
from pathlib import Path
import runpy
import struct
import subprocess
import tempfile
import uuid
import zlib


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
FIXTURES = ROOT / "analysis/fixtures"
GUID = uuid.UUID("30b174f3-7712-4cca-bd13-d0b8a8801997").bytes_le
HOB_END = struct.pack("<HHI", 0xffff, 8, 0)
OTHER = struct.pack("<HHI", 2, 8, 0)
PTR = 0x0000000100310000
INSTANCE = 0x102


def sha(data):
    return hashlib.sha256(data).hexdigest()


def descriptor(support, size=64, guid=GUID):
    return (struct.pack("<HHI", 4, size, 0) + guid
            + struct.pack("<B3xIQ", support, 0x76543210, PTR)
            + bytes([0x5a]) * (size - 40))


def apob_input():
    original = (FIXTURES / "granite-apob-pair-r4.apob").read_bytes()
    assert sha(original) == "34d688f17d803656c6c09f6278603a52102caf75039b61324ab9b578dccc6d27"
    header = bytearray(original[:32])
    struct.pack_into("<I", header, 8, len(original) + 96)
    first = struct.pack("<4I", 2, 7, INSTANCE, 48) + bytes([0xc3]) * 32
    last = struct.pack("<4I", 4, 3, INSTANCE, 48) + bytes([0x5c]) * 32
    return bytes(header) + first + original[32:] + last


def full_inputs():
    # Every original run uses a complete, initialized synthetic HOB list and
    # container. Missing capture bytes are handled by stopping observations,
    # never by substituting zeroes into either provider's inputs.
    apob = apob_input()
    foreign = descriptor(0xff, 40, GUID[:-1] + bytes([GUID[-1] ^ 0x80]))
    for name, prefix, support in (("first-disabled", b"", 0), ("first-enabled", b"", 0x80),
                                  ("later-disabled", OTHER + foreign, 0), ("later-enabled", OTHER + foreign, 0xff)):
        yield name, prefix + descriptor(support) + HOB_END, apob, len(prefix), support
    yield "foreign-only", foreign + HOB_END, apob, None, None
    yield "end-first", OTHER + HOB_END + descriptor(1), apob, None, None


def native_trace(helper, image, role, hob, apob):
    u, x = helper["u"], helper["x"]
    hp, sp, op, end = (helper[k] for k in ("HOB", "STACK", "OUT", "STOP"))
    p = helper["PROFILES"][role]
    vm = u.Uc(u.UC_ARCH_X86, u.UC_MODE_64)
    for base, length in ((0, 0x10000), (0x100000, 0x20000), (hp, 0x1000),
                         (PTR, 0x1000), (op, 0x1000)):
        vm.mem_map(base, length)
    vm.mem_write(0, image)
    vm.mem_write(p["cache"], struct.pack("<Q", hp))
    vm.mem_write(p["assertion"], bytes(1))
    vm.mem_write(p["diagnostic"], bytes(8))
    vm.mem_write(hp, hob)
    vm.mem_write(PTR, apob)
    vm.mem_write(sp, struct.pack("<Q", end))
    vm.mem_write(sp + 0x28, struct.pack("<Q", op))
    vm.reg_write(x.UC_X86_REG_RSP, sp)
    vm.reg_write(x.UC_X86_REG_R8, INSTANCE)
    vm.mem_protect(0, 0x10000, u.UC_PROT_READ | u.UC_PROT_EXEC)
    vm.mem_protect(hp, 0x1000, u.UC_PROT_READ)
    vm.mem_protect(PTR, 0x1000, u.UC_PROT_READ)
    spans = []
    visited = {}

    def instruction(cpu, pc, size, _):
        if pc == end:
            cpu.emu_stop()
            return
        assert any(lo <= pc < hi for lo, hi in p["ranges"])
        raw = bytes(cpu.mem_read(pc, size))
        assert raw == image[pc:pc + size]
        assert raw[0] not in (0xe4, 0xe5, 0xe6, 0xe7, 0xec, 0xed, 0xee, 0xef) and raw[:2] != b"\x66\xef"
        visited[pc] = raw.hex()

    def observe(cpu, _access, addr, size, _value, _):
        for group, base, data in (("hob", hp, hob), ("apob", PTR, apob)):
            if base <= addr < base + 0x1000:
                assert addr + size <= base + len(data)
                spans.append((group, addr - base, size, cpu.reg_read(x.UC_X86_REG_RIP)))

    def check_write(_cpu, _access, addr, size, _value, _):
        assert 0x100000 <= addr <= 0x120000 - size or op <= addr <= op + 8 - size

    vm.hook_add(u.UC_HOOK_CODE, instruction)
    vm.hook_add(u.UC_HOOK_MEM_READ, observe)
    vm.hook_add(u.UC_HOOK_MEM_WRITE, check_write)
    vm.emu_start(p["entry"], end + 1, count=4096)
    assert vm.reg_read(x.UC_X86_REG_RIP) == end
    out, = struct.unpack("<Q", vm.mem_read(op, 8))
    return vm.reg_read(x.UC_X86_REG_RAX), out - PTR if out else None, spans, visited


def first_missing(spans, group, cut):
    for part, off, size, pc in spans:
        if part == group and off + size > cut:
            return dict(offset=off, width=size, rva=hex(pc))
    return None


def capture_prefixes():
    for name, hob, apob, pos, support in full_inputs():
        if pos is None:
            cuts = (0, 7, 16, 23, len(hob))
        else:
            cuts = [pos + n for n in (0, 7, 8, 15, 16, 23, 24, 25, 27, 28, 31, 32, 35, 39, 40, 48, 63, 64)]
        for cut in cuts:
            yield name + "-hob-" + str(cut), name, "hob", cut, hob[:cut], apob, pos, support
        if support:
            for cut in (0, 4, 12, 16, 32, 48, 95, 96, 535, 536, 539, 548, 551, 552, len(apob) - 1, len(apob)):
                yield name + "-apob-" + str(cut), name, "apob", cut, hob, apob[:cut], pos, support


def dxe_report(input_dir):
    pair = runpy.run_path(str(HERE / "replay-r4-x870e-apob-pair.py"))
    helper = pair["HANDOFF"]
    providers, all_traces = {}, {}
    for role in ("a", "b"):
        filename = "uefi-granite-topology-provider-" + role + ".bin"
        digest = pair["H"]["PROVIDERS"][role][0]
        image = pair["H"]["image"](input_dir / filename, digest)
        traces, code, cases = {}, {}, []
        for name, hob, apob, pos, support in full_inputs():
            ret, off, spans, visited = native_trace(helper, image, role, hob, apob)
            assert ret == (0 if support else helper["NOT_FOUND"])
            assert off == (80 if support else None)
            if pos is not None:
                matches = [(k - pos, n) for part, k, n, _ in spans if part == "hob" and k >= pos + 24]
                assert matches == ([(24, 1), (32, 8)] if support else [(24, 1)])
            traces[name] = spans
            code.update(visited)
            cases.append(dict(case=name, efi_status=hex(ret), selected_record_offset=off,
                              hob_bytes_needed=max(k+n for part,k,n,_ in spans if part == "hob"),
                              apob_bytes_needed=max((k+n for part,k,n,_ in spans if part == "apob"),default=0),
                              read_order=[[part,k,n,hex(pc)] for part,k,n,pc in spans]))
        anchors = ([0x9b8,0x9bf,0x9cf,0x9d8,0x2c11,0x2c1a,0x2c43,0x2c5c,0x2c7c,0x2ca5,0x2d5a]
                   if role == "a" else [0xa00,0xa07,0xa17,0xa20,0x2b81,0x2b8a,0x2bb3,0x2bcc,0x2bec,0x2c15,0x2cca])
        providers[role] = dict(file=filename, sha256=digest, cases=cases,
                               instructions=[dict(rva=hex(pc), bytes=code[pc]) for pc in anchors])
        all_traces[role] = traces
    projections = []
    for label, name, group, cut, hob, apob, _, _ in capture_prefixes():
        missed = {role:first_missing(traces[name], group, cut) for role,traces in all_traces.items()}
        left, right = missed["a"], missed["b"]
        assert (left is None) == (right is None)
        if left:
            assert (left["offset"], left["width"]) == (right["offset"], right["width"])
        projections.append(dict(case=label, hob_sha256=sha(hob), container_sha256=sha(apob),
                                first_unseen_provider_read=missed))
    return providers, projections


def firmware_cases(input_dir, study_dir):
    a = runpy.run_path(str(HERE / "replay-r5-x870e-a.py"))
    b = runpy.run_path(str(HERE / "replay-r5-x870e-b.py"))
    images = {}
    for name in ("smu", "mp5"):
        body = (input_dir/(name+"-62-54-body.bin")).read_bytes()
        listing = a["TOPOLOGY"]["instructions"](study_dir/name/"smu-study.json", body,
                                               a["TOPOLOGY"][name.upper()+"_SHA"])
        images[name] = (body, listing)
    smu, sc = images["smu"]
    mp5, mc = images["mp5"]
    pm = []
    # A disabled sample and a zero-time sample can retain the same source
    # while leaving different timer histories. Target 1 occupies either slot.
    for presence in (2, 3):
        packets = a["TOPOLOGY"]["startup_packets"](smu, sc, presence, 0, (0,0), a["Slice"])
        pack = next(p for p in packets if p[0] == 1)
        for gate, elapsed in ((0, 8), (0xff, 0), (1, 8)):
            chip = a["Slice"](mp5, mc)
            a["MP5"]["seed_accumulation"](chip)
            chip.put(0x1289c, 0xfffffffc)
            chip.put(a["BASELINE"], 9)
            chip.putf(a["SOURCE"], 17.5)
            scale, _ = a["coefficient"](chip, 4, 1)
            a["advance"](chip, gate, elapsed, 1, scale, 45, 0, 0x20)
            chip.putf(a["MIRROR"], 8192.0)
            chip.run(0x2f370, 0x2f536)
            words = a["R4"]["export"](chip, pack, 1)
            offset = a["R4"]["row_offset"](8, pack[0x11],pack[0x18])
            pm.append(dict(presence=presence, slot=pack[0x18], gate=gate, elapsed=elapsed,
                           pm_offset=offset, pm_word=words[offset],
                           count_after=chip.get(a["BASELINE"]), timer_after=chip.get(0x1289c)))
    assert pm[0]["pm_word"] == pm[1]["pm_word"] == pm[3]["pm_word"] == pm[4]["pm_word"]
    assert pm[0]["pm_word"] != pm[2]["pm_word"] and pm[0]["pm_offset"] != pm[3]["pm_offset"]
    common = []
    for initial, request, permit in ((0,1,1),(0x80,0,2),(1,0,1),(0,1,0xff)):
        chip = a["Slice"](smu, sc)
        chip.put(a["CONFIG_FLAG"], initial, 1)
        chip.put(0x8170, permit, 1)
        chip.put(0x9d20 + 0x2e, 0x55, 1)
        chip.put(0x9720 + 0x83, 0x66, 1)
        chip.r["a2"] = 0x4400
        callbacks = (0x14ec,0x1f14c,0x2f68,0x3bb64,0x3803c,0x3bc38,0x1f520)
        replies = []
        hooks = {addr: (lambda _vm: None) for addr in callbacks}
        hooks[0x14ec] = lambda vm: replies.append(vm.r["a11"])
        chip.run((0x1e30c,0x1e364)[request], None, hooks=hooks)
        chip.run(0x2d113,0x2d13a)
        raw = chip.get(0x15fdc).to_bytes(4,"little")
        assert raw == (b"DC  " if (request if permit==1 else initial) else b"AC  ")
        assert replies == ([1] if permit==1 else [255])
        common.append(dict(initial=initial, request=request, permit=permit, reply=replies[0],
                           flag_after=chip.get(a["CONFIG_FLAG"],1), raw=raw.hex()))
    local = b["source_fixture"]()
    values=lambda at: list(local[at:at+15])
    packets, expected, _ = b["send"](smu, sc, values(b["SHAPER"]["BASELINE"]), values(b["SHAPER"]["STORED"]))
    # Identical point values in two different complete captures can mask an
    # immediate commit before any data or a commit between two store groups.
    shaper = []
    for history in ((), (0x80,), (packets[2],0x80,packets[0]), (*packets[:3],0x80), tuple(packets)):
        chip = b["Receiver"](mp5, mc, expected)
        calls = []
        for msg in history:
            calls.extend(chip.deliver(msg))
        assert b["match_masks"](chip.table(),expected) == [7]*5
        shaper.append(dict(messages=[hex(n) for n in history], observed_commits=calls.count("rebuild_cores"),
                           matrix_sha256=sha(chip.table()), raw_hex=chip.table().hex(), masks=[7]*5))
    assert len({r["matrix_sha256"] for r in shaper}) == 1
    partial = []
    chip = b["Receiver"](mp5, mc, [b["different"](v) for v in expected])
    chip.deliver(packets[3])
    for point, (_, data) in enumerate(chip.stores):
        masks = b["match_masks"](data, expected)
        assert masks == [0,0,0,(1 << (point+1))-1,0]
        partial.append(dict(tier=3, completed_point_stores=point+1, raw_hex=data.hex(), masks=masks,
                            matrix_sha256=sha(data)))
    before = chip.table()
    assert chip.deliver(0x80) == ["rebuild_model","rebuild_cores","ack"] and chip.table() == before
    return pm, common, shaper, partial


def offline_short_records():
    # Follow the first GUID's declared boundary even with another complete
    # descriptor adjacent. These are defensive file inputs only.
    apob = apob_input()
    for size in (24,25,31,32,39):
        for support in (0,0x80):
            one = bytearray(descriptor(support)[:size])
            struct.pack_into("<H", one, 2, size)
            hob = bytes(one) + descriptor(1) + HOB_END
            yield f"short-declaration-{size}-{support}", hob, apob, size, support


def original_report(input_dir, study_dir):
    provider, prefixes = dxe_report(input_dir)
    pm, common, shaper, partial = firmware_cases(input_dir, study_dir)
    short_cases = [dict(case=label, hob_sha256=sha(hob), container_sha256=sha(apob))
                   for label,hob,apob,_,_ in offline_short_records()]
    return dict(schema=1, platform="ProArt X870E-CREATOR WIFI", bios="2503", smu="98.84.0",
                hardware_accessed=False, same_boot_verified=False, mp5_commit_verified=False,
                sources_sha256={name: sha((input_dir / name).read_bytes()) for name in
                                ("ProArt-X870E-CREATOR-WIFI-ASUS-2503.CAP","smu-62-54-body.bin","mp5-62-54-body.bin")},
                counts=dict(dxe_original_calls=2*len(list(full_inputs())),
                            paired_capture_prefixes=len(prefixes), independent_short_record_controls=len(short_cases),
                            smu_presence_executions=2, mp5_row8_sessions=len(pm),
                            smu_setter_export_sessions=len(common), smu_shaper_sends=1,
                            mp5_shaper_receiver_calls=sum(len(row["messages"]) for row in shaper)+2,
                            intermediate_mp5_store_snapshots=len(partial)),
                legacy_quirk=["granite_mp5_target_row8_retains_gated_counter",
                              "x870e_mp5_shaper_commit_ignores_tier_history","x870e_apob_descriptor_size_ignored"],
                providers=provider, prefixes=prefixes, offline_short_records=short_cases, row8=pm,
                power_tag=common, shaper_histories=shaper, out_of_order_shaper_stores=partial,
                scope=["DXE calls use full synthetic buffers and the pinned original code. A projection stops at the first input read outside the captured bytes.",
                       "An unavailable read has no observed return value. A complete read prefix of the selector does not make a truncated topology payload valid.",
                       "SMU and MP5 calls use synthetic RAM, gates and a bounded transport. Callback observations do not establish downstream hardware effects."])


def expected_prefix(hob, pos, declared):
    if pos is None or len(hob) < pos + 24:
        return None
    size = min(len(hob) - pos, declared)
    if size >= declared and declared >= 40:
        return None
    support = hob[pos+24] if size >= 25 else None
    word = struct.unpack_from("<I", hob, pos+28)[0] if size >= 32 else None
    ptr = struct.unpack_from("<Q", hob, pos+32)[0] if size >= 40 else None
    gate = ("not_observed" if support is None else "disabled" if not support
            else "pointer_missing" if ptr is None else "pointer_available")
    return dict(offset=pos, guid="30b174f3-7712-4cca-bd13-d0b8a8801997",
                support_byte=support, declared_bytes=word,
                pointer=f"0x{ptr:016x}" if ptr is not None else None, provider_support_gate=gate,
                hob_length=declared, captured_bytes=size)


def verify_product(report, scratch, cli=None, probe=None):
    hobfile, afile = scratch/"list.hob", scratch/"table.apob"
    counts = dict(apob_prefix_comparisons=0,apob_short_record_controls=0,pm_cli=0,shaper_cli=0)

    def call(args):
        command = subprocess.run([str(cli), *map(str,args)],capture_output=True)
        obj = json.loads(command.stdout)
        assert obj["ok"] == (command.returncode == 0)
        if args[0] == "amd-pm-decode":
            assert obj["data"]["offline"] and not obj["data"]["table_read_attempted"]
            assert not obj["data"]["direct_register_access"]
        else:
            assert obj["data"]["hardware_accessed"] is False
        return obj

    def pair(label,hob,apob,pos,declared,support):
        hobfile.write_bytes(hob)
        afile.write_bytes(apob)
        if cli:
            obj = call(("amd-topology-decode","--file",afile,"--descriptor-hob",hobfile,"--apob-instance","0x102"))
            assert obj["data"]["same_boot_verified"] is False
            info = obj["data"]["apob_pair"]
        else:
            obj = subprocess.run([str(probe),"apob",str(hobfile),str(afile),"0x102"],capture_output=True,check=True)
            info = json.loads(obj.stdout)["pair"]
        assert info["same_boot_verified"] is False and info["pointer_dereferenced"] is False
        found = pos is not None and declared >= 40 and len(hob) >= pos + declared
        assert info["descriptor_found"] == found, label
        assert info["captured_bytes"] == len(apob)
        successful = found and bool(support) and len(apob) == 584
        assert (info["error"] == 0) == successful, (label,info)
        expected = expected_prefix(hob,pos,declared)
        actual = info.get("descriptor_prefix")
        if expected is None:
            assert actual is None, (label,actual)
        else:
            assert {k:actual[k] for k in expected} == expected, (label,actual,expected)

    for (label,_,_,_,hob,apob,pos,support), archived in zip(capture_prefixes(),report["prefixes"],strict=True):
        assert (label,sha(hob),sha(apob)) == (archived["case"],archived["hob_sha256"],archived["container_sha256"])
        pair(label,hob,apob,pos,64,support)
        counts["apob_prefix_comparisons"] += 1
    for (label,hob,apob,declared,support),archived in zip(offline_short_records(),report["offline_short_records"],strict=True):
        assert label == archived["case"] and sha(hob) == archived["hob_sha256"]
        pair(label,hob,apob,0,declared,support)
        counts["apob_short_record_controls"] += 1
    if not cli:
        return counts
    for i, row in enumerate(report["row8"]):
        tag = report["power_tag"][i % len(report["power_tag"])]
        version = 0x620105 if row["presence"]==2 else 0x620205
        cap = json.loads((FIXTURES/"x870e-pm-producers-r5.json").read_bytes())
        raw = bytearray(1828 if version==0x620105 else 2452)
        raw[0x49c:0x4a0] = bytes.fromhex(tag["raw"])
        struct.pack_into("<I",raw,row["pm_offset"],row["pm_word"])
        window = dict(gate=row["gate"],timer=(0xfffffffc+row["elapsed"]) & 0xffffffff,
                      parameter_bits=0x40800000)
        if row["gate"] and row["elapsed"]:
            window.update(shift=1,counter_low=45,counter_high=0,counter_tag=0x20)
        cap.update(version=f"0x{version:08x}",captured_bytes=len(raw),raw_hex=raw.hex(),
                   granite_row8_input=dict(presence_mask=row["presence"],target=1,previous_timer=0xfffffffc,
                                           previous_count=9,previous_source_bits=0x418c0000,windows=[window]),
                   granite_power_tag_input=dict(previous_flag=tag["initial"],requested_flag=tag["request"],permit_byte=tag["permit"]))
        f = scratch/"pm.json"
        f.write_text(json.dumps(cap),encoding="utf8")
        result = call(("amd-pm-decode","--file",f))["data"]["pm"]
        compare = result["granite_row8_comparison"]
        assert (compare["slot"],compare["byte_offset"],compare["simulated_word"]) == (row["slot"],row["pm_offset"],row["pm_word"])
        assert compare["same_boot_verified"] is False and compare["matches_table"] and not compare["physical_unit_verified"]
        w, = compare["windows"]
        assert (w["timer_after"],w["count_after"]) == (row["timer_after"],row["count_after"])
        assert w["source_updated"] == bool(row["gate"] and row["elapsed"])
        setter = result["granite_power_tag_comparison"]
        assert setter["matches_table"] and (setter["flag_after"],setter["response_code"]) == (tag["flag_after"],tag["reply"])
        assert result["common_word_295"]["raw_bytes"] == tag["raw"] and not result["common_word_295"]["physical_power_source_verified"]
        counts["pm_cli"] += 1
    packed = (FIXTURES/"granite-shaper-upload-local.qz").read_bytes()
    local = scratch/"local.bin"
    local.write_bytes(zlib.decompress(packed[4:]))
    assert local.stat().st_size == struct.unpack_from(">I",packed)[0]
    for row in [report["shaper_histories"][0],*report["out_of_order_shaper_stores"]]:
        data = bytes.fromhex(row["raw_hex"])
        assert sha(data) == row["matrix_sha256"]
        afile.write_bytes(data)
        result=call(("amd-curve-shaper-preview","--smu-local",local,"--mp5-file",afile))["data"]
        assert result["mp5_tier_match_masks"] == row["masks"]
        upper = next((k for k,m in enumerate(row["masks"]) if m!=7),5)
        assert result["mp5_max_possible_completed_tiers"] == upper
        assert result["same_boot_verified"] is False and result["mp5_commit_verified"] is False
        counts["shaper_cli"] += 1
    return counts


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--input-dir",type=Path,default=ROOT/"build/firmware-input")
    p.add_argument("--study-dir",type=Path,default=ROOT/"build/firmware-evidence")
    g = p.add_mutually_exclusive_group(required=True)
    g.add_argument("--check",type=Path)
    g.add_argument("--output",type=Path)
    h = p.add_mutually_exclusive_group()
    h.add_argument("--cli",type=Path,help="compare archived evidence through the actual offline CLI; uses only the standard library")
    h.add_argument("--probe",type=Path,help="compare the APOB controls with the R4 native offline API probe")
    p.add_argument("--scratch",type=Path)
    args = p.parse_args()
    if not __debug__:
        p.error("run this verification with assertions enabled")
    if args.cli or args.probe:
        if not args.scratch or not args.check:
            p.error("product comparison requires --scratch and --check")
        args.scratch.mkdir(parents=True,exist_ok=True)
        with tempfile.TemporaryDirectory(dir=args.scratch) as directory:
            counts=verify_product(json.loads(args.check.read_bytes()),Path(directory),
                                  cli=args.cli.resolve() if args.cli else None,
                                  probe=args.probe.resolve() if args.probe else None)
    else:
        result=original_report(args.input_dir,args.study_dir)
        counts=result["counts"]
        if args.check:
            assert result == json.loads(args.check.read_bytes()), "original-byte evidence differs"
        else:
            args.output.write_bytes((json.dumps(result,indent=2)+"\n").encode())
    print(json.dumps(counts,sort_keys=True))


if __name__ == "__main__":
    main()

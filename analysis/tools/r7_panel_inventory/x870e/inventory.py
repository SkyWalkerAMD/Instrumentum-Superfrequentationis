"""Regenerate the fixed 2503 X870E surface inventory from the original offline inputs."""
import argparse
from collections import defaultdict
import hashlib
import json
from pathlib import Path
import runpy
import struct
import subprocess
import uuid

from app_probe import CHECK, ROOT, Source, inputs, runtime_entries, symbols

SCRATCH = Path(__file__).resolve().parent
FW = ROOT / "build/firmware-input"
STUDY = ROOT / "build/firmware-evidence"
DOC = ROOT / "docs/validation"
TOOLS = ROOT / "analysis/tools"
BASE = "ef0846966ca380b03d87546c1da618b506dde429"
SCHEMA = "octool.r7.x870e.inventory.v1"


def sha(b):
    return hashlib.sha256(b).hexdigest()


def u32(body, at):
    return struct.unpack_from("<I", body, at)[0]


def readjson(path):
    return json.loads(path.read_bytes())


def ct_text(path):
    return subprocess.check_output(["git", "show", BASE + ":" + path], cwd=ROOT).decode("utf-8")


def disk_record(path):
    data = path.read_bytes()
    return dict(file=path.name, bytes=len(data), sha256=sha(data))


def compressed_ranges(values):
    spans = []
    for n in sorted(set(values)):
        if spans and n == spans[-1][1] + 1:
            spans[-1][1] = n
        else:
            spans.append([n,n])
    return spans


def span(source, start, stop):
    data = source.read(start, stop - start)
    return dict(rva=hex(start), end_exclusive=hex(stop), sha256=sha(data))


def app_inventory(elf, pe):
    names, pdata = symbols(elf), runtime_entries(pe)
    layout, layout_size = names["_ZN10AMD_PM_LOG10get_layoutEv"]
    assert layout == 0x236b80
    assert names["_Z10is_granitev"] == (0x225510, 0x50)
    selected = ["_Z10is_granitev", "_ZN10AMD_PM_LOG10get_layoutEv",
                "_ZN10AMD_PM_LOG24get_percore_power_offsetEv", "_ZN10AMD_PM_LOG12get_pm_patchEi",
                "_ZN10MainWindow22on_actionVRM_triggeredEv"]
    precise_symbols = []
    for name in selected:
        addr, size = names[name]
        precise_symbols.append(dict(symbol=name, rva=hex(addr), bytes=size, sha256=sha(elf.read(addr,size))))

    def labels(source, addresses, wanted):
        result = []
        for pc, label in zip(addresses, wanted):
            ins = source.read(pc,7)
            assert ins[:3] in (b"\x48\x8d\x35", b"\x48\x8d\x15", b"\x4c\x8d\x0d")
            dest = pc + 7 + struct.unpack_from("<i", ins, 3)[0]
            raw = label.encode("ascii") + b"\0"
            assert source.read(dest, len(raw)) == raw
            result.append(dict(label=label, string_rva=hex(dest), lea_rva=hex(pc), lea_bytes=ins.hex()))
        return result

    def branch(source, pc, to):
        raw = source.read(pc,6)
        assert raw[:2] == b"\x0f\x85" and pc + len(raw) + struct.unpack_from("<i",raw,2)[0] == to
        return dict(jne_rva=hex(pc), target_rva=hex(to), bytes=raw.hex())

    original_rows = ["X870", "VCore", "SOC", "VDDIO", "VMisc"]
    linux_x = [0x8ea009,0x8e9ed0,0x8e9ee7,0x8e9efb,0x8e9f0f]
    win_x = [0xbe4c97,0xbe4f7b,0xbe4f8d,0xbe4f9f,0xbe4fb1]
    assert any(a == 0xbe27d0 and all(a <= pc < b for pc in win_x) for a,b,_ in pdata)
    assert elf.read(0x225523,2) == b"\x3c\x1a" and elf.read(0x225542,5) == bytes.fromhex("bed8140000")
    assert elf.read(0x225547,5) == bytes.fromhex("bf22100000")
    patch_pc = 0x2e7bc5
    assert elf.read(patch_pc,11) == bytes.fromhex("4181bff00c000004047300")
    display = ["C0 Residency", "CPPC Max Freq", "VDDM Power"]
    return dict(original_linux_sha256=sha(elf.data), original_windows_sha256=sha(pe.data),
        linux_symbols=precise_symbols,
        original_granite_detection=dict(rva="0x225510", cpu_family_comparison="0x1a",
            fallback_after_zero_return="PCI 1022:14d8", witness=span(elf,0x225510,0x225560),
            limitation="The application condition does not verify BIOS 2503, PM version or motherboard identity."),
        original_x870_vrm_panel=dict(
            linux=dict(route=branch(elf,0x8ea01c,0x8e9ec8), references=labels(elf,linux_x,original_rows)),
            windows=dict(function_entry_from_pdata="0xbe27d0", route=branch(pe,0xbe4cad,0xbe4f7b),
                         references=labels(pe,win_x,original_rows)),
            observation="Both original applications test the X870 substring and prepare the same four ordered VRM display labels on its matched branch. The string alone does not distinguish the ProArt SKU or identify a physical rail."),
        original_pm_labels=dict(linux=labels(elf,[0x259a08,0x259a7f,0x259b9d],display),
            windows=labels(pe,[0x719e8,0x71a74,0x71b71],display),
            linux_label_owner="_ZN10AMD_PM_LOGC1Eiij", windows_label_function_rva="0x6ed00",
            linux_layout_boundary=dict(rva=hex(patch_pc), bytes=elf.read(patch_pc,11).hex(), comparison="0x730404"),
            limitation="These are original monitor labels shared by several paths. Their textual matches do not assign an index, unit or physical rail to a 0x620105/0x620205 word. Exact attribution of any additional application callbacks to the reference board remains open."))


def firmware():
    provenance = runpy.run_path(str(TOOLS / "firmware-granite-input.py"))
    capture = (FW / provenance["CAPSULE_NAME"]).read_bytes()
    assert sha(capture) == provenance["CAPSULE_SHA"]
    assets = {"capsule": dict(file=provenance["CAPSULE_NAME"],bytes=len(capture),sha256=sha(capture))}
    bodies, listings = {}, {}
    for name in ("smu", "mp5"):
        path = FW / f"{name}-62-54-body.bin"
        data = path.read_bytes()
        fresh, record = provenance["extract"](capture,name)
        assert data == fresh
        listing_path = STUDY / name / "smu-study.json"
        raw = listing_path.read_bytes()
        listing = json.loads(raw)
        assert listing["source_sha256"] == sha(data)
        code = {int(i["address"],16):i for f in listing["functions"] for i in f["instructions"]}
        assets[name] = dict(file=path.name,bytes=len(data),sha256=sha(data),
            capsule_offsets=[hex(a) for a in record["capsule_offsets"]],listing_sha256=sha(raw))
        bodies[name], listings[name] = data, code
    return assets,bodies,listings


def firmware_anchors(bodies, code):
    points = {
        "smu": {
            0x136c:"message table dispatcher",0x1f2d0:"version getter",0x2d1a0:"PM version and length",
            0x2d113:"common tag formatter",0x2d13a:"common pointer walk",0x2d16b:"common prefix length",
            0x3117c:"public word 288 latch service",0x3cd78:"public word 289 service",
            0x37db8:"public word 294 status",0x37ff4:"status reply source under study",
            0x2ac14:"saved Shaper getter",0x2ab74:"packet formatter",0x3d940:"prior parameter save/restore",
            0x1d7ec:"target initialization packet",
        },
        "mp5": {
            0x10c8:"queue dispatcher",0x2d59c:"counter capture",0x2f370:"per-core/target accumulation",
            0x2f54c:"PM array export",0x2f5af:"post-normalization scatter",
            0x26820:"parameter block accessor",0x2d818:"parameter-scale consumer",
            0x2a048:"Shaper receiver",0x29b14:"common rebuild",0x29f9c:"local slot rebuild",
            0x2c1a0:"core sampling",0x2cae8:"local target counters",
        }
    }
    found = {}
    for role,anchors in points.items():
        rows = []
        for pc,label in sorted(anchors.items()):
            raw = bytes.fromhex(code[role][pc]["bytes"])
            assert bodies[role][pc:pc+len(raw)] == raw
            rows.append(dict(purpose=label, body_offset=hex(pc), bytes=raw.hex(), instruction=code[role][pc]["text"]))
        found[role]=rows
    return found


def dispatch(bodies):
    s, m = bodies["smu"],bodies["mp5"]
    assert u32(s,0xc20) == 0x7d28 and u32(m,0xbcc) == 0x13558
    def summarize(body,pointer_at,count_at,queues):
        grouped=defaultdict(list)
        for q in range(queues):
            start,n=u32(body,pointer_at+4*q),u32(body,count_at+4*q)
            grouped[(start,n)].append(q)
        rows=[]
        for (addr,n),q in sorted(grouped.items(), key=lambda item:item[1][0]):
            table=body[addr:addr+8*n]
            assert len(table)==n*8
            targets=[x for x,_ in struct.iter_unpack("<II",table) if x]
            rows.append(dict(routes=q,table_body_offset=hex(addr) if n else None,entries=n,
                     nonnull_entries=len(targets),unique_nonnull_handlers=len(set(targets)),
                     table_sha256=sha(table) if n else None))
        return rows

    rm={2:"firmware version",3:"PM table transfer request",4:"PM table address metadata",
        5:"PM table version/length",7:"all-core curve policy",0x56:"PPT policy",0x57:"TDC policy",
        0x58:"EDC policy",0x59:"temperature policy",0x5b:"Scalar policy setter",
        0x5d:"manual OC enable",0x5e:"manual OC disable",0x6d:"stored Scalar getter",
        0x6e:"stored Fmax getter",0x6f:"capability and mode flags",
        0x70:"Fmax policy",0x84:"five-word saved Shaper getter",0xa6:"one-tier saved Shaper policy"}
    pm={0x0f:"all-core curve receipt",0x27:"PM arrays export",
        0x32:"initial policy record",0x47:"Shaper matrix/rebuild",0x72:"policy scale",0x90:"policy record"}
    def entries(body,base,items):
        rows=[]
        for n,label in sorted(items.items()):
            a=base+8*n
            handler,flags=struct.unpack_from("<II",body,a)
            assert handler
            rows.append(dict(selector=hex(n),meaning=label,entry_body_offset=hex(a),handler_body_offset=hex(handler),flags=hex(flags)))
        return rows
    return dict(smu_image_descriptors=summarize(s,0x7eec,0x7f5c,28),
        mp5_image_descriptors=summarize(m,0x13750,0x13758,2),
        selected_rsmu_0x6fa4=entries(s,0x6fa4,rm), selected_mp5_queue1_0x13298=entries(m,0x13298,pm),
        evidence="Counts are static initial descriptors. Empty and aliased routes are retained. Only listed feature handlers are classified here. Runtime table state, scheduling and device acceptance require separate evidence.")


def common_inventory(smu):
    src=ct_text("gui/core/amd_pm.cpp")
    assert "s.fields.size() == 41" in ct_text("gui/tests/amd_granite_pm_core_test.cpp")
    assert '"granite_shared_request"' in src and "readWord(pm, 0x498)" in ct_text("gui/core/r6_x870e_b.cpp")
    names={}
    def put(i,label,unit,scope):
        assert i not in names
        names[i]=(label,unit,scope)
    put(19,"Shared voltage request mirror (averaged)","V","firmware software request")
    for c in range(3):
        for off,(name,unit) in enumerate((("command mirror","V"),("voltage","V"),("current","A"),("power","W"),("temperature","deg C"))):
            put(48+5*c+off,f"SVI channel {c} {name} (averaged)",unit,
                "software mirror" if off==0 else "firmware channel telemetry, freshness and physical rail unverified")
    for state in range(4):
        put(67+state,f"DPM state {state} sample share","%","sample-count fraction")
        for kind,name in enumerate(("clock policy A (FCLK candidate)","clock policy B (UCLK candidate)","clock policy C (MCLK candidate)","voltage policy")):
            put(71+4*kind+state,f"DPM state {state} {name}","V" if kind==3 else "MHz","software policy")
    for t in range(2):
        for k,letter in enumerate("AB"):
            put(259+t+2*k,f"Firmware target {t} configuration {letter} (averaged)","unverified","fixed target mirror")
    put(269,"Local configuration C mirror","unverified","local software mirror")
    assert len(names)==41
    put(288,"latched event counter","count","u32")
    put(289,"service completion counter","count","u32")
    put(294,"service reply value","unverified","binary32, public value can differ from three local mirrors")
    put(295,"AC / DC software tag","ASCII","four literal bytes")
    pointers=struct.unpack_from("<301I",smu,0xb340)
    typed=[dict(index=i,byte_offset=hex(i*4),name=label,unit=unit,interpretation=scope,
                initial_pointer=hex(pointers[i]) if pointers[i] else None) for i,(label,unit,scope) in sorted(names.items())]
    remainder=set(range(len(pointers)))-set(names)
    return dict(words=len(pointers),common_bytes=1204,initial_pointer_table="0xb340",
                initial_pointer_table_sha256=sha(smu[0xb340:0xb340+1204]),
                initial_nonnull_count=sum(bool(p) for p in pointers),initial_distinct_nonnull_count=len(set(pointers)-{0}),
                initial_null_count=pointers.count(0),
                default_decoder_fields=41,additional_service_and_tag_words=4,
                distinct_classified_common_words=len(typed),remaining_words_without_specific_decoder_fields=len(remainder),
                zero_based_inclusive_ranges_without_specific_decoder_fields=compressed_ranges(remainder),
                remaining_initial_nonnull=sum(bool(pointers[i]) for i in remainder),rows=typed,
                interpretation="All 301 words are exposed by the raw inspector. A linked pointer supplies a source location, not a measurement name. A zero pointer skips the generic copy; it does not imply zero output. Separate formatter/service paths can set words 294/295. Counts describe the R6 implementation.")


CORE_ROWS=[
    ("Core corrected model (averaged)","unverified"),("Core voltage model (averaged)","V"),
    ("Core temperature (sensor maximum, averaged)","deg C"),("Core divider frequency model (averaged)","GHz"),
    ("Core counter rate A (averaged)","unverified"),("C0 residency candidate (averaged)","%"),
    ("CC1 residency candidate (averaged)","%"),("CC6 residency candidate (averaged)","%"),
    ("Core firmware code A (averaged)","code"),("Core request policy A (averaged)","GHz"),
    ("Core request policy B (averaged)","GHz"),("Core firmware code B (averaged)","code"),
    ("Core counter rate B (averaged)","unverified"),("Core counter fraction A (averaged)","ratio"),
    ("Core counter fraction B (averaged)","ratio"),("Core counter percentage A (averaged)","%"),
    ("Core counter percentage B (averaged)","%"),("Core counter percentage C (averaged, may retain old value)","%")]
TARGET_ROWS=[
    ("CCD model A (averaged)","unverified"),("CCD corrected model B (averaged)","unverified"),
    ("CCD configuration mirror (averaged)","unverified"),("CCD sensor maximum A (averaged)","deg C"),
    ("CCD sensor maximum B (conditional, averaged)","deg C"),("CCD frequency model (averaged)","GHz"),
    ("CCD counter rate A (averaged)","unverified"),("CCD firmware code (averaged)","code"),
    ("CCD scaled counter rate B (averaged)","unverified"),("CCD counter percentage (averaged, may retain old value)","%"),
    ("CCD fused frequency policy (averaged)","GHz"),("MP5 interval counter percentage (averaged)","%")]


def layout_replay(bodies, code):
    proof=runpy.run_path(str(TOOLS / "firmware-granite-proof.py"))
    src=ct_text("gui/core/amd_pm.cpp")
    def intervals(kind, rows):
        ret=[]
        for r,(label,unit) in enumerate(rows):
            assert label in src
            first=lambda n:301+(r*8*n if kind=="core" else (144+r)*n)
            ret.append(dict(row=r,name=label,unit=unit,
                one_target_word_indices=[first(1),first(1)+(7 if kind=="core" else 0)],
                two_target_word_indices=[first(2),first(2)+(15 if kind=="core" else 1)]))
        return ret
    metadata=[]
    for width in (1,2):
        result,trace=proof["metadata"](bodies["smu"],code["smu"],0x2d1a0,width,0)
        assert result=={0:0x620005+0x100*width,1:1204+624*width}
        metadata.append(dict(width=width,version=hex(result[0]),bytes=result[1],words=result[1]//4,steps=len(trace)))
    scatter=[]
    for width in (1,2):
        combined={}
        for ord_ in range(width):
            writes,trace=proof["replay"](bodies["mp5"],code["mp5"],width,ord_)
            expected={1204+4*((r*width+ord_)*8+c):0x3f000000+r*8+c for r in range(18) for c in range(8)}
            expected.update({1204+4*((144+r)*width+ord_):0x3f000000+144+r for r in range(12)})
            assert expected==writes and not combined.keys()&writes.keys()
            combined.update(writes)
            case_sha=sha(b"".join(struct.pack("<II",k,v) for k,v in sorted(writes.items())))
            scatter.append(dict(width=width,target_storage_ordinal=ord_,distinct_word_writes=len(writes),
                 interpreted_steps=len(trace),observed_word_and_offset_sha256=case_sha))
        assert set(combined)==set(range(1204,1204+624*width,4))
    return dict(metadata_replays=metadata,scatter_replays=scatter,core_rows=intervals("core",CORE_ROWS),
        target_rows=intervals("target",TARGET_ROWS),unverified_units=dict(core=[0,4,12],target=[0,1,2,6,8]),
        interpretation="The two widths have eight or sixteen core slots. Each target contributes 18 × 8 core words and 12 target words. Rows use ascending firmware presence rank, independent of the number of enabled cores. A single-target table alone does not identify which target is present. Core/CCD physical identity, OS/APIC binding and freshness are unresolved.",
        replay_boundary="Metadata mailbox return helpers are fixtures. The integer scatter replays validate the address, captured raw marker and source ordering of each word. Three float operations in the slice use pre-normalized fixture words; this run does not test normalization or infer units.")


def hob_apob(assets):
    r3=readjson(DOC/"r3-x870e-hob-pm.json")
    r4=readjson(DOC/"r4-x870e-b-rea.json")
    def te(key,pcs):
        info=r3["inputs"][key]
        data=(ROOT/info["file"]).read_bytes()
        assert sha(data)==info["sha256"]
        assets["pei_"+key] = dict(file=Path(info["file"]).name,bytes=len(data),sha256=sha(data),
                               image_base=info["image_base"],rva_minus_raw_offset=info["rva_minus_raw_offset"])
        return [dict(rva=hex(pc),file_offset=hex(pc-info["rva_minus_raw_offset"]),
                     first_bytes=data[pc-info["rva_minus_raw_offset"]:pc-info["rva_minus_raw_offset"]+8].hex()) for pc in pcs]
    te_windows=dict(producer=te("producer",[0x66d,0x118a,0x4552]),consumer=te("consumer",[0x1f7b,0x2100,0x434a]),
                    allocator=te("allocator",[0x32bf]))
    providers=[]
    for k in ("a","b"):
        p=FW/f"uefi-granite-topology-provider-{k}.bin"
        obj=Source("dxe_"+k,p.read_bytes())
        assets["dxe_"+k]=disk_record(p)
        archived=r4["providers"][k]
        assert archived["sha256"]==sha(obj.data)
        verified=[]
        for row in archived["instruction_anchors"]:
            pc=int(row["rva"],16);raw=bytes.fromhex(row["bytes"])
            assert obj.read(pc,len(raw))==raw
            verified.append(pc)
        providers.append(dict(role=k,selector_rva=archived["record_selector_rva"],checked_anchor_count=len(verified),
            checked_anchor_rvas=[hex(v) for v in sorted(set(verified))]))
    core_guid=r3["core_status_guid"]
    descriptor_guid="30b174f3-7712-4cca-bd13-d0b8a8801997"
    def find_records(filename):
        data=(ROOT/"analysis/fixtures"/filename).read_bytes()
        off=0;items=[]
        while off+8<=len(data):
            kind,n,_=struct.unpack_from("<HHI",data,off)
            assert n>=8 and off+n<=len(data)
            if kind==4 and n>=24:
                g=str(uuid.UUID(bytes_le=data[off+8:off+24]))
                if g in (core_guid,descriptor_guid):
                    items.append(dict(offset=hex(off),guid=g,bytes=n))
            if kind==0xffff: break
            off+=n
        return dict(file=filename,sha256=sha(data),complete_matching_guid_records=items)
    lists=[find_records(n) for n in ("granite-hob-pm-target1.hoblist","granite-apob-pair-r4.hoblist")]
    return dict(te_windows=te_windows,provider_windows=providers,independent_hob_list_checks=lists,
        core_status=dict(guid=core_guid,length=528,payload=500,padding=4,
          observed="Two target entries, eight local bits. Fuse-disabled, enabled and runtime-not-enabled are distinct. The first matching core-status HOB is selected."),
        apob=dict(guid=descriptor_guid,producer="0x118a",directory_lookup="0x4552",
          observed="Other GUID. Fixed DXE consumers select the first matching descriptor, take the one-byte support flag and 64-bit pointer, and search the supplied APOB for a matching record. A recorded pointer is a descriptive value in the offline application. Container bytes are a separate input."),
        limits="Same-boot pairing, installed provider, physical core and OS identity remain unverified. A coincidentally equal pair of records supplies no provenance.")


def board_inputs():
    return [
        dict(feature="Common/raw PM, per-core and per-target rows",gui="AMD tuning > PM telemetry > Open PM snapshot…",cli="amd-pm-decode",source="gui/core/amd_pm.cpp",scope="Offline exact-version capture. 301 common words, 18 core rows, 12 target rows."),
        dict(feature="Target/core status and compact PM projection",gui="AMD tuning > SMU / curves > Compare HOB and PM table…",cli="amd-core-status-decode",source="gui/core/amd_granite_core_status.cpp",scope="Offline row/slot lookup from separately supplied records."),
        dict(feature="APOB descriptor and independent container",gui="AMD tuning > SMU / curves > Compare APOB descriptor HOB…",cli="amd-topology-decode",source="gui/platformpanels.cpp",scope="First matching descriptor and independent supplied APOB bytes."),
        dict(feature="Curve Shaper",gui="AMD tuning > SMU / curves > Open Shaper file…",cli="amd-curve-shaper-preview",source="docs/amd-granite-controls.md",scope="Host payload, saved area or SMU local image; optional MP5 receiver and host comparison."),
        dict(feature="Topology/mapping",gui="AMD tuning > PM telemetry",cli="amd-granite-map",source="gui/core/amd_granite_mapping.cpp",scope="Explicit PM version, presence, enabled-core and SMT inputs. Active-command and storage ranks are distinct."),
        dict(feature="Capabilities, Fmax, Scalar, OC, PBO limits, all-core CO and saved Shaper policy",gui="AMD tuning > SMU / curves",cli="amd-pbo-capabilities, amd-pbo-fmax-*, amd-pbo-scalar-*, amd-oc-mode-set, amd-pbo-limit-set, amd-curve-all-set, amd-curve-shaper-*",source="docs/amd-granite-controls.md",scope="Existing exact-version policy surfaces. Capability flags, stored settings, acknowledgement and physical readback are different evidence levels. Inventory only.")
    ]


def build():
    elf,pe=inputs()
    assets,bodies,code=firmware()
    assets.update(elf=dict(file="dist/octool-linux.zip!octool-linux/octool",bytes=len(elf.data),sha256=sha(elf.data)),
                  windows=dict(file="../octool-windows/Tool.exe",bytes=len(pe.data),sha256=sha(pe.data)))
    app=app_inventory(elf,pe)
    anchors=firmware_anchors(bodies,code)
    layout=layout_replay(bodies,code)
    hobs=hob_apob(assets)
    selection=readjson(SCRATCH/"selection.json")
    shaper=dict(stored_bytes=15,frequency_tiers=5,temperature_points=3,smu_baseline_base="0x13984",
        smu_saved_base="0x13993",host_configuration_offsets=["0x4c0","0x4cf"],mp5_receiver_matrix_base="0x19bd4",
        mp5_receiver_bytes=60,profile_parameter_initial_word=hex(u32(bodies["mp5"],0x7cac)),
        known="0x84 reads five tagged words; accepted 0xa6 updates one tier, normalizes all saved offsets and forwards five data packets and a rebuild event. MP5 receiver values and its common/local model rebuilds are distinct. R6 connects the saved parameter directory to 0x7cac.",
        unknown="Cold-start calibration source and physical units of 0x7cac, file provenance, actual receiver commit and device effects remain unverified.")
    coverage=dict(executable_images=2,firmware_capsules=1,extracted_xtensa_bodies=2,
        checked_xtensa_instruction_anchors=sum(map(len,anchors.values())),
        checked_original_application_label_xrefs=sum(len(rows) for rows in [
            app["original_x870_vrm_panel"]["linux"]["references"],app["original_x870_vrm_panel"]["windows"]["references"],
            app["original_pm_labels"]["linux"],app["original_pm_labels"]["windows"]]),
        checked_pei_te_entry_prefixes=sum(map(len,hobs["te_windows"].values())),
        checked_dxe_original_instruction_anchors=sum(p["checked_anchor_count"] for p in hobs["provider_windows"]),
        fixed_original_metadata_replays=len(layout["metadata_replays"]),fixed_original_integer_scatter_replays=len(layout["scatter_replays"]),
        raw_array_word_observations_across_replays=sum(c["distinct_word_writes"] for c in layout["scatter_replays"]),
        existing_complete_hoblist_fixtures_inspected=len(hobs["independent_hob_list_checks"]),
        live_hardware_cases=0,original_application_process_launches=0)
    return dict(schema=SCHEMA,agent="06_inv_x870e",wave=1,platform="x870e",board="ASUS ProArt X870E-CREATOR WIFI",
        bios="2503",smu_mp5="98.84.0",compared_baseline=BASE,hardware_accessed=False,
        same_boot_verified=False,mp5_commit_verified=False,physical_core_binding_verified=False,
        source_identities=assets,coordinate_convention="ELF and PE use module RVAs. PEI TE includes its stripped file adjustment. SMU and MP5 offsets refer to the original decompressed body.",
        original_application=app,firmware_instruction_anchors=anchors,dispatch=dispatch(bodies),
        pm_common=common_inventory(bodies["smu"]),pm_arrays=layout,hob_and_apob=hobs,curve_shaper=shaper,
        product_entry_points=board_inputs(),track_selection=selection,
        count_scope="The 233 RSMU and 151 MP5 queue-1 entries are fixed table-slot denominators. Non-null pointers are linked table entries. Six public feature families describe available application entry points; none of these counts represents completed handlers or overall feature coverage. Two metadata replays and three MP5 integer scatter replays are counted once. Their 468 word observations include multiple layouts. Static anchors and file inspections are counted separately.",
        compared_reports=["docs/validation/r3-x870e-hob-pm.json","docs/validation/r4-x870e-b-rea.json",
            "docs/validation/r5-x870e-a-rea.json","docs/validation/r5-x870e-b-rea.json",
            "docs/validation/r6-x870e-a-rea.json","docs/validation/r6-x870e-b-rea.json","docs/validation/r6-platform-summary.md"],
        unfinished=[
            dict(subject="Public common field names",risk="read-only file interpretation",evidence_needed="Trace the selected non-null source and actual export. A static pointer alone supplies neither a unit nor a device label. Distinguish skipped copy slots and formatter/service stores."),
            dict(subject="Eight row units",risk="read-only file interpretation",evidence_needed="Core 0/4/12 and target 0/1/2/6/8 lack independent coefficient, timer/event or input-unit anchors. Preserve raw bits and known dataflow."),
            dict(subject="Target and core identity",risk="read-only cross-file inference",evidence_needed="Bind actual same-boot core status, APOB, active SMU command order and PM target/slots to independent OS/APIC observations."),
            dict(subject="Reply packer/table and Shaper calibration",risk="read-only firmware/data analysis",evidence_needed="R6 left 0x37ff4 payload origin, 0xd24c index provenance, cold-start source of 0x7cac, and independent live commit unresolved."),
            dict(subject="PBO/CO and voltage controls",risk="state-changing or hardware-dependent",evidence_needed="The exact reference supports stored Fmax/Scalar and saved Shaper readbacks; acknowledgements alone do not establish effective PPT/TDC/EDC/temperature limits or all-core margin. Independent second-rail readback, manual-OC frequency protocol, physical X870 rail assignment and system acceptance remain unresolved.")
        ],counts=coverage)


if __name__ == "__main__":
    p=argparse.ArgumentParser(__doc__)
    mode=p.add_mutually_exclusive_group(required=True)
    mode.add_argument("--write",type=Path)
    mode.add_argument("--check",type=Path)
    args=p.parse_args()
    result=build()
    data=(json.dumps(result,indent=2,ensure_ascii=False)+"\n").encode("utf-8")
    if args.check:
        assert args.check.read_bytes() == data, "inventory changed"
    else:
        args.write.write_bytes(data)
    print(json.dumps(dict(report_sha256=sha(data),counts=result["counts"]),sort_keys=True))

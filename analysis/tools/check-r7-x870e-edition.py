#!/usr/bin/env python3
"""Compare X870E UI routes and file-only C++ decoders with ordinary fixed 2503 observations."""
import argparse
from collections import Counter
from copy import deepcopy
from dataclasses import dataclass
import hashlib
from itertools import permutations
import json
import os
from pathlib import Path
import runpy
import shutil
import struct
import subprocess
import sys
import tempfile
from unittest.mock import patch
from zipfile import ZipFile


TOOLS = Path(__file__).resolve().parent
ROOT = TOOLS.parents[1]
FIXTURES = ROOT / "analysis/fixtures"
FIRMWARE = "ProArt X870E-CREATOR WIFI 2503 / 98.84.0"
FLAGS = {"same_boot_verified": False, "mp5_commit_verified": False}
PANEL_FLAGS = {key: "false" for key in FLAGS}
STRICT_UNITS = ["r7_global_route", "r7_global_host", *["r7_x870e_" + track for track in "abcd"]]
sys.dont_write_bytecode = True


def canonical(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":"), allow_nan=False).encode()


def sha(raw):
    return hashlib.sha256(raw).hexdigest()


def require(condition, message):
    if not condition:
        raise ValueError(message)


def word(value):
    if isinstance(value, str):
        value = int(value, 0)
    return f"0x{value:08x}"


def float_bits(value):
    return struct.unpack("<I", struct.pack("<f", value))[0]


def fixture(name):
    return json.loads((FIXTURES / name).read_bytes())


def vrm_labels(route, native):
    addresses = {"elf": (0x8e9eb2, 0x8ea009, 0x8e9ed0, 0x8e9ee7, 0x8e9efb, 0x8e9f0f),
                 "pe": (0xbe4c61, 0xbe4c97, 0xbe4f7b, 0xbe4f8d, 0xbe4f9f, 0xbe4fb1)}
    references = []
    for at, text in zip(addresses[native.edition], ("X670", "X870", "VCore", "SOC", "VDDIO", "VMisc"), strict=True):
        instruction = native.code(at, at + 16)[0]
        target = route["target"](instruction)
        require(instruction.mnemonic == "lea" and native.string(target) == text, ("VRM literal", hex(at)))
        references.append(dict(lea=hex(at), literal_rva=hex(target), value=text))
    return references


@dataclass
class Case:
    group: str
    name: str
    capture: dict
    expected: dict


def original_ui(args, route, cases):
    profile = next(p for p in route["fixture_data"]() if p["id"] == "x870e")
    menus = route["MENU"]
    elf_fixture = menus["load_fixture"]()
    with ZipFile(args.linux_zip) as archive:
        elf = archive.read("octool-linux/octool")
    images = {"elf": elf, "pe": args.windows.read_bytes()}
    source_ids = route["SOURCES"]["ORIGINALS"]
    witnesses = {}
    names = ("actionAM5_MB_2", "actionAMD_Monitor", "actionVRM")
    for edition, raw in images.items():
        native = route["Image"](edition, raw)
        require(sha(raw) == source_ids["elf" if edition == "elf" else "windows"], edition)
        if edition == "elf":
            for f in elf_fixture["functions"]:
                require(native.read(f["address"], f["size"]) == bytes.fromhex(f["code_hex"]), f["symbol"])
            for literal in elf_fixture["literals"]:
                require(native.string(literal["address"]) == literal["text"], literal["text"])
        attached, attach_steps = route["menus"](native)
        identity = {key: route["identity_field"](native, profile["manufacturer"].encode(),
                    profile["product"].encode(), key) for key in ("product", "manufacturer")}
        admitted = route["gate"](native, elf_fixture, identity["product"], identity["manufacturer"], profile["vrm"])
        visible = route["visibility"](native, attached, dict(profile, accepted=admitted["accepted"]))
        reached = {name for name, record in visible["actions"].items() if record["reachable"]}
        require(reached == set(names), (edition, reached))
        meta_steps = route["activation_cases"](native, {name: attached[name] for name in names})
        if edition == "elf":
            machine = menus["MenuMachine"](elf_fixture, dict(profile, board=identity["product"]))
            require(machine.run(menus["AMD"])["outcome"] == "returned", "ordinary AM5 MB slot")
            panels = [p["panel"] for p in machine.panels]
        else:
            result = route["pe_amd_menu"](native, profile)
            require(result["outcome"] == "returned", "ordinary AM5 MB slot")
            panels = [p["panel"] for p in result["windows"]]
        monitor = route["monitor_window"](native, profile, 16)
        vrm = route["ordinary_vrm"](native, profile)
        labels = vrm_labels(route, native)
        require(vrm == "four X670/X870 labels" and len(labels) == 6, "ordinary X870 branch")
        require(panels == ["am5_mb3"] and monitor == "amd_am3", "ordinary X870 windows")
        base = fixture("r7-global-route-x870e-" + ("vrm" if edition == "elf" else "monitor") + ".json")["inputs"]
        base["probes"].update(nvl=False, topology_span_bytes=16)
        observed = {}
        for name in names:
            method = attached[name]
            fields = dict(menu_action=name, menu_caption=method["caption"], menu_owner=method["menu"],
                          method_index=str(method["index"]), slot_rva=method["slot"], normal_menu="reachable",
                          dmi_product=identity["product"], dmi_manufacturer=identity["manufacturer"],
                          admission="accepted")
            if name == "actionAM5_MB_2":
                fields.update(window_count=str(len(panels)), window_1=panels[0], slot_boundary="windows shown")
            elif name == "actionAMD_Monitor":
                fields.update(window_count="1", window_1=monitor, slot_boundary="constructor boundary")
            else:
                fields.update(window_count="0", rail_labels=", ".join(r["value"] for r in labels[2:]),
                              slot_boundary="branch boundary", slot_detail=vrm)
            inputs = dict(base, selected_action=name)
            cases.append(Case("ui_" + edition, name, dict(kind="menu", action="menu-route", inputs=inputs), fields))
            observed[name] = dict(path=[method["menu_caption"], method["caption"]], slot_rva=method["slot"],
                menu_attachment_rva=method["addAction"], metacall_steps=meta_steps[name],
                selection=panels if name == "actionAM5_MB_2" else monitor if name == "actionAMD_Monitor" else vrm)
        witnesses[edition] = dict(sha256=sha(raw), routes=observed, vrm_literal_references=labels,
            input_identity=identity, menu_attachment_steps=attach_steps,
            original_operations=dict(type2_field_reads=len(identity), manufacturer_predicates=1, visibility_filters=1,
                                     menu_attachments=1, metacall_dispatches=len(meta_steps), ordinary_slots=len(observed)))
    return witnesses


def board(action, inputs):
    return dict(kind="board", action=action, inputs=inputs)


def original_a(images, track, cases, counts):
    samples = {}
    seen = {"smu": set(), "mp5": set()}
    trace = []
    packet = track["boot_packet"](images["smu"], 0, trace)
    counts["A_normal_smu_startup_packets"] += 1
    seen["smu"].update(trace)
    for varied in (False, True):
        # Retain the actual replay RAM after the fixed unpacker and its two coefficient copies.
        observed = []
        def new_machine(image):
            observed.append(track["new"](image))
            return observed[-1]
        trace = []
        unpack = track["cold_unpack"]
        with patch.dict(unpack.__globals__, new=new_machine):
            result = unpack(images["mp5"], packet, varied, trace)
        counts["A_normal_mp5_cold_unpacks"] += 1
        seen["mp5"].update(trace)
        machine, = observed
        name = result["captured_source_pattern"]
        src = [v * 0x01020304 if varied else 0 for v in range(1, result["captured_word_reads"] + 1)]
        native_words = [machine.get(0x7858 + index * 4) for index in range(result["unpacked_words"])]
        for index, value in enumerate(native_words):
            inputs = dict(firmware=FIRMWARE, packet_mode=packet[0x65], source_words=src, record_index=index)
            expect = dict(packet_mode=str(packet[0x65]), source_word_count=str(len(src)),
                record_word_count=str(len(native_words)), record_index=str(index), record_word=word(value),
                record_tail_index=str(result["count_or_last"]), image_parameter_bits=word(result["image_parameter_bits"]),
                unpacker_wrote_parameter=str(result["key_touched"]).lower(),
                coefficient_copy_1=word(result["two_derived_copy_bits"][0]),
                coefficient_copy_2=word(result["two_derived_copy_bits"][1]), **PANEL_FLAGS)
            cases.append(Case("A_cold", f"{name}-{index}", board("mp5-cold-calibration", inputs), expect))
        samples[name] = dict(record_words_sha256=sha(struct.pack("<167I", *native_words)),
            source_words=len(src), record_words=len(native_words), final_index=result["count_or_last"],
            image_parameter=word(result["image_parameter_bits"]), coefficient_copies=result["two_derived_copy_bits"])
    template = fixture("r7-x870e-a-pm-positive.json")
    for selector in range(5):
        for path in ("positive", "zero"):
            for active in (1, 2):
                trace, result = track["run_cycle"](images["smu"], selector, path, active)
                seen["smu"].update(trace)
                counts["A_completed_smu_reply_sequences"] += 1
                readings = result["ordered_captured_reads"]
                require([r[0] for r in readings] == ["status", "status", "first", "second"], "complete reply only")
                inputs = deepcopy(template["inputs"])
                events = inputs["events"]
                events[0]["id_word"] = word(result["query"])
                events[3].update(active_count=active, status=word(readings[0][1]))
                events[4].update(status=word(readings[1][1]), first_word=word(readings[2][1]), second_word=word(readings[3][1]))
                require(len(set(result["mirror_bits"])) == 1, "three checked mirrors")
                ticks = result["state_countdown_pending"]
                fallback = [str(int(at, 16) - 0xd24c) for at in result["fallback_read_addresses"]]
                expect = dict(selector_row=str(result["selector_at_reply"]), enable_replies=",".join(map(str, result["activation_replies"])),
                    scheduler_ticks=",".join("/".join(map(str, t)) for t in ticks), scheduler_state=str(ticks[-1][0]),
                    countdown=str(ticks[-1][1]), pending=str(bool(ticks[-1][2])).lower(),
                    ordered_reads="submit-status,reply-status,first-word,second-word",
                    outgoing_word=word(result["outgoing_word"]), pm_fallback_rows=",".join(fallback),
                    reply_first_word=events[4]["first_word"], reply_second_word=events[4]["second_word"],
                    reply_divided_bits=word(result["local_divided_value_bits"]), reply_middle_bits=word(result["local_middle_byte_scaled_bits"]),
                    pm_294_bits=word(result["pm294_bits"]), mirror_bits=word(result["mirror_bits"][0]),
                    incomplete_replies=str(result["incomplete_reply_counter"]), **PANEL_FLAGS)
                cases.append(Case("A_completed_reply", f"row{selector}-{path}-targets{active}", board(template["action"], inputs), expect))
                if selector == 2 and active == 2:
                    samples["completed_" + path] = {key: expect[key] for key in ("outgoing_word", "pm_294_bits", "mirror_bits",
                                                                                 "reply_divided_bits", "ordered_reads")}
    return dict(witnesses=samples, unique_executed_pcs={key: len(values) for key, values in seen.items()})


def publication(images, track, mask, profile, sequence, seen):
    vm, version, length = track["setup"](images, mask, profile, seen)
    _, frames, late_update = sequence
    direct = {}
    companion = dict(zip(track["COMPANIONS"], track["PRIOR"], strict=True))
    for ordinal, frame in enumerate(frames, 1):
        track["apply_frame"](vm, profile, frame, direct, companion, seen)
        track["sample"](vm, frame, ordinal)
    if late_update is not None:
        track["apply_frame"](vm, profile, late_update, direct, companion, seen)
    public = track["publish"](vm, len(frames), seen)
    seen.update(vm.trace)
    prefix = bytes(vm.get(track["PUBLIC"] + i, 1) for i in range(0x4b4))
    return version, length, prefix, public


def counter_capture(mask, packet, observations):
    target, width, ordinal = packet[0], packet[0x11], packet[0x18]
    timer = counter = 64
    accepted = [[64, 64] for _ in range(8)]
    initial = dict(timer=64, pending_ticks=0, elapsed_carry=False, word10=64, word12=64, row4_bits=0, row12_bits=0)
    source = dict(presence_mask=mask, target=target, initial_cores=[initial] * 8,
                  initial_target=dict(timer=64, counter=64, row6_bits=0), samples=[])
    expected = dict(target=target, width=width, compact_ordinal=ordinal, sample_count=len(observations),
                    samples=[], physical_unit_verified=False, physical_core_binding_verified=False, **FLAGS)
    for observation in observations:
        ticks = observation["ticks"]
        timer += ticks
        counter += observation["target_delta"]
        records, cores = [], []
        for local, (d4, d12) in enumerate(observation["core_deltas"]):
            accepted[local][0] += d4
            accepted[local][1] += d12
            response = [0] * 30
            response[0] = 1
            response[10], response[12] = accepted[local]
            records.append(dict(timer=timer, completion_status=0, response=response))
            actual4, actual12 = observation["values"][2 * local:2 * local + 2]
            cores.append(dict(local_slot=local, action="updated", timer=timer, interval_ticks=ticks,
                rate_ticks=observation["core_rate_ticks"][local], pending_ticks=0, status_gated=False, empty_response=False,
                accepted_word10=response[10], accepted_word12=response[12], row4_bits=float_bits(actual4), row12_bits=float_bits(actual12)))
        source["samples"].append(dict(cores=records, target=dict(timer=timer, counter=counter)))
        expected["samples"].append(dict(cores=cores, target=dict(action="updated", timer=timer, interval_ticks=ticks,
            accepted_counter=counter, row6_bits=float_bits(observation["values"][-1]))))
    return source, expected


def counter_layouts(images, track, mask, counts, traces):
    packets = track["T"]["startup_packets"](*images["smu"], mask, mask,
        [0xff if mask & (1 << target) else 0 for target in range(2)], track["H"]["Slice"])
    counts["C_smu_packet_builder_runs"] += 1
    counts["C_smu_target_packets"] += len(packets)
    descriptors = track["descriptor_table"](images["mp5"][0])
    for durations in ((16, 16), (8, 32)):
        tail, participants = {}, []
        for ordinal, packet in enumerate(packets):
            output, observed, steps = track["sequence"](*images["mp5"], descriptors, packet, durations)
            traces.update(steps)
            counts["C_completed_mp5_two_sample_sequences"] += 1
            source, expected = counter_capture(mask, packet, observed)
            require(not set(output).intersection(tail), "overlapping MP5 compact exports")
            tail.update(output)
            def exported(row, slot):
                offset = track["address"](row, slot, len(packets), ordinal)
                bits = output[offset]
                return dict(byte_offset=offset, simulated_word=bits, captured_word=bits, matches_table=True)
            for row in (4, 12):
                expected[f"core_row{row}"] = [exported(row, slot) for slot in range(8)]
            expected["target_row6"] = exported(6, None)
            participants.append((source, expected))
        require(sorted(tail) == list(range(0x4b4, 0x4b4 + 624 * len(packets), 4)), "complete compact layout")
        yield durations, b"".join(struct.pack("<I", tail[o]) for o in sorted(tail)), participants


def policies(mapping, published):
    rows = []
    for index, info in mapping.items():
        bits = published[int(index)]
        value, = struct.unpack("<f", struct.pack("<I", bits))
        kind = {"direct binary32": "direct", "binary32 mean": "sample_mean",
                "binary32 maximum from zeroed accumulator": "sample_maximum"}[info["storage"]]
        rows.append(dict(offset=info["byte_offset"], raw=bits, value=value, name=info["name"], unit=info["unit"],
                         source=int(info["source"], 16), kind=kind, **FLAGS))
    return rows


def original_pm(images, b, c, cases, counts):
    mapping = b["fields"](images["smu"][0])
    plans = [(b["PROFILES"][0], next(s for s in b["SEQUENCES"] if s[0] == "rise")),
             (b["PROFILES"][1], next(s for s in b["SEQUENCES"] if s[0] == "late_rise"))]
    smu_pcs, mp5_steps = set(), Counter()
    seen, published = [], []
    for mask in (1, 2, 3):
        counters = list(counter_layouts(images, c, mask, counts, mp5_steps))
        for profile, sequence in plans:
            version, length, prefix, fields = publication(images["smu"], b, mask, profile, sequence, smu_pcs)
            counts["B_completed_smu_publications"] += 1
            if mask == 1 and profile[0] == "capped_half":
                tracked = (FIXTURES / "r7-x870e-b-policy-late-rise.bin").read_bytes()
                require(tracked == prefix + bytes(length - len(prefix)), "tracked mean/direct fixture")
            published.append(dict(presence_mask=mask, profile=profile[0], sequence=sequence[0], bytes=length,
                common_sha256=sha(prefix), ppt_direct=word(fields[2]), ppt_companion=word(fields[3]),
                svi_mean=word(fields[50]), svi_max=word(fields[64])))
            for periods, tail, participants in counters:
                raw = prefix + tail
                require(len(raw) == length, "exact standard PM size")
                raw_words = list(struct.unpack(f"<{length // 4}I", raw))
                selected = []
                for source, rates in participants:
                    case = f"mask{mask}-{profile[0]}-{sequence[0]}-{periods[0]}+{periods[1]}-target{source['target']}"
                    capture = dict(kind="pm", version=version, hex=raw.hex(), rates=source)
                    expected = dict(rejected=False, captured=length, expected=length, words=raw_words,
                                    policy=policies(mapping, fields), rates=rates)
                    cases.append(Case("BC_stitched_pm", case, capture, expected))
                    selected.append(dict(target=source["target"], ordinal=rates["compact_ordinal"],
                        slot0_row4=word(rates["core_row4"][0]["captured_word"]),
                        slot0_row12=word(rates["core_row12"][0]["captured_word"]),
                        target_row6=word(rates["target_row6"]["captured_word"])))
                seen.append(dict(presence_mask=mask, smu_sequence=sequence[0], durations=list(periods),
                    pm_bytes=length, version=word(version), table_sha256=sha(raw), target_rows=selected))
    return dict(publications=published, stitched_tables=seen, smu_unique_executed_pcs=len(smu_pcs),
                mp5_executed_instructions=sum(mp5_steps.values()), mp5_unique_executed_pcs=len(mp5_steps),
                mp5_exported_core_words=mp5_steps[0x2f5ea], mp5_exported_target_words=mp5_steps[0x2f62f],
                mp5_exported_misc_words=mp5_steps[0x2f650])


def original_hobs(args, track, cases, counts):
    capsule = track["load_modules"](args.input_dir)
    images = {}
    for name, module in capsule["modules"].items():
        reader = track["PEI"]["TeImage"] if module["family"] == "pei" else track["DXE"]["image"]
        images[name] = reader(args.input_dir / module["file"], module["sha256"])
    trace = {name: Counter() for name in ("pei_consumer", "pei_core_service", "sidt_fixture", "dxe_a", "dxe_b")}
    records, _ = track["fixtures"](FIXTURES)
    found, orders = Counter(), []
    tracked = {(FIXTURES / f"r7-x870e-d-mixed-{order}-first.hoblist").read_bytes(): order for order in ("dual", "target1")}
    matched = set()
    for order in permutations(("C0", "C1", "A0", "A1")):
        data, index = track["list_fixture"](list(order), records)
        core_visits, core_offset, core = track["pei_lookup"](images["core-status-consumer"],
                                                             images["core-status-allocator"], data, trace)
        counts["D_pei_lookups"] += 1
        a = track["dxe_lookup"](images["topology-provider-a"], "a", data, trace)
        b = track["dxe_lookup"](images["topology-provider-b"], "b", data, trace)
        counts["D_dxe_a_lookups"] += 1
        counts["D_dxe_b_lookups"] += 1
        require(a == b and core is not None, "ordinary matching HOBs")
        apob_visits, apob_offset, descriptor = a
        require(descriptor["supported"] == 1, "normal supported descriptor")
        expected = dict(captured_bytes=len(data), end_offset=len(data) - 8,
            core_status=dict(found=True, record_offset=core_offset, guid_comparisons=core_visits,
                presence_mask=core["present_mask"], target_local_states=core["target_local_states"]),
            apob_descriptor=dict(found=True, record_offset=apob_offset, guid_comparisons=apob_visits,
                support_byte=descriptor["supported"], declared_bytes=descriptor["file_declared_bytes"],
                recorded_address=descriptor["file_recorded_address"], loaded_address=descriptor["native_loaded_address"]),
            physical_core_binding_verified=False, installed_dxe_provider_verified=False, pointer_dereferenced=False,
            hardware_accessed=False, **FLAGS)
        name = "-".join(order)
        cases.append(Case("D_complete_hob", name, dict(kind="hob", hex=data.hex()),
            dict(rejected=False, published_core=True, published_descriptor=True, lookup=expected)))
        pair = index[core_offset] + "/" + index[apob_offset]
        found[pair] += 1
        if data in tracked:
            matched.add(tracked[data])
        orders.append(dict(order=name, first=pair, core_record=core_offset, descriptor_record=apob_offset,
                           core_comparisons=len(core_visits), descriptor_comparisons=len(apob_visits)))
    require(sorted(found.values()) == [6, 6, 6, 6] and matched == set(tracked.values()), "independent first matches")
    return dict(module_sha256={n: v["sha256"] for n, v in capsule["modules"].items()},
        independent_first_pairs=dict(sorted(found.items())), matched_tracked_files=sorted(matched), orders=orders,
        instructions_by_role={k: sum(v.values()) for k, v in trace.items() if k != "sidt_fixture"},
        fixture_sidt_substitutions=sum(trace["sidt_fixture"].values()))


def model_only(cases):
    completed = next(c for c in cases if c.group == "A_completed_reply" and c.name == "row2-positive-targets2")
    for retries in (1, 3, 10):
        capture = deepcopy(completed.capture)
        input_events = capture["inputs"]["events"]
        input_events.extend(deepcopy(input_events[2:4]))
        input_events.extend([dict(op="reply", status=word(0)) for _ in range(retries)])
        expect = {k: completed.expected[k] for k in ("pm_294_bits", "mirror_bits", "reply_first_word", "reply_second_word")}
        expect.update(pending="true", scheduler_state="3", incomplete_replies=str(retries), reply_outcome="reply pending", **PANEL_FLAGS)
        cases.append(Case("model_A_wait", f"completed-then-{retries}-outstanding-polls", capture, expect))
    denied_submit = deepcopy(completed.capture)
    events = denied_submit["inputs"]["events"]
    following = deepcopy(events[2:4])
    following[-1]["status"] = word(2)
    events.extend(following)
    cases.append(Case("model_A_wait", "completed-then-denied-submission", denied_submit,
        dict(pm_294_bits=completed.expected["pm_294_bits"], mirror_bits=completed.expected["mirror_bits"],
             pending="false", incomplete_requests="1", reply_outcome="submission rejected", **PANEL_FLAGS)))
    cold = fixture("r7-x870e-a-cold.json")
    for n in (0, 1, 7, 126):
        inputs = dict(cold["inputs"], source_words=cold["inputs"]["source_words"][:n])
        cases.append(Case("model_A_reject", f"{n}-source-words", board(cold["action"], inputs), {"rejected": True}))
    for key in FLAGS:
        capture = deepcopy(completed.capture)
        capture["inputs"][key] = True
        cases.append(Case("model_A_reject", "input-claims-" + key, capture, {"rejected": True}))
    for key, value in (("pci_vendor", 0x8086), ("dmi_product", "unrelated system")):
        capture = dict(completed.capture, **{key: value})
        cases.append(Case("model_A_reject", "different-" + key, capture, {"rejected": True}))
    capture = deepcopy(completed.capture)
    del capture["inputs"]["events"][-1]["second_word"]
    cases.append(Case("model_A_reject", "short-success-reply", capture, {"rejected": True}))

    pair = next(c for c in cases if c.group == "BC_stitched_pm")
    dual = next(c for c in cases if c.group == "BC_stitched_pm" and c.capture["rates"]["presence_mask"] == 3)
    for normal in (pair, dual):
        pm = normal.capture
        size = len(pm["hex"]) // 2
        for stop in (0, 3, 1203, 1204, size - 1):
            short = dict(kind="pm", version=pm["version"], hex=pm["hex"][:2 * stop])
            cases.append(Case("model_B_short", f"{size}-byte-layout-prefix-{stop}", short,
                dict(rejected=True, captured=stop, expected=size, policy=[], words=[])))
    reader_calls = ["pm_table_version", "pm_table_size", "pm_table", "pm_table_version", "pm_table_size"]
    for index, leaf in enumerate(reader_calls):
        capture = dict(kind="reader_timeout", version=dual.capture["version"], hex=dual.capture["hex"], fail_at=index)
        cases.append(Case("model_pm_reader_timeout", f"read-{index + 1}-{leaf}", capture,
            dict(timed_out=True, reads=reader_calls[:index + 1], table_attempted=index >= 2, published_fields=0, published_bytes=0)))
    for n in (0, 10, 29):
        capture = deepcopy(pair.capture)
        sample = capture["rates"]["samples"][-1]["cores"][-1]
        sample["response"] = sample["response"][:n]
        cases.append(Case("model_C_reject", f"{n}-words-in-final-response", capture, {"rejected": True}))
    capture = deepcopy(pair.capture)
    capture["rates"]["target"] = 1 - capture["rates"]["target"]
    cases.append(Case("model_C_reject", "absent-target", capture, {"rejected": True}))
    capture = deepcopy(dual.capture)
    capture["rates"]["samples"] = []
    cases.append(Case("model_C_reject", "no-samples", capture, {"rejected": True}))
    # One separately captured PM word disagrees. Every simulated producer value and the other 16 comparisons survive.
    capture = deepcopy(dual.capture)
    expected_rates = deepcopy(dual.expected["rates"])
    changed = expected_rates["core_row12"][7]
    modified = changed["captured_word"] ^ 1
    body = bytearray.fromhex(capture["hex"])
    struct.pack_into("<I", body, changed["byte_offset"], modified)
    changed.update(captured_word=modified, matches_table=False)
    capture["hex"] = body.hex()
    cases.append(Case("model_C_mismatch", "last-local-row12-differs", capture, {"rates": expected_rates}))

    hob = next(c for c in cases if c.group == "D_complete_hob")
    full = bytes.fromhex(hob.capture["hex"])
    lookup = hob.expected["lookup"]
    positions = (0, 7, 55, lookup["core_status"]["record_offset"] + 527,
                 lookup["apob_descriptor"]["record_offset"] + 39, len(full) - 8, len(full) - 1)
    for stop in positions:
        cases.append(Case("model_D_short", f"prefix-{stop}", dict(kind="hob", hex=full[:stop].hex()),
            dict(rejected=True, captured=stop, published_core=False, published_descriptor=False, lookup=None)))
    disabled = bytearray(full)
    disabled[lookup["apob_descriptor"]["record_offset"] + 24] = 0
    expected = deepcopy(hob.expected)
    expected["lookup"]["apob_descriptor"].update(support_byte=0, loaded_address=None)
    cases.append(Case("model_D_disabled", "first-descriptor-disabled-later-descriptor-supported",
                      dict(kind="hob", hex=disabled.hex()), expected))


def build(command, directory):
    result = subprocess.run(command, cwd=directory, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if result.returncode:
        sys.stderr.buffer.write(result.stdout)
        raise subprocess.CalledProcessError(result.returncode, command)


def compile_probe(args, directory):
    core = ROOT / "gui/core"
    compiler = shutil.which(args.cxx)
    require(compiler is not None, ("C++ compiler", args.cxx))
    library = args.core_library
    if library is None:
        build_dir = directory / "core"
        configure = [args.cmake, "-S", core, "-B", build_dir, "-G", "Ninja", "-DBUILD_TESTING=OFF",
                     "-DCMAKE_BUILD_TYPE=Release", "-DCMAKE_CXX_FLAGS_RELEASE:STRING=-O0",
                     "-DCMAKE_CXX_COMPILER:FILEPATH=" + Path(compiler).as_posix()]
        if args.ninja:
            configure.append("-DCMAKE_MAKE_PROGRAM:FILEPATH=" + args.ninja.resolve().as_posix())
        build(configure, directory)
        build([args.cmake, "--build", build_dir, "--target", "octool_core", "--parallel", "4"], directory)
        library = build_dir / "liboctool_core.a"
    common = [compiler, "-std=c++11", "-Wall", "-Wextra", "-Werror", "-Wconversion", "-Wsign-conversion",
              "-I" + str(core), "-I" + str(ROOT / "cli")]
    build([*common, "-fsyntax-only", *[core / (n + ".cpp") for n in STRICT_UNITS]], directory)
    program = directory / ("x870e-edition.exe" if os.name == "nt" else "x870e-edition")
    build([*common, TOOLS / "r7-x870e-edition-probe.cpp", ROOT / "cli/json.cpp",
           library.resolve(), "-pthread", "-o", program], directory)
    return program


def compare(expected, actual, path):
    if isinstance(expected, dict):
        require(isinstance(actual, dict), (path, "expected object", actual))
        require(expected.keys() <= actual.keys(), (path, "missing members", expected.keys() - actual.keys(), actual))
        return sum(compare(value, actual[key], path + "." + key) for key, value in expected.items())
    if isinstance(expected, list):
        require(isinstance(actual, list) and len(actual) == len(expected), (path, "array length", len(expected), actual))
        return sum(compare(e, a, f"{path}[{i}]") for i, (e, a) in enumerate(zip(expected, actual, strict=True)))
    require(isinstance(actual, bool) == isinstance(expected, bool) and actual == expected, (path, expected, actual))
    return 1


def product_input(capture):
    kind = capture["kind"]
    if kind in ("board", "menu"):
        native = dict(schema=1, board="global" if kind == "menu" else "x870e", pci_vendor=capture.get("pci_vendor", 0x1022),
                      action=capture["action"], inputs=capture["inputs"])
        if kind == "board":
            native["dmi_product"] = capture.get("dmi_product", "ProArt X870E-CREATOR WIFI")
        return dict(kind=kind, capture=canonical(native).decode())
    if kind == "pm":
        native = dict(schema=1, format="octool-amd-pm", version=word(capture["version"]),
                      raw_hex=capture["hex"], captured_bytes=len(capture["hex"]) // 2, bclk_mhz=None)
        if "rates" in capture:
            native["granite_counter_rates_input"] = capture["rates"]
        return dict(kind=kind, capture=canonical(native).decode())
    return capture


def pm_fields(serialized):
    require(serialized["format"] == "octool-amd-pm", "public PM export")
    rows = []
    for f in serialized["fields"]:
        if f.get("group") == "granite_policy_publication":
            rows.append(dict(offset=int(f["offset"], 16), raw=int(f["raw"], 16), value=f["stored_value"],
                name=f["name"], unit=f["unit"], source=int(f["producer_source_address"], 16), kind=f["producer_kind"],
                same_boot_verified=f["same_boot_verified"], mp5_commit_verified=f["mp5_commit_verified"]))
    result = dict(rejected=not serialized["granite_stored_words"], detail=serialized["detail"], published_fields=len(serialized["fields"]),
                  captured=serialized["captured_bytes"], expected=serialized["expected_bytes"], policy=rows,
                  words=[int(w["raw"], 16) for w in serialized["granite_stored_words"]])
    if "granite_counter_rates_comparison" in serialized:
        result["rates"] = serialized["granite_counter_rates_comparison"]
    return result


def compare_product(probe, cases):
    result = subprocess.run([probe], input=b"".join(canonical(product_input(c.capture)) + b"\n" for c in cases),
                            stdout=subprocess.PIPE, check=True)
    outputs = [json.loads(line) for line in result.stdout.splitlines()]
    require(len(outputs) == len(cases), ("one output per C++ capture", len(cases), len(outputs)))
    numbers, assertions = Counter(), Counter()
    stream = hashlib.sha256()
    for case, actual in zip(cases, outputs, strict=True):
        name = case.group + "/" + case.name
        if case.capture["kind"] == "pm":
            if case.group == "BC_stitched_pm":
                require(actual["raw_hex"] == case.capture["hex"] and
                        actual["granite_counter_rates_input"] == case.capture["rates"], (name, "public PM export"))
            actual = pm_fields(actual)
        assertions[case.group] += compare(case.expected, actual, name)
        # A rejected capture cannot publish a partly decoded counter or board observation.
        if case.group in ("model_A_reject", "model_C_reject"):
            require(actual["detail"] and actual["published_fields"] == 0, (name, actual))
        numbers[case.group] += 1
        stream.update(canonical([case.group, case.name, case.capture, case.expected]) + b"\n")
    return dict(cases=dict(sorted(numbers.items())), total=len(outputs),
                compared_scalar_values=dict(sorted(assertions.items())), corpus_sha256=stream.hexdigest(),
                original_paired_captures=sum(n for g, n in numbers.items() if not g.startswith("model_")),
                model_only_captures=sum(n for g, n in numbers.items() if g.startswith("model_")))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input-dir", type=Path, default=ROOT / "build/firmware-input")
    parser.add_argument("--study-dir", type=Path, default=ROOT / "build/firmware-evidence")
    parser.add_argument("--linux-zip", type=Path, default=ROOT / "dist/octool-linux.zip")
    parser.add_argument("--windows", type=Path, default=ROOT.parent / "octool-windows/Tool.exe")
    parser.add_argument("--cxx", default=os.environ.get("CXX", "c++"))
    parser.add_argument("--cmake", default="cmake")
    parser.add_argument("--ninja", type=Path, help="Ninja program, if outside PATH")
    parser.add_argument("--core-library", type=Path, help="already built registered octool_core archive from the same source")
    parser.add_argument("--scratch", type=Path, default=ROOT / ".tmp-codex/r7-77_v_x870eed/tmp")
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    args = parser.parse_args()
    args.scratch = args.scratch.resolve()
    args.scratch.mkdir(parents=True, exist_ok=True)
    for key in ("TEMP", "TMP", "TMPDIR"):
        os.environ[key] = str(args.scratch)
    os.environ.update(PYTHONDONTWRITEBYTECODE="1", PIP_CACHE_DIR=str(args.scratch / "pip-cache"),
                      UV_CACHE_DIR=str(args.scratch / "uv-cache"))
    a, b, c, d = (runpy.run_path(str(TOOLS / f"replay-r7-x870e-{letter}.py")) for letter in "abcd")
    route = runpy.run_path(str(TOOLS / "replay-r7-global-route.py"))
    cases, counts = [], Counter()
    images, sources, capsule_sha = c["originals"](args)
    ui = original_ui(args, route, cases)
    cold = original_a(images, a, cases, counts)
    pm = original_pm(images, b, c, cases, counts)
    hobs = original_hobs(args, d, cases, counts)
    model_only(cases)
    with tempfile.TemporaryDirectory(prefix="probe-", dir=args.scratch) as work:
        probe = compile_probe(args, Path(work))
        matches = compare_product(probe, cases)
    policy_labels = b["applications"](args.linux_zip, args.windows)
    report = dict(schema=1, platform="ProArt X870E-CREATOR WIFI", reference_bios="2503", reference_smu_mp5="98.84.0",
        baseline=route["BASELINE"], hardware_accessed=False, **FLAGS,
        sources=dict(capsule_sha256=capsule_sha, firmware={key: {k: v for k, v in sources[key].items()
            if k in ("file", "sha256", "ghidra_listing_sha256", "packed_sha256", "capsule_offsets")} for key in ("smu", "mp5")},
            reference_coordinates=dict(smu_reply="0x38148 / 0x381a4 -> 0x37db8, 0x37ff4", startup="SMU 0x1d95e -> MP5 0x1059, 0x26b44, 0x2d818",
                policy="SMU 0x2cc68, 0x2ce2c, 0x2d13a", counters="MP5 0x2c474, 0x2c569, 0x2c5ea, 0x2cb67, 0x2f370, 0x2f54c",
                hob="PEI 0x1f7b / 0x434a and GetHobList 0x32af. DXE A 0x2bb0 / 0x99c and B 0x2b20 / 0x9e4.")),
        application_ui=ui, application_source_anchors=dict(command_labels=policy_labels["records"], pm_monitor=sources["application"]),
        static_application_reference_counts=dict(elf_initialized_policy_objects=len(policy_labels["records"]),
            pe_command_name_references=len(policy_labels["records"]), pm_monitor_string_references=len(sources["application"]),
            vrm_key_and_caption_references=sum(len(s["vrm_literal_references"]) for s in ui.values())),
        original_firmware_operations=dict(sorted(counts.items())), A_cold_and_completed_replies=cold,
        BC_common_and_compact_pm=pm, D_first_hob_selections=hobs, compiled_comparison=matches,
        counting=[
            "Each edition supplies one normal menu attachment, one manufacturer predicate, two Type 2 field reads and one visibility filter. Three reachable actions per edition each execute once through the Qt metacall and once through the selected slot or prefix.",
            "Firmware counts describe completed original helper sequences on private RAM. The C++ probe projects both original cold records at all 167 indices. It decodes complete stitched PM tables once per selected present target. The comparison stream contains capture inputs and the checked expected projection.",
            "The 15 named publications, full raw PM word arrays and sample-by-sample rows are checked separately. Scalar comparisons count each checked scalar, including repeated metadata.",
            "PEI GetHobList runs inside each of the 24 original PEI lookups. Each complete file also goes through both DXE readers. The SIDT service substitute is counted outside original instruction totals.",
            "Unsupported identities or claims, delayed or denied replies, missing words, malformed files, a disabled first descriptor and a changed capture word are exercised only by the compiled capture model. Five injected ETIMEDOUT returns use a pure in-memory file callback. Outstanding service polls measure captured state, with no elapsed-time inference.",
        ],
        scope=[
            "The two 1.5.06 applications expose an AMD monitor, a motherboard window and the X670/X870 VRM branch for the supplied synthetic identity. Menu routes, initialized command names and monitor strings establish application evidence. Direct original GUI importers for the four firmware observations remain unresolved in both editions.",
            "Fixed capsule routines and their byte-verified instruction listings supply the cold record, completed PM replies, public table and compact target rows. The issuer, electrical meaning, physical identities, installed firmware and any independent setting readback remain unverified.",
            "The comparison joins independently executed SMU and MP5 outputs by their standard file offsets. Boot identity, the installed DXE provider and the contents at its reported APOB address remain unresolved.",
            "The compiled probe imports A and the two menu editions through decodeBoardPanelCapture. Both PM layouts and their counter histories enter through parseAmdPmCapture. The published fields and retained source bytes and events come from amdPmJson. HOBs enter through inspectGraniteHobLookups, the paired reader used by the core-status and topology routes. Desktop GUI and CLI processes are separate acceptance checks.",
        ],
        reproduce=dict(command="python -B analysis/tools/check-r7-x870e-edition.py --cxx clang++ --check docs/validation/r7-x870e-edition.json",
            inputs=["dist/octool-linux.zip::octool-linux/octool", "../octool-windows/Tool.exe", "build/firmware-input", "build/firmware-evidence"],
            requires="Python 3.10+, the repository replay dependencies, fixed inputs and listings, CMake, Ninja and a GNU-compatible C++11 compiler.",
            probe="analysis/tools/r7-x870e-edition-probe.cpp", strict_new_unit_flags=["-Wall", "-Wextra", "-Werror", "-Wconversion", "-Wsign-conversion"]))
    if args.check:
        require(json.loads(args.check.read_bytes()) == report, "stored X870E edition comparison differs")
    else:
        args.output.write_bytes((json.dumps(report, indent=2, ensure_ascii=True, allow_nan=False) + "\n").encode())
    print(f"X870E edition comparison passed: {matches['original_paired_captures']} original-paired C++ captures, "
          f"{matches['model_only_captures']} model-only, {matches['total']} total.")


if __name__ == "__main__":
    main()

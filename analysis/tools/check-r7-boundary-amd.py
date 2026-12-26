#!/usr/bin/env python3
"""Compare original AMD menu routes with the registered board, PM and HOB capture APIs."""
import argparse
from collections import Counter
from copy import deepcopy
import hashlib
import json
from pathlib import Path
import runpy
import struct
import subprocess
import sys
from zipfile import ZipFile


TOOLS = Path(__file__).resolve().parent
ROOT = TOOLS.parents[1]
FIXTURES = ROOT / "analysis/fixtures"
WRX = "Pro WS WRX90E-SAGE SE"
TRX = "Pro WS TRX50-SAGE WIFI"
PROART = "ProArt X870E-CREATOR WIFI"
LOWER = "Pro WS trx50-SAGE WIFI"
MAKER = "ASUSTeK COMPUTER INC."
BOARD, MONITOR, VRM = "actionAM5_MB_2", "actionAMD_Monitor", "actionVRM"
FLAGS = ("same_boot_verified", "mp5_commit_verified")
sys.dont_write_bytecode = True


def canonical(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":"), allow_nan=False)


def sha(raw):
    return hashlib.sha256(raw).hexdigest()


def require(condition, message):
    if not condition:
        raise ValueError(message)


def fixture(name):
    return json.loads((FIXTURES / name).read_bytes())


def word(value):
    return f"0x{int(value, 0):08x}"


def flat_count(expected, actual, path):
    if isinstance(expected, dict):
        require(isinstance(actual, dict), (path, "expected object"))
        return sum(flat_count(v, actual[k], f"{path}.{k}") for k, v in expected.items())
    if isinstance(expected, list):
        require(isinstance(actual, list) and len(actual) == len(expected), (path, "array length"))
        return sum(flat_count(e, a, f"{path}[{i}]")
                   for i, (e, a) in enumerate(zip(expected, actual, strict=True)))
    require(type(expected) is type(actual) and actual == expected, (path, expected, actual))
    return 1


class Audit:
    def __init__(self, process):
        self.process = process
        self.original = Counter()
        self.calls = Counter()
        self.apis = Counter()
        self.checks = Counter()
        self.stream = hashlib.sha256()

    def run(self, group, name, api, payload, expected=None):
        entry = {"kind": api}
        if api == "hob":
            entry["hex"] = payload.hex()
        else:
            entry["capture"] = canonical(payload)
        self.process.stdin.write(canonical(entry) + "\n")
        self.process.stdin.flush()
        line = self.process.stdout.readline()
        require(line, ("probe exited before replying", name))
        result = json.loads(line)
        self.calls[group] += 1
        self.apis[api] += 1
        self.stream.update(canonical([group, name, sha(canonical(entry).encode()),
                                      sha(canonical(result).encode())]).encode() + b"\n")
        if expected is not None:
            self.compare(group, name, expected, result)
        return result

    def compare(self, group, name, expected, actual):
        self.checks[group] += flat_count(expected, actual, name)

    def rejected(self, name, payload):
        self.run("own_rejections", name, "board", payload, {"rejected": True, "published_fields": 0})


def profile(product, vendor=0x1022, device=0, bdf=-1, shimada=False, flag=False, maker=MAKER):
    return dict(product=product, manufacturer=maker, vendor=vendor, vrm=1, device=device,
                tr5_bdf=bdf, shimada=shimada, pe_tr5_flag=int(flag), pe_gnr_at_filter=0)


def menu_capture(p, edition, swapped, action):
    strings = [p["manufacturer"], p["product"]]
    record = dict(manufacturer_index=2 if swapped else 1, product_index=1 if swapped else 2,
                  strings=strings[::-1] if swapped else strings)
    probes = dict(vrm_code=p["vrm"], nvl=False, topology_span_bytes=32)
    if edition == "elf":
        probes.update(linux_tr5_found=p["tr5_bdf"] != -1, linux_shimada=p["shimada"])
    else:
        probes.update(windows_admission_block=False, windows_admission_nvl=False,
                      pci_device=p["device"], windows_tr5_flag=bool(p["pe_tr5_flag"]))
    inputs = dict(edition="linux" if edition == "elf" else "windows", smbios_type2=record,
                  probes=probes, selected_action=action, invocation="menu")
    return dict(schema=1, board="global", pci_vendor=p["vendor"], action="menu-route", inputs=inputs)


def vendor_observation(route, native, elf_fixture, vendor):
    if native.edition == "elf":
        machine = route["MENU"]["MenuMachine"](elf_fixture, {"vendor": vendor})
        result = machine.run("_Z12check_if_amdv")
        require(result["outcome"] == "returned", "ordinary ELF host vendor predicate")
        reads = [e["pci_word_offset"] for e in result["events"] if "pci_word_offset" in e]
        value, steps, rva = bool(result["return_al"]), result["steps"], "0x4b9e10"
    else:
        machine = route["Machine"](native)
        machine.code(0x4d8d40, 0x4d8d62)
        reads = []

        def read_word(bdf, offset, *_):
            require(bdf == 0, "ordinary root-bridge vendor")
            reads.append(offset)
            return vendor

        machine.hook(0x68d10, read_word)
        require(machine.run(0x4d8d40, {route["STOP"]: "returned"}) == "returned", "ordinary PE host vendor predicate")
        value, steps, rva = bool(machine.reg("al")), machine.steps, "0x4d8d40"
    require(reads == [0], ("vendor word at offset zero", reads))
    return dict(amd=value, root_pci_word_offsets=reads, instructions=steps, rva=rva)


def opened_windows(route, image, fixture_data, p):
    if image.edition == "elf":
        menus = route["MENU"]
        machine = menus["MenuMachine"](fixture_data, dict(p, board=p["product"]))
        record = machine.run(menus["AMD"])
        require(record["outcome"] == "returned" and all(w["show_calls"] == 1 for w in machine.panels),
                "ordinary ELF board slot return")
        return [(w["panel"], w.get("window_title"), w.get("member_0x38_at_show")) for w in machine.panels]
    record = route["pe_amd_menu"](image, p)
    require(record["outcome"] == "returned", "ordinary PE board slot return")
    return [(w["panel"], w.get("title"), w.get("member_38")) for w in record["windows"]]


def action_observation(route, native, elf_fixture, binding, p, action):
    if action == BOARD:
        opened = opened_windows(route, native, elf_fixture, p)
        fields = dict(window_count=str(len(opened)), slot_boundary="windows shown")
        for i, (panel, title, member) in enumerate(opened, 1):
            fields[f"window_{i}"] = panel
            if title is not None:
                fields[f"window_{i}_title"] = title
                fields[f"window_{i}_selector"] = str(member)
        return fields
    if action == MONITOR:
        window = route["monitor_window"](native, p, 32)
        return dict(window_count="1", slot_boundary="constructor boundary", window_1=window)
    branch = route["ordinary_vrm"](native, p)
    fields = dict(window_count="0", slot_boundary="branch boundary", slot_detail=branch)
    if branch == "four X670/X870 labels":
        # These are the original LEAs at the branch, not names sourced from the core.
        sites = (0x8e9ed0, 0x8e9ee7, 0x8e9efb, 0x8e9f0f) if native.edition == "elf" else (
            0xbe4f7b, 0xbe4f8d, 0xbe4f9f, 0xbe4fb1)
        labels = []
        for site in sites:
            ins = native.code(site, site + 16)[0]
            require(ins.mnemonic == "lea", (binding["slot"], hex(site)))
            labels.append(native.string(route["target"](ins)))
        fields["rail_labels"] = ", ".join(labels)
    return fields


def original_menus(args, audit):
    route = runpy.run_path(str(TOOLS / "replay-r7-global-route.py"))
    elf_fixture = route["MENU"]["load_fixture"]()
    with ZipFile(args.linux_zip) as archive:
        elf = archive.read("octool-linux/octool")
    # The two independent family tests deliberately disagree on the last two alternate-vendor rows.
    profiles = {
        "wrx_named_without_family": profile(WRX), "trx_named_without_family": profile(TRX),
        "trx_named_with_family": profile(TRX, device=0x14a4, bdf=0x106),
        "wrx_named_vendor_1002": profile(WRX, 0x1002), "trx_named_vendor_1002": profile(TRX, 0x1002),
        "lowercase_without_family": profile(LOWER), "lowercase_root_family": profile(LOWER, device=0x14a4, bdf=0x106),
        "proart": profile(PROART, device=0x14d8), "proart_vendor_1002": profile(PROART, 0x1002),
        "proart_independent_family": profile(PROART, device=0x14a4, bdf=0x106),
        "alt_vendor_device_and_shimada": profile(LOWER, 0x1002, device=0x14a4, shimada=True),
        "alt_vendor_windows_flag": profile(LOWER, 0x1002, flag=True),
        "intel_vendor_named": profile(TRX, 0x8086), "unrecognized_manufacturer": profile(PROART, maker="ACME"),
    }
    report, controls = {}, {}
    for edition, raw in (("elf", elf), ("pe", args.windows.read_bytes())):
        digest = sha(raw)
        require(digest == route["SOURCES"]["ORIGINALS"]["elf" if edition == "elf" else "windows"], edition)
        native = route["Image"](edition, raw)
        if edition == "elf":
            for f in elf_fixture["functions"]:
                require(native.read(f["address"], f["size"]) == bytes.fromhex(f["code_hex"]), f["symbol"])
            for literal in elf_fixture["literals"]:
                require(native.string(literal["address"]) == literal["text"], literal["text"])
        bindings, steps = route["menus"](native)
        audit.original[f"{edition}_menu_attachment"] += 1
        actions = (BOARD, MONITOR, VRM)
        meta = route["activation_cases"](native, {a: bindings[a] for a in actions})
        audit.original[f"{edition}_metacall_dispatch"] += len(meta)
        vendors = {hex(v): vendor_observation(route, native, elf_fixture, v)
                   for v in sorted({p["vendor"] for p in profiles.values()})}
        audit.original[f"{edition}_root_vendor_predicate"] += len(vendors)
        rows = {}
        for index, (name, p) in enumerate(profiles.items()):
            swapped = bool(index % 2)
            dmi = {k: route["identity_field"](native, p["manufacturer"].encode(), p["product"].encode(), k, swapped)
                   for k in ("manufacturer", "product")}
            audit.original[f"{edition}_type2_field"] += len(dmi)
            admitted = route["gate"](native, elf_fixture, dmi["product"], dmi["manufacturer"], p["vrm"])
            visible = route["visibility"](native, bindings, dict(p, **dmi, accepted=admitted["accepted"]))
            require(visible["actions"][BOARD]["reachable"] == (admitted["accepted"] and vendors[hex(p["vendor"])]["amd"]),
                    (name, "separately executed original vendor predicate and menu visibility"))
            audit.original[f"{edition}_admission"] += 1
            audit.original[f"{edition}_constructor_filter"] += 1
            reads = admitted["identity_reads"] + ["checkvrm"] * admitted["vrm_probes"]
            observations = {}
            for action in actions:
                if action == VRM and (name == "intel_vendor_named" or name == "unrecognized_manufacturer"):
                    continue
                binding = bindings[action]
                fields = dict(menu_action=action, identity_source="SMBIOS Type 2", dmi_product=dmi["product"],
                              dmi_manufacturer=dmi["manufacturer"], menu_owner=binding["menu"], menu_caption=binding["caption"],
                              method_index=str(binding["index"]), slot_rva=binding["slot"], admission_reads=", ".join(reads),
                              admission="accepted" if admitted["accepted"] else "rejected")
                if visible["actions"][action]["reachable"]:
                    outcome = action_observation(route, native, elf_fixture, binding, dict(p, **dmi), action)
                    audit.original[f"{edition}_{action}_slot"] += 1
                    fields.update(normal_menu="reachable", **outcome)
                else:
                    outcome = dict(window_count="0", slot_boundary="not invoked",
                                   normal_menu="hidden" if visible["outcome"] == "ready" else "startup rejected")
                    fields.update(outcome)
                capture = menu_capture(p, edition, swapped, action)
                actual = audit.run("original_menu", f"{edition}/{name}/{action}", "board", capture, fields)
                if name == "proart" and action == BOARD:
                    controls[edition] = (capture, actual)
                observations[action] = outcome
            rows[name] = observations
        slots = {k: dict(slot_rva=bindings[k]["slot"], menu_add_action=bindings[k]["addAction"],
                         method_index=bindings[k]["index"], metacall_instructions=meta[k]) for k in actions}
        rtti = {} if edition == "elf" else route["pe_panel_names"](native, route["AMD_CTORS"])
        report[edition] = dict(sha256=digest, attachment_instructions=steps, slots=slots, pe_constructor_rtti=rtti,
                               vendor_predicates=vendors,
                               observations=rows)
    return dict(inputs=profiles, editions=report), controls


def firmware_board(args, audit):
    track = runpy.run_path(str(TOOLS / "replay-r7-x870e-a.py"))
    source = runpy.run_path(str(TOOLS / "replay-r7-x870e-c.py"))
    images, ids, cap = source["originals"](args)
    ready = fixture("r7-x870e-a-pm-positive.json")
    trace, reply = track["run_cycle"](images["smu"], 2, "positive", 2)
    audit.original["smu_completed_reply"] += 1
    events = ready["inputs"]["events"]
    require([int(events[0]["id_word"], 0), events[3]["active_count"], int(events[4]["first_word"], 0),
             int(events[4]["second_word"], 0)] == [int(reply["query"], 0), reply["active_count_input"],
             int(reply["ordered_captured_reads"][-2][1], 0), int(reply["ordered_captured_reads"][-1][1], 0)],
            "SMU fixture inputs")
    expected = dict(outgoing_word=word(reply["outgoing_word"]), pm_294_bits=word(reply["pm294_bits"]),
                    mirror_bits=word(reply["mirror_bits"][0]), **dict.fromkeys(FLAGS, "false"))
    ready_output = audit.run("original_firmware", ready["action"], "board", ready, expected)
    cold = fixture("r7-x870e-a-cold.json")
    packet_trace, cold_trace = [], []
    packet = track["boot_packet"](images["smu"], 0, packet_trace)
    unpack = track["cold_unpack"](images["mp5"], packet, True, cold_trace)
    audit.original["smu_startup_packet"] += 1
    audit.original["mp5_cold_unpack"] += 1
    require(cold["inputs"]["source_words"] == [0x01020304 * (i + 1) for i in range(unpack["captured_word_reads"])],
            "position-coded MP5 input words")
    cold_expected = dict(packet_mode=str(unpack["smu_packet_mode"]), record_word_count=str(unpack["unpacked_words"]),
                         record_tail_index=str(unpack["count_or_last"]), image_parameter_bits=word(unpack["image_parameter_bits"]),
                         coefficient_copy_1=word(unpack["two_derived_copy_bits"][0]),
                         coefficient_copy_2=word(unpack["two_derived_copy_bits"][1]), **dict.fromkeys(FLAGS, "false"))
    cold_output = audit.run("original_firmware", cold["action"], "board", cold, cold_expected)
    sources = {role: {k: ids[role][k] for k in ("sha256", "ghidra_listing_sha256", "capsule_offsets")}
               for role in ("smu", "mp5")}
    return dict(capsule_sha256=cap, extracted=sources, smu_reply=expected, mp5_cold=cold_expected,
                executed_instructions=dict(smu_reply=len(trace), smu_packet=len(packet_trace), mp5_cold=len(cold_trace))), [
                    (ready, ready_output), (cold, cold_output)]


def hob_witnesses(args, audit):
    track = runpy.run_path(str(TOOLS / "replay-r7-x870e-d.py"))
    modules = track["load_modules"](args.input_dir)["modules"]
    images = {}
    for name in ("core-status-consumer", "core-status-allocator", "topology-provider-a", "topology-provider-b"):
        m = modules[name]
        reader = track["PEI"]["TeImage"] if m["family"] == "pei" else track["DXE"]["image"]
        images[name] = reader(args.input_dir / m["file"], m["sha256"])
    traces = {k: Counter() for k in ("pei_consumer", "pei_core_service", "sidt_fixture", "dxe_a", "dxe_b")}
    observations = {}
    for order in ("target1", "dual"):
        raw = (FIXTURES / f"r7-x870e-d-mixed-{order}-first.hoblist").read_bytes()
        visits, at, status = track["pei_lookup"](images["core-status-consumer"], images["core-status-allocator"], raw, traces)
        a = track["dxe_lookup"](images["topology-provider-a"], "a", raw, traces)
        b = track["dxe_lookup"](images["topology-provider-b"], "b", raw, traces)
        require(a == b, ("two fixed DXE reference consumers", order))
        audit.original.update(("pei_core_status_lookup", "dxe_a_descriptor_lookup", "dxe_b_descriptor_lookup"))
        visits_apob, at_apob, desc = a
        expected = dict(captured_bytes=len(raw), end_offset=len(raw) - 8, **dict.fromkeys(FLAGS, False),
                        core_status=dict(record_offset=at, presence_mask=status["present_mask"], guid_comparisons=visits,
                                         target_local_states=status["target_local_states"]),
                        apob_descriptor=dict(record_offset=at_apob, guid_comparisons=visits_apob,
                                             recorded_address=desc["file_recorded_address"],
                                             loaded_address=desc["native_loaded_address"]))
        result = audit.run("original_hob", order, "hob", raw, dict(rejected=False, published_core=True,
                           published_descriptor=True, lookup=expected))
        require(all(flag_counts(result)[flag] for flag in FLAGS), "HOB evidence flags")
        observations[order] = dict(sha256=sha(raw), **expected)
    return dict(modules={k: modules[k]["sha256"] for k in sorted(images)}, lists=observations,
                executed_instructions={k: sum(v.values()) for k, v in traces.items() if k != "sidt_fixture"},
                substituted_sidt=sum(traces["sidt_fixture"].values()))


def tr5_registrations(menus, audit):
    named = fixture("r7-trx50-d-opening.json")
    linux = fixture("r7-trx50-a-rails-parents.json")
    windows = fixture("r7-trx50-c-windows-refresh.json")
    named_fields = {k: str(v) for k, v in named["inputs"]["readings"].items()}
    named_fields["checkBox"] = str(named["inputs"]["enable"])
    cases = {}
    for name, p in menus["inputs"].items():
        cases[name] = {}
        for edition, template in (("elf", linux), ("pe", windows)):
            # These are the actual selected original board windows, including failed admission.
            observed = menus["editions"][edition]["observations"][name][BOARD]
            window = observed.get("window_1")
            label = f"{edition}/{name}"
            expect_fallback = window == "tr5_mb"
            capture = deepcopy(template)
            capture.update(dmi_product=p["product"], pci_vendor=p["vendor"])
            inp = capture["inputs"]
            if edition == "elf":
                inp.update(tr5_bdf=p["tr5_bdf"], shimada=p["shimada"])
                expected = dict(d1_5=str(inp["clock_readbacks"][0]), d1_6=str(inp["clock_readbacks"][1]),
                                label_9=str(inp["parents_mv"]["vsoc"]), label_14=str(inp["standalone"]["mc_word"]))
            else:
                inp.update(root_device_id=p["device"], tr5_menu_flag=bool(p["pe_tr5_flag"]))
                expected = dict(refresh="explicit", publication_0="d1_5", publication_1="d1_6")
            if expect_fallback:
                audit.run("route_to_board_fixture", label, "board", capture, expected)
            else:
                audit.rejected(label + "/fallback", capture)
            # The full sixteen-event named readback fixture is PE-only.
            if edition == "pe":
                for board, dmi in (("wrx90e", WRX), ("trx50", TRX)):
                    cap = dict(named, board=board, pci_vendor=p["vendor"], dmi_product=p["product"])
                    if window == "tr5_mb2" and p["product"] == dmi:
                        audit.run("route_to_board_fixture", label + "/" + board, "board", cap, named_fields)
                    else:
                        audit.rejected(label + "/" + board, cap)
            cases[name][edition] = dict(original_first_window=window, fallback_capture_accepted=expect_fallback)
    return cases


def board_boundaries(firmware, audit):
    for capture, _ in firmware:
        name = capture["action"]
        for vendor in (0x1002, 0x8086):
            audit.rejected(f"{name}/vendor-{vendor:x}", dict(capture, pci_vendor=vendor))
        for dmi in (WRX, TRX, LOWER, "PROART X870E-CREATOR WIFI", PROART + " II"):
            audit.rejected(name + "/" + dmi, dict(capture, dmi_product=dmi))
        audit.rejected(name + "/no-dmi", {k: v for k, v in capture.items() if k != "dmi_product"})
        audit.rejected(name + "/other-firmware", dict(capture, inputs=dict(capture["inputs"], firmware="2504")))
        for board in ("global", "wrx90e", "trx50", "tr5"):
            audit.rejected(name + "/" + board, dict(capture, board=board))
        audit.rejected(name + "/unregistered-action", dict(capture, action="menu-route"))


def flag_counts(value):
    observed = Counter()
    if isinstance(value, dict):
        for key, child in value.items():
            if key in ("board", "dmi_product", "dmi_manufacturer"):
                require(child in (None, "", "unknown", "unresolved"), ("independent file published a board identity", key, child))
            if key in FLAGS:
                require(child is False, ("provenance promoted", key, child))
                observed[key] += 1
            else:
                observed.update(flag_counts(child))
    elif isinstance(value, list):
        for item in value:
            observed.update(flag_counts(item))
    return observed


def pm_witnesses(audit):
    name = "r7-x870e-platform-policy-counter.json"
    initial = fixture(name)
    raw_only = dict(initial)
    del raw_only["granite_counter_rates_input"]
    raw_only["raw_hex"] = (FIXTURES / "r7-x870e-b-policy-late-rise.bin").read_bytes().hex()
    named = {"policy_table": raw_only, "counter_present_target_1": initial,
             "counter_present_target_0": fixture("r7-x870e-c-counter-rates-retained.json")}
    # Change one stored sample word while retaining the independent response history, only in our model.
    changed = bytearray.fromhex(initial["raw_hex"])
    row4_offset = 0x4b4 + (4 * 8) * 4
    changed[row4_offset] ^= 1
    named["one_changed_table_word"] = dict(initial, raw_hex=changed.hex())
    report, baseline = {}, None
    for key, payload in named.items():
        group = "own_properties" if key == "one_changed_table_word" else "file_witness"
        pm = audit.run(group, key, "pm", payload)
        raw = bytes.fromhex(payload["raw_hex"])
        words = list(struct.iter_unpack("<I", raw))
        stored = [dict(offset=f"0x{i * 4:08x}", raw=f"0x{v:08x}") for i, (v,) in enumerate(words)]
        audit.compare(group, key, dict(raw_hex=raw.hex(), captured_bytes=len(raw), expected_bytes=len(raw),
                      granite_stored_words=stored, error=0), pm)
        flags = flag_counts(pm)
        require(all(flags[k] > 0 for k in FLAGS), (key, "missing policy evidence flags"))
        output = dict(raw_bytes=len(raw), raw_sha256=sha(raw), compared_storage_words=len(stored),
                      false_provenance_flags=dict(flags))
        history = payload.get("granite_counter_rates_input")
        if history is None:
            require("granite_counter_rates_comparison" not in pm, "raw PM has no replay history")
        else:
            comparison = pm["granite_counter_rates_comparison"]
            audit.compare(group, key, dict(target=history["target"], width=1, **dict.fromkeys(FLAGS, False)), comparison)
            cells = comparison["core_row4"] + comparison["core_row12"] + [comparison["target_row6"]]
            offsets = [0x4b4 + (row * 8 + slot) * 4 for row in (4, 12) for slot in range(8)]
            offsets.append(0x4b4 + (18 * 8 + 6) * 4)
            # Each compared offset comes from the independent one-target reference storage layout.
            for at, cell in zip(offsets, cells, strict=True):
                actual_word, = struct.unpack_from("<I", raw, at)
                audit.compare(group, key, dict(byte_offset=at, captured_word=actual_word,
                              matches_table=cell["simulated_word"] == actual_word), cell)
            disagreements = [v["byte_offset"] for v in cells if not v["matches_table"]]
            audit.compare(group, key, [row4_offset] if key == "one_changed_table_word" else [], disagreements)
            simulated = [v["simulated_word"] for v in cells]
            if key == "counter_present_target_1":
                baseline = pm
                reference = simulated
            if key == "one_changed_table_word":
                audit.compare(group, "unchanged counter response history", reference, simulated)
            output.update(target=history["target"], matching_words=len(cells) - len(disagreements),
                          mismatch_offsets=disagreements, simulated_words_sha256=sha(struct.pack("<17I", *simulated)))
        require(pm["platform"] == "granite-ridge", (key, "Granite PM layout identity"))
        report[key] = output
    return report, initial, baseline


def independent_inputs(audit, controls, firmware, pm, baseline_pm, hobs):
    group = "own_properties"
    # Native PM and HOB reads run between the initial board calls and these repeated observations.
    # Top-level descriptive metadata deliberately claims a contradictory board and a physical result.
    claims = dict(board="wrx90e", dmi_product=WRX, same_boot_verified=True, mp5_commit_verified=True,
                  granite_counter_rates_comparison=dict.fromkeys(FLAGS, True),
                  hob_file_sha256=hobs["lists"]["target1"]["sha256"])
    tagged_pm = audit.run(group, "untrusted-board-claims-on-PM", "pm", dict(pm, **claims))
    require(canonical(tagged_pm) == canonical(baseline_pm), "extra PM metadata changed the native export")
    audit.rejected("PM-capture-as-named-board", {**pm, "board": "wrx90e", "action": "mb2-named-publication",
                  "pci_vendor": 0x1022, "dmi_product": PROART, "inputs": fixture("r7-trx50-d-opening.json")["inputs"]})
    distractions = dict(same_boot_verified=True, mp5_commit_verified=True, pm_capture=pm,
                        hob_file_sha256=hobs["lists"]["dual"]["sha256"])
    for edition, (capture, original) in controls.items():
        output = audit.run(group, edition + "/unchanged-global-route", "board", dict(capture, **distractions))
        require(output == original, (edition, "independent captures changed the entire global output"))
        bare = deepcopy(capture)
        del bare["inputs"]["smbios_type2"]
        bare.update(distractions, dmi_product=WRX)
        missing = audit.run(group, edition + "/missing-menu-identity", "board", bare,
                            dict(admission="unobserved", normal_menu="unobserved", slot_boundary="missing observation",
                                 window_count="0"))
        require("dmi_product" not in missing, (edition, "unrelated metadata supplied an identity"))
    for capture, original in firmware:
        output = audit.run(group, capture["action"] + "/unchanged-board", "board", dict(capture, **distractions),
                           dict.fromkeys(FLAGS, "false"))
        require(output == original, (capture["action"], "independent telemetry changed board publication"))
        invalid = {k: v for k, v in capture.items() if k != "dmi_product"}
        audit.rejected(capture["action"] + "/missing-identity-with-telemetry", dict(invalid, **distractions))
    for name in ("r7-trx50-d-opening.json", "r7-trx50-a-rails-parents.json"):
        cap = fixture(name)
        if cap["board"] == "tr5":
            cap["inputs"].update(tr5_bdf=-1, shimada=False)
        else:
            cap["dmi_product"] = PROART
        audit.rejected(name + "/identity-unavailable-with-telemetry", dict(cap, **distractions))
    return dict(forged_pm_export_equal=True, observed_global_routes_unchanged=len(controls),
                observed_firmware_boards_unchanged=len(firmware), same_boot_verified=False, mp5_commit_verified=False)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--linux-zip", type=Path, default=ROOT / "dist/octool-linux.zip")
    parser.add_argument("--windows", type=Path, default=ROOT.parent / "octool-windows/Tool.exe")
    parser.add_argument("--input-dir", type=Path, default=ROOT / "build/firmware-input")
    parser.add_argument("--study-dir", type=Path, default=ROOT / "build/firmware-evidence")
    parser.add_argument("--probe", type=Path, required=True,
                        help="r7-x870e-edition-probe.cpp linked with cli/json.cpp and the integrated octool_core")
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    args = parser.parse_args()
    with subprocess.Popen([args.probe.resolve()], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          text=True, encoding="utf-8") as process:
        try:
            audit = Audit(process)
            menus, controls = original_menus(args, audit)
            fw, boards = firmware_board(args, audit)
            hobs = hob_witnesses(args, audit)
            tr5 = tr5_registrations(menus, audit)
            board_boundaries(boards, audit)
            pm, payload, baseline = pm_witnesses(audit)
            interleaved = independent_inputs(audit, controls, boards, payload, baseline, hobs)
        finally:
            process.stdin.close()
        require(process.wait() == 0, "public core probe failed")
    counts = dict(fresh_original_operations=dict(sorted(audit.original.items())), reused_original_executions=0,
                  public_calls_by_evidence=dict(sorted(audit.calls.items())), public_calls_by_api=dict(sorted(audit.apis.items())),
                  public_calls=sum(audit.calls.values()), compared_leaves_by_evidence=dict(sorted(audit.checks.items())))
    report = dict(schema=1, platforms=["WRX90E", "TRX50", "ProArt X870E-CREATOR WIFI"], counts=counts,
                  original_menu=menus, original_proart_firmware=fw, original_hob=hobs, board_registration=tr5,
                  independent_pm_files=pm, independent_inputs=interleaved, public_stream_sha256=audit.stream.hexdigest(),
                  methods=[
                      "Original ELF/PE machine code executes SMBIOS field reads, admission, menu filtering and reachable slots on supplied ordinary records. Constructor/show and external service callbacks use memory-backed observations. PE constructor names are checked against RTTI.",
                      "The registered board PM-reply and cold-unpack captures are matched to fresh instructions in the fixed ProArt 2503 SMU/MP5. The selected HOB records are matched to the original PEI and both independent DXE lookup consumers.",
                      "The public r7-x870e-edition-probe uses decodeBoardPanelCapture, parseAmdPmCapture/amdPmJson and inspectGraniteHobLookups/graniteHobLookupsJson. Every call uses the linked core. Fixed readback fields and independent PM byte/coordinate checks are counted separately from fresh original comparisons.",
                      "Rejected identity combinations, the altered PM table and extra descriptive metadata are tested only against our parser. Full output equality is checked after interleaved captures. Compared leaves exclude native internal assertions and structural or whole-output checks."],
                  limits=[
                      "Type 2 strings, vendor/device values, family flags and callback replies are independent reference inputs. No physical board, endpoint, installed firmware, OS core binding or electrical setting was measured.",
                      "Both named TR5 products open the same tr5_mb2. The named sixteen-event publication fixture uses the PE readback. An unnamed fallback adds two VRM windows. On the desktop, an X870 name can reach a shared Raw VRM branch independently of the exact ProArt 2503 file registration.",
                      "PM, counter history and HOB files do not identify an installed TR5 board, their boot, or an MP5 commit. The PM comparisons use file storage coordinates. GUI rendering and CLI processes are covered separately."],
                  reproduce=dict(script="analysis/tools/check-r7-boundary-amd.py", probe="analysis/tools/r7-x870e-edition-probe.cpp",
                                 link=["cli/json.cpp", "registered octool_core"], report="docs/validation/r7-boundary-amd.json"))
    data = (json.dumps(report, indent=2, ensure_ascii=True) + "\n").encode()
    if args.check:
        require(args.check.read_bytes() == data, "AMD boundary report differs")
    else:
        args.output.write_bytes(data)
    print(f"{counts['public_calls']} public calls matched, sha256 {sha(data)}")


if __name__ == "__main__":
    main()

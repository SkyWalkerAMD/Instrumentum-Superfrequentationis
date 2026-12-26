#!/usr/bin/env python3
"""Verify the R6 original instruction evidence, simulated cases, source annotations and index."""

import argparse
from collections import Counter
import hashlib
import json
from pathlib import Path
import re
import runpy
import struct
from types import SimpleNamespace
from zipfile import ZipFile


ROOT = Path(__file__).resolve().parents[2]
TOOLS = ROOT / "analysis/tools"
REPORTS = ROOT / "docs/validation"
R5 = runpy.run_path(str(TOOLS / "check-r5-evidence.py"))
R4 = R5["R4"]
TRACKS = R5["TRACKS"]
REVIEWS = R5["REVIEWS"]
require = R5["require"]
number = R5["number"]
BASE = "a21e03495347afd0dd85bfb2403a5a41a5436249"
IMPLEMENTATION = "17a64a61a0d532d0acebdb0a360f41c55d9fe4fe"
IMPLEMENTATION_TREE = "8ab412a571bf69adf9d2fc4d1b4d6ee8804a0cf3"
QT_SHA = "3b2129169999b948ca6ef1931410c235ac2aece3088ff9fc486145dcf772dd46"
SHA = re.compile(r"[a-f0-9]{64}")
SIM_CHECKS = {
    "w790-a": "w790-dialog", "w790-b": "w790-mc-vccd",
    "w890-a": "w890-vcore2", "w890-b": "w890-rail-apply",
    "wrx90-a": "wrx90-a-sim", "trx50-a": "trx50-power", "trx50-b": "trx50-fallback-vrm",
    "z790-a": "z790-refresh", "z790-b": "z790-ratio",
    "x870e-a": "x870e-model", "x870e-b": "x870e-common-services",
}


def digest(data):
    return hashlib.sha256(data).hexdigest()


def repository_digest(path):
    data = path.read_bytes()
    if path.suffix.lower() in (".json", ".py", ".cpp", ".h", ".md"):
        data = data.replace(b"\r\n", b"\n")
    return digest(data)


def read(name):
    path = REPORTS / f"r6-{name}.json"
    return json.loads(path.read_bytes()), repository_digest(path)


def originals(args):
    if args.elf:
        elf = args.elf.read_bytes()
    else:
        with ZipFile(args.linux_zip) as archive:
            elf = archive.read("octool-linux/octool")
    fw = runpy.run_path(str(TOOLS / "replay-r4-wrx90-tmc-firmware.py"))
    mbec, _, _, _ = fw["firmware"](args.wrx90_cap)
    images = dict(elf=elf, windows=args.windows.read_bytes(), mbec=mbec,
                  wrx90_cap=args.wrx90_cap.read_bytes(),
                  x870e_cap=(args.firmware_dir / "ProArt-X870E-CREATOR-WIFI-ASUS-2503.CAP").read_bytes(),
                  smu=(args.firmware_dir / "smu-62-54-body.bin").read_bytes(),
                  mp5=(args.firmware_dir / "mp5-62-54-body.bin").read_bytes())
    result = {name: R4["Source"](name, data) for name, data in images.items()}
    result["qtcore"] = R4["Source"]("qtcore", args.qt_core.read_bytes(), QT_SHA)
    return result


def ranges(image, sections):
    """Read only original-coordinate records from explicitly identified source sections."""
    nested = {id(row) for _, block in R4["records"](sections) if isinstance(block.get("bytes"), str)
              for row in block.get("instructions", []) if isinstance(row, dict)}
    windows = spans = instructions = 0
    for key, entry in R4["records"](sections):
        at = entry.get("rva", entry.get("elf_rva", entry.get("pe_rva")))
        if at is None and re.fullmatch(r"0x[0-9a-f]+", key):
            at = key
        if at is None:
            continue
        rva = number(at)
        if "va" in entry:
            require(number(entry["va"]) == image.base + rva, f"{image.name} VA at {rva:#x}")
        code = entry.get("code_address", entry.get("code") if image.name == "mbec" else None)
        if code is not None:
            mapped = rva if rva < 0x10000 else 0x4000 + rva % 0x4000
            require(image.name == "mbec" and number(code) == mapped,
                    f"MBEC bank/CODE at file {rva:#x}")
            if "bank" in entry:
                require(entry["bank"] == (0 if rva < 0x10000 else rva // 0x4000), f"MBEC file bank at {rva:#x}")
        size = entry.get("size", entry.get("length"))
        if "end_exclusive" in entry:
            size = number(entry["end_exclusive"]) - rva
        raw = entry.get("bytes", entry.get("hex"))
        if isinstance(raw, int):
            size = raw
        elif isinstance(raw, str):
            block = bytes.fromhex(raw)
            require(block and image.read(rva, len(block)) == block, f"{image.name} window at {rva:#x}")
            require(size is None or number(size) == len(block), f"{image.name} length at {rva:#x}")
            size = len(block)
            if id(entry) in nested:
                instructions += 1
            else:
                windows += 1
        stamp = entry.get("code_sha256", entry.get("sha256"))
        if stamp and size is not None:
            require(number(size) > 0 and digest(image.read(rva, number(size))) == stamp,
                    f"{image.name} byte span at {rva:#x}")
            spans += 1
    return dict(byte_windows=windows, span_digests=spans, embedded_instruction_windows=instructions)


def track_sources(name, d, images, args):
    if name in ("w790-a", "w790-b", "w890-b", "wrx90-b"):
        headers = d.get("originals", d.get("sources"))
        for label, hdr in headers.items():
            source = "windows" if label in ("pe", "windows") else "elf"
            require(hdr["sha256"] == R4["ORIGINALS"][source], f"{name} {source} digest")
            yield source, hdr
    elif name == "wrx90-a":
        hdr = d["source"]
        require(hdr["mbec_sha256"] == R4["ORIGINALS"]["mbec"]
                and hdr["capsule_sha256"] == R4["ORIGINALS"]["wrx90_cap"]
                and hdr["common_code_sha256"] == digest(images["mbec"].data[:65536]), "WRX90E image identity")
        for item in d["verifier_mutations"]:
            byte = images["mbec"].read(number(item["file_offset"]), 1)[0]
            require(byte == item["original"] and byte != item["replacement"], "WRX90E mutation witness")
        yield "mbec", hdr
    elif name.startswith("x870e"):
        require(d["capsule_sha256"] == R4["ORIGINALS"]["x870e_cap"], "X870E capsule identity")
        for source, hdr in d["sources"].items():
            listing = args.study_dir / source / "smu-study.json"
            require(hdr["sha256"] == R4["ORIGINALS"][source] and
                    hdr["ghidra_listing_sha256"] == digest(listing.read_bytes()), f"X870E {source} source")
            rows = [r for r in d.get("verified_instruction_windows", []) if r["image"] == source]
            yield source, [hdr, rows]
    else:
        hdr = d["source"] if isinstance(d.get("source"), dict) else d
        require(hdr.get("sha256", d.get("source_sha256", d.get("source_elf_sha256"))) == R4["ORIGINALS"]["elf"],
                f"{name} ELF identity")
        keys = ("functions", "instructions", "spans", "instruction_anchors", "instruction_windows", "function_spans")
        yield "elf", [hdr.get(key, []) for key in keys]


def original_count(name, d):
    if name == "wrx90-a":
        groups = {key: len(value) for key, value in d["replay"].items()}
        require(groups == d["counts"] and all(d["scope"][k] is None for k in (
            "physical_pin", "pwm_or_dac", "raw_to_physical_units", "actual_timer_input_hz", "elapsed_service_time"))
                and d["scope"]["hardware_measured"] is False, "WRX90E physical boundary or case groups")
        count, claim = sum(groups.values()), d["original_scenarios"]
    elif name == "wrx90-b":
        g = d["getter_matrix"]
        ni, nf = (upper - lower + 1 for lower, upper in (g["index_range"], g["fraction_range"]))
        require(ni * nf == g["original_calls"] == sum(g["outcomes"].values())
                and d["qt_boundary"]["windows_dll_sha256"] == QT_SHA, "TR5 two-input FCH getter and Qt")
        count = len(d["cases"]) + ni * nf + len(d["panel_gate"]["linux_metacall"])
        claim = d["executed"]["total"]
    elif name == "w790-a":
        c = d["counts"]
        require(d["case_count"] == len(d["cases"]) and d["panel"]["original_qt_conversions"]["dll_sha256"] == QT_SHA
                and len(d["panel"]["qt_model_indices"]) == c["additional_qt_model_indices"]
                and c["elf_option_constructor"] == 1 and d["panel"]["constructor_window"], "W790 standalone panel")
        count = 2 * (len(d["cases"]) + len(d["compare_motherboard"])) + c["elf_option_constructor"]
        claim = c["total_original_replays"]
    elif name == "w790-b":
        c = d["replay_counts"]
        require(all("linux" in s and "windows" in s for s in d["cases"])
                and c["paired_inputs"] == len(d["cases"]), "W790 MC_VCCD builds")
        count = 2 * len(d["cases"]) + len(d["original_word_prefixes"])
        claim = c["original_panel_executions"] + c["original_word_transport_executions"]
    elif name == "w890-a":
        outcomes = Counter(case["observed"]["outcome"] for case in d["cases"])
        require(dict(outcomes) == d["counts"]["outcomes"], "W890 full refresh outcome counts")
        count = len(d["cases"]) + len(d["constructors"])
        claim = d["counts"]["original_replays"]
    elif name == "w890-b":
        pe = d["pe_matched_elf_requests"]
        require(set(pe) <= {s["case"] for s in d["cases"]} and len(pe) == len(set(pe)), "W890 paired PE buttons")
        c = d["case_counts"]
        require(len(d["bindings"]) == c["elf_four_controller_constructions"] == c["pe_four_controller_constructions"]
                and c["extra_widget_constructor"] == 1, "W890 original constructors")
        count = len(d["cases"]) + len(pe) + 2 * len(d["bindings"]) + c["extra_widget_constructor"]
        claim = d["original_instruction_case_count"]
    elif name == "trx50-a":
        require(len(d["startup_cases"]) == d["supplemental_startup_cases"], "TR5 startup supplement")
        count = len(d["cases"]) + len(d["mb2_cases"])
        claim = d["original_instruction_cases"]
    elif name == "trx50-b":
        count = len(d["cases"]) + len(d["menus"]) + len(d["constructors"])
        require(all(0 <= i < len(d["event_catalog"]) for c in d["cases"] for i in c["event_ids"]),
                "TR5 original button transcript indexes")
        claim = d["original_instruction_cases"]
    elif name == "z790-a":
        require(all((t["formatted_rows"], t["descriptor_count"], t["stored_label_count"]) == (44, 44, 41)
                    for t in d["mailbox_layouts"]), "ADL Times stored names")
        count = len(d["cases"]) + 2 * len(d["dual_source"]) + len(d["mailbox_layouts"])
        claim = d["counts"]["native_executions"]
    elif name == "z790-b":
        require(d["constructor_items"][5:7] == ["OCMB Final VF Ratio", "OCMB Max Per Core Ratio"],
                "Z790 ratio selector order")
        count = 1 + sum(len(d[k]) for k in ("menu_routes", "selection_cases", "cases", "readback_cases", "wrapper_cases"))
        claim = d["case_counts"]["total"]
    elif name == "x870e-a":
        cfg, model = d["configuration"], d["model"]
        require(d["same_boot_verified"] is False and d["mp5_commit_verified"] is False
                and int(cfg["record_start"], 16) + int(cfg["parameter_offset"], 16) == int(cfg["parameter"], 16)
                and set(model["ordered_shrink"]) >= {"before", "after"}, "MP5 provenance and K offset")
        count = (len(cfg["mp5_cache_maintenance"]) + len(cfg["neighbouring_mailboxes"]) + len(cfg["scenarios"])
                 + len(model["count_cases"]) + len(model["cases"]) + 1)
        claim = d["original_instruction_replays"]
    else:
        groups = {key: value["cases"] for key, value in d["original_cases"].items()}
        require(all(d["replay_case_counts"][k] == v for k, v in groups.items())
                and all(SHA.fullmatch(v["results_sha256"]) and v["witnesses"] for v in d["original_cases"].values())
                and d["same_boot_verified"] is False and d["mp5_commit_verified"] is False
                and d["atomic_snapshot_verified"] is False, "SMU PM counter sample boundaries")
        count = sum(groups.values())
        claim = d["replay_case_counts"]["total"]
    require(count == claim and count > 0, f"{name} recorded {claim} original cases, counted {count}")
    return count


def quirk_ids(d):
    return R5["identifiers"](d.get("legacy_quirk", [])) | R5["identifiers"](d.get("reaffirmed_legacy_quirk", []))


def ledger():
    text = (ROOT / "docs/legacy-quirks.md").read_text(encoding="utf-8")
    earlier, marker, section = text.partition("## R6 新增见证")
    require(marker, "Missing R6 quirk index")
    old = {tag for line in earlier.splitlines() if line.startswith("| ")
           for tag in re.findall(r"`(" + R5["QUIRK"].pattern + r")`", line.split("|", 2)[1])}
    ids = []
    for row in re.split(r"(?m)^## ", section, maxsplit=1)[0].splitlines():
        cells = [c.strip() for c in row.split("|")]
        if len(cells) == 6 and re.fullmatch(r"`[a-z0-9_]+`", cells[2]):
            tag = cells[2].strip("`")
            ids.append(tag)
            require(re.search(r"0x[0-9a-f]+", cells[3]) and cells[4] and "](validation/r6-" in cells[4],
                    f"Missing original address, safety recommendation or evidence in {cells[2]}")
            links = re.findall(r"\]\(validation/r6-([\w-]+)\.json\)", cells[4])
            require(links and any(tag in quirk_ids(read(link)[0]) for link in links),
                    f"{tag} is absent from the evidence linked by its index row")
    require(len(ids) == len(set(ids)) and not old.intersection(ids), "Duplicate R6 quirk declaration")
    return old, set(ids)


def file_references(d):
    """Check path/digest pairs and maps published by the individual evidence producers."""
    checked = {}
    def check(path, stamp):
        if stamp is None or not isinstance(path, str) or not path.startswith(("analysis/", "docs/validation/", "gui/", "cli/")):
            return
        require(isinstance(stamp, str) and SHA.fullmatch(stamp), "Malformed SHA-256 for " + path)
        target = ROOT / path
        require(target.is_file() and repository_digest(target) == stamp, "Changed artifact named by evidence: " + path)
        checked[path] = stamp

    for _, item in R4["records"](d):
        for key, value in item.items():
            if isinstance(value, str):
                check(key, value)
            if key.endswith("_sha256"):
                check(item.get(key[:-7]), value)
            if isinstance(value, dict):
                check(key, value.get("sha256"))
        check(item.get("path", item.get("file")), item.get("sha256"))
        if "sha256" in item:
            for key in ("source", "script", "test"):
                check(item.get(key), item["sha256"])
    return dict(sorted(checked.items()))


def scoped_annotations(new, active):
    historical = {}
    archive = json.loads((REPORTS / "r5-evidence-audit.json").read_bytes())
    for track in archive["tracks"].values():
        for tag, paths in track["legacy_quirk"].items():
            historical.setdefault(tag, set()).update(paths)
    archive = json.loads((REPORTS / "r4-evidence-audit.json").read_bytes())
    for track in archive["tracks"].values():
        for tag, paths in track["legacy_quirk_source_witnesses"].items():
            historical.setdefault(tag, set()).update("gui/core/" + name for name in paths)
    actual = R5["annotations"]()
    owners = {tag: historical.get(tag, set()).copy() for tag in active}
    tag_comment = re.compile(r"//\s*legacy_quirk[\s:]+(" + R5["QUIRK"].pattern + ")")
    for name in TRACKS:
        tag_source = "gui/core/r6_" + name.replace("-", "_") + ".cpp"
        sim, _ = read(name + "-sim")
        ids = quirk_ids(sim)
        comments = set(tag_comment.findall((ROOT / tag_source).read_text(encoding="utf-8")))
        require(comments <= ids, f"{name} source markers missing from its simulation archive: {comments - ids}")
        for tag in ids:
            if tag in new or tag_source in actual.get(tag, set()):
                owners[tag].add(tag_source)
    for tag, paths in owners.items():
        require(paths and paths <= actual.get(tag, set()), f"{tag} missing historical or owning R6 source comment")
    return owners


def check_simulation_origin(name, sim, stamp, native):
    for key in ("baseline", "base_commit"):
        require(sim.get(key, BASE) == BASE, f"{name} simulation base commit")
    for key in ("original_report", "instruction_evidence"):
        if key in sim:
            require(sim[key] == f"docs/validation/r6-{name}-rea.json", f"{name} simulation source path")
    if "original_evidence" in sim:
        evidence = sim["original_evidence"]
        path = evidence.get("path") if isinstance(evidence, dict) else evidence
        require(path == f"docs/validation/r6-{name}-rea.json", f"{name} original evidence path")
    for key in ("original_report_sha256", "original_evidence_sha256", "source_report_sha256", "original_sha256"):
        if key in sim:
            require(sim[key] == stamp, name + " original evidence archive digest")
    for key in ("original_instruction_replays", "original_replays"):
        if key in sim:
            require(sim[key] == native, f"{name} simulation/original replay count")
    if "source_elf_sha256" in sim:
        require(sim["source_elf_sha256"] == R4["ORIGINALS"]["elf"], name + " ELF source")
    if name in ("z790-a", "z790-b"):
        source = sim["original" if name == "z790-a" else "source"]
        require(source["sha256"] == R4["ORIGINALS"]["elf"], "Z790 simulation ELF")
    if name == "wrx90-a":
        require(sim["source_sha256"] == R4["ORIGINALS"]["mbec"], "WRX90E simulation MBEC")
    if name == "x870e-a":
        require(sim["original_sources"] == {k: R4["ORIGINALS"][k] for k in ("smu", "mp5")}, "X870E firmware")
    if name in ("x870e-b", "wrx90-b"):
        evidence = sim["original_evidence"]
        source_keys = ({"capsule_sha256": "x870e_cap", "smu_sha256": "smu"} if name == "x870e-b"
                       else {"windows_pe_sha256": "windows", "linux_elf_sha256": "elf"})
        require(evidence["original_replays"] == native and all(
            evidence[k] == R4["ORIGINALS"][artifact] for k, artifact in source_keys.items()),
                f"{name} simulation firmware/application provenance")


def validate_tracks(args, images, marks, indexed):
    tracks = {}
    for name in TRACKS:
        d, od = read(name + "-rea")
        sim, sd = read(name + "-sim")
        require(sim.get("hardware_accessed") is False, name + " uses simulated sources")
        if "hardware_accessed" in d:
            require(d["hardware_accessed"] is False, name + " original simulation")
        native = original_count(name, d)
        original_ids, ids = quirk_ids(d), quirk_ids(sim)
        additional = {"trx50-b": {"tr5_fallback_amd_status_recheck_reissues_transfer"},
                      "x870e-a": {"x870e_mp5_temperature_selector_three_reads_reciprocal"}}.get(name, set())
        require(ids == original_ids | additional and not original_ids.intersection(additional),
                f"{name} original/model quirk mismatch: {original_ids ^ ids}")
        if additional:
            review, _ = read(name.split("-")[0] + "-adversarial")
            require(additional <= quirk_ids(review), f"{name} additional original witness missing")
        require(ids <= indexed and ids <= marks.keys(), f"{name} missing source/index ID: {ids - (indexed & marks.keys())}")
        regions = {source: ranges(images[source], table) for source, table in track_sources(name, d, images, args)}
        require(all(sum(s.values()) > 0 for s in regions.values()), name + " lacks original byte evidence")
        if name == "trx50-a":
            sym = d["source"]["coefficient_symbol"]
            raw = bytes.fromhex(sym["symbol_record"])
            off, text = number(sym["symbol_file_offset"]), number(sym["name_file_offset"])
            image = images["elf"].data
            require(image[off:off + len(raw)] == raw and struct.unpack_from("<Q", raw, 8)[0] == number(sym["rva"])
                    and image[text:text + len(sym["name"]) + 1] == sym["name"].encode() + b"\0"
                    and sym["section"] == "SHT_NOBITS", "ELF BSS symbol for TR5 vendor flag")
        if name == "x870e-a":
            cfg = d["configuration"]
            require(int.from_bytes(images["mp5"].read(number(cfg["parameter"]), 4), "little")
                    == number(cfg["firmware_image_word"]), "MP5 original K word")
        if name == "wrx90-b":
            require(sim["verification"]["matrix"]["sha256"] == d["getter_matrix"]["sha256"], "WRX90E FCH exhaustive matrix")
        check_simulation_origin(name, sim, od, native)
        fixtures = R5["fixture_hashes"](d, sim)
        references = {**file_references(d), **file_references(sim)}
        require(fixtures, name + " has no identified sample")
        subject = "r6_" + name.replace("-", "_")
        owned = (f"gui/core/{subject}.cpp", f"gui/core/{subject}.h")
        test = f"gui/tests/{subject}_core_test.cpp"
        verifier = "analysis/tools/check-r6-" + SIM_CHECKS[name] + ".py" if name in SIM_CHECKS else test
        if args.replayed_originals:
            fresh = args.replayed_originals / (name + "-rea.json")
            require(fresh.read_bytes().replace(b"\r\n", b"\n") ==
                    (REPORTS / f"r6-{name}-rea.json").read_bytes().replace(b"\r\n", b"\n"),
                    f"{name} independently replayed original differs")
        tracks[name] = dict(original_report_sha256=od, simulation_report_sha256=sd,
                            replay_sha256=repository_digest(TOOLS / f"replay-r6-{name}.py"),
                            original_replays=native, independent_simulated_cases=sim_count(name, sim),
                            checked_sources=regions, fixture_sha256=fixtures, referenced_file_sha256=references,
                            implementation_sha256={path: repository_digest(ROOT / path) for path in owned},
                            core_test=dict(path=test, sha256=repository_digest(ROOT / test)),
                            simulation_verifier=dict(path=verifier, sha256=repository_digest(ROOT / verifier)),
                            legacy_quirk={tag: sorted(marks[tag]) for tag in sorted(ids)})
    return tracks



def sim_count(track, d):
    if "simulated_by_category" in d:
        count, groups = d["simulated_core_cases"], d["simulated_by_category"]
    elif "independent_groups" in d:
        count, groups = d["independent_simulated_cases"], d["independent_groups"]
    elif track == "wrx90-b":
        t = d["verification"]
        count = t["independent_simulated_cases"]
        groups = dict(matrix=t["exhaustive_public_fch_sample_pairs"],
                      additional=t["additional_input_route_wait_edit_and_parser_cases"])
    elif track == "w790-a":
        count = d["independent_simulated_cases"]
        groups = dict(accepted=d["accepted_cases"], rejected=d["rejected_cases"])
    elif track == "w790-b":
        count = d["independent_simulated_cases"]
        groups = dict(accepted=d["standalone_valid_captures"], rejected=d["standalone_invalid_captures_rejected"])
    elif track == "w890-b":
        count = d["independent_simulated_cases"]
        # Native comparisons reuse some input captures from the standalone core test.
        groups = dict(core=d["core_unit"]["distinct_inputs"],
                      additional=d["original_comparisons"]["distinct_inputs"] - d["core_unit"]["inputs_also_in_matrix"])
    elif track == "trx50-b":
        t = d["simulation"]
        count, groups = t["independent_simulated_cases"], t["cases_by_group"]
        require(count == t["valid_simulated_cases"] + t["expected_rejections"], "TR5 accepted/rejected inputs")
    elif track == "z790-a":
        t = d["simulation"]
        count = t["independent_simulated_cases"]
        groups = dict(accepted=t["distinct_accepted"], rejected=t["distinct_expected_rejections"])
    elif track == "z790-b":
        t = d["simulation"]
        count, groups = d["independent_simulated_cases"], t["families"]
        require(count == t["valid"] + t["expected_rejections"] == t["passed"] and t["failed"] == 0,
                "Z790 B7 simulation results")
    else:
        raise ValueError(f"No independent input groups for {track}")
    require(all(isinstance(n, int) and n >= 0 for n in groups.values()) and sum(groups.values()) == count > 0,
            f"{track} independent simulated input groups")
    if track.startswith("x870e"):
        require(d["same_boot_verified"] is False and d["mp5_commit_verified"] is False, "Granite simulation provenance")
    return count


def central_evidence(images, args):
    shared, shared_hash = read("shared-rea")
    tool = runpy.run_path(str(TOOLS / "rea-r6-panel-view.py"))
    require(shared["hardware_accessed"] is False and shared["schema"] == "octool.r6.shared-rea.v1",
            "shared REA evidence schema or source")
    builder = runpy.run_path(str(TOOLS / "rea-tr5-panel-view.py"))
    builder["FUNCTIONS"].clear()
    builder["FUNCTIONS"]["tr5_mb2_refresh"] = (0x9CD670, 1)
    builder["FUNCTIONS"].update({name: (rva, 16) for name, rva in tool["ELF"].items()})
    builder["DATA"].clear()
    # Both builders consume only the input's bytes, including when the ELF came from its distribution ZIP.
    _, elf_manifest = builder["build"](SimpleNamespace(read_bytes=lambda: images["elf"].data))
    pe_builder = runpy.run_path(str(TOOLS / "rea-r5-panel-view.py"))
    pe_builder["WINDOWS_ANCHORS"].clear()
    pe_builder["WINDOWS_ANCHORS"].update(tool["WINDOWS"])
    _, pe_manifest, _ = pe_builder["windows_view"](args.windows)
    sections = {}
    for name in ("elf", "windows"):
        origin = images[name]
        rec = shared[name]
        manifest = elf_manifest if name == "elf" else pe_manifest
        hash_key = "source_elf_sha256" if name == "elf" else "source_pe_sha256"
        require(manifest[hash_key] == R4["ORIGINALS"][name], f"{name} REA input")
        for section in manifest["sections"]:
            rva = number(section.get("original_va", section.get("pe_rva")))
            require(digest(origin.read(rva, section["bytes"])) == section["sha256"], f"{name} REA page at {rva:#x}")
        tool["verify"](rec, origin, manifest, tool[name.upper()])
        sections[name] = dict(view_sha256=manifest["view_sha256"], source_sections=len(manifest["sections"]),
                              byte_windows=len(rec["anchors"]), decoded_anchors=sum(
                                  row["instruction"] is not None for row in rec["anchors"]),
                              procedure_instructions=len(rec["procedure"]["disassembly"]))
    sleigh, sleigh_hash = read("wrx90-sleigh")
    decoder = runpy.run_path(str(TOOLS / "check-r6-wrx90-sleigh.py"))
    if args.sleigh_logs:
        observations = {key: decoder["observations"](args.sleigh_logs / key / "decode.log")
                        for key in decoder["SITES"]}
    else:
        observations = {key: {number(r["code"]): (r["bytes"], r["instruction"]) for r in data["rows"]}
                        for key, data in sleigh["views"].items()}
    require(decoder["check_rows"](images["mbec"].data, args.wrx90_cap, observations) == sleigh,
            "8051 source windows or SLEIGH decoder receipt")
    return dict(shared_rea=dict(archive_sha256=shared_hash, provider=shared["provider"], sources=sections),
                wrx90_sleigh=dict(archive_sha256=sleigh_hash, provider=sleigh["provider"],
                                  sites={k: len(v) for k, v in observations.items()}))


def review_sources(name, d, images, args):
    if name == "boundary-w790-w890":
        sources = {k: dict(sha256=d[h], windows=d["source_windows"][k]) for k, h in (
            ("elf", "source_elf_sha256"), ("windows", "source_pe_sha256"))}
    elif name == "boundary-wrx90-trx50":
        sources = dict(d["originals"])
        require(sources.pop("wrx90_capsule")["sha256"] == R4["ORIGINALS"]["wrx90_cap"], "TR5 capsule identity")
    elif name == "w790-adversarial":
        sources = d["original_applications"]
    elif name == "w890-adversarial":
        sources = dict(elf=d["sources"]["elf"], windows=d["sources"]["pe"])
    elif name == "trx50-adversarial":
        sources = dict(elf=dict(sha256=d["source_elf_sha256"], windows=d["instruction_windows"]))
    elif name == "z790-adversarial":
        sources = dict(elf=d["source"])
    elif name == "x870e-adversarial":
        require(d["sources"]["bios_2503_sha256"] == R4["ORIGINALS"]["x870e_cap"], "X870E review capsule")
        sources = {k: d["sources"][k] for k in ("smu", "mp5")}
        for key, hdr in sources.items():
            require(hdr["listing_sha256"] == digest((args.study_dir / key / "smu-study.json").read_bytes()),
                    f"X870E review {key} original Ghidra listing")
    else:
        require(name == "wrx90-adversarial" and d["capsule_sha256"] == R4["ORIGINALS"]["wrx90_cap"],
                "WRX90E review capsule")
        sources = d["sources"]
    regions = {}
    for key, table in sources.items():
        require(table["sha256"] == R4["ORIGINALS"][key], f"{name} {key} original SHA-256")
        regions[key] = ranges(images[key], table)
        require(regions[key]["byte_windows"] > 0, f"{name} {key} missing original window")
    return regions


def review_counts(name, d):
    c = d.get("counts", {})
    if name == "w790-adversarial":
        native, public = len(d["cases"]), c["accepted"] + c["expected_rejections"]
        require(dict(Counter(s["group"] for s in d["cases"])) == c["original_groups"]
                and c["original_calls"] == native and all(SHA.fullmatch(s["input_sha256"]) for s in d["cases"])
                and c["public_captures"] == public, "W790 adversarial cases")
    elif name == "w890-adversarial":
        native = sum(c[k] for k in ("elf_board_refresh", "elf_rail_buttons", "pe_rail_writers", "elf_mc_buttons"))
        ctor = sum(c[k] for k in ("board_constructors", "mixed_elf_constructors", "uniform_pe_constructors"))
        public = len(d["cases"])
        require(native == c["original_actions"] and ctor == c["original_constructors"]
                and public == c["decoded"] + c["expected_rejections"] == c["public_captures"]
                and len(d["rail_observations"]) == c["elf_rail_buttons"], "W890 four independent original parents")
        native += ctor
    elif name == "wrx90-adversarial":
        public = len(d["rows"])
        native = sum(not r["expected_rejection"] for r in d["rows"])
        require(dict(Counter(r["category"] for r in d["rows"])) == c["per_category"]
                and sum(r["fields_checked"] for r in d["rows"]) == c["compared_fields"]
                and (native, public) == (c["original_observations"], c["public_captures"]), "WRX90E review cases")
    elif name == "trx50-adversarial":
        g = d["original_counts"]
        public, native = sum(d["public_input_counts"].values()), sum(g.values())
        require((native, public) == (d["original_replays"], d["public_captures"]) and d["same_process"]
                and len(d["amd_status_samples"]) == g["amd_status_primitive_runs"]
                and len(d["fallback_sequences"]) + len(d["main_window_sequences"]) == d["independent_sequences"],
                "TRX50 status-poll and chained panel cases")
    elif name == "z790-adversarial":
        native = sum(r["original_calls"] for r in d["cases"].values())
        public = len(d["cases"])
        require(sum(bool(r["observed"].get("rejected")) for r in d["cases"].values())
                == c["expected_public_rejections"] and (native, public) == (c["original_scenarios"], c["public_captures"]),
                "Z790 instruction runs, public captures and rejections")
    elif name == "x870e-adversarial":
        n = [len(d[k]) for k in ("context_cases", "model_cases", "service_cases")]
        require(n == [c[k] for k in ("context_sequences", "receiver_rebuild_sequences", "mixed_common_service_sequences")]
                and d["same_boot_verified"] is False and d["mp5_commit_verified"] is False, "X870E review scopes")
        public = sum(v for k, v in d["public"].items() if k != "public_calls")
        native = sum(n)
        require(native == c["original_scenarios"] and public == d["public"]["public_calls"]
                and any(0x3D800000 in row["output"]["selected_temperature_words"] for row in d["model_cases"]),
                "X870E file counts and temperature selector witness")
    elif name == "boundary-w790-w890":
        native, public = sum(c["original_by_group"].values()), sum(c["native_public_by_group"].values())
        require(native == c["original_total"] and c["native_public_total"] == public
                and public == c["native_public_usable"] + c["native_public_rejected"]
                and c["cross_rail_triplets"] == len(d["same_rail_controls"])
                and c["same_lineEdit5_triplets"] == len(d["lineEdit5_owners"])
                and c["shared_device_sequences"] == len(d["interleaved_devices"])
                and c["cli_vectors"] == len(d["cli_cases"]), "workstation rail/window ownership sequences")
    else:
        require(name == "boundary-wrx90-trx50", "unknown R6 review " + name)
        p = d["public_checks"]
        native = sum(d["original_scenario_counts"].values())
        public = sum(g["accepted"] + g["rejected"] for g in p["groups"].values())
        require(native == d["original_scenarios"] and public == p["total"] == d["public_captures"]
                and p["mixed_sequence_lengths"] == [30, 30, 30] and p["same_process_full_result_pairs"] > 0,
                "TR5 shared and fallback window board boundaries")
    require(native > 0 and public > 0, name + " empty review")
    return native, public


def validate_reviews(args, images, marks):
    results = {}
    scripts = {"boundary-w790-w890": "workstation-boundaries", "boundary-wrx90-trx50": "tr5-board-boundaries"}
    for name in REVIEWS:
        d, stamp = read(name)
        require(d["hardware_accessed"] is False, name + " hardware access")
        ids = quirk_ids(d)
        require(ids <= marks.keys(), name + " unaccounted quirk " + str(ids - marks.keys()))
        native, public = review_counts(name, d)
        source = TOOLS / ("check-r6-" + scripts.get(name, name) + ".py")
        fixtures = R5["fixture_hashes"](d)
        if name == "x870e-adversarial":
            for fixture, stamp_expected in d["sources"]["hob_sha256"].items():
                path = "analysis/fixtures/" + fixture
                require(Path(fixture).name == fixture and Path(fixture).suffix == ".hob"
                        and repository_digest(ROOT / path) == stamp_expected, "X870E original HOB fixture " + fixture)
                fixtures[path] = stamp_expected
        results[name] = dict(report_sha256=stamp, verifier_sha256=repository_digest(source),
                             original_scenarios=native, public_captures=public,
                             checked_sources=review_sources(name, d, images, args),
                             fixture_sha256=dict(sorted(fixtures.items())), referenced_file_sha256=file_references(d),
                             legacy_quirk={tag: sorted(marks[tag]) for tag in sorted(ids)})
    return results


def build(args):
    old, new = ledger()
    active = set().union(*(quirk_ids(read(name)[0]) for name in
                           [*(key + "-sim" for key in TRACKS), *REVIEWS]))
    require(active - old == new, "R6 index and original/simulated markers differ: " + str((active - old) ^ new))
    marks = scoped_annotations(new, active)
    images = originals(args)
    tracks = validate_tracks(args, images, marks, old | new)
    reviews = validate_reviews(args, images, marks)
    central = central_evidence(images, args)
    all_fixtures = {path for record in (*tracks.values(), *reviews.values()) for path in record["fixture_sha256"]}
    # Scope this set to the round so adding a later round cannot change an R6 receipt.
    delivered_fixtures = {path.relative_to(ROOT).as_posix() for path in (ROOT / "analysis/fixtures").glob("r6-*")
                          if path.is_file()}
    require(delivered_fixtures <= all_fixtures, "unwitnessed R6 fixture " + str(delivered_fixtures - all_fixtures))
    totals = {}
    for label, group in (("tracks", tracks), ("reviews", reviews)):
        windows = [r for record in group.values() for r in record["checked_sources"].values()]
        totals[label] = {field: sum(r[field] for r in windows) for field in windows[0]}
    return dict(schema="octool.r6.evidence-audit.v1", baseline=BASE, implementation_commit=IMPLEMENTATION,
                implementation_tree=IMPLEMENTATION_TREE, hardware_accessed=False,
                original_sha256={k: digest(v.data) for k, v in sorted(images.items())},
                digest_scope="Originals and binary fixtures use their exact file bytes. Repository text uses LF.",
                tracks=tracks, reviews=reviews, central_evidence=central,
                new_legacy_quirks=sorted(new), reaffirmed_legacy_quirks=sorted(active & old),
                totals=dict(original_track_replays=sum(x["original_replays"] for x in tracks.values()),
                            independent_simulated_cases=sum(x["independent_simulated_cases"] for x in tracks.values()),
                            independent_review_originals=sum(x["original_scenarios"] for x in reviews.values()),
                            independent_review_public_captures=sum(x["public_captures"] for x in reviews.values()),
                            checked_windows=totals, unique_fixture_paths=len(all_fixtures),
                            round_fixture_paths=len(delivered_fixtures), new_legacy_quirks=len(new),
                            reaffirmed_legacy_quirks=len(active & old), active_legacy_quirks=len(active)),
                count_scope="Main-track original runs, independent simulated inputs, and the eight review suites are "
                            "counted separately. Public captures include accepted inputs and expected rejections. "
                            "Compiler repeats, CLI, GUI and supplemental comparisons are recorded separately. Each "
                            "source window, its nested instruction rows and its span digest have distinct counters.")


def arguments():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", type=Path, help="original ELF; otherwise extracted in memory from --linux-zip")
    parser.add_argument("--linux-zip", type=Path, default=ROOT / "dist/octool-linux.zip")
    parser.add_argument("--windows", type=Path, default=ROOT.parent / "octool-windows/Tool.exe")
    parser.add_argument("--qt-core", type=Path, help="original Qt5Core.dll; defaults to its location beside Tool.exe")
    parser.add_argument("--firmware-dir", type=Path, default=ROOT / "build/firmware-input")
    parser.add_argument("--study-dir", type=Path, default=ROOT / "build/firmware-evidence")
    parser.add_argument("--wrx90-cap", type=Path, default=ROOT.parent / "BIOS-Parametrorum-Praedefinitorum"
                        / "bios_raw/asus-pro-ws-wrx90e-sage-se/Pro-WS-WRX90E-SAGE-SE-ASUS-1405.CAP")
    parser.add_argument("--sleigh-logs", type=Path, help="directory containing fresh common/bank7 decoder logs")
    parser.add_argument("--replayed-originals", type=Path, help="directory of independently regenerated TRACK-rea.json files")
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    args = parser.parse_args()
    if args.qt_core is None:
        args.qt_core = args.windows.with_name("Qt5Core.dll")
    return args


def main():
    args = arguments()
    result = build(args)
    if args.check:
        require(json.loads(args.check.read_bytes()) == result, "Archived R6 evidence audit differs")
    if args.output:
        args.output.write_bytes((json.dumps(result, indent=2, ensure_ascii=False) + "\n").encode("utf-8"))
    counts = result["totals"]
    print(f"Verified {len(result['tracks'])} tracks and {len(result['reviews'])} independent reviews. "
          f"{counts['original_track_replays']} original runs, {counts['independent_simulated_cases']} simulated "
          f"inputs, {counts['new_legacy_quirks']} new quirk IDs.")


if __name__ == "__main__":
    main()

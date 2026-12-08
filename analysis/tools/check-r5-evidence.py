#!/usr/bin/env python3
"""Audit R5 source bytes, replay counts, fixtures, platform boundaries and quirk witnesses."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import runpy
import zlib


ROOT = Path(__file__).resolve().parents[2]
TOOLS = ROOT / "analysis/tools"
REPORTS = ROOT / "docs/validation"
R4 = runpy.run_path(str(TOOLS / "check-r4-evidence.py"))
PLATFORMS = ("w790", "w890", "wrx90", "trx50", "z790", "x870e")
TRACKS = [f"{platform}-{letter}" for platform in PLATFORMS for letter in ("a", "b")]
REVIEWS = [name + "-adversarial" for name in PLATFORMS] + [
    "boundary-w790-w890", "boundary-wrx90-trx50"]
FIXTURE = re.compile(r"analysis/fixtures/[\w.+-]+\.(?:json|bin|pm|hoblist|hob|apob|qz)\b")
HEX = re.compile(r"[a-f0-9]{64}")
QUIRK = re.compile(r"[a-z][a-z0-9]+(?:_[a-z0-9]+)+")


def require(condition, detail):
    if not condition:
        raise ValueError(detail)


def digest(data):
    return hashlib.sha256(data).hexdigest()


def read(name):
    data = (REPORTS / ("r5-" + name + ".json")).read_bytes()
    return json.loads(data), digest(data.replace(b"\r\n", b"\n"))


def number(value):
    return int(value, 0) if isinstance(value, str) else value


def verify_ranges(image, section):
    """Use only explicitly identified source subtrees; simulated addresses are not file RVAs."""
    windows = spans = 0
    for key, item in R4["records"](section):
        address = item.get("rva", item.get("elf_rva", item.get("pe_rva")))
        if address is None and re.fullmatch(r"0x[0-9a-f]+", key):
            address = key
        if address is None:
            continue
        at = number(address)
        if "va" in item:
            require(number(item["va"]) == image.base + at, f"{image.name} VA at {at:#x}")
        data = item.get("bytes")
        if "bytes_at_start" in item:
            prefix = bytes.fromhex(item["bytes_at_start"])
            require(prefix and image.read(at, len(prefix)) == prefix, f"{image.name} prefix at {at:#x}")
            windows += 1
        size = item.get("size", item.get("length"))
        expected = item.get("code_sha256") or item.get("sha256")
        if "end_exclusive" in item:
            size = number(item["end_exclusive"]) - at
        if isinstance(data, int):
            size = data
        if isinstance(data, str):
            raw = bytes.fromhex(data)
            require(raw and image.read(at, len(raw)) == raw, f"{image.name} bytes at {at:#x}")
            if size is not None:
                require(size == len(raw), f"{image.name} window size at {at:#x}")
            size = len(raw)
            windows += 1
            if "target_rva" in item:
                if len(raw) == 5 and raw[0] in (0xe8, 0xe9):
                    target = at + 5 + int.from_bytes(raw[1:], "little", signed=True)
                else:
                    require(len(raw) == 8, f"Unrecognized target encoding at {at:#x}")
                    target = int.from_bytes(raw, "little") - image.base
                require(target == number(item["target_rva"]), f"Wrong target at {at:#x}")
        if expected and size is not None:
            require(size > 0 and digest(image.read(at, size)) == expected, f"{image.name} SHA-256 at {at:#x}")
            spans += 1
    return windows, spans


def artifact_tables(track, d, sources):
    if track == "w790-a":
        for name in ("elf", "windows"):
            header = d["originals"][name]
            yield name, header["sha256"], [header, d["bindings"][name], d["instruction_windows"][name],
                                           d["bindings"]["widgets"] if name == "elf" else []]
    elif track == "w790-b":
        for name in ("elf", "windows"):
            yield name, d[name]["sha256"], d[name]
    elif track in ("trx50-a", "wrx90-b"):
        for role, header in d.get("sources", d.get("originals")).items():
            yield ("elf" if role == "linux" else "windows"), header["sha256"], header
    elif track == "wrx90-a":
        header = d["source"]
        require(header["capsule_sha256"] == R4["ORIGINALS"]["wrx90_cap"] and
                header["common_code_sha256"] == digest(sources["mbec"].data[:65536]), "WRX90E capsule/common CODE")
        yield "mbec", header["mbec_sha256"], header["instruction_anchors"]
    elif track == "x870e-a":
        require(d["capsule_sha256"] == R4["ORIGINALS"]["x870e_cap"], "X870E capsule")
        for name in ("smu", "mp5"):
            rows = [entry for entry in d["verified_instruction_windows"] if entry["image"] == name]
            yield name, d["sources"][name]["sha256"], rows
    elif track == "x870e-b":
        for name in ("smu", "mp5"):
            header = d["sources"][name]
            yield name, header["sha256"], header
    else:
        yield "elf", d.get("source_elf_sha256", d.get("source_sha256")), d


def native_count(track, d):
    if track == "w790-a":
        return 2 * sum(len(d[key]) for key in ("panel_cases", "port_cases", "port_to_display_cases"))
    if track == "w790-b":
        require(set(d["ordered_trace_sha256"]) == set(d["counts"]), "W790 combined trace groups")
        return sum(d["counts"].values())
    if track == "w890-a":
        return d["constructor_replays"] + len(d["cases"])
    if track == "w890-b":
        return 2 * len(d["constructor_pairs"]) + sum(len(d[k]) for k in (
            "motherboard_cases", "independent_dialog_cases", "independent_vmin_cases"))
    if track == "wrx90-a":
        return sum(d["replay"]["counts"].values())
    if track == "wrx90-b":
        return (2 * len(d["enable_linux_pe_pairs"]) + 1 + len(d["linux_dispatch"]) +
                len(d["windows_constructor"]) + len(d["windows_apply_bclk"]))
    if track == "trx50-a":
        return (2 * sum(len(d[k]) for k in ("constructor_cases_both", "cases", "extreme_input_cases")) +
                len(d["menu_cases"]) + len(d["windows_menu"]["cases"]))
    if track == "trx50-b":
        return len(d["original_routes"]) + len(d["cases"])
    if track == "z790-a":
        return len(d["cases"]) + 2 * len(d["dual_source"])
    if track == "z790-b":
        require(len(d["constructor_options"]) == 19, "Z790 constructor control count")
        return len(d["menu_routes"]) + 1 + len(d["cases"]) + len(d["independent_report_cases"])
    if track == "x870e-a":
        return sum(v for k, v in d["replay_case_counts"].items() if k != "total")
    return d["counts"]["smu_senders"] + d["counts"]["mp5_receives"]


def original_claim(track, d):
    if track == "w890-a":
        return d["case_count"] + d["constructor_replays"]
    if track == "wrx90-a":
        return d["replay"]["original_scenarios"]
    if track == "z790-a":
        return d["counts"]["native_executions"]
    for key in ("case_count", "original_instruction_case_count", "original_instruction_cases", "cases_passed",
                "original_instruction_replays"):
        if key in d:
            return d[key]
    for key in ("case_counts", "executed", "replay_case_counts"):
        if key in d:
            return d[key]["total"]
    raise ValueError("No original count for " + track)


def fixture_hashes(*reports):
    paths = {}
    def register(name, expected=None):
        file = ROOT / name
        if name not in paths:
            data = file.read_bytes()
            if file.suffix == ".json":
                data = data.replace(b"\r\n", b"\n")
            paths[name] = digest(data)
        if expected is not None:
            require(paths[name] == expected, f"Wrong fixture hash for {name}")

    def visit(item):
        if isinstance(item, str):
            for name in FIXTURE.findall(item):
                register(name)
        elif isinstance(item, list):
            for child in item:
                visit(child)
        elif isinstance(item, dict):
            for key, child in item.items():
                if FIXTURE.fullmatch(key):
                    expected = child if isinstance(child, str) and HEX.fullmatch(child) else None
                    register(key, child.get("sha256") if isinstance(child, dict) else expected)
                if key in ("path", "file") and isinstance(child, str):
                    location = child
                    if not location.startswith("analysis/fixtures/") and "/" not in location:
                        location = "analysis/fixtures/" + location
                    if FIXTURE.fullmatch(location) and (ROOT / location).is_file():
                        register(location, item.get("fixture_sha256", item.get("sha256")))
                visit(child)
    visit(list(reports))
    return dict(sorted(paths.items()))


def identifiers(items):
    result = {value["id"] if isinstance(value, dict) else value for value in items}
    require(all(isinstance(name, str) and QUIRK.fullmatch(name) for name in result), "Invalid quirk identifier")
    return result


def annotations():
    markers = {}
    for path in sorted((ROOT / "gui/core").glob("*")):
        if path.suffix not in (".cpp", ".h"):
            continue
        for line in path.read_text(encoding="utf-8").splitlines():
            if "//" in line and "legacy_quirk" in line:
                comment = line.split("//", 1)[1]
                for name in QUIRK.findall(comment):
                    markers.setdefault(name, set()).add(path.relative_to(ROOT).as_posix())
    return markers


def cross_check(track, d, sim, sources):
    if track == "wrx90-a":
        scope = d["scope"]
        require(not scope["hardware_measured"] and all(scope[k] is None for k in (
            "elapsed_service_time", "actual_timer_input_hz", "physical_pin", "identified_pwm_or_dac",
            "raw_to_physical_units")), "WRX90E physical evidence boundary")
        require(d["replay"]["counts"]["phase_byte_sweep"] == 256, "WRX90E service phase coverage")
        original = sim["original_differential"]
        require(sum(original["by_category"].values()) == original["scenarios"] <= native_count(track, d),
                "WRX90E original/model paired subset count")
    elif track == "w790-b":
        require(sim["paired_by_group"] == d["counts"] and
                sim["ordered_original_trace_sha256"] == d["ordered_trace_sha256"], "W790 combined trace digests")
    elif track == "wrx90-b":
        require(d["qt_clock_boundary"]["sha256"] == digest(sources["qtcore"].data), "Original Qt5Core.dll")
    elif track in ("x870e-a", "x870e-b"):
        require(d["same_boot_verified"] is False, "Granite pair provenance")
        if track == "x870e-a":
            require(d["row8"]["physical_unit_verified"] is False and
                    d["common_295"]["physical_power_source_verified"] is False, "Granite physical boundaries")
            return
        require(sim["same_boot_verified"] is False and sim["mp5_commit_verified"] is False and
                d["mp5_commit_verified"] is False, "Curve Shaper comparison provenance")
        f = sim["fixture"]
        packed = (ROOT / f["smu_local_qcompress"]).read_bytes()
        raw = zlib.decompress(packed[4:])
        require(len(raw) == int.from_bytes(packed[:4], "big") == f["smu_local_raw_bytes"] and
                digest(raw) == f["smu_local_raw_sha256"] == d["fixture"]["local_sha256"],
                "Source SMU save-area fixture")
        require(digest((ROOT / f["mp5_file"]).read_bytes()) == f["mp5_sha256"] ==
                d["fixture"]["torn_mp5_sha256"], "MP5 partial capture")
        hob = sim["descriptor_hob"]
        paths = FIXTURE.findall(hob["cli"])
        for ext, field in ((".apob", "container_sha256"), (".hoblist", "hob_sha256")):
            file, = [path for path in paths if path.endswith(ext)]
            require(digest((ROOT / file).read_bytes()) == hob[field], "APOB/HOB capture digest")
        result = hob["shared_core_result"]
        require(result["same_boot_verified"] is False and result["pointer_dereferenced"] is False and
                result["descriptor_prefix"]["pointer"] is None, "Incomplete descriptor pointer provenance")


def simulation_count(track, d):
    if track == "w790-b":
        return sum(group["standalone_valid_captures"] + group["standalone_invalid_captures_rejected"]
                   for group in (d, d["full_second_apply"]))
    if track == "wrx90-a":
        count, groups = d["simulated_core_cases"], d["simulated_by_category"]
    elif track == "wrx90-b":
        values = d["verification"]
        count = values["independent_simulated_cases"]
        require(all(r["passed"] == count for r in values["host_runs"]), "WRX90E B compiler results")
        return count
    elif track == "w890-a":
        test = d["test"]
        count, groups = test["unique_simulated_cases"], test["cases_by_group"]
    elif track == "w890-b":
        groups = dict(d["simulation"]["counts"])
        count = groups.pop("total")
    elif track == "trx50-a":
        count, groups = d["mock_cases"], d["case_counts"]
    elif track == "x870e-a":
        values = d["simulations"]
        count = values["total"]
        require(values["windows_msvc_19_44_35230_W4_WX"] == count and
                values["windows_llvm_mingw_clang_23_1_7_strict"] == count, "X870E A compiler results")
        groups = {k: v for k, v in values.items() if k != "total" and not k.startswith(("windows_", "existing_"))}
    elif track == "x870e-b":
        values = d["simulation"]
        count = values["passed"]
        groups = {k: values[k] for k in ("shaper_cases", "hob_cases")}
    elif track == "z790-a":
        count, groups = d["simulation"]["cases_per_compiler"], d["simulation"]["cases"]
    else:
        values = d.get("tests", d.get("simulation"))
        count = values["passed"]
        groups = values.get("groups", values.get("by_group", values.get("families")))
        require(values.get("failed", 0) == 0, f"{track} test failure")
    require(isinstance(groups, dict) and count == sum(groups.values()) and count > 0,
            f"{track} simulation category counts")
    return count


def report_track(track, sources, markers, indexed, args):
    original, original_hash = read(track + "-rea")
    sim, sim_hash = read(track + "-sim")
    expected_ids = identifiers(original["legacy_quirk"])
    observed_ids = identifiers(sim["legacy_quirk"])
    # This report also names two R4 IDs. The R5 original records the same cases
    # by input name, without duplicating the inherited IDs in its quirk section.
    if track == "w790-a":
        cases = {entry["case"]: entry for entry in original["panel_cases"]}
        require(cases["bad_nonempty"]["labels_26_27_46_47"][:2] == [0, 0] and
                cases["write_old_page"]["labels_26_27_46_47"][:2] == [291, 55], "W790 A inherited witnesses")
        expected_ids |= {"nonempty_invalid_edit_writes_zero", "w790_ocp_rejected_select_uses_prior_page"}
    if observed_ids - expected_ids and track in ("w790-a", "w790-b", "w890-b", "x870e-b"):
        reviewer, _ = read(track.split("-")[0] + "-adversarial")
        expected_ids |= observed_ids & identifiers(reviewer["legacy_quirk"])
    require(expected_ids == observed_ids, f"{track} quirk IDs differ: {expected_ids ^ observed_ids}")
    for name in observed_ids:
        require(name in indexed and name in markers, f"{track} missing quirk index or source marker: {name}")
    artifacts = {}
    for name, identity, table in artifact_tables(track, original, sources):
        require(identity == R4["ORIGINALS"][name], f"{track} wrong original {name}")
        if track.startswith("x870e"):
            info = original["sources"][name]
            listing = args.study_dir / name / "smu-study.json"
            require(digest(listing.read_bytes()) == info.get("listing_sha256", info.get("ghidra_listing_sha256")),
                    f"{track} {name} Ghidra listing")
        windows, spans = verify_ranges(sources[name], table)
        require(windows + spans > 0, f"{track} unchecked {name} original")
        artifacts[name] = dict(byte_windows=windows, span_digests=spans)
    cross_check(track, original, sim, sources)
    count = native_count(track, original)
    require(count == original_claim(track, original) and count > 0, f"{track} original replay count")
    for obj in (sim.get("original_evidence"), sim.get("reference_replay"), sim.get("original")):
        if isinstance(obj, dict) and obj.get("path") == f"docs/validation/r5-{track}-rea.json" and "sha256" in obj:
            require(obj["sha256"] == original_hash, f"{track} simulation reference digest")
    for key in ("source_evidence_sha256", "source_report_sha256"):
        if key in sim:
            require(sim[key] == original_hash, f"{track} cited original digest")
    return dict(original_report_sha256=original_hash, simulation_report_sha256=sim_hash,
                original_replays=count, independent_simulated_cases=simulation_count(track, sim), checked_sources=artifacts,
                fixture_sha256=fixture_hashes(original, sim),
                legacy_quirk={name: sorted(markers[name]) for name in sorted(expected_ids)})


def shared_rea(sources):
    data, report_hash = read("shared-rea")
    firmware = data["wrx90_firmware_scope"]
    require(data["hardware_accessed"] is False and
            firmware["common_code_sha256"] == digest(sources["mbec"].data[:65536]) and
            firmware["windows_rea_ghidra_raw_8051"] == "target_format_unsupported", "REA provider scope")
    result = dict(report_sha256=report_hash, windows_provider_scope=data["windows_provider_scope"],
                  firmware_provider_scope=firmware)
    for name, manifest_name, anchors_name, position in (
            ("elf", "view", "anchors", "original_va"), ("windows", "windows_view", "windows_anchors", "pe_rva")):
        image = sources[name]
        manifest, anchors = data[manifest_name], data[anchors_name]
        require(manifest["source_" + ("pe" if name == "windows" else name) + "_sha256"] ==
                R4["ORIGINALS"][name], f"{name} view original")
        for region in manifest["sections"]:
            require(digest(image.read(number(region[position]), region["bytes"])) == region["sha256"],
                    f"{name} sparse view source page")
        windows, _ = verify_ranges(image, anchors)
        require(windows == len(anchors) and windows > 0, name + " REA anchors")
        for anchor in anchors:
            require(re.fullmatch(r"ev_[0-9a-f]{64}", anchor["read_bytes_evidence"]), "REA byte evidence ID")
            if anchor.get("listing_status") == "decoded":
                require(anchor["listing_instruction"], "Decoded instruction missing")
                if "listing_bytes" in anchor:
                    require(bytes.fromhex(anchor["bytes"]).startswith(bytes.fromhex(anchor["listing_bytes"])),
                            "Decoded instruction differs from original")
                require(re.fullmatch(r"ev_[0-9a-f]{64}", anchor["listing_evidence"]), "REA listing evidence ID")
            else:
                require(not anchor.get("listing_instruction"), "Instruction attributed to an unavailable listing")
        result[name] = dict(view_sha256=manifest["view_sha256"], source_sections=len(manifest["sections"]),
                            byte_windows=windows, decoded=sum(a.get("listing_status") == "decoded" for a in anchors))
    return result


def w790_page_matrix(sources):
    report, report_hash = read("w790-a-pages")
    sim, _ = read("w790-a-sim")
    require(report_hash == sim["loadline_page_replay"]["sha256"] and report["hardware_accessed"] is False,
            "W790 load-line page report")
    windows = {}
    for key, role, field in (("elf", "linux", "original_elf_sha256"), ("windows", "windows", "original_pe_sha256")):
        require(report[field] == R4["ORIGINALS"][key], f"W790 page matrix {key} digest")
        n, spans = verify_ranges(sources[key], report["instruction_windows"][role])
        require(n and n == len(report["instruction_windows"][role]), f"W790 page matrix {key} source bytes")
        windows[key] = dict(byte_windows=n, span_digests=spans)
    rows = report["rows"]
    require(len(rows) == report["cases_per_build"] and 2 * len(rows) == report["original_cases"] and
            report["both_builds_match"] is True and {(r["initial"], r["mask"]) for r in rows} ==
            {(initial, mask) for initial in range(2) for mask in range(16)}, "W790 page matrix coverage")
    require(digest(json.dumps(rows, separators=(",", ":")).encode()) == report["canonical_rows_sha256"],
            "W790 page matrix digest")
    for row in rows:
        pages = []
        current = row["initial"]
        for bit, requested in enumerate(row["requested"]):
            if row["mask"] & (1 << bit):
                current = requested
            pages.append(current)
        require(row["requested"] == [0, 0, 0, 1] and row["actual_pages"] == pages, "W790 simulated page latch")
    require(report["witness"] in rows and report["witness"]["displays"] == [2, 1, 564, 564],
            "W790 load-line page witness")
    return dict(report_sha256=report_hash, checked_sources=windows, original_replays=report["original_cases"],
                legacy_quirk=sorted(identifiers(report["legacy_quirk"])))


def review_report(name, sources, all_ids):
    d, report_hash = read(name)
    require(d.get("hardware_accessed") is False, name + " hardware-access declaration")
    windows = {}

    def check(key, table):
        count, spans = verify_ranges(sources[key], table)
        require(count + spans > 0, f"{name} has no byte windows for {key}")
        windows[key] = {"byte_windows": count, "span_digests": spans}

    identity_keys = {"source_elf_sha256": "elf", "original_elf_sha256": "elf", "elf_sha256": "elf",
                     "source_pe_sha256": "windows", "windows_sha256": "windows",
                     "wrx90e_capsule_sha256": "wrx90_cap", "mbec_sha256": "mbec"}
    for field, key in identity_keys.items():
        if field in d:
            require(d[field] == R4["ORIGINALS"][key], f"{name} {key} digest")
    if name == "boundary-w790-w890":
        for key in ("elf", "windows"):
            check(key, d["source_windows"][key])
        pe = sources["windows"]
        for record in d["pe_rtti"].values():
            at = number(record["ctor_vtable_lea_rva"])
            instruction = pe.read(at, 7)
            vtable = number(record["vtable_rva"])
            require(instruction[:3] == b"\x48\x8d\x05" and
                    at + 7 + int.from_bytes(instruction[3:], "little", signed=True) == vtable,
                    f"RTTI vtable reference at {at:#x}")
            locator = int.from_bytes(pe.read(vtable - 8, 8), "little") - pe.base
            descriptor = int.from_bytes(pe.read(locator + 12, 4), "little")
            label = record["name"].encode("ascii") + b"\0"
            require(descriptor == number(record["type_descriptor_rva"]) and
                    pe.read(descriptor + 16, len(label)) == label, "RTTI type descriptor")
        windows["windows"]["rtti_type_names"] = len(d["pe_rtti"])
        counts = d["counts"]
        require(sum(counts["native_public_by_group"].values()) == counts["native_public_total"] and
                sum(v for k, v in counts.items() if k.startswith("original_") and k != "original_total") ==
                counts["original_total"] and
                len(d["menu"]) == counts["original_menu_elf"] == counts["original_menu_windows"],
                "W790/W890 boundary counts")
    elif name == "boundary-wrx90-trx50":
        for key, region in (("elf", "elf_menu"), ("windows", "pe_menu")):
            check(key, d[region])
        require(sum(d["original_scenario_counts"].values()) == d["original_scenarios"] and
                sum(d["public_capture_counts"].values()) == d["public_captures"], "TR5 boundary counts")
        counts = dict(original=d["original_scenario_counts"], public=d["public_capture_counts"])
    elif name == "wrx90-adversarial":
        values = d["sources"]
        require(values["elf"] == R4["ORIGINALS"]["elf"] and values["windows"] == R4["ORIGINALS"]["windows"] and
                values["capsule"] == R4["ORIGINALS"]["wrx90_cap"] and
                values["mbec_common"] == digest(sources["mbec"].data[:65536]), name + " originals")
        for role, key in (("8051", "mbec"), ("elf_rva", "elf"), ("pe_rva", "windows")):
            check(key, [{"rva": va, "bytes": data} for va, data in d["original_instruction_bytes"][role].items()])
        counts = d["counts"]
    elif name == "x870e-adversarial":
        for filename, key in (("ProArt-X870E-CREATOR-WIFI-ASUS-2503.CAP", "x870e_cap"),
                              ("smu-62-54-body.bin", "smu"), ("mp5-62-54-body.bin", "mp5")):
            require(d["sources_sha256"][filename] == R4["ORIGINALS"][key], f"{name} {key} digest")
        for role, provider in d["providers"].items():
            key = "dxe_" + role
            require(provider["sha256"] == R4["ORIGINALS"][key], f"{name} {key} digest")
            check(key, provider["instructions"])
        require(d["same_boot_verified"] is False and d["mp5_commit_verified"] is False and
                sum(len(row["cases"]) for row in d["providers"].values()) == d["counts"]["dxe_original_calls"] and
                len(d["prefixes"]) == d["counts"]["paired_capture_prefixes"], "X870E prefix controls")
        counts = d["counts"]
    elif name == "w790-adversarial":
        for key in ("elf", "windows"):
            anchors = d["instruction_anchors"][key]
            check(key, anchors)
            abi = "pe" if key == "windows" else "elf"
            require({d["slot_rvas"][abi + "_" + label] for label in ("apply", "refresh")} <=
                    {entry["rva"] for entry in anchors}, "W790 slot entry windows")
        oracle = d["public_capture_oracle"]
        joint = read("w790-b-sim")[0]["full_second_apply"]
        nominal = d["witnesses"]["nominal"]
        require([int(label) for label in nominal["labels"]] == joint["nominal_displays"] and
                [step[3] for step in nominal["trace"] if step[:3] == ["write", 0xbe, 0x28]] == [0, 0] and
                [step[3] for step in nominal["trace"] if step[:3] == ["write", 0xbe, 0xf2]] == [0, 1],
                "W790 eight-edit combined path")
        cutoff = d["return_prefix_7_native_high_byte"]
        witness = d["witnesses"][cutoff["case"]]
        require(witness["notice"] is True and witness["status"] == "waiting" and
                witness["labels"] == ["old-" + str(n) for n in (24, 25, 26, 27, 44, 45, 46, 47)] and
                witness["trace"][-1] == ["waiting", 7, 0xbc, 0x46, 1], "W790 eighth word cutoff")
        for key in ("elf", "windows"):
            case = cutoff[key]
            require((case["address"], case["page"], case["command"], case["low_byte_supplied"]) ==
                    (0xbc, 1, 0x46, 0x22) and case["native_ec"]["word"] is None and
                    case["native_ec"]["payload_banks_and_registers"] == [[0, 4], [0, 5]],
                    "W790 eighth word missing high byte on " + key)
        require(d["original_cases_total"] == 2 * d["original_cases_per_build"] == oracle["expected_captures"] and
                oracle["action"] == joint["action"] and HEX.fullmatch(oracle["expected_fields_sha256"]) and
                d["embedded_original_port_path_executions"] <= d["original_cases_total"], "W790 joint result counts")
        counts = dict(original=d["original_cases_total"], public_comparisons=oracle["expected_captures"],
                      ordered_fields=oracle["expected_ordered_fields"],
                      embedded_original_port_paths=d["embedded_original_port_path_executions"])
    elif name == "trx50-adversarial":
        for key, role in (("elf", "linux"), ("windows", "windows")):
            require(d["source_sha256"][role] == R4["ORIGINALS"][key], f"{name} {key} digest")
            check(key, d["instruction_anchors"][role])
        require(len(d["manual"]) == d["manual_sessions"] and
                sum(row["calls"] for row in d["manual"]) == d["original_manual_slot_calls"] and
                len(d["routing_preconditions"]) == d["baseline_menu_replays"] and
                len(d["loadline"]) == d["original_loadline_button_calls"] == d["loadline_captures"],
                "TRX50 independent run counts")
        counts = {k: d[k] for k in ("manual_sessions", "loadline_captures", "baseline_menu_replays",
                                     "public_captures", "original_manual_slot_calls", "original_loadline_button_calls")}
    elif name == "w890-adversarial":
        check("elf", d["instruction_anchors"])
        require(len(d["cases"]) == d["simulated_captures"] and
                sum(row["public_error"] != 0 for row in d["cases"]) == d["expected_rejections"] and
                all(HEX.fullmatch(row["original_observation_sha256"]) for row in d["cases"]),
                "W890 adversarial result counts")
        counts = {k: d[k] for k in ("original_constructor_runs", "original_action_runs", "simulated_captures",
                                     "expected_rejections")}
    elif name == "z790-adversarial":
        check("elf", d["instruction_anchors"])
        counts = d["counts"]
        require(len(d["timing"]) == counts["public_timing_captures"] and
                len(d["tvb_writes"]) == counts["native_and_public_tvb_writes"] and
                len(d["independent_reports"]) == counts["native_and_public_reports"] and
                len(d["rejected"]) == counts["additional_public_rejections"] and
                counts["native_executions"] == sum(counts[k] for k in (
                    "native_mmio_pages_and_adl3_groups", "native_and_public_tvb_writes", "native_and_public_reports")) and
                counts["public_captures"] == sum(len(d[k]) for k in ("timing", "tvb_writes", "independent_reports", "rejected")),
                "Z790 adversarial result counts")
    else:
        raise ValueError("Unrecognized R5 review report: " + name)
    ids = identifiers(d.get("legacy_quirk", []))
    require(ids <= all_ids, name + " quirk unaccounted for: " + str(sorted(ids - all_ids)))
    return dict(report_sha256=report_hash, checked_sources=windows, reported_counts=counts,
                fixture_sha256=fixture_hashes(d), legacy_quirk=sorted(ids))


def build(args):
    sources = R4["sources"](args)
    qt = args.qt_core or args.windows.with_name("Qt5Core.dll")
    sources["qtcore"] = R4["Source"]("qtcore", qt.read_bytes(),
                                     "3b2129169999b948ca6ef1931410c235ac2aece3088ff9fc486145dcf772dd46")
    index = (ROOT / "docs/legacy-quirks.md").read_text(encoding="utf-8")
    old, _, new = index.partition("## R5 新增见证")
    require(new, "R5 legacy quirk index missing")
    old_ids, new_ids = (
        {tag for line in text.splitlines() if line.startswith("| ")
         for tag in re.findall(r"\x60(" + QUIRK.pattern + r")\x60", line.split("|", 2)[1])} for text in (old, new))
    markers = annotations()
    tracks = {key: report_track(key, sources, markers, old_ids | new_ids, args) for key in TRACKS}
    all_ids = {name for ledger in tracks.values() for name in ledger["legacy_quirk"]}
    for key in REVIEWS:
        review, _ = read(key)
        all_ids.update(identifiers(review.get("legacy_quirk", [])))
    for name in all_ids:
        require(name in markers and name in old_ids | new_ids, "Missing index or code witness for " + name)
    require(new_ids == all_ids - old_ids, "R5 index differs from new IDs: " + str(new_ids ^ (all_ids - old_ids)))
    reviews = {key: review_report(key, sources, all_ids) for key in REVIEWS}
    page_matrix = w790_page_matrix(sources)
    native, _ = read("wrx90-a-rea")
    decoder = native["independent_decoder"]
    program = runpy.run_path(str(TOOLS / "replay-r5-wrx90-a.py"))
    require(decoder["receipt_sha256"] == program["SLEIGH_RECEIPT"] and
            decoder["sites"] == len(program["SLEIGH_POINTS"]), "8051 decoder identity")
    if args.sleigh_log:
        program["check_sleigh"](args.sleigh_log)
    artifacts = {name: digest(img.data) for name, img in sorted(sources.items()) if name != "mec1701"}
    checked_windows = {}
    for title, records in (("tracks", tracks), ("reviews", reviews)):
        regions = [region for record in records.values() for region in record["checked_sources"].values()]
        checked_windows[title] = {field: sum(region[field] for region in regions)
                                  for field in ("byte_windows", "span_digests")}
    fixture_paths = {path for report in [*tracks.values(), *reviews.values()] for path in report["fixture_sha256"]}
    return dict(schema=1, baseline="33c1619482f32c0d048db14caeff9a0b892f5286",
                implementation_commit="fac7eea571f59b8fc1b25880c198596aa068d234", hardware_accessed=False,
                original_sha256=artifacts, shared_rea=shared_rea(sources),
                digest_scope="Binary SHA-256 covers original bytes. Repository JSON and JSON fixtures use LF line endings.",
                wrx90_8051_decoder=dict(name=decoder["name"], sites=decoder["sites"],
                                        normalized_receipt_sha256=decoder["receipt_sha256"],
                                        verification="With --sleigh-log, check the external Ghidra output against "
                                                     "the pinned normalized receipt. The source bytes are checked independently."),
                tracks=tracks, reviews=reviews, supplementary={"w790-a-pages": page_matrix},
                new_legacy_quirks=sorted(new_ids),
                totals=dict(original_track_replays=sum(t["original_replays"] for t in tracks.values()),
                            independent_simulated_cases=sum(t["independent_simulated_cases"] for t in tracks.values()),
                            checked_windows=checked_windows, unique_fixture_paths=len(fixture_paths),
                            active_legacy_quirks=len(all_ids), new_legacy_quirks=len(new_ids)),
                count_scope="The twelve main-track counts are separate from the original-to-model comparisons, "
                            "eight review reports, the supplementary 64-case W790 page matrix, compiler repeats, "
                            "and CLI subprocess checks.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", type=Path)
    parser.add_argument("--linux-zip", type=Path, default=ROOT / "dist/octool-linux.zip")
    parser.add_argument("--windows", type=Path, default=ROOT.parent / "octool-windows/Tool.exe")
    parser.add_argument("--qt-core", type=Path, help="original Windows Qt5Core.dll next to Tool.exe by default")
    parser.add_argument("--firmware-dir", type=Path, default=ROOT / "build/firmware-input")
    parser.add_argument("--study-dir", type=Path, default=ROOT / "build/firmware-evidence")
    parser.add_argument("--sleigh-log", type=Path, help="independently generated Ghidra 8051 output")
    parser.add_argument("--wrx90-cap", type=Path, default=ROOT.parent / "BIOS-Parametrorum-Praedefinitorum" /
                        "bios_raw/asus-pro-ws-wrx90e-sage-se/Pro-WS-WRX90E-SAGE-SE-ASUS-1405.CAP")
    parser.add_argument("--output", type=Path)
    parser.add_argument("--check", type=Path)
    args = parser.parse_args()
    result = build(args)
    if args.check:
        require(json.loads(args.check.read_bytes()) == result, "Archived R5 audit differs")
    if args.output:
        args.output.write_bytes((json.dumps(result, indent=2, ensure_ascii=False) + "\n").encode())
    print(f"Checked {len(result['tracks'])} tracks and {len(result['reviews'])} independent review reports.")


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Check the R4 reports against original file bytes, capture fixtures and product annotations."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import runpy
import struct
from zipfile import ZipFile


ROOT = Path(__file__).resolve().parents[2]
TOOLS = ROOT / "analysis/tools"
REPORTS = ROOT / "docs/validation"
FIXTURES = ROOT / "analysis/fixtures"
PLATFORMS = ("w790", "w890", "wrx90", "trx50", "z790", "x870e")
ORIGINALS = {
    "elf": "44598dc8177050599afcc46f6355504161f942330d7917d1aaa010d864aaff10",
    "windows": "04a6a6043b9b653737a3e7030ded0cd3f67289575f6959ef8096b0b1a2a1c609",
    "wrx90_cap": "79bc86dfae16f33be8184dd09325d3372c4209e217ae04c30bc1204f0cc9f5db",
    "mbec": "9cfe99cba31b29a42460beaad24e6492b98ac7bc47dfdfcdb62efb35678614f6",
    "mec1701": "e4cea57c9e8698226c62e2d5c194965fd83b6ce2f540f228cd6fbb33e3cc8044",
    "x870e_cap": "f34be92fa4577c976b299495d29f66e437839165cfecf2856d030487880b20a9",
    "smu": "5d7951d30fefea6c5f435ac219fe4879adb0d8f66727211e32af1ff89d6b7596",
    "mp5": "fb5d96c17b909cc4f681523ccc931796e27c7457ba5ad637a3d4fce1c78ce556",
    "dxe_a": "8ea4e45882f053775e87943b20b092d2086787a9500a120fb9f35af62d424295",
    "dxe_b": "c4828555b14a4d8b8e84c7f94f2258b941a778a553cbb7666aac603b251a56b4",
}


def sha(data):
    return hashlib.sha256(data).hexdigest()


def require(ok, detail):
    if not ok:
        raise ValueError(detail)


def read_report(name):
    raw = (REPORTS / name).read_bytes()
    return json.loads(raw), sha(raw.replace(b"\r\n", b"\n"))


def number(value):
    return int(value, 0) if isinstance(value, str) else value


class Source:
    """Translate a module RVA to on-disk bytes using file-backed sections only."""
    def __init__(self, name, data, expected=None):
        self.name, self.data = name, data
        require(sha(data) == (expected or ORIGINALS[name]), f"{name} SHA-256")
        self.base = 0
        self.ranges = [(0, len(data), 0)]
        if data.startswith(b"\x7fELF"):
            phoff = struct.unpack_from("<Q", data, 32)[0]
            stride, count = struct.unpack_from("<HH", data, 54)
            segments = [struct.unpack_from("<II6Q", data, phoff + n * stride) for n in range(count)]
            self.ranges = [(s[3], s[5], s[2]) for s in segments if s[0] == 1]
            require(struct.unpack_from("<H", data, 16)[0] == 3 and min(r[0] for r in self.ranges) == 0,
                    "expected ET_DYN, lowest PT_LOAD 0")
        elif data.startswith(b"MZ"):
            off = struct.unpack_from("<I", data, 60)[0]
            require(data[off:off + 4] == b"PE\0\0", f"{name} PE signature")
            count = struct.unpack_from("<H", data, off + 6)[0]
            opt_len = struct.unpack_from("<H", data, off + 20)[0]
            opt = off + 24
            require(struct.unpack_from("<H", data, opt)[0] == 0x20b, f"{name} PE32+")
            self.base = struct.unpack_from("<Q", data, opt + 24)[0]
            self.ranges = [struct.unpack_from("<III", data, opt + opt_len + n * 40 + 12)
                           for n in range(count)]

    def read(self, rva, length):
        for start, size, offset in self.ranges:
            if start <= rva and rva + length <= start + size:
                pos = offset + rva - start
                block = self.data[pos:pos + length]
                require(len(block) == length, f"{self.name} truncated at {rva:#x}")
                return block
        raise ValueError(f"{self.name} no file-backed bytes at RVA {rva:#x} + {length}")


def sources(args):
    if args.elf:
        elf = args.elf.read_bytes()
    else:
        with ZipFile(args.linux_zip) as archive:
            elf = archive.read("octool-linux/octool")
    mbec, mec, _, _ = runpy.run_path(str(TOOLS / "replay-r4-wrx90-tmc-firmware.py"))["firmware"](args.wrx90_cap)
    data = dict(elf=elf, windows=args.windows.read_bytes(), mbec=mbec, mec1701=mec,
                wrx90_cap=args.wrx90_cap.read_bytes(),
                x870e_cap=(args.firmware_dir / "ProArt-X870E-CREATOR-WIFI-ASUS-2503.CAP").read_bytes(),
                smu=(args.firmware_dir / "smu-62-54-body.bin").read_bytes(),
                mp5=(args.firmware_dir / "mp5-62-54-body.bin").read_bytes())
    for role in ("a", "b"):
        data["dxe_" + role] = (args.firmware_dir / f"uefi-granite-topology-provider-{role}.bin").read_bytes()
    return {name: Source(name, block) for name, block in data.items()}


def records(value, key=""):
    if isinstance(value, dict):
        yield key, value
        for k, v in value.items():
            yield from records(v, k)
    elif isinstance(value, list):
        for item in value:
            yield from records(item, key)


def check_ranges(source, table):
    windows = spans = 0
    for key, item in records(table):
        addr = next((item[k] for k in ("rva", "elf_rva", "elf_va", "call_rva", "constructor_target_slice_rva",
                                        "start", "va") if k in item), None)
        if addr is None and re.fullmatch(r"0x[0-9a-f]+", key):
            addr = key
        if addr is None:
            continue
        rva = number(addr)
        if "rva" in item and "va" in item:
            require(number(item["va"]) == source.base + rva, f"{source.name} VA/RVA {rva:#x}")
        expected = item.get("bytes")
        if isinstance(expected, str):
            actual = source.read(rva, len(bytes.fromhex(expected)))
            require(actual == bytes.fromhex(expected), f"{source.name} byte window {rva:#x}")
            if "call_rva" in item:
                require(len(actual) == 5 and actual[0] == 0xe8 and
                        rva + 5 + int.from_bytes(actual[1:], "little", signed=True) == number(item["target_rva"]),
                        f"{source.name} relative call {rva:#x}")
            windows += 1
        digest = item.get("span_sha256") or item.get("bytes_sha256") or item.get("sha256")
        size = item.get("size", item.get("length", expected))
        if digest and isinstance(size, int):
            require(sha(source.read(rva, size)) == digest, f"{source.name} span {rva:#x}+{size}")
            spans += 1
    return windows, spans


def track_ranges(track, d):
    if track == "w790-a":
        for key in ("elf", "windows"):
            yield key, [d[key]["functions"], d["bindings"][key + "_calls"]]
    elif track == "w790-b":
        yield "elf", d["sources"]["linux"]["functions"]
        yield "windows", d["sources"]["windows"]["functions"]
    elif track == "wrx90-a":
        yield "elf", d["host"]["anchors"]
        yield "mbec", d["firmware"]["instruction_anchors"]
    elif track == "x870e-a":
        for role in ("smu", "mp5"):
            ranges = [r for r in d["verified_ghidra_listing_ranges"] if r["image"] == role]
            yield role, [ranges, d["evidence"]["smu_packet" if role == "smu" else "mp5"]]
    elif track == "x870e-b":
        for role, p in d["providers"].items():
            yield "dxe_" + role, p["instruction_anchors"]
    else:
        yield "elf", d


def native_cases(track, d):
    if track == "w790-a":
        return sum(len(v) for v in d["panel"].values()) + len(d["windows_cases"]) + len(d["word_transport"])
    if track == "w790-b":
        return 2 * len(d["panel_cases"]) + len(d["transport_cases"])
    if track == "w890-a":
        return len(d["constructor"]) + len(d["cases"])
    if track == "w890-b":
        return d["probe"]["complete_status_byte_cases"] + len(d["panel_cases"])
    if track == "wrx90-a":
        return len(d["raw_8051_replays"]) + len(d["raw_8051_boundary_replays"])
    if track == "wrx90-b":
        return d["status_predicate"]["cases_passed"] + len(d["cases"])
    if track == "trx50-a":
        return sum(len(d[k]) for k in ("clock_cases", "menu_cases", "fallback_cases"))
    if track == "z790-b":
        return len(d["one_hot_and_inverted_dwords"]) + len(d["cases"])
    if track == "x870e-a":
        return sum(v for k, v in d["replay_case_counts"].items() if k != "total")
    if track == "x870e-b":
        require(len(d["cases"]) == d["paired_provider_comparisons"], "provider pairing count")
        return sum(p["executed_cases"] for p in d["providers"].values())
    return len(d["cases"])


def fixture_names(d):
    names = set()
    for _, item in records(d):
        for val in item.values():
            if isinstance(val, str):
                names.update(re.findall(r"analysis/fixtures/([\w.-]+\.(?:json|hoblist|hob|pm|apob))\b", val))
                if re.fullmatch(r"(?:board-|z790-|granite-)[\w.-]+\.(?:json|hoblist|hob|pm|apob)", val):
                    names.add(val)
    return names


def quirk_ids(value):
    if isinstance(value, dict):
        return set(value)
    ids = set()
    for v in value:
        if isinstance(v, dict) and "id" in v:
            ids.add(v["id"])
        elif isinstance(v, str):
            identifier = v.split(":", 1)[0]
            if re.fullmatch(r"[a-z0-9]+(?:_[a-z0-9]+)+", identifier):
                ids.add(identifier)
    return ids


# The four tracks with prose annotations have explicit source markers and per-report witnesses.
PROSE = {
    "w890-a": [("r4_w890_a.cpp", "Temp Scale", "temperature slot 4", "temperature slot 4"),
               ("board_w890.cpp", "short MC read", "short EC reply", "short EC reply")],
    "wrx90-a": [("r4_wrx90_a.cpp", "2400", "2400", "0x960")],
    "wrx90-b": [("r4_wrx90_b.cpp", "0x1f", "low five bits", "bit 7"),
               ("r4_trx50_a.cpp", "rejected FD write", "Rejected page", "rejected")],
    "trx50-a": [("r4_trx50_a.cpp", "rejected FD write", "rejected selector", "Rejecting FD"),
               ("r4_trx50_a.cpp", "hidden edit", "hidden CLK0", "hidden d1_6"),
               ("r4_trx50_a.cpp", "Neither", "typed CLK", "typed frequency"),
               ("r4_trx50_a.cpp", "delay 51", "51 unsuccessful", "delay 51")],
}


def quirk_annotations(track, native, sim, extra):
    a, b = native["legacy_quirk"], sim["legacy_quirk"]
    ids = quirk_ids(a) | quirk_ids(b)
    src = list((ROOT / "gui/core").glob("*.cpp")) + list((ROOT / "gui/core").glob("*.h"))
    texts = {p.name: p.read_text(encoding="utf-8") for p in src}
    native_text, sim_text = json.dumps(a).lower(), json.dumps(b).lower()
    witnesses = {}
    for item in sorted(ids):
        require(item in native_text or item in json.dumps(extra).lower(), f"{track} original quirk {item}")
        require(item in sim_text, f"{track} missing simulation quirk {item}")
        hits = [name for name, text in texts.items() if item in text and "legacy_quirk" in text]
        require(hits, f"{track} missing source quirk {item}")
        witnesses[item] = sorted(hits)
    for file, marker, original, simulated in PROSE.get(track, []):
        lines = texts[file].splitlines()
        require(any(marker.lower() in line.lower() and "legacy_quirk" in
                    "\n".join(lines[max(0,i-3):i+4]) for i,line in enumerate(lines)),
                f"{track} missing annotated product behavior {marker}")
        require(original.lower() in native_text and simulated.lower() in sim_text,
                f"{track} missing report behavior {original}")
        witnesses[original] = [file]
    require(witnesses, f"{track} supplied no source annotations")
    return witnesses


def simulation_count(key, data):
    if key == "w790-a":
        return data["tests"]["passed"]
    if key == "w790-b":
        checks = data["validation"]
        return checks["simulated_captures_passed"] + checks["malformed_captures_rejected"]
    if key == "w890-a":
        return data["native_test"]["passed_cases"]
    if key == "w890-b":
        return data["simulation"]["total"]
    if key == "wrx90-a":
        return data["simulated_core_cases"]
    if key == "wrx90-b":
        return data["test"]["cases_passed"]
    if key == "trx50-a":
        return data["local_native_tests"]["total"]
    if key == "trx50-b":
        return data["mock_regression"]["cases_passed"]
    return data.get("simulator", data.get("simulation"))["passed"]


def check_firmware_data(key, d, src, args):
    if key == "wrx90-a":
        firmware = d["separate_firmware"]
        require(sha(src["mbec"].data[:65536]) == d["firmware"]["common_code_sha256"], "8051 common window")
        for a in firmware["anchors"]:
            off, rva = number(a["region_file_offset"]), number(a["rva"])
            require(rva == off - number(firmware["payload_file_offset"]) and
                    number(a["va"]) == number(firmware["load_address"]) + rva, "MEC1701 address basis")
            block = bytes.fromhex(a["bytes"])
            require(src["mec1701"].data[off:off+len(block)] == block, f"MEC1701 {off:#x}")
    if key == "x870e-a":
        for name in ("smu", "mp5"):
            listing = args.study_dir / name / "smu-study.json"
            require(sha(listing.read_bytes()) == d["sources"][name]["listing_sha256"], f"{name} Ghidra listing")
        for fixture in d["offline_comparisons"]["fixtures"]:
            data = (FIXTURES / ("granite-hob-pm-" + fixture["fixture"] + ".pm")).read_bytes()
            require(sha(data) == fixture["sha256"], "Granite PM table fixture")
            for row in fixture["rows"]:
                require(struct.unpack_from("<I", data, number(row["offset"]))[0] == number(row["word"]),
                        f"Granite PM row {row['row']}")
    if key == "x870e-b":
        for ext in ("apob", "hoblist"):
            path = FIXTURES / ("granite-apob-pair-r4." + ext)
            require(sha(path.read_bytes()) == d["fixture"][ext + "_sha256"], "APOB pair fixture")


def review_summary(panel, d, digest, src):
    require(d.get("hardware_accessed") is False, panel + " simulated review boundary")
    if panel == "x870e":
        require(d["same_boot_verified"] is False, "X870E adversarial capture provenance")
        for name, expected in d["samples_sha256"].items():
            normalized = "x870e_cap" if name == "capsule" else name
            require(ORIGINALS[normalized] == expected, name + " adversarial original")
    elif panel == "wrx90":
        require(d["elf_sha256"] == ORIGINALS["elf"] and d["mbec_sha256"] == ORIGINALS["mbec"], "WRX90 inputs")
        for address, expected in d["firmware_anchors"].items():
            block = bytes.fromhex(expected)
            require(src["mbec"].read(number(address), len(block)) == block, "MBEC adversarial " + address)
    elif panel == "w790":
        require(d["source_sha256"] == {"elf": ORIGINALS["elf"], "windows": ORIGINALS["windows"]}, "W790 inputs")
        check_ranges(src["elf"], d["ocp_selector_anchors"])
    elif panel == "r4-boundary-wrx90-trx50.json":
        require(d["source_elf_sha256"] == ORIGINALS["elf"] and
                d["wrx90e_capsule_sha256"] == ORIGINALS["wrx90_cap"] and
                d["wrx90e_mbec_sha256"] == ORIGINALS["mbec"], "TR5 boundary inputs")
        check_ranges(src["elf"], d["menu_anchors"])
        require(sum(v for k,v in d["counts"].items() if k.startswith("original_")) == d["original_instruction_cases"]
                and sum(v for k,v in d["counts"].items() if k.startswith("model_")) == d["native_model_invocations"],
                "TR5 boundary count")
    else:
        require(d.get("source_elf_sha256", d.get("elf_sha256")) == ORIGINALS["elf"], panel + " original ELF")
        check_ranges(src["elf"], d.get("original_instruction_anchors", d.get("spans", d.get("page_tail_calls", {}))))
    if panel == "r4-boundary-w790-w890.json":
        require(sum(d["counts"]["native_capture_by_group"].values()) == d["counts"]["native_total"],
                "Intel board boundary count")
    counts = d.get("counts", {k:v for k,v in d.items() if type(v) is int and k != "schema"})
    return {"sha256": digest, "reported_counts": counts}


def static_view(name, src):
    d, digest = read_report(name)
    for section in d["view"]["sections"]:
        require(sha(src["elf"].read(number(section["original_va"]), section["bytes"])) == section["sha256"],
                f"{name} ELF section {section['original_va']}")
    for a in d["anchors"]:
        require(re.fullmatch(r"ev_[a-f0-9]{64}", a["read_bytes_evidence"]), "static read_bytes evidence id")
        if a.get("listing_status") != "decoded":
            require(not a.get("listing_instruction"), "unlisted instruction attributed to Ghidra")
    w, _ = check_ranges(src["elf"], d["anchors"])
    require(w == len(d["anchors"]) and w > 0, "static ELF view byte coverage")
    return {"report_sha256": digest, "view_sha256": d["view"]["view_sha256"], "byte_windows": w,
            "listing_decoded": sum(a.get("listing_status") == "decoded" for a in d["anchors"]),
            "not_in_listing": sum(a.get("listing_status") == "not-in-listing" for a in d["anchors"]),
            "remaining_windows": sum("listing_status" not in a for a in d["anchors"])}


def shaper_boundary(src, args):
    name = "r4-x870e-shaper-boundary.json"
    d, digest = read_report(name)
    require(d["hardware_accessed"] is False and d["same_boot_verified"] is False, "Curve Shaper provenance")
    dxe_file = args.firmware_dir / "uefi-granite-register-service.bin"
    dxe_digest = "61a6f2850ea3cd207264d4c831dbaff253a53137eefcc5a3890e254698c10963"
    dxe = Source("Granite register-service DXE", dxe_file.read_bytes(), dxe_digest)
    host = FIXTURES / "granite-shaper-upload-host.qz"
    require(d["source_sha256"] == {"dxe": dxe_digest, "smu": ORIGINALS["smu"], "mp5": ORIGINALS["mp5"],
                                   "synthetic_host_qz": sha(host.read_bytes())}, "Curve Shaper input identity")
    a = d["instruction_anchors"]
    check_ranges(dxe, {"rva": a["dxe_rva"], "bytes": a["dxe_entry_bytes"]})
    windows = {"register_service_dxe": 1}
    for role in ("smu", "mp5"):
        records = [{"rva": x["pc"], "bytes": x["bytes"]} for x in a[role + "_image_pc"]]
        windows[role], _ = check_ranges(src[role], records)
        require(windows[role] > 0, role + " Curve Shaper anchors")

    # The displayed table is point-major. Only two cells of the first tier
    # change in these four traces. Rebuild their bytes from signed input counts.
    timelines = {case["name"]: case for case in d["timelines"]}
    require(set(timelines) == {"upper-a", "upper-b", "lower-a", "lower-b"}, "Curve Shaper timelines")
    for t in timelines.values():
        values = [((base + max(-50, min(30, saved)) + 128) % 256) - 128
                  for base, saved in t["initial_two_cells"]]
        matrix = bytearray(60)
        for n, value in enumerate(values):
            struct.pack_into("<f", matrix, 20*n, value)
        words = [number(w) for w in t["message_words"]]
        first_word = ((values[0] & 255) << 8) | ((values[1] & 255) << 16)
        require(t["output_two_cells"] == values and words == [first_word, 1, 2, 3, 4, 0x80] and
                sha(matrix) == t["committed_table_sha256"] and t["mp5_before_commit_equals_after"],
                "Curve Shaper signed arithmetic, transport order or MP5 matrix")
    for row in d["cross_capture"]:
        left, right = (timelines[row["family"] + suffix] for suffix in ("-a", "-b"))
        require(left["host_sha256"] != right["host_sha256"] and left["pre_sha256"] != right["pre_sha256"]
                and left["committed_table_sha256"] == right["committed_table_sha256"] == row["matrix_sha256"]
                and row["same_emulator_instance"] is False and row["same_boot_verified"] is False
                and row["mp5_commit_verified"] is False, "Curve Shaper independent capture evidence")
    for row in d["offline_capture_lengths"]:
        n = row["mp5_capture_bytes"]
        require(row["complete_table"] == (n == 60) and row["complete_binary32_words"] == n // 4 and
                row["same_boot_verified"] is False, "Curve Shaper offline receiver length")
    count = {"native_timelines": len(timelines), "native_mp5_receives": sum(len(t["message_words"]) for t in timelines.values()),
             "cross_capture_comparisons": len(d["cross_capture"]), "offline_length_controls": len(d["offline_capture_lengths"])}
    require(count == d["counts"], "Curve Shaper supplemental count")
    quirk = "x870e_curve_shaper_forwarded_signed_byte_wrap"
    require(quirk in d["legacy_quirk"] and any(quirk in line and "legacy_quirk" in line
            for line in (ROOT / "gui/core/amd_pbo.cpp").read_text(encoding="utf-8").splitlines()), "Curve Shaper source marker")
    return {"report": "docs/validation/" + name, "sha256": digest, "input_sha256": d["source_sha256"],
            "verified_byte_windows": windows, "counts": count, "same_boot_verified": False,
            "legacy_quirk": quirk, "offline_cli_checker": "analysis/tools/check-r4-x870e-shaper-cli.py",
            "count_scope": "The MP5 receives occur inside the original timelines. Cross-capture and file-length controls are separate."}


def build(args):
    src = sources(args)
    report = {"schema": 1, "baseline": "51135ba0100e2c89391769a1963b26ecea930096",
              "hardware_accessed": False, "original_file_sha256": dict(ORIGINALS),
              "digest_encoding": "Original binary bytes; tracked text and JSON digests use canonical LF.",
              "tracks": {}, "review_reports": {}, "fixture_sha256": {}}
    reviews = {}
    for panel in PLATFORMS:
        file = f"r4-{panel}-adversarial.json"
        reviews[panel], digest = read_report(file)
        report["review_reports"][file] = review_summary(panel, reviews[panel], digest, src)
    for panel in PLATFORMS:
        for letter in "ab":
            key = panel + "-" + letter
            native, n_hash = read_report(f"r4-{key}-rea.json")
            sim, s_hash = read_report(f"r4-{key}-sim.json")
            check_firmware_data(key, native, src, args)
            stats = {}
            for role, blocks in track_ranges(key, native):
                w, s = check_ranges(src[role], blocks)
                require(w or s, f"{key} empty source evidence for {role}")
                stats[role] = {"byte_windows": w, "hashed_spans": s}
            if key.startswith("x870e"):
                require(native["same_boot_verified"] is False and sim["same_boot_verified"] is False,
                        f"{key} same-boot provenance")
            count = native_cases(key, native)
            announced = [native[k] for k in ("case_count","cases_passed","original_instruction_case_count",
                                               "original_instruction_replays","simulated_cases") if k in native]
            if key == "z790-b":
                announced.append(native["case_counts"]["total"])
            if key == "x870e-a":
                announced.append(native["replay_case_counts"]["total"])
            require(all(expected == count for expected in announced), f"{key} replay case count")
            fixtures = fixture_names(native) | fixture_names(sim)
            if key == "x870e-b":
                fixtures.update(("granite-apob-pair-r4.hoblist","granite-apob-pair-r4.apob"))
            if key == "wrx90-a":
                fixtures.add("board-wrx90e-tmc-firmware-1405.json")
                require(all(row["notice"] == "Applied!" and row["panel_label_35"] == 2400 for row in sim["cases"])
                        and len(sim["cases"]) == sim["original_instruction_cases"], "WRX90E original host replay")
            for name in sorted(fixtures):
                raw = (FIXTURES / name).read_bytes()
                if name.endswith(".json"):
                    raw = raw.replace(b"\r\n", b"\n")
                report["fixture_sha256"][name] = sha(raw)
            explicit = [v for doc in (native, sim) for _, row in records(doc) for v in row.values()
                        if isinstance(v, str) and re.fullmatch(r"[a-f0-9]{64}", v)]
            for _, item in records([native, sim]):
                for tag, hash_key in (("hob","hob_sha256"), ("pm","pm_sha256"), ("hob_file","hob_sha256"),
                                      ("container_file","container_sha256"), ("derived_from","source_sha256"),
                                      ("fixture","fixture_sha256"), ("path","sha256"), ("file","sha256")):
                    name = item.get(tag)
                    if not isinstance(name, str) or Path(name).name not in fixtures:
                        continue
                    expected = item.get(hash_key) or item.get("sha256")
                    if expected:
                        require(report["fixture_sha256"][Path(name).name] == expected, f"{key} {name} digest")
            for role in stats:
                require(ORIGINALS[role] in explicit, f"{key} missing original identity {role}")
            report["tracks"][key] = {"original_report_sha256": n_hash, "simulation_report_sha256": s_hash,
                "native_replay_cases": count, "reported_core_simulation_cases": simulation_count(key, sim),
                "original_ranges_verified": stats,
                "fixture_files": sorted(fixtures), "legacy_quirk_source_witnesses":
                    quirk_annotations(key, native, sim, reviews[panel])}
            if key == "wrx90-a":
                require("target_format_unsupported" in native["rea"]["instruction_status"], "8051 REA adapter scope")
                report["tracks"][key]["additional_original_host_replays"] = sim["original_instruction_cases"]
                report["tracks"][key]["firmware_instruction_source"] = native["rea"]["independent_decoder"]
            if key == "x870e-a":
                require(native["r4_analysis_provenance"]["optional_rea_compare_artifacts"]["status"] == "not_executed",
                        "X870E optional comparison provenance")
                report["tracks"][key]["independent_static_ranges"] = len(native["verified_ghidra_listing_ranges"])
    for name in ("r4-boundary-w790-w890.json", "r4-boundary-wrx90-trx50.json"):
        data, digest = read_report(name)
        report["review_reports"][name] = review_summary(name, data, digest, src)
    w790_sim, digest = read_report("r4-w790-adversarial-sim.json")
    report["w790_supplementary_core_comparisons"] = {"sha256": digest, "cases": w790_sim["shared_core_captures"]}
    report["shared_rea"] = {name: static_view(name, src) for name in ("r4-shared-rea.json", "r4-adl-times-rea.json")}
    report["x870e_supplementary_curve_shaper"] = shaper_boundary(src, args)
    report["coverage"] = ["Instruction windows and hashes were compared at file-backed source addresses.",
        "Byte windows and overlapping functions are evidence, not additional replay cases.",
        "WRX90E A reports 17 MBEC cases. Fourteen separate original host replays are in the simulation report.",
        "The X870E A fixture word comparisons and the X870E B paired-provider comparisons overlap their respective evidence.",
        "Simulation counts, route checks and adversarial reports remain separate from original replay counts."]
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", type=Path, help="unpacked original Linux OCTool (otherwise read --linux-zip)")
    parser.add_argument("--linux-zip", type=Path, default=ROOT / "dist/octool-linux.zip")
    parser.add_argument("--windows", type=Path, default=ROOT.parent / "octool-windows/Tool.exe")
    parser.add_argument("--firmware-dir", type=Path, default=ROOT / "build/firmware-input")
    parser.add_argument("--study-dir", type=Path, default=ROOT / "build/firmware-evidence")
    parser.add_argument("--wrx90-cap", type=Path, default=ROOT.parent / "BIOS-Parametrorum-Praedefinitorum"
                        / "bios_raw/asus-pro-ws-wrx90e-sage-se/Pro-WS-WRX90E-SAGE-SE-ASUS-1405.CAP")
    parser.add_argument("--output", type=Path)
    parser.add_argument("--check", type=Path)
    args = parser.parse_args()
    result = build(args)
    if args.check:
        require(result == json.loads(args.check.read_bytes()), "stored R4 evidence audit differs")
    if args.output:
        args.output.write_bytes((json.dumps(result, indent=2) + "\n").encode("utf-8"))
    print(f"Verified {len(result['tracks'])} tracks and {len(result['review_reports'])} separate review reports.")


if __name__ == "__main__":
    main()

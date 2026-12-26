#!/usr/bin/env python3
"""Compare W790 C++ board fields with normal fixed captures in both original 1.5.06 images."""
import argparse
from collections import Counter, defaultdict
from contextlib import contextmanager
from dataclasses import dataclass, field
import hashlib
import json
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import sys
import tempfile
import zipfile


TOOLS = Path(__file__).resolve().parent
ROOT = TOOLS.parents[1]
WORK = ROOT / ".tmp-codex/r7-69_v_w790ed"
sys.dont_write_bytecode = True
A, B, C, D = [runpy.run_path(str(TOOLS / f"replay-r7-w790-{part}.py")) for part in "abcd"]
BUILDS = {"elf": "linux-1506", "pe": "windows-1506"}
RAILS = ("vcore", "fivra", "faon", "ehv")
LABELS = ("label_8", "label_9", "label_10", "label_11")
EDITORS = ("lineEdit", "lineEdit_2", "lineEdit_3", "lineEdit_4")
CHIPS = ("vrm152c", "vrm1528")
CLOCK_EDITS = ("d1_5", "d1_6")
NORMAL_CODES = (131, 134, 151, 133)


def packed(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":"), ensure_ascii=True, allow_nan=False).encode()


def digest(value):
    return hashlib.sha256(value).hexdigest()


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def capture(abi, action, inputs):
    return {"schema": 1, "board": "w790", "pci_vendor": 32902, "gnr_sp": False, "action": action,
            "inputs": {"source_build": BUILDS[abi], **inputs}}


@dataclass
class Row:
    group: str
    name: str
    abi: str
    capture: dict
    expected: dict
    origin: str = "whole action"
    checked: int = 0
    ordered_events: int = 0


@dataclass
class Corpus:
    rows: list = field(default_factory=list)
    calls: Counter = field(default_factory=Counter)
    observations: dict = field(default_factory=dict)

    def observe(self, abi, family, name, result):
        index = (abi, family, name)
        require(index not in self.observations, f"duplicate original observation {index}")
        self.observations[index] = result
        self.calls[abi, family] += 1

    def add(self, group, name, abi, action, inputs, expected, origin="whole action"):
        self.rows.append(Row(group, name, abi, capture(abi, action, inputs), expected, origin))


def blocks(codes=NORMAL_CODES, headers=(0x31, 0x45, 0x62, 0x79), tags=(3, 13, 7, 11)):
    return [(bytes((header, 255 - header)) + (code | tag << 12).to_bytes(2, "little")).hex()
            for code, header, tag in zip(codes, headers, tags, strict=True)]


def rail_cases():
    yield "four-distinct", blocks()
    for i, rail in enumerate(RAILS):
        changed = list(NORMAL_CODES)
        changed[i] += 4
        yield "only-" + rail + "-reading-changes", blocks(changed)
    yield "headers-only", blocks(headers=(0x85, 0x96, 0xa7, 0xb8))
    yield "upper-tags-only", blocks(tags=(14, 2, 12, 3))
    yield "exchange-folded-page-one-readings", blocks((131, 133, 151, 134))
    yield "same-code-four-rails", blocks((139, 139, 139, 139))


def rail_inputs(raw, offset):
    return {"readbacks": {RAILS[i]: list(bytes.fromhex(raw[i])) for i in range(offset, offset + 2)}}


def label_pairs(events):
    return [(event[1], event[2]) for event in events if event[0] == "label"]


def four_rails(corpus, abi, panel):
    for name, raw in rail_cases():
        case = {"edits": {}, "action": "refresh", "readbacks": raw}
        observed = panel.run(case)
        corpus.observe(abi, "four_rail_refresh", name, observed)
        events = observed["events"]
        reads = [(e[1], e[2]) for e in events if e[0] == "read"]
        labels = label_pairs(events)
        require([item[0] for item in reads] == list(RAILS) and [item[0] for item in labels] == list(LABELS),
                f"{abi} {name}: four ordered getter and QLabel identities")
        require([e[0] for e in events] == ["refresh"] + ["read"] * 4 + ["label"] * 4,
                f"{abi} {name}: original publishes after all four independent getters")
        for offset, group, action in ((0, "B: four-rail projection", "vcore-fivra-voltage-refresh"),
                                      (2, "A: four-rail projection", "faon-ehv-voltage-refresh")):
            selected = labels[offset:offset + 2]
            read_names = [RAILS[i] + "_reply" if offset == 2 else LABELS[i] for i in range(offset, offset + 2)]
            expect = {"panel": "w790_mb", "edits": [], "order": [item[0] for item in selected],
                      "display": {**dict(selected), "capture_state": "returned"},
                      "raw": dict(zip(read_names, (r[1] for r in reads[offset:offset + 2]), strict=True))}
            corpus.add(group, name, abi, action, rail_inputs(raw, offset), expect)


def rail_apply(corpus, abi, panel_a, panel_b):
    # Only ordinary positive text enters these slots. All readbacks are complete and independent of the edit.
    for name, form, replies in (
        ("empty", ("", ""), blocks()),
        ("faon-only", ("1003", ""), blocks()),
        ("ehv-only", ("", "1807"), blocks()),
        ("two-editors", ("1003", "1807"), blocks()),
        ("unchanged-edits-new-reads", ("1003", "1807"), blocks((131, 134, 154, 136))),
        ("qt-decimal-text", (" +01000 ", "\t01800 "), blocks()),
    ):
        edits = dict(zip(EDITORS[2:], form, strict=True))
        native = panel_a.run({"action": "apply", "edits": edits, "readbacks": replies})
        corpus.observe(abi, "faon_ehv_apply", name, native)
        selected = [(e[1], e[2]) for e in native["events"] if e[0] == "suppressed-setter"]
        calls = [(A["ROWS"][rail]["edit"], str(value)) for rail, value in selected]
        grid = [(rail + "_grid_index", str(value)) for rail, value in native["pre_transport_grid_indices"].items()]
        labels = label_pairs(native["events"])[2:]
        notice, = [e for e in native["events"] if e[0] == "notice"]
        reads = [(e[1] + "_reply", e[2]) for e in native["events"] if e[0] == "read" and e[1] in RAILS[2:]]
        order = [item[0] for pair in zip(calls, grid, strict=True) for item in pair]
        order += ["pushButton", "refresh"] + [name for name, _ in reads + labels]
        corpus.add("A: ordinary Apply", name, abi, "faon-ehv-voltage-apply",
                   {**rail_inputs(replies, 2), "edits": edits},
                   {"panel": "w790_mb", "edits": list(map(list, edits.items())), "order": order,
                    "raw": dict(reads), "display": dict(calls + grid + labels, pushButton=notice[2],
                                                        capture_state="returned")})

    for name, form, replies in (
        ("empty", ("", ""), blocks()),
        ("vcore-only", ("1803", ""), blocks()),
        ("fivra-only", ("", "1816"), blocks()),
        ("two-editors", ("1803", "1816"), blocks()),
        ("unchanged-edits-new-reads", ("1803", "1816"), blocks((136, 132, 151, 133))),
        ("qt-decimal-text", ("\t+01800 ", " 01799"), blocks()),
    ):
        native = panel_b.run_input({"action": "apply", "edits": list(form), "reply_hex": replies[:2]})
        corpus.observe(abi, "vcore_fivra_apply", name, native)
        edits = dict(zip(EDITORS[:2], form, strict=True))
        calls = [(EDITORS[e[1]], str(e[2])) for e in native["events"] if e[0] == "writer_input"]
        reads = [(LABELS[e[1]], e[2]) for e in native["events"] if e[0] == "reply"]
        corpus.add("B: ordinary Apply", name, abi, "vcore-fivra-voltage-apply",
                   {**rail_inputs(replies, 0), "edits": edits, "include_trace": True},
                   {"panel": "w790_mb", "edits": list(map(list, edits.items())), "raw": dict(reads),
                    "display": dict(calls + label_pairs(native["events"]), capture_state=native["state"],
                                    vcore_fivra_ec_gate=str(native["ec_gate"])), "rail_trace": native["events"]})


def caller_prefixes(corpus, abi, panel, image):
    # The native arithmetic window ends at the CALL address for every value, including the one above the cap.
    # Out-of-band values are deliberately never passed through any original setter.
    for rail, editor, limit in (("faon", "lineEdit_3", 1800), ("ehv", "lineEdit_4", 2800)):
        for value in (limit - 1, limit, limit + 1):
            argument = panel.caller_value(rail, value)
            name = f"{rail}-{value}"
            corpus.observe(abi, "caller_argument_prefix", name, argument)
            corpus.add("A: caller argument only", name, abi, "faon-ehv-voltage-apply",
                       {**rail_inputs(blocks(), 2), "edits": {editor: str(value)}},
                       {"panel": "w790_mb", "display": {editor: str(argument)}}, "caller instruction slice")
    for outcome in B["handoff_values"](image, abi == "pe"):
        page, value, argument = (outcome[k] for k in ("page", "converted_input", "writer_argument"))
        name = f"{RAILS[page]}-{value}"
        require(not outcome["writer_entered"], "B caller slice stops before the CALL")
        corpus.observe(abi, "caller_argument_prefix", name, argument)
        corpus.add("B: caller argument only", name, abi, "vcore-fivra-voltage-apply",
                   {**rail_inputs(blocks(), 0), "edits": {EDITORS[page]: str(value)}},
                   {"panel": "w790_mb", "display": {EDITORS[page]: str(argument)}}, "caller instruction slice")


def vrm_cases():
    factory = C["fixture"]
    yield factory("normal")
    yield factory("only-vrm152c-calibration", modes=((23, 22), (23, 25)))
    yield factory("only-vrm1528-calibration", modes=((24, 22), (24, 25)))
    yield factory("unselected-modes", modes=((24, 21), (23, 26)))
    yield factory("mode-format-only", modes=((56, 22), (87, 25)))
    yield factory("ordinary-polls-before-completion", ready_after=(1, 2))
    for i, rail in enumerate(RAILS):
        words = list(C["BASE_WORDS"])
        low, high = words[i]
        words[i] = (low + 7, high + 3)
        yield factory("only-" + rail + "-words", words=words)


def readback_id(device, page, command):
    row = C["DEVICES"].index(device) * 2 + page
    quantity = ("vmin", "vmax")[C["COMMANDS"].index(command)]
    return RAILS[row] + "_" + quantity + "_readback"


def vrm_startup(corpus, abi, machine):
    for case in vrm_cases():
        name = case["name"]
        native = machine.run_case(case)
        corpus.observe(abi, "vrm_startup_first_refresh", name, native)
        require(native["first_refresh_reached"] and native["outcome"] == "returned", name)
        selection = [e for e in native["calibration_events"] if e[0] == "select_zero"]
        modes = [e for e in native["calibration_events"] if e[0] == "mode_data"]
        display = dict(native["voltage_edits"], capture_state=native["outcome"])
        raw, numeric = {}, {}
        for i, (device, fmt, exponent) in enumerate(native["controllers_device_format_exponent"]):
            chip = CHIPS[C["DEVICES"].index(device)]
            require(selection[i][2] and selection[i][1] == modes[i][1] == device, name)
            display.update({chip + "_mode_page": str(selection[i][3]),
                            chip + "_mode_polls": str(native["mode_status_reads"][i]),
                            chip + "_mode_format": str(fmt), chip + "_mode_exponent": str(exponent)})
            for suffix in ("_mode_format", "_mode_exponent"):
                raw[chip + suffix] = str(modes[i][3])
        for device, page, command, word, millivolts in native["physical_device_page_command_word_mV"]:
            key = readback_id(device, page, command)
            raw[key], numeric[key] = str(word), millivolts
        order = []
        for event in machine.events:
            if event[0] == "read_word" and event[3] in C["COMMANDS"]:
                order.append(readback_id(*event[1:4]))
            if event[0] == "set_text" and event[1] in C["FIELD_AT"]:
                order.append(C["FIELD_AT"][event[1]])
        require(len(order) == 16, "eight original word reads and eight named QLineEdit publications")
        devices = {chip: {"initial_page": case["initial_page"][i], "select_zero_accepted": True,
                          "busy_before_ready": case["busy_before_ready"][i],
                          "vout_mode_by_page": case["mode_by_chip_and_page"][i]} for i, chip in enumerate(CHIPS)}
        words = {rail: dict(zip(("vmin", "vmax"), pair, strict=True))
                 for rail, pair in zip(RAILS, case["voltage_words"], strict=True)}
        corpus.add("C: startup and first refresh", name, abi, "vrm-voltage-startup",
                   {"devices": devices, "first_refresh_words": words},
                   {"panel": "w790_vrm_module", "edits": [], "order": order, "raw": raw,
                    "display": display, "numeric": numeric})


def clock_actions(corpus, abi, panel):
    for case in D["scenarios"]():
        native = panel.run(case)
        form = dict(zip(CLOCK_EDITS, case["edits"], strict=True))
        for index, ((action, sample_id), result) in enumerate(zip(case["actions"], native, strict=True)):
            name = f"{case['id']}/{index + 1}-{action}"
            corpus.observe(abi, "bclk_" + action, name, result)
            events = result["events"]
            require(events[0] == [action], "original entered the designated clock slot")
            replies = [[sample.byte_reply(i) for i in range(5)] for sample in D["SAMPLES"][sample_id]]
            inputs = {"fd1": replies[0], "fd0": replies[1], "edits": dict(form), "include_trace": True}
            expected = {"panel": "w790_mb", "edits": list(map(list, form.items())) if action == "apply" else [],
                        "display": dict(result["form_on_return"], capture_state="returned"), "clock_trace": events}
            if action == "apply":
                request_groups = {key: [e[2] for e in events if e[:2] == ["request_mhz", clock]]
                                  for clock, key in (("CLK1", "clk1_requests"), ("CLK0", "clk0_requests"))}
                for key, requests in request_groups.items():
                    expected["display"][key] = str(len(requests))
                expected["requests"] = request_groups
                expected["display"]["bclk_delay_us"] = str(sum(e[1] for e in events if e[0] == "delay_us"))
            corpus.add("D: board clock " + action, name, abi, "mb-bclk-" + action, inputs, expected)
            form = dict(result["form_on_return"])


def editions(corpus, elf_path, pe_path, qt_path):
    sources = {}
    for abi, path in (("elf", elf_path), ("pe", pe_path)):
        image = A["Image"](path, A["SOURCE_IDS"][abi])
        if abi == "elf":
            unsigned = A["OriginalQt"](elf_path)
            parse = D["NUMBERS"]["QtDouble"](elf_path)
            formatter = D["NUMBERS"]["NUMBER"]["QtGeneralNumber"](elf_path)
        else:
            unsigned = A["WindowsQtUnsigned"](qt_path)
            qt = D["WindowsQtNumbers"](qt_path)
            parse, formatter = qt.parse, qt.format
        rail_a = A["Board"](image, abi, unsigned)
        rail_b = B["Board"](image, abi == "pe", unsigned)
        four_rails(corpus, abi, rail_a)
        rail_apply(corpus, abi, rail_a, rail_b)
        caller_prefixes(corpus, abi, rail_a, image)
        vrm_startup(corpus, abi, C["DialogConstruction"](image, abi))
        clock = D["ClockPanel"](image, abi, parse, formatter)
        clock_actions(corpus, abi, clock)
        # Record each file-backed source region once per edition; a digest adds no execution cases.
        coords = {}
        b_functions = B["ELF" if abi == "elf" else "WIN"]
        b_voltage = {name: b_functions[name] for name in ("wr0", "wr1", "rd0", "rd1")}
        caller_windows = dict(zip(("faon", "ehv"), A["CALLER"][abi], strict=True))
        caller_windows["vcore"], caller_windows["fivra"] = (
            ((0xa2d205, 0xa2d20a), (0xa2d28a, 0xa2d28f)) if abi == "elf" else
            ((0xd5b501, 0xd5b50c), (0xd5b565, 0xd5b570)))
        slices = {rail: (start, stop - start) for rail, (start, stop) in caller_windows.items()}
        for label, spans in (("voltage", A["FUNCTIONS"][abi]), ("vcore_fivra", b_voltage),
                             ("caller_argument", slices), ("dialog", C["SPANS"][abi]), ("clock", D["FUNCTIONS"][abi])):
            for key, (rva, size) in spans.items():
                base = A["PE"] if abi == "pe" else 0
                coords[label + "/" + key] = {
                    "rva": hex(rva), "size": size, "sha256": digest(image.read(base + rva, size))}
        sources[abi] = {"software": BUILDS[abi], "sha256": digest(image.data), "coordinate": "RVA",
                        "image_base": hex(A["PE"] if abi == "pe" else 0), "regions": coords,
                        "measured_clock_function_entries": dict(sorted(clock.entries.items()))}
        if abi == "pe":
            # A's short CMOVA replay supplies the two registers at entry. Check their immediates in the PE.
            disassembler = A["Cs"](A["CS_ARCH_X86"], A["CS_MODE_64"])
            setup = {}
            for rail, register, limit in (("faon", "r14d", 1800), ("ehv", "esi", 2800)):
                rva, size = A["ANCHORS"]["pe"][rail + "_caller_limit"]
                raw = image.read(A["PE"] + rva, size)
                instruction, = disassembler.disasm(raw, A["PE"] + rva)
                require((instruction.mnemonic, instruction.op_str) == ("mov", f"{register}, {limit:#x}"),
                        f"PE {rail} caller cap register initialization")
                setup[rail] = {"rva": hex(rva), "instruction": "mov " + instruction.op_str, "hex": raw.hex()}
            sources[abi]["caller_register_initialization_static"] = setup
    sources["windows_qt"] = {"sha256": digest(qt_path.read_bytes()),
                             "usage": "Original QString::toUInt, toDouble and number exports in Unicorn."}
    return sources


def compare_product(row, got):
    where = f"{row.abi} {row.group} {row.name}"

    def same(label, actual, wanted):
        if actual != wanted:
            raise AssertionError(f"{where} {label}\nactual={actual!r}\nexpected={wanted!r}")
        row.checked += 1

    def same_sequence(label, actual, wanted):
        same(label + " length", len(actual), len(wanted))
        for i, (value, reference) in enumerate(zip(actual, wanted, strict=True)):
            same(f"{label}[{i}]", value, reference)
        row.ordered_events += len(wanted)

    same("decoder error", got["error"], 0)
    expected = row.expected
    same("panel", got["panel"], expected["panel"])
    fields = {key: (raw, display) for key, _, raw, display in got["fields"] if key != "bclk_event"}
    if "edits" in expected:
        same("editor identities and retained text", got["edits"], expected["edits"])
    for key, value in expected.get("display", {}).items():
        same(key + " display", fields[key][1], value)
    for key, value in expected.get("raw", {}).items():
        same(key + " raw", fields[key][0], value)
    for key, value in expected.get("numeric", {}).items():
        same(key + " readback in mV", float(fields[key][1]), value)
    if "order" in expected:
        members = set(expected["order"])
        controls = [key for key, *_ in got["fields"] if key in members]
        same_sequence("named field order", controls, expected["order"])
    if "rail_trace" in expected:
        data, count = fields["vcore_fivra_trace"]
        same("reported rail event count", int(count), len(expected["rail_trace"]))
        same_sequence("all rail events", json.loads(data), expected["rail_trace"])
    for key, values in expected.get("requests", {}).items():
        raw = fields[key][0]
        actual = [float(s) for s in raw.split(", ")] if raw else []
        same(key + " arguments (MHz)", actual, values)
    if "clock_trace" in expected:
        # Preserve the editor text byte-for-byte. Parse only the documented numeric event arguments.
        trace = []
        for key, name, first, second in got["fields"]:
            if key != "bclk_event":
                continue
            if name in ("apply", "refresh"):
                require(first == second == "", "unexpected payload on clock slot entry")
                item = [name]
            elif name == "delay_us":
                require(second == "", "unexpected second timer argument")
                item = [name, int(first)]
            elif name == "format_g6":
                item = [name, float(first), second]
            elif name in ("parse_mhz", "read_mhz", "request_mhz"):
                item = [name, first, float(second)]
            else:
                require(name in ("text", "publish"), "unexpected original clock event " + name)
                item = [name, first, second]
            trace.append(item)
        same_sequence("all clock events", trace, expected["clock_trace"])


def compile_probe(folder, cxx, public_core):
    out = folder / ("w790-edition.exe" if os.name == "nt" else "w790-edition")
    cmd = [cxx, "-std=c++11", "-Wall", "-Wextra", "-Werror", "-Wconversion", "-Wsign-conversion",
           "-Igui/core", "-Icli", str(TOOLS / "r7-w790-edition-probe.cpp"), "cli/json.cpp"]
    if public_core:
        cmd += ["-DOCTOOL_R7_PUBLIC_ROUTING", str(public_core), "-pthread"]
    else:
        cmd += [f"gui/core/r7_w790_{letter}.cpp" for letter in "abcd"]
    subprocess.run(cmd + ["-o", str(out)], cwd=ROOT, check=True)
    return out


@contextmanager
def elf_input(path, zip_path, temp):
    if path:
        yield path
    else:
        out = temp / "octool.elf"
        with zipfile.ZipFile(zip_path) as archive, archive.open("octool-linux/octool") as src, out.open("wb") as dst:
            shutil.copyfileobj(src, dst)
        yield out


def compare_all(probe, corpus):
    payload = b"".join(packed(row.capture) + b"\n" for row in corpus.rows)
    run = subprocess.run([str(probe)], input=payload, stdout=subprocess.PIPE, check=True)
    outputs = [json.loads(line) for line in run.stdout.splitlines()]
    require(len(outputs) == len(corpus.rows), "one C++ output is required for each capture")
    for row, result in zip(corpus.rows, outputs, strict=True):
        compare_product(row, result)


def comparative_summary(corpus):
    by_input = defaultdict(dict)
    by_group = defaultdict(list)
    for row in corpus.rows:
        key = (row.group, row.name)
        require(row.abi not in by_input[key], f"duplicate C++ edition for {key}")
        by_input[key][row.abi] = row
        by_group[row.group].append(row)
    differences = []
    for (group, name), pair in sorted(by_input.items()):
        require(set(pair) == set(BUILDS), f"both editions required for {name}")
        elf, pe = (pair[abi] for abi in BUILDS)
        if elf.expected != pe.expected:
            require(elf.origin == pe.origin == "caller instruction slice", f"unexplained edition difference: {name}")
            differences.append({"editor_case": name, "elf_argument_mV": next(iter(elf.expected["display"].values())),
                                "pe_argument_mV": next(iter(pe.expected["display"].values()))})
    require({d["editor_case"] for d in differences} == {"faon-1801", "ehv-2801", "vcore-2801", "fivra-2801"},
            "four edition-specific caller witnesses")
    groups = {}
    for group, rows in sorted(by_group.items()):
        records = [{"name": r.name, "abi": r.abi, "capture": r.capture, "observed": r.expected} for r in rows]
        groups[group] = {"paired_inputs": len({r.name for r in rows}), "product_decodes": len(rows),
                         "comparison_assertions": sum(r.checked for r in rows),
                         "ordered_items_compared": sum(r.ordered_events for r in rows),
                         "matched_inputs_and_observations_sha256": digest(packed(records))}
    measurements = {abi: dict(sorted((family, count) for (source, family), count in corpus.calls.items() if source == abi))
                    for abi in BUILDS}
    full = sum(count for (abi, family), count in corpus.calls.items() if family != "caller_argument_prefix")
    prefixes = sum(count for (_, family), count in corpus.calls.items() if family == "caller_argument_prefix")
    unique = len({packed({**row.capture, "inputs": {**row.capture["inputs"], "source_build": "paired"}})
                  for row in corpus.rows})
    counts = {"paired_full_original_actions": full // 2, "original_full_action_runs": full,
              "paired_caller_only_inputs": prefixes // 2, "original_caller_only_slices": prefixes,
              "ordinary_product_decodes": sum(row.origin == "whole action" for row in corpus.rows),
              "caller_argument_product_decodes": sum(row.origin == "caller instruction slice" for row in corpus.rows),
              "paired_product_comparisons": len(by_input), "unique_product_captures_excluding_edition": unique,
              "actual_product_decodes": len(corpus.rows), "actual_comparison_assertions": sum(r.checked for r in corpus.rows),
              "actual_ordered_items_compared": sum(r.ordered_events for r in corpus.rows),
              "edition_dependent_caller_arguments": len(differences)}
    return groups, measurements, counts, differences


def independence_checks(corpus):
    rows = []
    for abi in BUILDS:
        def changed(name, baseline, variant, expected_keys):
            require(baseline.keys() == variant.keys(), name + " changed available fields")
            observed = [k for k in baseline if baseline[k] != variant[k]]
            require(observed == expected_keys, f"{abi} {name}: {observed} differs from {expected_keys}")
            rows.append({"edition": abi, "change": name, "differing_fields": observed})

        def board_labels(name):
            data = corpus.observations[abi, "four_rail_refresh", name]
            return dict(label_pairs(data["events"]))

        base = board_labels("four-distinct")
        for i, rail in enumerate(RAILS):
            name = "only-" + rail + "-reading-changes"
            changed(name, base, board_labels(name), [LABELS[i]])
        for name in ("headers-only", "upper-tags-only"):
            changed(name, base, board_labels(name), [])
        name = "exchange-folded-page-one-readings"
        changed(name, base, board_labels(name), ["label_9", "label_11"])

        def physical(native):
            return {readback_id(dev, page, cmd): mv for dev, page, cmd, _, mv
                    in native["physical_device_page_command_word_mV"]}

        base = corpus.observations[abi, "vrm_startup_first_refresh", "normal"]
        for i, chip in enumerate(CHIPS):
            name = "only-" + chip + "-calibration"
            native = corpus.observations[abi, "vrm_startup_first_refresh", name]
            affected = [rail + "_" + key + "_readback" for rail in RAILS[i * 2:i * 2 + 2] for key in ("vmin", "vmax")]
            changed(name + "/calculations", physical(base), physical(native), affected)
            changed(name + "/editor-publications", base["voltage_edits"], native["voltage_edits"],
                    [] if i else list(base["voltage_edits"]))

        def clocks(sample):
            obs = corpus.observations[abi, "bclk_refresh", f"refresh-only-{sample}/1-refresh"]
            return {e[1]: e[2] for e in obs["events"] if e[0] == "read_mhz"}, obs["form_on_return"]

        base_clocks, base_form = clocks("split")
        for i, name in enumerate(("changed-clk1", "changed-clk0")):
            readings, edits = clocks(name)
            changed(name + "/raw-MHz", base_clocks, readings, [D["CLOCKS"][i]])
            changed(name + "/published-edits", base_form, edits, [CLOCK_EDITS[i]])
    return rows


def witnesses(corpus):
    # Make the independent readbacks visible without dumping every paired trace.
    rail_values = {}
    for name, _ in rail_cases():
        observation = corpus.observations["elf", "four_rail_refresh", name]["events"]
        rail_values[name] = {"reply_by_rail": {e[1]: e[2] for e in observation if e[0] == "read"},
                             "display_mV": dict(label_pairs(observation))}
    vrm_values = {}
    for name in ("normal", "only-vrm152c-calibration", "only-vrm1528-calibration", "only-faon-words"):
        value = corpus.observations["elf", "vrm_startup_first_refresh", name]
        vrm_values[name] = {"controllers_address_format_exponent": value["controllers_device_format_exponent"],
                            "returned_mV": [row[-1] for row in value["physical_device_page_command_word_mV"]],
                            "published_text": value["voltage_edits"]}
    clock_values = {}
    for row in corpus.rows:
        if row.abi == "elf" and row.group.startswith("D:") and (
                row.name.startswith("refresh-only-") or row.name.startswith("nominal-100.2-100.2/")):
            trace = row.expected["clock_trace"]
            clock_values[row.name] = {"captured_MHz": {e[1]: e[2] for e in trace if e[0] == "read_mhz"},
                                      "returned_edits": {k: row.expected["display"][k] for k in CLOCK_EDITS}}
            if "requests" in row.expected:
                clock_values[row.name]["suppressed_setter_arguments_MHz"] = row.expected["requests"]
    return {"board_rail_refresh": rail_values, "vrm_constructor_and_first_refresh": vrm_values,
            "independent_board_clocks": clock_values}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", type=Path, help="unpacked pinned Linux ELF (defaults to the ZIP member)")
    parser.add_argument("--linux-zip", type=Path, default=ROOT / "dist/octool-linux.zip")
    parser.add_argument("--windows", type=Path, default=ROOT.parent / "octool-windows/Tool.exe")
    parser.add_argument("--qt-core", type=Path, help="Windows Qt5Core.dll, next to Tool.exe by default")
    parser.add_argument("--cxx", default=os.environ.get("CXX", "c++"), help="GNU-compatible C++ compiler")
    parser.add_argument("--public-core", type=Path, help="link the registered public board decoder from this archive")
    parser.add_argument("--scratch", type=Path, default=WORK / "tmp", help="temporary compiler and original input directory")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    args = parser.parse_args()
    temp = args.scratch.resolve()
    temp.mkdir(parents=True, exist_ok=True)
    for key in ("TEMP", "TMP", "TMPDIR"):
        os.environ[key] = str(temp)
    os.environ["PYTHONDONTWRITEBYTECODE"] = "1"
    corpus = Corpus()
    with tempfile.TemporaryDirectory(prefix="edition-", dir=temp) as scratch:
        folder = Path(scratch)
        probe = compile_probe(folder, args.cxx, args.public_core)
        with elf_input(args.elf, args.linux_zip, folder) as elf:
            sources = editions(corpus, elf, args.windows, args.qt_core or args.windows.with_name("Qt5Core.dll"))
        compare_all(probe, corpus)
    groups, measurements, counts, differences = comparative_summary(corpus)
    counts["file_backed_region_digests"] = sum(len(sources[abi]["regions"]) for abi in BUILDS)
    counts["unique_file_backed_regions"] = len({(abi, info["rva"], info["size"]) for abi in BUILDS
                                               for info in sources[abi]["regions"].values()})
    counts["static_caller_initializers"] = len(sources["pe"]["caller_register_initialization_static"])
    independent = independence_checks(corpus)
    counts["separate_normal_input_change_checks"] = len(independent)
    report = {
        "schema": "octool.r7.w790.edition.v1", "platform": "W790", "baseline": "ef08469", "status": "passed",
        "entry": "decodeBoardPanelCapture" if args.public_core else "decodeR7W790A/B/C/D in one standalone C++ process",
        "hardware_accessed": False, "sources": sources, "measurements_by_edition": measurements,
        "counts": counts, "comparisons": groups, "edition_dependent_caller_arguments": differences,
        "paired_witnesses": witnesses(corpus), "normal_input_change_checks": independent,
        "reproduce": {"working_directory": "repository root",
                      "dependencies": "Python 3.10+, Capstone, Unicorn, pefile, pyelftools and a GNU-compatible C++11 compiler.",
                      "command": "python -B analysis/tools/check-r7-w790-edition.py --cxx clang++ --check docs/validation/r7-w790-edition.json",
                      "default_inputs": ["dist/octool-linux.zip::octool-linux/octool", "../octool-windows/Tool.exe",
                                         "../octool-windows/Qt5Core.dll"],
                      "analysis_replayers": [f"analysis/tools/replay-r7-w790-{part}.py" for part in "abcd"],
                      "cpp_probe": "analysis/tools/r7-w790-edition-probe.cpp"},
        "method": [
            "Both pinned 1.5.06 binaries execute offline in Unicorn. Fresh in-memory observations supply the reference voltage, word conversion, editor value, clock reading and ordered trace for each comparison.",
            "Every whole-panel run uses complete, successful captures. The motherboard rail experiment gives both controllers independently tagged replies in one original refresh, then feeds each pair to its respective C++ action. Original field order spans four labels. Product ordering is checked within each exposed action.",
            "Each edition uses its own original Qt unsigned parser for ordinary rail edits and its own Qt floating-point parser and formatter for clocks. B compares all ordered ordinary in-memory rail events. Clock setters are intercepted at entry and timers have in-memory substitutes.",
            "The separate caller prefixes finish before the writer call. Each comparison records the forwarded numeric argument. The report counts file-backed region hashes separately from executed cases.",
            "Repeated clock actions pass the preceding original return's edit values into the next product capture. Each actual product output is compared element by element with the observation for that same edition.",
        ],
        "scope_limits": [
            "R6 covered the independent VRM window and fifth motherboard editor. This comparison adds the preceding four rails, the constructor calibration used by the first refresh and the separate board-clock button across seven R7 actions.",
            "Mock rejection, timeout and truncation belong to the separate state checks. The four-rail motherboard experiment compares two product actions. Each publishes its own pair of labels.",
            "Fixed successful fixtures and emulated arithmetic provide software evidence. Physical acceptance, electrical response, elapsed time and a real board refresh after a change remain unmeasured.",
        ],
    }
    payload = (json.dumps(report, indent=2, ensure_ascii=True, allow_nan=False) + "\n").encode()
    if args.output:
        args.output.write_bytes(payload)
    if args.check:
        require(args.check.read_bytes() == payload, f"regenerated report differs from {args.check}")
    print(json.dumps(counts, sort_keys=True))


if __name__ == "__main__":
    main()
